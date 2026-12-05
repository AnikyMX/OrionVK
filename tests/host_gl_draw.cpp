// Host test of the S6 fixed-function draws (D60-D70) on Mesa lavapipe + validation (sync validation on), through
// a real EGL pbuffer context: every case renders, reads the pbuffer back and compares pixels with values computed
// here from the glspec30 equations (2.19.1 lighting, 3.9 texture environments, 3.11 fog, 4.1 per-fragment ops).
// Textures here are a 1x1 white image; texture coordinates, texgen, filtering and FBOs are tested by host_gl_texture.
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#include "egl/egl.hpp"
#include "gl/api.hpp"
#include "gl/ff.hpp"
#include "gl/geometry.hpp"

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

constexpr int W = 32, H = 32;
EGLDisplay g_dpy;
EGLSurface g_pb;
EGLContext g_ctx;

void setup() {
    g_dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(eglInitialize(g_dpy, nullptr, nullptr));
    const EGLint cfg_attr[] = {EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                               EGL_DEPTH_SIZE, 24, EGL_SURFACE_TYPE, EGL_PBUFFER_BIT, EGL_NONE};
    EGLConfig cfg = nullptr;
    EGLint n = 0;
    CHECK(eglChooseConfig(g_dpy, cfg_attr, &cfg, 1, &n) && n == 1);
    const EGLint pb_attr[] = {EGL_WIDTH, W, EGL_HEIGHT, H, EGL_NONE};
    g_pb = eglCreatePbufferSurface(g_dpy, cfg, pb_attr);
    const EGLint ctx_attr[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    g_ctx = eglCreateContext(g_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
    CHECK(g_pb != EGL_NO_SURFACE && g_ctx != EGL_NO_CONTEXT);
    CHECK(eglMakeCurrent(g_dpy, g_pb, g_pb, g_ctx));
}

// ---- read-back --------------------------------------------------------------------------------------------
struct Image {
    std::vector<std::uint8_t> px;  // RGBA8, GL rows (y = 0 at the bottom)
    const std::uint8_t* at(int x, int y) const { return &px[(std::size_t(y) * W + x) * 4]; }
};

// Ends the frame: copies the pbuffer into host memory, swaps, waits. Pixels in GL orientation.
Image finish() {
    frame_end();  // render pass closed (a pending clear runs)
    egl::DefaultTarget t{};
    Image img;
    if (!egl::default_target(egl::g.draw, t)) {
        CHECK(!"no target");
        return img;
    }
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = 4u * W * H;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai{};
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocationInfo info{};
    VkBuffer buf;
    VmaAllocation mem;
    CHECK(vmaCreateBuffer(vk::core.vma, &bi, &ai, &buf, &mem, &info) == VK_SUCCESS);
    const VkCommandBuffer cmd = egl::g.ring.current().cmd;
    VkImageMemoryBarrier b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
    b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_READ_BIT;
    b.oldLayout = *t.layout;
    b.newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = t.image;
    b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::vkd.vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT, 0,
                                 0, nullptr, 0, nullptr, 1, &b);
    *t.layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {W, H, 1};
    vk::vkd.vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, buf, 1, &copy);
    CHECK(eglSwapBuffers(g_dpy, g_pb));
    vk::vkd.vkDeviceWaitIdle(vk::core.device);
    vmaInvalidateAllocation(vk::core.vma, mem, 0, VK_WHOLE_SIZE);
    img.px.resize(4u * W * H);
    const auto* src = static_cast<const std::uint8_t*>(info.pMappedData);
    for (int y = 0; y < H; ++y)  // framebuffer row 0 is the top (Vulkan); GL row 0 is the bottom
        std::memcpy(&img.px[std::size_t(y) * W * 4], src + std::size_t(H - 1 - y) * W * 4, 4u * W);
    vmaDestroyBuffer(vk::core.vma, buf, mem);
    return img;
}

std::uint8_t u8(float f) {
    f = f < 0 ? 0 : f > 1 ? 1 : f;
    return std::uint8_t(f * 255.f + 0.5f);
}

// Pixel (x, y) (GL window coordinates) within `tol` of the expected color (floats in [0, 1]).
bool near(const Image& img, int x, int y, float r, float g, float b, float a, int tol = 1) {
    const std::uint8_t* p = img.at(x, y);
    const std::uint8_t want[4] = {u8(r), u8(g), u8(b), u8(a)};
    for (int i = 0; i < 4; ++i)
        if (std::abs(int(p[i]) - int(want[i])) > tol) {
            std::printf("  pixel (%d,%d) = %d %d %d %d, want %d %d %d %d\n", x, y, p[0], p[1], p[2], p[3], want[0],
                        want[1], want[2], want[3]);
            return false;
        }
    return true;
}
#define PIX(img, x, y, r, g, b, a) CHECK(near(img, x, y, r, g, b, a))
#define PIX_TOL(img, x, y, r, g, b, a, t) CHECK(near(img, x, y, r, g, b, a, t))

// ---- drawing helpers ----------------------------------------------------------------------------------------
// Axis-aligned quad, counter-clockwise in GL window coordinates unless `cw`.
void quad(float x0, float y0, float x1, float y1, float z = 0.f, bool cw = false) {
    float v[4][3] = {{x0, y0, z}, {x1, y0, z}, {x1, y1, z}, {x0, y1, z}};
    if (cw) std::swap(v[1], v[3]);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, v);
    glDrawArrays(GL_QUADS, 0, 4);
    glDisableClientState(GL_VERTEX_ARRAY);
}
void full(float z = 0.f) { quad(-1, -1, 1, 1, z); }

void reset() {
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);
    glDisable(GL_ALPHA_TEST);
    glDisable(GL_FOG);
    glDisable(GL_LIGHTING);
    glDisable(GL_COLOR_MATERIAL);
    glDisable(GL_TEXTURE_2D);
    glDisable(GL_COLOR_LOGIC_OP);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDisable(GL_NORMALIZE);
    glDisable(GL_RESCALE_NORMAL);
    glShadeModel(GL_SMOOTH);
    glColorMask(1, 1, 1, 1);
    glDepthMask(1);
    glLineWidth(1.f);
    glViewport(0, 0, W, H);
    glMatrixMode(GL_PROJECTION);
    glLoadIdentity();
    glMatrixMode(GL_MODELVIEW);
    glLoadIdentity();
    glColor4f(1, 1, 1, 1);
    glClearColor(0, 0, 0, 1);
    glClearDepth(1.0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
}

// ---- cases --------------------------------------------------------------------------------------------------
void test_clear() {
    // loadOp CLEAR (nothing drawn: the clear still runs at frame end, D69).
    glClearColor(0.2f, 0.4f, 0.6f, 1.f);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    Image a = finish();
    PIX(a, 0, 0, 0.2f, 0.4f, 0.6f, 1);
    PIX(a, W - 1, H - 1, 0.2f, 0.4f, 0.6f, 1);
    // Clear inside the pass (vkCmdClearAttachments) after a draw.
    reset();
    glColor4f(1, 0, 0, 1);
    full();
    glClearColor(0, 1, 0, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    Image b = finish();
    PIX(b, 5, 5, 0, 1, 0, 1);
    // Partial color mask (clear pipeline): only R and B change.
    reset();
    glColorMask(1, 0, 1, 1);
    glClearColor(1, 1, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    Image c = finish();
    PIX(c, 7, 9, 1, 0, 1, 1);
    // Same, inside the pass.
    reset();
    glColor4f(0, 0, 0, 1);
    full();
    glColorMask(0, 1, 0, 0);
    glClearColor(0.5f, 1, 0.5f, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    Image d = finish();
    PIX(d, 3, 30, 0, 1, 0, 1);
    // Color mask 0 and depth mask off: glClear does nothing.
    reset();
    glColor4f(0, 0, 1, 1);
    full();
    glColorMask(0, 0, 0, 0);
    glDepthMask(0);
    glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
    glColorMask(1, 1, 1, 1);
    Image e = finish();
    PIX(e, 16, 16, 0, 0, 1, 1);
}

void test_orientation_viewport() {
    reset();
    glColor4f(1, 0, 0, 1);
    quad(-1, -1, 0, 1);  // left half
    glColor4f(0, 1, 0, 1);
    quad(0, 0, 1, 1);    // top-right quarter (GL y up)
    Image a = finish();
    PIX(a, 8, 8, 1, 0, 0, 1);
    PIX(a, 8, 24, 1, 0, 0, 1);
    PIX(a, 24, 24, 0, 1, 0, 1);
    PIX(a, 24, 8, 0, 0, 0, 1);
    // glViewport: lower-left 16x16 only.
    reset();
    glViewport(0, 0, 16, 16);
    glColor4f(1, 1, 0, 1);
    full();
    Image b = finish();
    PIX(b, 8, 8, 1, 1, 0, 1);
    PIX(b, 8, 24, 0, 0, 0, 1);
    PIX(b, 24, 8, 0, 0, 0, 1);
    // Empty viewport: nothing drawn, no error.
    reset();
    glViewport(0, 0, 0, 0);
    glColor4f(1, 1, 1, 1);
    full();
    CHECK(glGetError() == GL_NO_ERROR);
    Image c = finish();
    PIX(c, 16, 16, 0, 0, 0, 1);
}

void test_cull() {
    reset();
    glEnable(GL_CULL_FACE);  // CULL_FACE BACK, front = CCW (initial state)
    glColor4f(1, 0, 0, 1);
    quad(-1, -1, 0, 1, 0, false);  // CCW: front, drawn
    quad(0, -1, 1, 1, 0, true);    // CW: back, culled
    Image a = finish();
    PIX(a, 8, 16, 1, 0, 0, 1);
    PIX(a, 24, 16, 0, 0, 0, 1);
    reset();
    glEnable(GL_CULL_FACE);
    glCullFace(GL_FRONT);
    glColor4f(0, 0, 1, 1);
    quad(-1, -1, 0, 1, 0, false);
    quad(0, -1, 1, 1, 0, true);
    Image b = finish();
    PIX(b, 8, 16, 0, 0, 0, 1);
    PIX(b, 24, 16, 0, 0, 1, 1);
    glCullFace(GL_BACK);
}

void test_depth() {
    reset();
    glEnable(GL_DEPTH_TEST);  // LESS
    glColor4f(1, 0, 0, 1);
    full(0.5f);
    glColor4f(0, 0, 1, 1);
    full(0.f);  // nearer: drawn
    glColor4f(0, 1, 0, 1);
    full(0.8f);  // farther: hidden
    Image a = finish();
    PIX(a, 16, 16, 0, 0, 1, 1);
    // Depth mask off: passes the test but leaves the depth buffer, so a farther quad still passes after it.
    reset();
    glEnable(GL_DEPTH_TEST);
    full(0.f);
    glDepthMask(0);
    glColor4f(1, 1, 0, 1);
    full(-0.5f);
    glDepthMask(1);
    glColor4f(0, 1, 1, 1);
    full(-0.2f);
    Image b = finish();
    PIX(b, 16, 16, 0, 1, 1, 1);
    // Depth test disabled: no depth writes either (4.1.6).
    reset();
    full(0.9f);  // depth test off: would write 0.95 if writes happened
    glEnable(GL_DEPTH_TEST);
    glColor4f(1, 0, 1, 1);
    full(0.95f);  // passes against the cleared 1.0
    Image c = finish();
    PIX(c, 16, 16, 1, 0, 1, 1);
    // Polygon offset: the same depth fails LESS unless offset towards the viewer.
    reset();
    glEnable(GL_DEPTH_TEST);
    glColor4f(1, 0, 0, 1);
    quad(-1, -1, 0, 1, 0.25f);
    quad(0, -1, 1, 1, 0.25f);
    glColor4f(0, 1, 0, 1);
    quad(-1, -1, 0, 1, 0.25f);  // equal depth: fails
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(0.f, -3.f);
    quad(0, -1, 1, 1, 0.25f);  // pulled forward: passes
    glPolygonOffset(0.f, 0.f);
    Image d = finish();
    PIX(d, 8, 16, 1, 0, 0, 1);
    PIX(d, 24, 16, 0, 1, 0, 1);
}

void test_blend_alpha() {
    reset();
    glClearColor(0, 0, 1, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_BLEND);
    glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
    glColor4f(1, 0, 0, 0.5f);
    full();
    Image a = finish();
    PIX(a, 16, 16, 0.5f, 0, 0.5f, 0.75f);  // alpha: 0.5 * 0.5 + 1 * 0.5
    reset();
    glEnable(GL_ALPHA_TEST);
    glAlphaFunc(GL_GREATER, 0.5f);
    glColor4f(1, 0, 0, 0.4f);
    quad(-1, -1, 0, 1);  // alpha 0.4: discarded
    glColor4f(0, 1, 0, 0.6f);
    quad(0, -1, 1, 1);   // 0.6 > 0.5: kept
    Image b = finish();
    PIX(b, 8, 16, 0, 0, 0, 1);
    PIX(b, 24, 16, 0, 1, 0, 0.6f);
    glAlphaFunc(GL_ALWAYS, 0.f);
}

void test_fog() {
    // Eye z = -2 for every vertex: ortho with a deep range, modelview translated.
    struct Case {
        GLenum mode;
        float density, f;
    } cases[] = {{GL_LINEAR, 0, 0.5f}, {GL_EXP, 0.5f, std::exp(-1.f)}, {GL_EXP2, 0.25f, std::exp(-0.25f)}};
    for (const Case& c : cases) {
        reset();
        glMatrixMode(GL_PROJECTION);
        glOrtho(-1, 1, -1, 1, -10, 10);
        glMatrixMode(GL_MODELVIEW);
        glTranslatef(0, 0, -2);
        glEnable(GL_FOG);
        glFogi(GL_FOG_MODE, GLint(c.mode));
        glFogf(GL_FOG_START, 0.f);
        glFogf(GL_FOG_END, 4.f);  // LINEAR: (4 - 2) / 4
        glFogf(GL_FOG_DENSITY, c.density);
        const float fc[4] = {0, 0, 1, 1};
        glFogfv(GL_FOG_COLOR, fc);
        glColor4f(1, 0, 0, 0.5f);
        full();
        Image img = finish();
        // C = f Cr + (1 - f) Cf on RGB; alpha unchanged.
        PIX(img, 16, 16, c.f, 0, 1 - c.f, 0.5f);
    }
    // Vertex colors are clamped to [0, 1] before fog (2.19.6): red 2 still gives f * 1.
    reset();
    glMatrixMode(GL_PROJECTION);
    glOrtho(-1, 1, -1, 1, -10, 10);
    glMatrixMode(GL_MODELVIEW);
    glTranslatef(0, 0, -2);
    glEnable(GL_FOG);
    glFogi(GL_FOG_MODE, GL_LINEAR);
    glColor4f(2, 0, 0, 1);
    full();
    Image img = finish();
    PIX(img, 16, 16, 0.5f, 0, 0.5f, 1);
}

// glspec30 2.19.1 with one directional light: c = acm * acs + acm * acl + max(n . L, 0) * dcm * dcl.
void test_lighting() {
    const float pos[4] = {0, 0, 1, 0};
    auto lit = [&](float nx, float ny, float nz) {
        reset();
        glEnable(GL_LIGHTING);
        glEnable(GL_LIGHT0);  // diffuse (1,1,1,1), ambient (0,0,0,1)
        glLightfv(GL_LIGHT0, GL_POSITION, pos);
        glNormal3f(nx, ny, nz);
    };
    // Default material: ambient 0.2, diffuse 0.8; model ambient 0.2.
    lit(0, 0, 1);
    full();
    Image a = finish();
    PIX(a, 16, 16, 0.84f, 0.84f, 0.84f, 1);
    // n . L = 0.5.
    lit(0, std::sqrt(0.75f), 0.5f);
    full();
    Image b = finish();
    PIX(b, 16, 16, 0.44f, 0.44f, 0.44f, 1);
    // Unnormalized normal: used as is (clamped result) / with NORMALIZE.
    lit(0, 0, 0.5f);
    full();
    Image c = finish();
    PIX(c, 16, 16, 0.44f, 0.44f, 0.44f, 1);
    lit(0, 0, 0.5f);
    glEnable(GL_NORMALIZE);
    full();
    Image d = finish();
    PIX(d, 16, 16, 0.84f, 0.84f, 0.84f, 1);
    // RESCALE_NORMAL undoes a uniform scale of the modelview (n' = n M^-1 = n / 2).
    lit(0, 0, 1);
    glScalef(2, 2, 2);
    quad(-0.5f, -0.5f, 0.5f, 0.5f);
    Image e = finish();
    PIX(e, 16, 16, 0.44f, 0.44f, 0.44f, 1);
    lit(0, 0, 1);
    glScalef(2, 2, 2);
    glEnable(GL_RESCALE_NORMAL);
    quad(-0.5f, -0.5f, 0.5f, 0.5f);
    Image f = finish();
    PIX(f, 16, 16, 0.84f, 0.84f, 0.84f, 1);
    // Light ambient term: + acm * acl (acl = 0.1).
    lit(0, std::sqrt(0.75f), 0.5f);
    const float amb[4] = {0.1f, 0.1f, 0.1f, 1};
    glLightfv(GL_LIGHT0, GL_AMBIENT, amb);
    full();
    const float amb0[4] = {0, 0, 0, 1};
    glLightfv(GL_LIGHT0, GL_AMBIENT, amb0);
    Image amb_img = finish();
    PIX(amb_img, 16, 16, 0.46f, 0.46f, 0.46f, 1);  // 0.04 + 0.2 * 0.1 + 0.4
    // COLOR_MATERIAL (AMBIENT_AND_DIFFUSE): material = current color; alpha = diffuse alpha.
    lit(0, std::sqrt(0.75f), 0.5f);
    glEnable(GL_COLOR_MATERIAL);
    glColor4f(1, 0.5f, 0, 0.25f);
    full();
    Image g = finish();
    PIX(g, 16, 16, 0.2f + 0.5f, 0.1f + 0.25f, 0, 0.25f);
    // Per-vertex normals and colors from arrays (vanilla NORMAL s8x3 + pad, COLOR u8x4).
    lit(0, 0, 1);
    glEnable(GL_COLOR_MATERIAL);
    struct V {
        float pos[3];
        std::uint8_t color[4];
        std::int8_t normal[4];
    } v[4];
    const float corners[4][2] = {{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
    for (int i = 0; i < 4; ++i) v[i] = {{corners[i][0], corners[i][1], 0}, {0, 128, 0, 255}, {0, 64, 111, 0}};
    glEnableClientState(GL_VERTEX_ARRAY);
    glEnableClientState(GL_COLOR_ARRAY);
    glEnableClientState(GL_NORMAL_ARRAY);
    glVertexPointer(3, GL_FLOAT, sizeof(V), v[0].pos);
    glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(V), v[0].color);
    glNormalPointer(GL_BYTE, sizeof(V), v[0].normal);
    glDrawArrays(GL_QUADS, 0, 4);
    glDisableClientState(GL_VERTEX_ARRAY);
    glDisableClientState(GL_COLOR_ARRAY);
    glDisableClientState(GL_NORMAL_ARRAY);
    Image h = finish();
    // Normalized signed byte z = 111: glspec30 table 2.10 gives (2c + 1) / 255 = 0.87451, Vulkan SNORM c / 127 =
    // 0.87402 (a difference below one 8-bit step); n . L = z.
    const float nl = 111.f / 127.f;
    PIX(h, 16, 16, 0, (0.2f + nl) * 128.f / 255.f, 0, 1);
}

// A complete 1x1 white texture bound to the active unit (S7: a unit without a complete texture does not texture,
// glspec30 3.9.14).
void bind_white() {
    static GLuint tex = 0;
    if (!tex) {
        glGenTextures(1, &tex);
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        const std::uint32_t white = 0xFFFFFFFFu;
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 1, 1, 0, GL_BGRA, GL_UNSIGNED_INT_8_8_8_8_REV, &white);
    }
    glBindTexture(GL_TEXTURE_2D, tex);
}

void test_texenv() {
    // White texture: MODULATE keeps the fragment color, REPLACE gives white.
    reset();
    bind_white();
    glEnable(GL_TEXTURE_2D);
    glColor4f(0.25f, 0.5f, 0.75f, 1);
    quad(-1, -1, 0, 1);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_REPLACE);
    quad(0, -1, 1, 1);
    Image a = finish();
    PIX(a, 8, 16, 0.25f, 0.5f, 0.75f, 1);
    PIX(a, 24, 16, 1, 1, 1, 1);
    // COMBINE as caa.a (entity damage tint): RGB = INTERPOLATE(CONSTANT, PRIMARY_COLOR, SRC_ALPHA of PRIMARY).
    reset();
    glEnable(GL_TEXTURE_2D);
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_COMBINE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_INTERPOLATE);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_CONSTANT);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_PRIMARY_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_PRIMARY_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND0_RGB, GL_SRC_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND2_RGB, GL_SRC_ALPHA);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_REPLACE);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, GL_TEXTURE);
    const float env[4] = {0, 1, 0, 1};
    glTexEnvfv(GL_TEXTURE_ENV, GL_TEXTURE_ENV_COLOR, env);
    glColor4f(1, 0, 0, 0.25f);
    full();
    Image b = finish();
    // rgb = C * a + P * (1 - a), a = 0.25; alpha = texture alpha = 1.
    PIX(b, 16, 16, 0.75f, 0.25f, 0, 1);
    // Back to the initial environment.
    glTexEnvi(GL_TEXTURE_ENV, GL_TEXTURE_ENV_MODE, GL_MODULATE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_RGB, GL_MODULATE);
    glTexEnvi(GL_TEXTURE_ENV, GL_COMBINE_ALPHA, GL_MODULATE);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_RGB, GL_TEXTURE);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC1_RGB, GL_PREVIOUS);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC2_RGB, GL_CONSTANT);
    glTexEnvi(GL_TEXTURE_ENV, GL_OPERAND1_RGB, GL_SRC_COLOR);
    glTexEnvi(GL_TEXTURE_ENV, GL_SRC0_ALPHA, GL_TEXTURE);
    // Immediate mode (FontRenderer path) with texturing.
    reset();
    glEnable(GL_TEXTURE_2D);
    glColor4f(1, 1, 0, 1);
    glBegin(GL_TRIANGLE_STRIP);
    glTexCoord2f(0, 0);
    glVertex3f(-1, -1, 0);
    glTexCoord2f(0, 1);
    glVertex3f(-1, 1, 0);
    glTexCoord2f(1, 0);
    glVertex3f(1, -1, 0);
    glTexCoord2f(1, 1);
    glVertex3f(1, 1, 0);
    glEnd();
    Image c = finish();
    PIX(c, 16, 16, 1, 1, 0, 1);
}

void test_flat() {
    struct V {
        float pos[3];
        std::uint8_t color[4];
    } v[4] = {{{-1, -1, 0}, {255, 0, 0, 255}},
              {{1, -1, 0}, {0, 255, 0, 255}},
              {{1, 1, 0}, {0, 0, 255, 255}},
              {{-1, 1, 0}, {255, 255, 255, 255}}};
    auto draw = [&] {
        glEnableClientState(GL_VERTEX_ARRAY);
        glEnableClientState(GL_COLOR_ARRAY);
        glVertexPointer(3, GL_FLOAT, sizeof(V), v[0].pos);
        glColorPointer(4, GL_UNSIGNED_BYTE, sizeof(V), v[0].color);
        glDrawArrays(GL_QUADS, 0, 4);
        glDisableClientState(GL_VERTEX_ARRAY);
        glDisableClientState(GL_COLOR_ARRAY);
    };
    // FLAT: the whole quad takes vertex 4's color (glspec30 table 2.13, D64), in both triangles.
    reset();
    glShadeModel(GL_FLAT);
    draw();
    Image a = finish();
    PIX(a, 4, 4, 1, 1, 1, 1);
    PIX(a, 28, 4, 1, 1, 1, 1);
    PIX(a, 28, 28, 1, 1, 1, 1);
    PIX(a, 4, 28, 1, 1, 1, 1);
    // SMOOTH: corners keep their own colors.
    reset();
    draw();
    Image b = finish();
    CHECK(b.at(1, 1)[0] > 200 && b.at(1, 1)[1] < 60);   // near vertex 1: red
    CHECK(b.at(30, 1)[1] > 200 && b.at(30, 1)[0] < 60);  // near vertex 2: green
}

void test_logic_op(bool emulate) {
    force_no_logic_op = emulate;
    reset();
    glClearColor(0.2f, 0.4f, 0.6f, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glEnable(GL_COLOR_LOGIC_OP);
    glLogicOp(GL_OR_REVERSE);  // s | ~d, as bje.c (GuiTextField selection)
    glColor4f(0, 0, 1, 1);
    full();
    glDisable(GL_COLOR_LOGIC_OP);
    Image a = finish();
    // d = (51, 102, 153, 255): ~d = (204, 153, 102, 0); s = (0, 0, 255, 255).
    const std::uint8_t* p = a.at(16, 16);
    const bool ok = std::abs(p[0] - 204) <= 1 && std::abs(p[1] - 153) <= 1 && p[2] == 255 && p[3] == 255;
    if (!ok) std::printf("  logic op (%s): %d %d %d %d\n", emulate ? "emulated" : "native", p[0], p[1], p[2], p[3]);
    CHECK(ok);
    force_no_logic_op = false;
}

// Rows lit in column x.
int lit_rows(const Image& img, int x) {
    int n = 0;
    for (int y = 0; y < H; ++y) n += img.at(x, y)[0] > 128;
    return n;
}
int lit_cols(const Image& img, int y) {
    int n = 0;
    for (int x = 0; x < W; ++x) n += img.at(x, y)[0] > 128;
    return n;
}

void test_lines(bool emulate) {
    force_no_wide_lines = emulate;
    // Pixel centers at k + 0.5: y = 16.5 is NDC 1 / 32.
    const float yc = 1.f / 32.f;
    const float h[2][3] = {{-1, yc, 0}, {1, yc, 0}};
    const float vt[2][3] = {{yc, -1, 0}, {yc, 1, 0}};
    auto lines = [&](const float (*v)[3], GLenum mode) {
        glEnableClientState(GL_VERTEX_ARRAY);
        glVertexPointer(3, GL_FLOAT, 0, v);
        glDrawArrays(mode, 0, 2);
        glDisableClientState(GL_VERTEX_ARRAY);
    };
    reset();
    glColor4f(1, 0, 0, 1);
    lines(h, GL_LINES);
    Image a = finish();
    CHECK(lit_rows(a, 10) == 1 && a.at(10, 16)[0] == 255);
    // Width 3 (rounded, 3.5.2): x-major line covers 3 rows; y-major covers 3 columns.
    reset();
    glColor4f(1, 0, 0, 1);
    glLineWidth(3.f);
    lines(h, GL_LINES);
    Image b = finish();
    const int rb = lit_rows(b, 10);
    if (rb != 3) std::printf("  wide line (%s): %d rows\n", emulate ? "emulated" : "native", rb);
    CHECK(rb == 3 && b.at(10, 15)[0] == 255 && b.at(10, 17)[0] == 255);
    reset();
    glColor4f(1, 0, 0, 1);
    glLineWidth(2.6f);  // rounds to 3
    lines(vt, GL_LINE_STRIP);
    Image c = finish();
    const int cc = lit_cols(c, 10);
    if (cc != 3) std::printf("  wide strip (%s): %d columns\n", emulate ? "emulated" : "native", cc);
    CHECK(cc == 3);
    force_no_wide_lines = false;
}

void test_objects() {
    // A display list and a VBO draw render like client arrays.
    reset();
    const float v[4][3] = {{-1, -1, 0}, {0, -1, 0}, {0, 1, 0}, {-1, 1, 0}};
    const GLuint list = glGenLists(1);
    glNewList(list, GL_COMPILE);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, v);
    glDrawArrays(GL_QUADS, 0, 4);
    glDisableClientState(GL_VERTEX_ARRAY);
    glEndList();
    glColor4f(0, 1, 0, 1);
    glCallList(list);
    GLuint vbo = 0;
    glGenBuffers(1, &vbo);
    glBindBuffer(GL_ARRAY_BUFFER, vbo);
    const float w[4][3] = {{0, -1, 0}, {1, -1, 0}, {1, 1, 0}, {0, 1, 0}};
    glBufferData(GL_ARRAY_BUFFER, sizeof w, w, GL_STATIC_DRAW);
    glEnableClientState(GL_VERTEX_ARRAY);
    glVertexPointer(3, GL_FLOAT, 0, nullptr);
    glColor4f(0, 0, 1, 1);
    glDrawArrays(GL_QUADS, 0, 4);
    glDisableClientState(GL_VERTEX_ARRAY);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    Image a = finish();
    PIX(a, 8, 16, 0, 1, 0, 1);
    PIX(a, 24, 16, 0, 0, 1, 1);
    glDeleteLists(list, 1);
    glDeleteBuffers(1, &vbo);
}

// Xform.proj = C * P (write_xform): for each pre-rotation, a clip-space point must land where vk/prerotate.hpp
// says, after GL's y-up to Vulkan's y-down flip and z' = (z + w) / 2.
void test_prerotation() {
    State& s = *cur;
    Mat4 saved = s.projection[s.projection_depth];
    Mat4& proj = s.projection[s.projection_depth];
    std::memset(&proj, 0, sizeof proj);
    proj.m[0] = proj.m[5] = proj.m[10] = proj.m[15] = 1.f;
    for (int r = 0; r < 4; ++r) {
        const vk::ClipRotation cr = vk::clip_rotation(vk::Rotation(r));
        float m[4];
        target_matrix(vk::Rotation(r), true, m);
        XformBlock x{};
        write_xform(s, m, x);
        const float p[4] = {0.25f, 0.5f, -0.5f, 1.f};  // GL clip coordinates
        float q[4];
        for (int i = 0; i < 4; ++i)
            q[i] = x.proj[i] * p[0] + x.proj[4 + i] * p[1] + x.proj[8 + i] * p[2] + x.proj[12 + i] * p[3];
        const float yf = -p[1];  // flipped
        const float wx = cr.m[0] * p[0] + cr.m[1] * yf, wy = cr.m[2] * p[0] + cr.m[3] * yf;
        CHECK(q[0] == wx && q[1] == wy && q[2] == 0.25f && q[3] == 1.f);
    }
    // Offscreen targets (D73): no flip, no rotation.
    float m[4];
    target_matrix(vk::Rotation::R90, false, m);
    XformBlock x{};
    write_xform(s, m, x);
    CHECK(x.proj[0] == 1.f && x.proj[5] == 1.f && x.proj[1] == 0.f && x.proj[4] == 0.f);
    s.projection[s.projection_depth] = saved;
}

void test_cache() {
    const std::uint32_t before = ff_pipeline_count();
    reset();
    full();
    full();
    finish();
    CHECK(ff_pipeline_count() == before);  // every key already seen
    CHECK(ff_cache_data(nullptr, 0) > 0);  // D63 hook
    std::printf("pipelines created: %u\n", ff_pipeline_count());
}

}  // namespace

int main() {
    setup();
    test_clear();
    test_orientation_viewport();
    test_cull();
    test_depth();
    test_blend_alpha();
    test_fog();
    test_lighting();
    test_texenv();
    test_flat();
    test_logic_op(false);
    test_logic_op(true);
    test_lines(false);
    test_lines(true);
    test_objects();
    test_prerotation();
    test_cache();
    CHECK(glGetError() == GL_NO_ERROR);
    CHECK(eglMakeCurrent(g_dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    CHECK(eglTerminate(g_dpy));
    std::printf("validation errors: %u\n", vk::core.validation_errors);
    CHECK(vk::core.validation_errors == 0);
    std::printf("%s (%d failures)\n", g_fail ? "FAILED" : "OK", g_fail);
    return g_fail ? 1 : 0;
}
