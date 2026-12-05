// S5 geometry entry points: vertex array pointers, glDrawArrays, immediate mode, packet emission.
// Semantics: glspec30 2.6 (Begin/End), 2.8 (vertex arrays, DrawArrays = Begin + ArrayElement + End),
// 2.9 (buffer objects as array sources). Decisions D51-D59 (geometry.hpp).
#include "gl/geometry.hpp"

#include "egl/egl.hpp"
#include "gl/entry.hpp"
#include "vk/upload.hpp"

namespace orionvk::gl {

namespace {

// ---- packets of the frame being recorded --------------------------------------------------------
PodVec<DrawPacket> g_packets;
std::uint64_t g_packets_serial = 0;

// Matrix snapshot cache (D59): valid for one context within one frame.
struct MatrixCache {
    const State* owner;
    std::uint64_t serial;
    VkBuffer buffer;
    VkDeviceSize offset;
} g_mat{};

// Shared quad index buffer (D53): 0,1,2, 0,2,3 per quad, uint32.
vk::StaticBuffer g_quad_ib{};
std::uint32_t g_quad_cap = 0;  // quads

// Immediate-mode vertices (D58) gathered between glBegin and glEnd.
struct ImmVertex {
    float pos[3];
    float tex[2];
    std::uint8_t color[4];
};
static_assert(sizeof(ImmVertex) == 24);
PodVec<ImmVertex> g_imm;

// Draw scratch: draws are not reentrant (one GL thread, D22); a static keeps the ~200-byte Geometry
// off the stack (no stack-protector canary on the draw path).
Geometry g_geo;

constexpr std::uint32_t kAttrMaxOffset = 2047;  // minimum maxVertexInputAttributeOffset (Vulkan 1.1)

[[gnu::noinline]] bool grow_quads(std::uint32_t quads) {
    std::uint32_t cap = g_quad_cap ? g_quad_cap * 2 : 16384;
    while (cap < quads) cap *= 2;
    vk::FrameRing& ring = egl::g.ring;
    vk::StaticBuffer nb;
    const vk::StaticWrite w = vk::static_begin(ring, VkDeviceSize(cap) * 6 * 4, VK_BUFFER_USAGE_INDEX_BUFFER_BIT, nb);
    if (!w.ptr) return false;
    auto* idx = static_cast<std::uint32_t*>(w.ptr);
    for (std::uint32_t q = 0; q < cap; ++q) {
        const std::uint32_t v = q * 4;
        idx[0] = v;
        idx[1] = v + 1;
        idx[2] = v + 2;
        idx[3] = v;
        idx[4] = v + 2;
        idx[5] = v + 3;
        idx += 6;
    }
    vk::static_end(ring, nb, w);
    if (g_quad_ib.buffer) ring.retire(g_quad_ib.buffer, g_quad_ib.alloc);
    g_quad_ib = nb;
    g_quad_cap = cap;
    return true;
}

[[gnu::noinline]] void write_matrices(State& s, std::uint64_t serial) {
    const vk::ArenaAlloc a = egl::g.ring.current().arena.alloc(
        sizeof(Matrices), vk::core.props.limits.minUniformBufferOffsetAlignment);
    auto* m = static_cast<Matrices*>(a.ptr);
    m->modelview = s.modelview[s.modelview_depth];
    m->projection = s.projection[s.projection_depth];
    for (int u = 0; u < kUnits; ++u) m->texture[u] = s.unit[u].tex_stack[s.unit[u].tex_depth];
    g_mat = {&s, serial, a.buffer, a.offset};
}

// Vertices that form whole primitives (glspec30 2.6.1: incomplete primitives are ignored).
}  // namespace

std::uint32_t usable_count(GLenum mode, std::uint32_t n) {
    switch (mode) {
        case GL_LINES: return n & ~1u;
        case GL_LINE_STRIP: return n >= 2 ? n : 0;
        case GL_TRIANGLE_STRIP:
        case GL_TRIANGLE_FAN: return n >= 3 ? n : 0;
        default: return n & ~3u;  // GL_QUADS
    }
}

namespace {

bool valid_mode(GLenum mode) {
    return mode == GL_LINES || mode == GL_LINE_STRIP || mode == GL_TRIANGLE_STRIP || mode == GL_TRIANGLE_FAN ||
           mode == GL_QUADS;
}

struct Dst {
    void* ptr;
    VkBuffer buffer;
    VkDeviceSize offset;
};
[[gnu::always_inline]] inline Dst dst_alloc(bool to_list, std::uint32_t size) {
    if (to_list) {
        const std::uint32_t off = list_alloc(size);
        return {list_data() + off, VK_NULL_HANDLE, off};
    }
    const vk::ArenaAlloc a = egl::g.ring.current().arena.alloc(size, 16);
    return {a.ptr, a.buffer, a.offset};
}

std::uint8_t to_unorm8(float f) {  // glspec30 2.19.9: clamp to [0, 1], round to nearest k / 255
    f = clamp01(f);
    return std::uint8_t(f * 255.f + 0.5f);
}

// glspec30 table 2.4, intersected with the types 1.12.2 passes (D42).
bool vertex_type(GLenum t) { return t == GL_SHORT || t == GL_INT || t == GL_FLOAT; }
bool normal_type(GLenum t) { return t == GL_BYTE || vertex_type(t); }
bool color_type(GLenum t) { return t >= GL_BYTE && t <= GL_FLOAT; }

void set_pointer(State& s, int index, GLint size, GLenum type, GLsizei stride, std::uintptr_t ptr) {
    ArrayPointer& a = s.arrays[index];
    a.pointer = ptr;
    a.buffer = s.array_buffer;
    a.type = type;
    a.size = size;
    a.stride = stride;
}

}  // namespace

std::uint32_t type_size(GLenum type) {
    switch (type) {
        case GL_BYTE:
        case GL_UNSIGNED_BYTE: return 1;
        case GL_SHORT:
        case GL_UNSIGNED_SHORT: return 2;
        default: return 4;  // INT, UNSIGNED_INT, FLOAT
    }
}

const PodVec<DrawPacket>& frame_packets() {
    if (g_packets_serial != egl::g.ring.serial()) g_packets.clear();
    return g_packets;
}

void emit(State& s, const Geometry& g) {
    const std::uint64_t serial = egl::g.ring.serial();
    if (g_packets_serial != serial) [[unlikely]] {
        g_packets.clear();
        g_packets_serial = serial;
    }
    VkBuffer ib = VK_NULL_HANDLE;
    std::uint32_t index_count = 0;
    if (g.mode == GL_QUADS) {
        const std::uint32_t quads = g.count / 4;
        if (quads > g_quad_cap && !grow_quads(quads)) [[unlikely]] return;
        ib = g_quad_ib.buffer;
        index_count = quads * 6;
    }
    constexpr std::uint32_t kMatrixBits = kDirtyModelview | kDirtyProjection | kDirtyTexMatrix;
    if ((s.dirty & kMatrixBits) || g_mat.owner != &s || g_mat.serial != serial) write_matrices(s, serial);
    DrawPacket& p = g_packets.push_back(DrawPacket{});
    p.geo = g;
    p.index_buffer = ib;
    p.index_count = index_count;
    std::memcpy(p.color, s.color, sizeof p.color);
    std::memcpy(p.normal, s.normal, sizeof p.normal);
    for (int u = 0; u < kUnits; ++u) std::memcpy(p.texcoord[u], s.unit[u].texcoord, sizeof p.texcoord[u]);
    p.matrices = g_mat.buffer;
    p.matrices_offset = g_mat.offset;
    p.dirty = s.dirty;  // D59: what changed since the previous packet; S6 consumes it here
    s.dirty = 0;
}

// D54: enabled client arrays are copied verbatim. When every client array lies inside one stride of
// one base address (interleaved, the vanilla BufferBuilder case), a single memcpy copies the vertex
// range; otherwise each array is gathered into its own tightly packed binding. Arrays sourced from a
// buffer object are bound in place (grouped by buffer and stride), offset to `first`.
bool capture(const State& s, GLint first, std::uint32_t count, bool to_list, Geometry& g) {
    const std::uint8_t enabled = s.client;
    if (!(enabled & kClientVertex)) return false;  // no Vertex call: nothing is drawn (2.8)
    g.count = count;
    g.attr_mask = 0;
    g.n_bindings = 0;
    // Bytes per element and effective stride (0 = tightly packed, 2.8); recomputed, not stored, so no
    // local array (stack-protector canary) is needed.
    auto elem = [&s](int i) { return std::uint32_t(s.arrays[i].size) * type_size(s.arrays[i].type); };
    auto stride = [&s, &elem](int i) { return s.arrays[i].stride ? std::uint32_t(s.arrays[i].stride) : elem(i); };
    std::uint8_t client_mask = 0;
    for (int i = 0; i < kArrayCount; ++i) {
        if (!(enabled & (1u << i))) continue;
        const ArrayPointer& a = s.arrays[i];
        g.attr_mask |= std::uint8_t(1u << i);
        g.attr[i].size = std::uint8_t(a.size);
        g.attr[i].type = a.type;
        if (a.buffer) {
            if (to_list) return false;
            const VkBuffer b = buffer_storage(a.buffer);
            if (!b) return false;
            const VkDeviceSize base = a.pointer + VkDeviceSize(first) * stride(i);
            int k = 0;
            for (; k < g.n_bindings; ++k) {
                const VertexBinding& vb = g.bind[k];
                if (vb.buffer == b && vb.stride == stride(i) && base >= vb.offset &&
                    base - vb.offset <= kAttrMaxOffset)
                    break;
            }
            if (k == g.n_bindings) g.bind[g.n_bindings++] = {b, base, stride(i)};
            g.attr[i].binding = std::uint8_t(k);
            g.attr[i].offset = std::uint32_t(base - g.bind[k].offset);
        } else {
            client_mask |= std::uint8_t(1u << i);
        }
    }
    if (!client_mask) return true;

    // Interleaved?
    std::uintptr_t base = ~std::uintptr_t(0);
    std::uint32_t S = 0;
    bool inter = true;
    for (int i = 0; i < kArrayCount; ++i) {
        if (!(client_mask & (1u << i))) continue;
        if (S == 0) S = stride(i);
        inter &= stride(i) == S;
        if (s.arrays[i].pointer < base) base = s.arrays[i].pointer;
    }
    std::uint32_t span = 0;  // bytes of the last vertex actually read
    for (int i = 0; inter && i < kArrayCount; ++i) {
        if (!(client_mask & (1u << i))) continue;
        const std::uintptr_t off = s.arrays[i].pointer - base;
        if (off + elem(i) > S) inter = false;
        else if (off + elem(i) > span) span = std::uint32_t(off + elem(i));
    }
    if (inter) {
        const std::uint32_t bytes = (count - 1) * S + span;
        const Dst d = dst_alloc(to_list, bytes);
        std::memcpy(d.ptr, reinterpret_cast<const void*>(base + std::uintptr_t(first) * S), bytes);
        const std::uint8_t k = g.n_bindings++;
        g.bind[k] = {d.buffer, d.offset, S};
        for (int i = 0; i < kArrayCount; ++i)
            if (client_mask & (1u << i)) {
                g.attr[i].binding = k;
                g.attr[i].offset = std::uint32_t(s.arrays[i].pointer - base);
            }
        return true;
    }
    for (int i = 0; i < kArrayCount; ++i) {
        if (!(client_mask & (1u << i))) continue;
        const std::uint32_t out_stride = (elem(i) + 3) & ~3u;  // keep 4-byte alignment per vertex
        const Dst d = dst_alloc(to_list, count * out_stride);
        auto* dst = static_cast<std::uint8_t*>(d.ptr);
        const auto* src = reinterpret_cast<const std::uint8_t*>(s.arrays[i].pointer) + std::size_t(first) * stride(i);
        for (std::uint32_t v = 0; v < count; ++v) std::memcpy(dst + v * out_stride, src + v * stride(i), elem(i));
        const std::uint8_t k = g.n_bindings++;
        g.bind[k] = {d.buffer, d.offset, out_stride};
        g.attr[i].binding = k;
        g.attr[i].offset = 0;
    }
    return true;
}

// ---- vertex arrays ------------------------------------------------------------------------------
ORIONVK_GL_API void glVertexPointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    State& s = ORIONVK_GL_CTX();
    if (!vertex_type(type)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set_pointer(s, kArrayVertex, size, type, stride, reinterpret_cast<std::uintptr_t>(pointer));
}

ORIONVK_GL_API void glNormalPointer(GLenum type, GLsizei stride, const void* pointer) {
    State& s = ORIONVK_GL_CTX();
    if (!normal_type(type)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set_pointer(s, kArrayNormal, 3, type, stride, reinterpret_cast<std::uintptr_t>(pointer));
}

ORIONVK_GL_API void glColorPointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    State& s = ORIONVK_GL_CTX();
    if (!color_type(type)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set_pointer(s, kArrayColor, size, type, stride, reinterpret_cast<std::uintptr_t>(pointer));
}

ORIONVK_GL_API void glTexCoordPointer(GLint size, GLenum type, GLsizei stride, const void* pointer) {
    State& s = ORIONVK_GL_CTX();
    if (!vertex_type(type)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    set_pointer(s, kArrayTexCoord0 + s.client_active_unit, size, type, stride,
                reinterpret_cast<std::uintptr_t>(pointer));
}

ORIONVK_GL_API void glDrawArrays(GLenum mode, GLint first, GLsizei count) {
    State& s = ORIONVK_GL_CTX();
    if (!valid_mode(mode)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    if (s.compiling) [[unlikely]] return list_draw(s, mode, first, count);
    const std::uint32_t n = count > 0 ? usable_count(mode, std::uint32_t(count)) : 0;
    if (!n) return;
    g_geo.mode = mode;
    if (!capture(s, first, n, false, g_geo)) return;
    emit(s, g_geo);
}

// ---- immediate mode (D58: only FontRenderer, TexCoord2f + Vertex3f inside Begin/End) -------------
ORIONVK_GL_API void glBegin(GLenum mode) {
    State& s = ORIONVK_GL_CTX();
    if (!valid_mode(mode)) return ORIONVK_GL_ERROR(s, GL_INVALID_ENUM);
    s.in_begin = true;
    s.begin_mode = mode;
    g_imm.clear();
}

ORIONVK_GL_API void glVertex3f(GLfloat x, GLfloat y, GLfloat z) {
    State& s = ORIONVK_GL_CTX();
    if (!s.in_begin) [[unlikely]] return;  // outside Begin/End: ignored (1.12.2 never does it)
    ImmVertex& v = *g_imm.append(1);
    v.pos[0] = x;
    v.pos[1] = y;
    v.pos[2] = z;
    v.tex[0] = s.unit[0].texcoord[0];
    v.tex[1] = s.unit[0].texcoord[1];
    v.color[0] = to_unorm8(s.color[0]);
    v.color[1] = to_unorm8(s.color[1]);
    v.color[2] = to_unorm8(s.color[2]);
    v.color[3] = to_unorm8(s.color[3]);
}

ORIONVK_GL_API void glEnd() {
    State& s = ORIONVK_GL_CTX();
    if (!s.in_begin) return;
    s.in_begin = false;
    const std::uint32_t n = usable_count(s.begin_mode, g_imm.size());
    if (!n) return;
    const vk::ArenaAlloc a = egl::g.ring.current().arena.alloc(n * sizeof(ImmVertex), 16);
    std::memcpy(a.ptr, g_imm.data(), n * sizeof(ImmVertex));
    Geometry& g = g_geo;
    g.mode = s.begin_mode;
    g.count = n;
    g.attr_mask = kClientVertex | kClientColor | kClientTexCoord0;
    g.n_bindings = 1;
    g.bind[0] = {a.buffer, a.offset, sizeof(ImmVertex)};
    g.attr[kArrayVertex] = {0, 3, GL_FLOAT, 0};
    g.attr[kArrayTexCoord0] = {0, 2, GL_FLOAT, 12};
    g.attr[kArrayColor] = {0, 4, GL_UNSIGNED_BYTE, 20};
    emit(s, g);
}

// Called by objects.cpp.
void geometry_shutdown() {
    vk::static_destroy(g_quad_ib);
    g_quad_cap = 0;
    g_mat = MatrixCache{};
    g_packets.reset();
    g_imm.reset();
}

}  // namespace orionvk::gl
