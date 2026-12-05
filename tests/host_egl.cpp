// Host test of the EGL shim (S3, D40) on Mesa lavapipe + validation (synchronization validation via
// ctest). Window surfaces need an ANativeWindow and are compiled only in the Android build; this
// covers everything else, in the order Zalith's gl_bridge.c / egl_bridge.c call it:
// eglGetProcAddress for the 20 names, pojavTerminate on EGL_NO_DISPLAY, display/config/context/
// pbuffer lifecycle, the one-GL-thread rule (D29), frames ended by pbuffer swaps (D33) with image
// readback, deferred destruction, eglTerminate while current, and re-initialization.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <thread>

#include "egl/egl.hpp"

using namespace orionvk;

namespace {

int g_fail = 0;
#define CHECK(c)                                                          \
    do {                                                                  \
        if (!(c)) {                                                       \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c);      \
            ++g_fail;                                                     \
        }                                                                 \
    } while (0)
// Call returns `ret` and leaves `err` for eglGetError.
#define CHECK_EGL(call, ret, err)                                         \
    do {                                                                  \
        CHECK((call) == (ret));                                           \
        CHECK(eglGetError() == (err));                                    \
    } while (0)

struct Readback {
    VkBuffer buf;
    VmaAllocation mem;
    const std::uint8_t* ptr;
};

Readback make_readback(VkDeviceSize size) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    VmaAllocationCreateInfo ai{};
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    VmaAllocationInfo info{};
    Readback r{};
    CHECK(vmaCreateBuffer(vk::core.vma, &bi, &ai, &r.buf, &r.mem, &info) == VK_SUCCESS);
    r.ptr = static_cast<const std::uint8_t*>(info.pMappedData);
    return r;
}

std::uint8_t shade(std::uint32_t frame) { return static_cast<std::uint8_t>(17u + frame * 23u); }

// Record into the current frame: clear the current draw surface's default framebuffer to
// (shade, 7, 99, 255) and copy it into rb. Returns false if there was no target.
bool clear_and_copy(std::uint32_t frame, const Readback& rb) {
    egl::DefaultTarget t{};
    if (!egl::default_target(egl::g.draw, t)) return false;
    VkCommandBuffer cmd = egl::g.ring.current().cmd;
    auto barrier = [&](VkImageLayout to, VkAccessFlags src, VkAccessFlags dst, VkPipelineStageFlags ss,
                       VkPipelineStageFlags ds) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = src;
        b.dstAccessMask = dst;
        b.oldLayout = *t.layout;
        b.newLayout = to;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = t.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vk::vkd.vkCmdPipelineBarrier(cmd, ss, ds, 0, 0, nullptr, 0, nullptr, 1, &b);
        *t.layout = to;
    };
    barrier(VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkClearColorValue c{};
    c.float32[0] = shade(frame) / 255.f;
    c.float32[1] = 7 / 255.f;
    c.float32[2] = 99 / 255.f;
    c.float32[3] = 1.f;
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    vk::vkd.vkCmdClearColorImage(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &c, 1, &range);
    barrier(VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_ACCESS_TRANSFER_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT,
            VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT);
    VkBufferImageCopy copy{};
    copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    copy.imageExtent = {t.physical.width, t.physical.height, 1};
    vk::vkd.vkCmdCopyImageToBuffer(cmd, t.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, rb.buf, 1, &copy);
    return true;
}

bool pixels_are(const Readback& rb, std::uint32_t frame, std::uint32_t count) {
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint8_t* p = rb.ptr + 4u * i;
        if (p[0] != shade(frame) || p[1] != 7 || p[2] != 99 || p[3] != 255) return false;
    }
    return true;
}

void test_proc_address() {
    struct {
        const char* name;
        void* fn;
    } const want[] = {
        {"eglBindAPI", reinterpret_cast<void*>(&eglBindAPI)},
        {"eglChooseConfig", reinterpret_cast<void*>(&eglChooseConfig)},
        {"eglCreateContext", reinterpret_cast<void*>(&eglCreateContext)},
        {"eglCreatePbufferSurface", reinterpret_cast<void*>(&eglCreatePbufferSurface)},
        {"eglCreateWindowSurface", reinterpret_cast<void*>(&eglCreateWindowSurface)},
        {"eglDestroyContext", reinterpret_cast<void*>(&eglDestroyContext)},
        {"eglDestroySurface", reinterpret_cast<void*>(&eglDestroySurface)},
        {"eglGetConfigAttrib", reinterpret_cast<void*>(&eglGetConfigAttrib)},
        {"eglGetCurrentContext", reinterpret_cast<void*>(&eglGetCurrentContext)},
        {"eglGetDisplay", reinterpret_cast<void*>(&eglGetDisplay)},
        {"eglGetError", reinterpret_cast<void*>(&eglGetError)},
        {"eglInitialize", reinterpret_cast<void*>(&eglInitialize)},
        {"eglMakeCurrent", reinterpret_cast<void*>(&eglMakeCurrent)},
        {"eglSwapBuffers", reinterpret_cast<void*>(&eglSwapBuffers)},
        {"eglReleaseThread", reinterpret_cast<void*>(&eglReleaseThread)},
        {"eglSwapInterval", reinterpret_cast<void*>(&eglSwapInterval)},
        {"eglTerminate", reinterpret_cast<void*>(&eglTerminate)},
        {"eglGetCurrentSurface", reinterpret_cast<void*>(&eglGetCurrentSurface)},
        {"eglQuerySurface", reinterpret_cast<void*>(&eglQuerySurface)},
        {"eglGetProcAddress", reinterpret_cast<void*>(&eglGetProcAddress)},
    };
    for (const auto& w : want) CHECK(reinterpret_cast<void*>(eglGetProcAddress(w.name)) == w.fn);
    CHECK(eglGetProcAddress("eglQueryString") == nullptr);  // not in the served set
    CHECK(eglGetProcAddress("glClear") == nullptr);
    CHECK(eglGetProcAddress("") == nullptr);
    CHECK(eglGetProcAddress(nullptr) == nullptr);
}

// egl_bridge.c pojavTerminate() for the GL4ES bridge uses potatoBridge.eglDisplay, which the
// gl_bridge never sets: every call gets EGL_NO_DISPLAY and must fail cleanly.
void test_pojav_terminate_no_display() {
    CHECK_EGL(eglMakeCurrent(EGL_NO_DISPLAY, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT), EGL_FALSE, EGL_BAD_DISPLAY);
    CHECK_EGL(eglDestroySurface(EGL_NO_DISPLAY, EGL_NO_SURFACE), EGL_FALSE, EGL_BAD_DISPLAY);
    CHECK_EGL(eglDestroyContext(EGL_NO_DISPLAY, EGL_NO_CONTEXT), EGL_FALSE, EGL_BAD_DISPLAY);
    CHECK_EGL(eglTerminate(EGL_NO_DISPLAY), EGL_FALSE, EGL_BAD_DISPLAY);
    CHECK_EGL(eglReleaseThread(), EGL_TRUE, EGL_SUCCESS);
}

const EGLint kZalithConfig[] = {EGL_BLUE_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_RED_SIZE, 8, EGL_ALPHA_SIZE, 8,
                                EGL_DEPTH_SIZE, 24, EGL_SURFACE_TYPE, EGL_WINDOW_BIT | EGL_PBUFFER_BIT,
                                EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE};

EGLConfig test_config(EGLDisplay dpy) {
    EGLint n = -1;
    CHECK_EGL(eglChooseConfig(dpy, kZalithConfig, nullptr, 0, &n), EGL_TRUE, EGL_SUCCESS);
    CHECK(n == 1);
    EGLConfig cfg = nullptr;
    CHECK_EGL(eglChooseConfig(dpy, kZalithConfig, &cfg, 1, &n), EGL_TRUE, EGL_SUCCESS);
    CHECK(n == 1 && cfg != nullptr);
    EGLint v = -1;
    CHECK_EGL(eglGetConfigAttrib(dpy, cfg, EGL_NATIVE_VISUAL_ID, &v), EGL_TRUE, EGL_SUCCESS);
    CHECK(v == 2);  // D37
    CHECK(eglGetConfigAttrib(dpy, cfg, EGL_DEPTH_SIZE, &v) && v == 24);
    CHECK(eglGetConfigAttrib(dpy, cfg, EGL_STENCIL_SIZE, &v) && v == 0);
    CHECK(eglGetConfigAttrib(dpy, cfg, EGL_SURFACE_TYPE, &v) && v == (EGL_WINDOW_BIT | EGL_PBUFFER_BIT));
    CHECK(eglGetConfigAttrib(dpy, cfg, EGL_RENDERABLE_TYPE, &v) && (v & EGL_OPENGL_ES2_BIT) && (v & EGL_OPENGL_BIT));
    CHECK(eglGetConfigAttrib(dpy, cfg, EGL_MAX_SWAP_INTERVAL, &v) && v == 1);
    CHECK_EGL(eglGetConfigAttrib(dpy, cfg, 0x1234, &v), EGL_FALSE, EGL_BAD_ATTRIBUTE);
    CHECK_EGL(eglGetConfigAttrib(dpy, reinterpret_cast<EGLConfig>(0x10), EGL_DEPTH_SIZE, &v), EGL_FALSE, EGL_BAD_CONFIG);

    const EGLint stencil8[] = {EGL_STENCIL_SIZE, 8, EGL_NONE};
    CHECK_EGL(eglChooseConfig(dpy, stencil8, nullptr, 0, &n), EGL_TRUE, EGL_SUCCESS);
    CHECK(n == 0);
    const EGLint by_id[] = {EGL_STENCIL_SIZE, 8, EGL_CONFIG_ID, 1, EGL_NONE};  // id alone selects
    CHECK(eglChooseConfig(dpy, by_id, nullptr, 0, &n) && n == 1);
    const EGLint dont_care[] = {EGL_STENCIL_SIZE, EGL_DONT_CARE, EGL_SURFACE_TYPE, EGL_PIXMAP_BIT, EGL_NONE};
    CHECK(eglChooseConfig(dpy, dont_care, nullptr, 0, &n) && n == 0);  // no pixmap surfaces
    const EGLint bogus[] = {0x1234, 1, EGL_NONE};
    CHECK_EGL(eglChooseConfig(dpy, bogus, nullptr, 0, &n), EGL_FALSE, EGL_BAD_ATTRIBUTE);
    CHECK(eglChooseConfig(dpy, nullptr, &cfg, 0, &n) && n == 0);  // config_size 0
    CHECK_EGL(eglChooseConfig(dpy, nullptr, nullptr, 0, nullptr), EGL_FALSE, EGL_BAD_PARAMETER);
    return cfg;
}

}  // namespace

int main() {
    test_proc_address();
    test_pojav_terminate_no_display();

    EGLDisplay dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
    CHECK(dpy != EGL_NO_DISPLAY);
    CHECK(eglGetDisplay(reinterpret_cast<EGLNativeDisplayType>(5)) == EGL_NO_DISPLAY);
    EGLint n = 0;
    CHECK_EGL(eglChooseConfig(dpy, kZalithConfig, nullptr, 0, &n), EGL_FALSE, EGL_NOT_INITIALIZED);
    EGLint major = 0, minor = 0;
    if (!eglInitialize(dpy, &major, &minor)) {
        std::printf("FAIL: eglInitialize (no Vulkan 1.1 device?) error 0x%x\n", eglGetError());
        return 1;
    }
    CHECK(eglGetError() == EGL_SUCCESS);
    CHECK(major == 1 && minor == 4);
    CHECK(egl::g.vk_alive && vk::core.device != VK_NULL_HANDLE);  // D32

    EGLConfig cfg = test_config(dpy);
    CHECK_EGL(eglBindAPI(EGL_OPENGL_ES_API), EGL_TRUE, EGL_SUCCESS);
    CHECK_EGL(eglBindAPI(EGL_OPENGL_API), EGL_TRUE, EGL_SUCCESS);
    CHECK_EGL(eglBindAPI(EGL_OPENVG_API), EGL_FALSE, EGL_BAD_PARAMETER);

    const EGLint ctx_attribs[] = {EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE};
    EGLContext ctx1 = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, ctx_attribs);
    CHECK(ctx1 != EGL_NO_CONTEXT && eglGetError() == EGL_SUCCESS);
    EGLContext ctx2 = eglCreateContext(dpy, cfg, ctx1, ctx_attribs);  // D36: shared
    CHECK(ctx2 != EGL_NO_CONTEXT && eglGetError() == EGL_SUCCESS);
    CHECK_EGL(eglCreateContext(dpy, cfg, reinterpret_cast<EGLContext>(0x10), ctx_attribs), EGL_NO_CONTEXT, EGL_BAD_CONTEXT);
    const EGLint bad_ctx[] = {0x1234, 0, EGL_NONE};
    CHECK_EGL(eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, bad_ctx), EGL_NO_CONTEXT, EGL_BAD_ATTRIBUTE);
    CHECK_EGL(eglCreateContext(dpy, nullptr, EGL_NO_CONTEXT, ctx_attribs), EGL_NO_CONTEXT, EGL_BAD_CONFIG);

    CHECK_EGL(eglCreateWindowSurface(dpy, cfg, 0, nullptr), EGL_NO_SURFACE, EGL_BAD_NATIVE_WINDOW);  // host

    const EGLint pb1_attr[] = {EGL_WIDTH, 1, EGL_HEIGHT, 1, EGL_NONE};  // Zalith's dead-window fallback
    const EGLint pb64_attr[] = {EGL_WIDTH, 64, EGL_HEIGHT, 48, EGL_NONE};
    const EGLint pb0_attr[] = {EGL_NONE};
    EGLSurface pb1 = eglCreatePbufferSurface(dpy, cfg, pb1_attr);
    EGLSurface pb64 = eglCreatePbufferSurface(dpy, cfg, pb64_attr);
    EGLSurface pb0 = eglCreatePbufferSurface(dpy, cfg, pb0_attr);
    CHECK(pb1 != EGL_NO_SURFACE && pb64 != EGL_NO_SURFACE && pb0 != EGL_NO_SURFACE);
    CHECK(eglGetError() == EGL_SUCCESS);
    const EGLint neg[] = {EGL_WIDTH, -1, EGL_NONE};
    CHECK_EGL(eglCreatePbufferSurface(dpy, cfg, neg), EGL_NO_SURFACE, EGL_BAD_PARAMETER);
    const EGLint tex[] = {EGL_TEXTURE_FORMAT, EGL_TEXTURE_RGBA, EGL_NONE};
    CHECK_EGL(eglCreatePbufferSurface(dpy, cfg, tex), EGL_NO_SURFACE, EGL_BAD_MATCH);
    const EGLint huge[] = {EGL_WIDTH, 1 << 30, EGL_HEIGHT, 1, EGL_NONE};
    CHECK_EGL(eglCreatePbufferSurface(dpy, cfg, huge), EGL_NO_SURFACE, EGL_BAD_ALLOC);

    // Not current yet.
    CHECK(eglGetCurrentContext() == EGL_NO_CONTEXT);
    CHECK_EGL(eglSwapBuffers(dpy, pb64), EGL_FALSE, EGL_BAD_SURFACE);
    CHECK_EGL(eglSwapInterval(dpy, 0), EGL_FALSE, EGL_BAD_CONTEXT);
    CHECK_EGL(eglMakeCurrent(dpy, pb64, pb64, EGL_NO_CONTEXT), EGL_FALSE, EGL_BAD_MATCH);
    CHECK_EGL(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx1), EGL_FALSE, EGL_BAD_MATCH);
    CHECK_EGL(eglMakeCurrent(dpy, reinterpret_cast<EGLSurface>(0x10), pb64, ctx1), EGL_FALSE, EGL_BAD_SURFACE);

    CHECK_EGL(eglMakeCurrent(dpy, pb64, pb64, ctx1), EGL_TRUE, EGL_SUCCESS);
    CHECK(eglGetCurrentContext() == ctx1);
    CHECK(eglGetCurrentSurface(EGL_DRAW) == pb64 && eglGetCurrentSurface(EGL_READ) == pb64);
    CHECK_EGL(eglGetCurrentSurface(0), EGL_NO_SURFACE, EGL_BAD_PARAMETER);
    EGLint v = 0;
    CHECK(eglQuerySurface(dpy, pb64, EGL_WIDTH, &v) && v == 64);
    CHECK(eglQuerySurface(dpy, pb64, EGL_HEIGHT, &v) && v == 48);
    CHECK(eglQuerySurface(dpy, pb1, EGL_WIDTH, &v) && v == 1);
    // S4: GL state of the current context, viewport from the draw surface at first make-current
    // (glspec30 2.12.1), renderer string from the Vulkan device (D14).
    CHECK(gl::cur == &static_cast<egl::Context*>(ctx1)->gl);
    CHECK(gl::cur->viewport[2] == 64 && gl::cur->viewport[3] == 48);
    CHECK(std::strcmp(gl::device.renderer, vk::core.props.deviceName) == 0 && gl::device.renderer[0]);
    CHECK(gl::device.max_vertex_attribs == static_cast<gl::GLint>(vk::core.props.limits.maxVertexInputAttributes));
    CHECK(eglQuerySurface(dpy, pb64, EGL_SWAP_BEHAVIOR, &v) && v == EGL_BUFFER_DESTROYED);
    CHECK_EGL(eglQuerySurface(dpy, pb64, 0x1234, &v), EGL_FALSE, EGL_BAD_ATTRIBUTE);
    CHECK_EGL(eglSwapInterval(dpy, 0), EGL_TRUE, EGL_SUCCESS);
    CHECK(egl::g.draw->swap_interval == 0);
    CHECK(eglSwapInterval(dpy, 7) && egl::g.draw->swap_interval == 1);  // clamped to MAX_SWAP_INTERVAL

    // D29: a second thread cannot take the context, releasing there is a no-op.
    {
        EGLBoolean took = EGL_TRUE, released = EGL_FALSE;
        EGLint took_err = 0;
        EGLContext seen = ctx1;
        std::thread t([&] {
            took = eglMakeCurrent(dpy, pb1, pb1, ctx2);
            took_err = eglGetError();
            seen = eglGetCurrentContext();
            released = eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        });
        t.join();
        CHECK(took == EGL_FALSE && took_err == EGL_BAD_ACCESS);
        CHECK(seen == EGL_NO_CONTEXT);
        CHECK(released == EGL_TRUE);
        CHECK(eglGetCurrentContext() == ctx1);
    }

    // D33: frames ended by pbuffer swaps. Frame f copies into rb[f % 2]; begin() of frame f+2 waits
    // the fence of frame f, so after the swap of frame f+1 the data of frame f is final.
    const std::uint32_t px64 = 64 * 48;
    Readback rb[2] = {make_readback(4u * px64), make_readback(4u * px64)};
    const std::uint64_t s0 = egl::g.ring.serial();
    for (std::uint32_t f = 0; f < 10; ++f) {
        CHECK(clear_and_copy(f, rb[f % 2]));
        CHECK_EGL(eglSwapBuffers(dpy, pb64), EGL_TRUE, EGL_SUCCESS);
        if (f >= 1) CHECK(pixels_are(rb[(f - 1) % 2], f - 1, px64));
    }
    CHECK(egl::g.ring.serial() == s0 + 10);

    // Context switch on the same surfaces: the frame continues (no submit).
    const std::uint64_t s1 = egl::g.ring.serial();
    CHECK_EGL(eglMakeCurrent(dpy, pb64, pb64, ctx2), EGL_TRUE, EGL_SUCCESS);
    CHECK(egl::g.ring.serial() == s1 && eglGetCurrentContext() == ctx2);

    // Surface switch: the frame is submitted and a new one begins on the 1x1 pbuffer.
    CHECK(clear_and_copy(10, rb[0]));
    CHECK_EGL(eglMakeCurrent(dpy, pb1, pb1, ctx2), EGL_TRUE, EGL_SUCCESS);
    CHECK(egl::g.ring.serial() == s1 + 1);
    Readback rb1 = make_readback(4);
    CHECK(clear_and_copy(11, rb1));
    CHECK(eglSwapBuffers(dpy, pb1));
    CHECK(eglSwapBuffers(dpy, pb1));  // waits frame 10's fence
    CHECK(pixels_are(rb[0], 10, px64));
    CHECK(eglSwapBuffers(dpy, pb1));  // waits frame 11's fence
    CHECK(pixels_are(rb1, 11, 1));
    CHECK_EGL(eglSwapBuffers(dpy, pb64), EGL_FALSE, EGL_BAD_SURFACE);  // not the draw surface

    // Zero-sized pbuffer: nothing to render into, swaps still end frames.
    CHECK(eglMakeCurrent(dpy, pb0, pb0, ctx2));
    {
        egl::DefaultTarget t{};
        CHECK(!egl::default_target(egl::g.draw, t));
    }
    CHECK(eglQuerySurface(dpy, pb0, EGL_WIDTH, &v) && v == 0);
    CHECK_EGL(eglSwapBuffers(dpy, pb0), EGL_TRUE, EGL_SUCCESS);

    // Deferred destruction of the current surface and context.
    CHECK_EGL(eglDestroySurface(dpy, pb0), EGL_TRUE, EGL_SUCCESS);
    CHECK_EGL(eglQuerySurface(dpy, pb0, EGL_WIDTH, &v), EGL_FALSE, EGL_BAD_SURFACE);  // handle invalid
    CHECK_EGL(eglDestroyContext(dpy, ctx2), EGL_TRUE, EGL_SUCCESS);
    CHECK(eglGetCurrentContext() == ctx2);  // still current until released
    CHECK_EGL(eglMakeCurrent(dpy, pb1, pb1, ctx2), EGL_FALSE, EGL_BAD_CONTEXT);
    CHECK_EGL(eglMakeCurrent(dpy, pb64, pb64, ctx1), EGL_TRUE, EGL_SUCCESS);  // frees pb0 and ctx2
    {
        int surfaces = 0, contexts = 0;
        for (auto* s = egl::g.surfaces; s; s = s->next) ++surfaces;
        for (auto* c = egl::g.contexts; c; c = c->next) ++contexts;
        CHECK(surfaces == 2 && contexts == 1);
    }
    CHECK_EGL(eglDestroySurface(dpy, pb1), EGL_TRUE, EGL_SUCCESS);  // not current: freed now
    CHECK_EGL(eglDestroySurface(dpy, pb1), EGL_FALSE, EGL_BAD_SURFACE);

    // eglTerminate while current: handles die now, Vulkan lives until the thread releases.
    vk::vkd.vkDeviceWaitIdle(vk::core.device);
    for (Readback& r : rb) vmaDestroyBuffer(vk::core.vma, r.buf, r.mem);
    vmaDestroyBuffer(vk::core.vma, rb1.buf, rb1.mem);
    CHECK_EGL(eglTerminate(dpy), EGL_TRUE, EGL_SUCCESS);
    CHECK_EGL(eglChooseConfig(dpy, kZalithConfig, nullptr, 0, &n), EGL_FALSE, EGL_NOT_INITIALIZED);
    CHECK(egl::g.vk_alive);
    CHECK(eglSwapBuffers(dpy, pb64) == EGL_FALSE);  // display not initialized
    CHECK_EGL(eglReleaseThread(), EGL_TRUE, EGL_SUCCESS);
    CHECK(gl::cur == nullptr);  // D45: nothing current, no GL state
    CHECK(!egl::g.vk_alive && vk::core.device == VK_NULL_HANDLE);
    CHECK(egl::g.surfaces == nullptr && egl::g.contexts == nullptr);
    CHECK_EGL(eglTerminate(dpy), EGL_TRUE, EGL_SUCCESS);  // already terminated: no-op

    // Re-initialize; terminate while nothing is current tears down at once.
    CHECK(eglInitialize(dpy, nullptr, nullptr) && egl::g.vk_alive);
    cfg = test_config(dpy);
    ctx1 = eglCreateContext(dpy, cfg, EGL_NO_CONTEXT, nullptr);
    pb64 = eglCreatePbufferSurface(dpy, cfg, pb64_attr);
    CHECK(ctx1 && pb64);
    CHECK(eglMakeCurrent(dpy, pb64, pb64, ctx1));
    CHECK(gl::cur == &static_cast<egl::Context*>(ctx1)->gl && gl::cur->viewport[2] == 64);
    Readback rb2 = make_readback(4u * px64);
    CHECK(clear_and_copy(3, rb2));
    CHECK(eglSwapBuffers(dpy, pb64));
    CHECK(eglMakeCurrent(dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT));
    vk::vkd.vkDeviceWaitIdle(vk::core.device);
    CHECK(pixels_are(rb2, 3, px64));
    vmaDestroyBuffer(vk::core.vma, rb2.buf, rb2.mem);
    CHECK(eglTerminate(dpy));
    CHECK(!egl::g.vk_alive);

#if ORIONVK_VK_DEBUG
    std::printf("validation errors: %u\n", vk::core.validation_errors);
    CHECK(vk::core.validation_errors == 0);
#endif
    std::printf("%s\n", g_fail ? "host_egl: FAIL" : "host_egl: PASS");
    return g_fail ? 1 : 0;
}
