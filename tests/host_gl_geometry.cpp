// Host test of the S5 geometry layer (D51) on Mesa lavapipe + validation, through a real EGL pbuffer
// context: immediate mode (D58), client arrays (D54), VBOs (D55/D56, mapped and staged), display lists
// (D57), quad indices (D53), matrix snapshots + dirty hook (D59), draw modes and errors (D52/D42).
// Every byte a packet points at is read back from the GPU and compared with a CPU reference.
//   host_gl_geometry             run the checks
//   host_gl_geometry --accepted  every enum each S5 entry point accepts (tools/check_gl_accept.py)
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "egl/egl.hpp"
#include "gl/api.hpp"
#include "gl/geometry.hpp"
#include "vk/upload.hpp"

using namespace orionvk;
using namespace orionvk::gl;

namespace {

int g_fail = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            ++g_fail;                                                     \
        }                                                                 \
    } while (0)

EGLDisplay g_dpy;
EGLSurface g_pb;
EGLContext g_ctx;

void setup() {
    capture_packets = true;
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(eglInitialize(g_dpy, nullptr, nullptr));
    const EGLint cfg_attr[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                               EGL_DEPTH_SIZE, 24, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig cfg = nullptr;
    EGLint n = 0;
    CHECK(eglChooseConfig(g_dpy, cfg_attr, &cfg, 1, &n) && n == 1);
    const EGLint pb_attr[] = {EGL_WIDTH, 16, EGL_HEIGHT, 16, EGL_NONE};
    g_pb = eglCreatePbufferSurface(g_dpy, cfg, pb_attr);
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    CHECK(g_pb != EGL_NO_SURFACE && g_ctx != EGL_NO_CONTEXT);
    CHECK(eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx));
}

// ---- GPU readback ------------------------------------------------------------------------------
struct Pending {
    VkBuffer buf;
    VmaAllocation mem;
    const std::uint8_t* ptr;
    std::vector<std::uint8_t> want;
    const char* what;
    bool floats;  // compare as floats (0 == -0) instead of bytes
};
std::vector<Pending> g_pending;

// Copies `size` bytes at (buffer, offset) into a readback buffer within the current frame, to be
// compared with `want` after end_frame().
void expect_gpu(VkBuffer buffer, VkDeviceSize offset, const void* want, std::size_t size, const char* what,
                bool floats = false) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai{};
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocationInfo info{};
    Pending p{};
    CHECK(vmaCreateBuffer(vk::core.vma, &bi, &ai, &p.buf, &p.mem, &info) == VK_SUCCESS);
    p.ptr = static_cast<const std::uint8_t*>(info.pMappedData);
    p.want.assign(static_cast<const std::uint8_t*>(want), static_cast<const std::uint8_t*>(want) + size);
    p.what = what;
    p.floats = floats;
    end_pass();  // transfers are recorded outside the render pass
    VkCommandBuffer cmd = egl::g.ring.current().cmd;
    // Our upload barrier targets vertex input; the test reads with a transfer, so it adds its own.
    VkMemoryBarrier mb{};
    mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
    mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT | VK_ACCESS_HOST_WRITE_BIT;
    mb.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    vk::vkd.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_HOST_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 1, &mb, 0, nullptr, 0, nullptr);
    VkBufferCopy region{offset, 0, size};
    vk::vkd.vkCmdCopyBuffer(cmd, buffer, p.buf, 1, &region);
    g_pending.push_back(std::move(p));
}

void end_frame() {
    CHECK(eglSwapBuffers(g_dpy, g_pb));
    vk::vkd.vkDeviceWaitIdle(vk::core.device);
    for (Pending& p : g_pending) {
        vmaInvalidateAllocation(vk::core.vma, p.mem, 0, VK_WHOLE_SIZE);
        bool same = std::memcmp(p.ptr, p.want.data(), p.want.size()) == 0;
        if (p.floats) {
            same = true;
            for (std::size_t i = 0; i + 4 <= p.want.size(); i += 4) {
                float g, w;
                std::memcpy(&g, p.ptr + i, 4);
                std::memcpy(&w, p.want.data() + i, 4);
                same &= g == w;
            }
        }
        if (!same) {
            std::printf("FAIL readback mismatch: %s\n", p.what);
            if (p.want.size() % 4 == 0 && p.want.size() <= 64)
                for (std::size_t i = 0; i < p.want.size(); i += 4) {
                    float g, w;
                    std::memcpy(&g, p.ptr + i, 4);
                    std::memcpy(&w, p.want.data() + i, 4);
                    std::printf("  [%zu] got %g want %g\n", i / 4, g, w);
                }
        }
        g_fail += !same;
        vmaDestroyBuffer(vk::core.vma, p.buf, p.mem);
    }
    g_pending.clear();
}

const PodVec<DrawPacket>& packets() { return frame_packets(); }

// ---- vanilla vertex formats (cdy.<clinit>: BLOCK = pos f32x3, color u8x4, uv f32x2, lightmap s16x2) ----
struct BlockVertex {
    float pos[3];
    std::uint8_t color[4];
    float uv[2];
    std::int16_t lm[2];
};
static_assert(sizeof(BlockVertex) == 28);

void set_block_pointers(const BlockVertex* v) {
    const auto* b = reinterpret_cast<const std::uint8_t*>(v);
    glVertexPointer(3, GL_FLOAT, 28, b);
    glColorPointer(4, GL_UNSIGNED_BYTE, 28, b + 12);
    glClientActiveTexture(GL_TEXTURE0);
    glTexCoordPointer(2, GL_FLOAT, 28, b + 16);
    glClientActiveTexture(GL_TEXTURE1);
    glTexCoordPointer(2, GL_SHORT, 28, b + 24);
    glClientActiveTexture(GL_TEXTURE0);
}
void enable_block(bool on) {
    auto f = on ? glEnableClientState : glDisableClientState;
    f(GL_VERTEX_ARRAY);
    f(GL_COLOR_ARRAY);
    glClientActiveTexture(GL_TEXTURE0);
    f(GL_TEXTURE_COORD_ARRAY);
    glClientActiveTexture(GL_TEXTURE1);
    f(GL_TEXTURE_COORD_ARRAY);
    glClientActiveTexture(GL_TEXTURE0);
}

std::vector<BlockVertex> make_block(int n, float seed) {
    std::vector<BlockVertex> v(n);
    for (int i = 0; i < n; ++i) {
        v[i] = {{seed + i, seed * 2 + i, -float(i)},
                {std::uint8_t(i), std::uint8_t(2 * i), std::uint8_t(255 - i), 255},
                {i / 16.f, 1 - i / 16.f},
                {std::int16_t(i * 16), std::int16_t(240 - i)}};
    }
    return v;
}

void check_block_layout(const Geometry& g) {
    CHECK(g.n_bindings == 1 && g.bind[0].stride == 28);
    CHECK(g.attr_mask == (kClientVertex | kClientColor | kClientTexCoord0 | (kClientTexCoord0 << 1)));
    CHECK(g.attr[kArrayVertex].offset == 0 && g.attr[kArrayVertex].size == 3 && g.attr[kArrayVertex].type == GL_FLOAT);
    CHECK(g.attr[kArrayColor].offset == 12 && g.attr[kArrayColor].type == GL_UNSIGNED_BYTE);
    CHECK(g.attr[kArrayTexCoord0].offset == 16 && g.attr[kArrayTexCoord0].type == GL_FLOAT);
    CHECK(g.attr[kArrayTexCoord0 + 1].offset == 24 && g.attr[kArrayTexCoord0 + 1].type == GL_SHORT);
}

Mat4 current_modelview() { return cur->modelview[cur->modelview_depth]; }

// ---- tests ---------------------------------------------------------------------------------------
void test_immediate() {
    const std::uint32_t before = packets().size();
    glColor4f(1.f, 0.5f, 0.f, 2.f);  // alpha clamps to 1 (2.19.9)
    glBegin(GL_TRIANGLE_STRIP);
    const float q[4][5] = {{0, 0, 1, 2, 0}, {0, 1, 3, 4, 0}, {1, 0, 5, 6, 0}, {1, 1, 7, 8, 0}};
    for (const auto& v : q) {
        glTexCoord2f(v[0], v[1]);
        glVertex3f(v[2], v[3], v[4]);
    }
    glEnd();
    CHECK(glGetError() == GL_NO_ERROR);
    CHECK(packets().size() == before + 1);
    const DrawPacket& p = packets().back();
    CHECK(p.geo.mode == GL_TRIANGLE_STRIP && p.geo.count == 4 && p.index_buffer == VK_NULL_HANDLE);
    CHECK(p.geo.attr_mask == (kClientVertex | kClientColor | kClientTexCoord0));
    CHECK(p.geo.n_bindings == 1 && p.geo.bind[0].stride == 24);
    struct V {
        float pos[3], tex[2];
        std::uint8_t c[4];
    } want[4];
    for (int i = 0; i < 4; ++i) want[i] = {{q[i][2], q[i][3], q[i][4]}, {q[i][0], q[i][1]}, {255, 128, 0, 255}};
    expect_gpu(p.geo.bind[0].buffer, p.geo.bind[0].offset, want, sizeof want, "immediate vertices");
    // glVertex outside Begin/End and an incomplete strip produce nothing.
    glVertex3f(1, 2, 3);
    glBegin(GL_TRIANGLE_STRIP);
    glVertex3f(0, 0, 0);
    glVertex3f(1, 0, 0);
    glEnd();
    CHECK(packets().size() == before + 1);
}

void test_client_arrays() {
    const std::uint32_t before = packets().size();
    auto v = make_block(12, 3.f);
    set_block_pointers(v.data());
    enable_block(true);
    glDrawArrays(GL_QUADS, 2, 9);  // 9 -> 8 vertices (2.6.1), from vertex 2
    CHECK(packets().size() == before + 1);
    const DrawPacket& p = packets().back();
    CHECK(p.geo.mode == GL_QUADS && p.geo.count == 8 && p.index_count == 12 && p.index_buffer != VK_NULL_HANDLE);
    check_block_layout(p.geo);
    expect_gpu(p.geo.bind[0].buffer, p.geo.bind[0].offset, v.data() + 2, 8 * 28, "interleaved client copy");
    const std::uint32_t idx[12] = {0, 1, 2, 0, 2, 3, 4, 5, 6, 4, 6, 7};
    expect_gpu(p.index_buffer, 0, idx, sizeof idx, "quad index buffer");

    // Interleaved, last attribute ends before the stride (POSITION_NORMAL: pos 12 + normal 3 + pad 1):
    // the copy stops at the last byte read.
    enable_block(false);
    struct PN {
        float pos[3];
        std::int8_t n[3];
        std::uint8_t pad;
    } pn[3] = {{{1, 2, 3}, {1, -2, 3}, 0xAA}, {{4, 5, 6}, {-4, 5, -6}, 0xBB}, {{7, 8, 9}, {7, 8, 9}, 0xCC}};
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_NORMAL_ARRAY);
    glVertexPointer(3, GL_FLOAT, 16, pn);
    glNormalPointer(GL_BYTE, 16, reinterpret_cast<std::uint8_t*>(pn) + 12);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 3);
    const DrawPacket& q = packets().back();
    CHECK(q.geo.mode == GL_TRIANGLE_FAN && q.geo.count == 3 && q.geo.n_bindings == 1 && q.geo.bind[0].stride == 16);
    CHECK(q.geo.attr[kArrayNormal].offset == 12 && q.geo.attr[kArrayNormal].size == 3);
    expect_gpu(q.geo.bind[0].buffer, q.geo.bind[0].offset, pn, 2 * 16 + 15, "interleaved partial span");

    // Separate arrays: each gathered into its own 4-byte aligned binding.
    const float pos[4][3] = {{0, 0, 0}, {1, 0, 0}, {1, 1, 0}, {0, 1, 0}};
    const std::int8_t nrm[4][3] = {{0, 0, 127}, {0, 127, 0}, {127, 0, 0}, {-127, 0, 0}};
    glVertexPointer(3, GL_FLOAT, 0, pos);
    glNormalPointer(GL_BYTE, 0, nrm);
    glDrawArrays(GL_LINES, 1, 3);  // 3 -> 2 vertices
    const DrawPacket& r = packets().back();
    CHECK(r.geo.mode == GL_LINES && r.geo.count == 2 && r.geo.n_bindings == 2);
    const Geometry& g = r.geo;
    CHECK(g.bind[g.attr[kArrayVertex].binding].stride == 12 && g.bind[g.attr[kArrayNormal].binding].stride == 4);
    const VertexBinding& bv = g.bind[g.attr[kArrayVertex].binding];
    const VertexBinding& bn = g.bind[g.attr[kArrayNormal].binding];
    CHECK(bv.offset % 4 == 0 && bn.offset % 4 == 0);
    expect_gpu(bv.buffer, bv.offset, pos[1], 24, "separate positions");
    const std::int8_t nwant[8] = {0, 127, 0, 0, 127, 0, 0, 0};
    // Only the 3 normal bytes of each vertex are defined; compare them.
    expect_gpu(bn.buffer, bn.offset, nwant, 3, "separate normal v0");
    expect_gpu(bn.buffer, bn.offset + 4, nwant + 4, 3, "separate normal v1");

    // Current values ride along for the disabled arrays.
    glColor4f(0.25f, 0.5f, 0.75f, 1.f);
    glMultiTexCoord2f(GL_TEXTURE1, 9.f, 10.f);
    glDrawArrays(GL_LINE_STRIP, 0, 2);
    const DrawPacket& c = packets().back();
    CHECK(c.color[0] == 0.25f && c.color[2] == 0.75f && c.texcoord[1][0] == 9.f && c.texcoord[1][1] == 10.f);
    CHECK(c.normal[2] == 1.f);
    glDisableClientState(GL_NORMAL_ARRAY);

    // Incomplete primitives and no vertex array: nothing.
    const std::uint32_t n = packets().size();
    glDrawArrays(GL_LINE_STRIP, 0, 1);
    glDrawArrays(GL_TRIANGLE_FAN, 0, 2);
    glDrawArrays(GL_QUADS, 0, 3);
    glDrawArrays(GL_LINES, 0, 0);
    glDisableClientState(GL_VERTEX_ARRAY);
    glDrawArrays(GL_LINES, 0, 2);
    CHECK(packets().size() == n);
    CHECK(glGetError() == GL_NO_ERROR);
}

void test_errors() {
    const std::uint32_t n = packets().size();
    glEnableClientState(GL_VERTEX_ARRAY);
    const float pos[3][3] = {};
    glVertexPointer(3, GL_FLOAT, 0, pos);
    glDrawArrays(0x0004 /* TRIANGLES: not sent by 1.12.2, D52 */, 0, 3);
    CHECK(glGetError() == GL_INVALID_ENUM);
    glBegin(0x0009 /* POLYGON */);
    CHECK(glGetError() == GL_INVALID_ENUM);
    glVertexPointer(3, GL_BYTE, 0, pos);  // table 2.4: not a VertexPointer type
    CHECK(glGetError() == GL_INVALID_ENUM);
    glNormalPointer(GL_UNSIGNED_BYTE, 0, pos);
    CHECK(glGetError() == GL_INVALID_ENUM);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBufferData(GL_ARRAY_BUFFER, 16, pos, GL_STATIC_DRAW);  // nothing bound
    CHECK(glGetError() == GL_INVALID_OPERATION);
    glNewList(1, 0x1301 /* COMPILE_AND_EXECUTE: not sent */);
    CHECK(glGetError() == GL_INVALID_ENUM);
    CHECK(packets().size() == n);
    glDisableClientState(GL_VERTEX_ARRAY);
}

void test_vbo(bool staging) {
    vk::force_staging = staging;
    const char* tag = staging ? "staged" : "mapped";
    auto v = make_block(8, staging ? 7.f : 5.f);
    GLuint name = 0;
    glGenBuffers(1, &name);
    CHECK(name != 0);
    glBindBuffer(GL_ARRAY_BUFFER, name);
    glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(v.size() * 28), v.data(), GL_STATIC_DRAW);
    const VkBuffer first_store = buffer_storage(name);
    CHECK(first_store != VK_NULL_HANDLE && buffer_size(name) == v.size() * 28);
    CHECK(egl::g.ring.current().upload_open == staging);
    set_block_pointers(nullptr);  // offsets into the bound buffer (cdz: 0, 12, 16, 24)
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    enable_block(true);
    glDrawArrays(GL_QUADS, 4, 4);
    const DrawPacket& p = packets().back();
    check_block_layout(p.geo);
    CHECK(p.geo.bind[0].buffer == first_store && p.geo.bind[0].offset == 4 * 28);
    expect_gpu(first_store, 0, v.data(), v.size() * 28, staging ? "vbo staged" : "vbo mapped");

    // D55: a second glBufferData orphans; the old storage is retired with this frame.
    const std::uint32_t retired = egl::g.ring.current().retired.size();
    auto w = make_block(4, 11.f);
    glBindBuffer(GL_ARRAY_BUFFER, name);
    glBufferData(GL_ARRAY_BUFFER, GLsizeiptr(w.size() * 28), w.data(), GL_STATIC_DRAW);
    CHECK(buffer_storage(name) != first_store && buffer_size(name) == w.size() * 28);
    CHECK(egl::g.ring.current().retired.size() == retired + 1);
    glDrawArrays(GL_QUADS, 0, 4);
    CHECK(packets().back().geo.bind[0].buffer == buffer_storage(name));
    expect_gpu(buffer_storage(name), 0, w.data(), w.size() * 28, tag);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    enable_block(false);
    end_frame();

    // Delete: storage retired, the array binding cleared.
    glDeleteBuffers(1, &name);
    CHECK(buffer_storage(name) == VK_NULL_HANDLE);
    CHECK(cur->arrays[kArrayVertex].buffer == 0);
    GLuint again = 0;
    glGenBuffers(1, &again);
    CHECK(again == name);  // name reused
    glDeleteBuffers(1, &again);
    CHECK(egl::g.ring.current().retired.size() == 1);  // the deleted storage (the re-generated name had none)
    // D55: once this slot comes round again (its fence waited), its retired buffers are freed.
    end_frame();
    end_frame();
    CHECK(egl::g.ring.current().retired.size() == 0);
    vk::force_staging = false;
}

void test_lists() {
    const GLuint base = glGenLists(3);
    CHECK(base != 0);
    auto v = make_block(4, 1.f);
    const float shift[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 10, 20, 30, 1};  // translate (10, 20, 30)
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    const Mat4 before = current_modelview();
    const std::uint32_t n = packets().size();

    // bxm.a: NewList, PushMatrix, MultMatrixf, (client arrays), DrawArrays, PopMatrix, EndList.
    glNewList(base + 1, GL_COMPILE);
    glPushMatrix();
    glMultMatrixf(shift);
    set_block_pointers(v.data());
    enable_block(true);  // executed immediately (5.5)
    glDrawArrays(GL_QUADS, 0, 4);
    enable_block(false);
    glPopMatrix();
    glEndList();
    CHECK(glGetError() == GL_NO_ERROR);
    CHECK(packets().size() == n);  // COMPILE: nothing executed
    CHECK(std::memcmp(&before, &cur->modelview[cur->modelview_depth], sizeof(Mat4)) == 0);
    CHECK(cur->modelview_depth == 0);

    // Overwrite the client data: the list holds its own copy (5.4).
    auto saved = v;
    for (auto& x : v) x.pos[0] = -1;

    glCallList(base + 1);
    CHECK(packets().size() == n + 1);
    CHECK(cur->modelview_depth == 0);
    const DrawPacket& p = packets().back();
    check_block_layout(p.geo);
    CHECK(p.geo.mode == GL_QUADS && p.geo.count == 4 && p.index_count == 6);
    expect_gpu(p.geo.bind[0].buffer, p.geo.bind[0].offset, saved.data(), 4 * 28, "list vertex data");
    Mat4 want = before;
    want.m[12] = 10;
    want.m[13] = 20;
    want.m[14] = 30;
    CHECK(std::memcmp(&p.modelview, &want, sizeof want) == 0);  // pushed with the draw (D62)

    // Replay pushes / multiplies again: the modelview is dirty and pushed again with the same value.
    glCallList(base + 1);
    const DrawPacket& p2 = packets().back();
    CHECK(p2.dirty & kDirtyModelview);
    CHECK(std::memcmp(&p2.modelview, &want, sizeof want) == 0);

    // Recompiling replaces the list at glEndList; an empty list draws nothing.
    glNewList(base + 1, GL_COMPILE);
    glEndList();
    const std::uint32_t m = packets().size();
    glCallList(base + 1);
    glCallList(base);      // generated, never compiled: empty
    glCallList(base + 50); // never generated: no effect
    CHECK(packets().size() == m);
    glDeleteLists(base, 3);
    glCallList(base + 1);
    CHECK(packets().size() == m);
    CHECK(glGenLists(1) == base);  // a deleted name is reused for one list
    glDeleteLists(base, 1);
    CHECK(glGenLists(0) == 0);
    CHECK(glGetError() == GL_NO_ERROR);
}

// D62: the modelview travels in push constants; the projection / texture-matrix block (Xform) is written to
// the frame arena only when it changed, and the dirty mask a draw consumed is the state changed since the last.
void test_snapshots() {
    end_frame();
    glEnableClientState(GL_VERTEX_ARRAY);
    const float pos[3][3] = {{0, 0, 0}, {1, 0, 0}, {0, 1, 0}};
    glVertexPointer(3, GL_FLOAT, 0, pos);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 3);
    const DrawPacket a = packets().back();
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 3);
    const DrawPacket b = packets().back();
    CHECK(b.xform == a.xform && b.xform_offset == a.xform_offset);  // reused
    CHECK(b.dirty == 0 && b.pipeline == a.pipeline);
    glTranslatef(1, 2, 3);
    glEnable(GL_BLEND);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 3);
    const DrawPacket c = packets().back();
    CHECK(c.xform_offset == b.xform_offset);  // the modelview is not in the block
    CHECK(c.dirty == (kDirtyModelview | kDirtyEnable));
    CHECK(c.pipeline != b.pipeline);  // blending is part of the key
    CHECK(std::memcmp(&c.modelview, &cur->modelview[cur->modelview_depth], sizeof(Mat4)) == 0);
    glMatrixMode(GL_PROJECTION);
    glOrtho(0, 2, 0, 4, -1, 1);  // x' = x - 1, y' = y / 2 - 1, z' = -z
    glMatrixMode(GL_MODELVIEW);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 3);
    const DrawPacket d = packets().back();
    CHECK(d.xform_offset != c.xform_offset && d.dirty == kDirtyProjection);
    CHECK(d.xform_offset % vk::core.props.limits.minUniformBufferOffsetAlignment == 0);
    // Xform.proj = C * P with C: y' = -y, z' = (z + w) / 2 (pbuffer: no pre-rotation).
    const float proj[16] = {1, 0, 0, 0, 0, -0.5f, 0, 0, 0, 0, -0.5f, 0, -1, 1, 0.5f, 1};
    expect_gpu(d.xform, d.xform_offset, proj, sizeof proj, "Xform projection", true);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glDisable(GL_BLEND);
    glDisableClientState(GL_VERTEX_ARRAY);
    end_frame();
    CHECK(packets().size() == 0);  // a new frame starts with no packets
}

// ---- --accepted ------------------------------------------------------------------------------------
using Fn = void (*)(GLenum);
void sweep(const char* name, int arg, Fn call) {
    std::printf("%s arg%d:", name, arg);
    glGetError();
    for (long v = -1; v <= 0xFFFF; ++v) {
        call(GLenum(v));
        if (glGetError() == GL_NO_ERROR) std::printf(" %ld", v);
    }
    std::printf("\n");
}

void dump_accepted() {
    static const float buf[16] = {};
    static GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    sweep("glDrawArrays", 0, [](GLenum v) { glDrawArrays(v, 0, 0); });
    sweep("glBegin", 0, [](GLenum v) {
        glBegin(v);
        glEnd();
    });
    sweep("glVertexPointer", 1, [](GLenum v) { glVertexPointer(3, v, 0, buf); });
    sweep("glNormalPointer", 0, [](GLenum v) { glNormalPointer(v, 0, buf); });
    sweep("glColorPointer", 1, [](GLenum v) { glColorPointer(4, v, 0, buf); });
    sweep("glTexCoordPointer", 1, [](GLenum v) { glTexCoordPointer(2, v, 0, buf); });
    sweep("glBindBuffer", 0, [](GLenum v) { glBindBuffer(v, 0); });
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    sweep("glBufferData", 0, [](GLenum v) { glBufferData(v, 0, nullptr, GL_STATIC_DRAW); });
    sweep("glBufferData", 3, [](GLenum v) { glBufferData(GL_ARRAY_BUFFER, 0, nullptr, v); });
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    sweep("glNewList", 1, [](GLenum v) {
        glNewList(1, v);
        glEndList();
    });
    glDeleteBuffers(1, &vbo);
}

}  // namespace

int main(int argc, char** argv) {
    setup();
    if (argc == 2 && !std::strcmp(argv[1], "--accepted")) {
        dump_accepted();
    } else {
        test_immediate();
        test_client_arrays();
        test_errors();
        end_frame();
        test_vbo(false);
        test_vbo(true);
        test_lists();
        end_frame();
        test_snapshots();
    }
    end_frame();
    CHECK(eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglTerminate(g_dpy));  // objects_shutdown + core teardown
    if (argc == 1) std::printf("validation errors: %u\n", vk::core.validation_errors);
    CHECK(vk::core.validation_errors == 0);
    if (argc == 1) std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
