// S5 shared objects (D36: one namespace for every context): buffer objects (glspec30 2.9) and display
// lists (glspec30 5.4). Decisions D55 (glBufferData orphans), D56 (static memory), D57 (display lists).
#include <cstring>

#include "egl/egl.hpp"
#include "gl/entry.hpp"
#include "gl/geometry.hpp"
#include "vk/upload.hpp"

namespace orionvk::gl {

void geometry_shutdown();  // geometry.cpp

namespace {

// ---- buffer objects -----------------------------------------------------------------------------
struct BufferObj {
    vk::StaticBuffer store;
    bool used;  // generated (or bound) and not deleted
};
PodVec<BufferObj> g_buffers;  // index = name; 0 unused
PodVec<GLuint> g_free_buffers;

void retire(vk::StaticBuffer& b) {
    if (b.buffer) egl::g.ring.retire(b.buffer, b.alloc);
    b = vk::StaticBuffer{};
}

// ---- display lists ------------------------------------------------------------------------------
// Entry points the code records into a list, and those glspec30 5.5 executes immediately while
// compiling (tools/gl_lists.py checks both against the bytecode and the spec).
[[maybe_unused]] constexpr const char* kListRecorded[] = {"glDrawArrays", "glPushMatrix", "glPopMatrix", "glMultMatrixf"};
[[maybe_unused]] constexpr const char* kListImmediate[] = {
    "glEnableClientState", "glDisableClientState", "glVertexPointer", "glColorPointer", "glTexCoordPointer",
    "glNormalPointer", "glClientActiveTexture", "glBindBuffer", "glBufferData", "glGenBuffers",
    "glDeleteBuffers", "glGenLists", "glDeleteLists"};

enum class ListOp : std::uint8_t { Draw, Push, Pop, Mult };
struct ListCmd {
    ListOp op;
    std::uint32_t index;  // Draw: into draws; Mult: into mats
};

struct ListObj {
    PodVec<ListCmd> cmds;
    PodVec<Geometry> draws;  // bindings hold offsets into `store`
    PodVec<Mat4> mats;
    vk::StaticBuffer store;
};
PodVec<ListObj*> g_lists;  // index = name; nullptr = unused
GLuint g_next_list = 1;

// Compilation in progress (one GL thread, D22).
ListObj* g_compile = nullptr;
GLuint g_compile_name = 0;
PodVec<std::uint8_t> g_compile_data;

void free_list(ListObj* l, bool now) {
    if (!l) return;
    if (now) vk::static_destroy(l->store);
    else retire(l->store);
    delete l;
}

}  // namespace

std::uint32_t list_alloc(std::uint32_t size) {
    const std::uint32_t off = (g_compile_data.size() + 15) & ~15u;
    g_compile_data.resize(off);
    g_compile_data.append(size);
    return off;
}
std::uint8_t* list_data() { return g_compile_data.data(); }

VkBuffer buffer_storage(GLuint name) { return name < g_buffers.size() ? g_buffers[name].store.buffer : VK_NULL_HANDLE; }
VkDeviceSize buffer_size(GLuint name) { return name < g_buffers.size() ? g_buffers[name].store.size : 0; }

// ---- buffer entry points --------------------------------------------------------------------------
ORIONVK_GL_API void glGenBuffers(GLsizei n, GLuint* buffers) {
    ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < n; ++i) {
        GLuint name;
        if (!g_free_buffers.empty()) {
            name = g_free_buffers.back();
            g_free_buffers.pop_back();
        } else {
            if (g_buffers.empty()) g_buffers.resize(1);
            name = g_buffers.size();
            g_buffers.resize(name + 1);
        }
        g_buffers[name].used = true;
        buffers[i] = name;
    }
}

ORIONVK_GL_API void glDeleteBuffers(GLsizei n, const GLuint* buffers) {
    State& s = ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < n; ++i) {
        const GLuint name = buffers[i];
        if (name == 0 || name >= g_buffers.size() || !g_buffers[name].used) continue;  // ignored (2.9)
        retire(g_buffers[name].store);
        g_buffers[name].used = false;
        g_free_buffers.push_back(name);
        // glspec30 2.9 does not say what a binding of a deleted name refers to: cleared, so no draw
        // reads retired storage.
        if (s.array_buffer == name) s.array_buffer = 0;
        for (ArrayPointer& a : s.arrays)
            if (a.buffer == name) a.buffer = 0;
    }
}

ORIONVK_GL_API void glBindBuffer(GLenum target, GLuint buffer) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_ARRAY_BUFFER) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    if (buffer >= g_buffers.size()) [[unlikely]] {  // binding an unused name creates the object (2.9)
        if (g_buffers.empty()) g_buffers.resize(1);
        g_buffers.resize(buffer + 1);
    }
    if (buffer) g_buffers[buffer].used = true;
    s.array_buffer = buffer;
}

ORIONVK_GL_API void glBufferData(GLenum target, GLsizeiptr size, const void* data, GLenum usage) {
    State& s = ORIONVK_GL_CTX();
    if (target != GL_ARRAY_BUFFER || usage != GL_STATIC_DRAW) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    if (s.array_buffer == 0) return ORIONVK_GL_ERROR(s, GL_INVALID_OPERATION);
    BufferObj& b = g_buffers[s.array_buffer];
    retire(b.store);  // D55: never written in place
    if (size <= 0) return;  // D42: no INVALID_VALUE for a negative size
    vk::FrameRing& ring = egl::g.ring;
    const vk::StaticWrite w =
        vk::static_begin(ring, VkDeviceSize(size), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, b.store);
    if (!w.ptr) return ORIONVK_GL_ERROR(s, GL_OUT_OF_MEMORY);
    if (data) std::memcpy(w.ptr, data, std::size_t(size));
    vk::static_end(ring, b.store, w);
}

// ---- display list entry points --------------------------------------------------------------------
ORIONVK_GL_API GLuint glGenLists(GLsizei range) {
    ORIONVK_GL_CTX();
    if (range <= 0) return 0;
    // Fresh names at the end; a single name may reuse a deleted one.
    GLuint first = 0;
    if (range == 1)
        for (GLuint n = 1; n < g_lists.size() && n < g_next_list; ++n)
            if (!g_lists[n]) {
                first = n;
                break;
            }
    if (!first) {
        first = g_next_list;
        g_next_list += GLuint(range);
        if (g_lists.size() < g_next_list) g_lists.resize(g_next_list);
    }
    for (GLsizei i = 0; i < range; ++i) g_lists[first + i] = new ListObj{};  // empty lists (5.4)
    return first;
}

ORIONVK_GL_API void glDeleteLists(GLuint list, GLsizei range) {
    ORIONVK_GL_CTX();
    for (GLsizei i = 0; i < range; ++i) {
        const GLuint n = list + GLuint(i);
        if (n == 0 || n >= g_lists.size()) continue;
        free_list(g_lists[n], false);
        g_lists[n] = nullptr;
    }
}

ORIONVK_GL_API void glNewList(GLuint list, GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    if (mode != GL_COMPILE) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);  // D42: only COMPILE is sent
    if (!g_compile) g_compile = new ListObj{};
    g_compile->cmds.clear();
    g_compile->draws.clear();
    g_compile->mats.clear();
    g_compile_data.clear();
    g_compile_name = list;
    s.compiling = true;
}

ORIONVK_GL_API void glEndList() {
    State& s = ORIONVK_GL_CTX();
    if (!s.compiling) return;
    s.compiling = false;
    ListObj* l = g_compile;
    g_compile = nullptr;
    if (!g_compile_data.empty()) {
        vk::FrameRing& ring = egl::g.ring;
        const vk::StaticWrite w =
            vk::static_begin(ring, g_compile_data.size(), VK_BUFFER_USAGE_VERTEX_BUFFER_BIT, l->store);
        if (!w.ptr) {
            free_list(l, true);
            return ORIONVK_GL_ERROR(s, GL_OUT_OF_MEMORY);  // 5.4: the old list stays
        }
        std::memcpy(w.ptr, g_compile_data.data(), g_compile_data.size());
        vk::static_end(ring, l->store, w);
        for (Geometry& g : l->draws)
            for (int k = 0; k < g.n_bindings; ++k) g.bind[k].buffer = l->store.buffer;
    }
    // 5.4: the list is associated with its name only now.
    const GLuint n = g_compile_name;
    if (n >= g_lists.size()) g_lists.resize(n + 1);
    if (n >= g_next_list) g_next_list = n + 1;
    free_list(g_lists[n], false);
    g_lists[n] = l;
}

ORIONVK_GL_API void glCallList(GLuint list) {
    State& s = ORIONVK_GL_CTX();
    if (list >= g_lists.size() || !g_lists[list]) return;  // no such list: no effect (5.4)
    const ListObj& l = *g_lists[list];
    for (const ListCmd& c : l.cmds) {
        switch (c.op) {
            case ListOp::Draw: emit(s, l.draws[c.index]); break;
            case ListOp::Push: matrix_push(s); break;
            case ListOp::Pop: matrix_pop(s); break;
            case ListOp::Mult: matrix_mult(s, l.mats[c.index].m); break;
        }
    }
}

// ---- recording (called while s.compiling) ---------------------------------------------------------
void list_draw(State& s, GLenum mode, GLint first, GLsizei count) {
    const std::uint32_t n = count > 0 ? usable_count(mode, std::uint32_t(count)) : 0;
    if (!n) return;
    Geometry g{};
    g.mode = mode;
    // 5.4: array data is dereferenced now. Buffer-object sources are not reached while compiling (D57).
    if (!capture(s, first, n, true, g)) {
#if ORIONVK_VK_DEBUG
        if (s.client & kClientVertex) ORIONVK_LOGW("glDrawArrays in a display list reads a buffer object: dropped");
#endif
        return;
    }
    g_compile->cmds.push_back({ListOp::Draw, g_compile->draws.size()});
    g_compile->draws.push_back(g);
}

void list_push(State&) { g_compile->cmds.push_back({ListOp::Push, 0}); }
void list_pop(State&) { g_compile->cmds.push_back({ListOp::Pop, 0}); }
void list_mult(State&, const GLfloat* m) {
    g_compile->cmds.push_back({ListOp::Mult, g_compile->mats.size()});
    Mat4& d = g_compile->mats.push_back(Mat4{});
    std::memcpy(d.m, m, sizeof d.m);
}

void list_debug_check([[maybe_unused]] const char* fn) {
#if ORIONVK_VK_DEBUG
    for (const char* n : kListRecorded)
        if (!std::strcmp(n, fn)) return;
    for (const char* n : kListImmediate)
        if (!std::strcmp(n, fn)) return;
    if (!std::strcmp(fn, "glEndList")) return;
    static const char* logged[64];
    static int n_logged = 0;
    for (int i = 0; i < n_logged; ++i)
        if (logged[i] == fn) return;
    if (n_logged < 64) logged[n_logged++] = fn;
    ORIONVK_LOGW("%s called while compiling a display list: executed immediately (D57)", fn);
#endif
}

void objects_shutdown() {
    vk::vkd.vkDeviceWaitIdle(vk::core.device);  // immediate frees below
    for (BufferObj& b : g_buffers) vk::static_destroy(b.store);
    g_buffers.reset();
    g_free_buffers.reset();
    for (ListObj*& l : g_lists) {
        free_list(l, true);
        l = nullptr;
    }
    g_lists.reset();
    g_next_list = 1;
    free_list(g_compile, true);
    g_compile = nullptr;
    g_compile_data.reset();
    geometry_shutdown();
}

}  // namespace orionvk::gl
