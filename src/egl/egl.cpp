// EGL 1.4 shim over the Vulkan core (S3). Serves exactly what Zalith's ctxbridges resolve
// (egl_loader.c: 19 names, each through eglGetProcAddress first; see CLAUDE.md). Types and
// constants come from the NDK r30 sysroot <EGL/egl.h> (D31); the prototypes there type-check the
// definitions below. None of these symbols is exported (D30): only eglGetProcAddress is.
#include "egl/egl.hpp"
#include "gl/geometry.hpp"
#include "gl/texture.hpp"

#include <climits>
#include <cstring>
#include <new>

#if defined(VK_USE_PLATFORM_ANDROID_KHR)
#include <android/hardware_buffer.h>
#include <android/native_window.h>
#endif

#include "core/log.hpp"
#include "gl/state.hpp"

namespace orionvk::egl {

State g{};

namespace {

// ---- handles ----------------------------------------------------------------------------------
// One display (&g) and one config (&kConfigTag), D38.
const int kConfigTag = 1;
constexpr EGLint kConfigId = 1;

EGLDisplay display_handle() { return static_cast<EGLDisplay>(&g); }
EGLConfig config_handle() { return const_cast<int*>(&kConfigTag); }

// D37: EGL_NATIVE_VISUAL_ID = AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM.
constexpr EGLint kNativeVisualId = 2;
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
static_assert(kNativeVisualId == AHARDWAREBUFFER_FORMAT_R8G8B8X8_UNORM);
#endif

constexpr EGLint kRenderable = EGL_OPENGL_ES2_BIT | EGL_OPENGL_ES3_BIT | EGL_OPENGL_BIT;  // D38
constexpr VkFormat kPbufferFormat = VK_FORMAT_R8G8B8A8_UNORM;

// ---- error model (D29: process-wide) ----------------------------------------------------------
template <class T>
T fail(EGLint e, T r) {
    g.error = e;
    return r;
}
EGLBoolean ok() {
    g.error = EGL_SUCCESS;
    return EGL_TRUE;
}

// Checks return 0 when fine, else the EGL error (EGL_SUCCESS is 0x3000, not 0).
EGLint check_display(EGLDisplay dpy) {
    if (dpy != display_handle()) return EGL_BAD_DISPLAY;
    if (!g.initialized) return EGL_NOT_INITIALIZED;
    return 0;
}

bool on_owner_thread() { return g.ctx && pthread_equal(g.owner, pthread_self()); }

// ---- registries -------------------------------------------------------------------------------
Context* find_context(EGLContext h) {
    for (Context* c = g.contexts; c; c = c->next)
        if (static_cast<EGLContext>(c) == h) return c->destroy_pending ? nullptr : c;
    return nullptr;
}

Surface* find_surface(EGLSurface h) {
    if (g.draw && static_cast<EGLSurface>(g.draw) == h) return g.draw->destroy_pending ? nullptr : g.draw;
    for (Surface* s = g.surfaces; s; s = s->next)
        if (static_cast<EGLSurface>(s) == h) return s->destroy_pending ? nullptr : s;
    return nullptr;
}

template <class T>
void unlink(T*& head, T* x) {
    for (T** p = &head; *p; p = &(*p)->next)
        if (*p == x) {
            *p = x->next;
            return;
        }
}

void free_context(Context* c) {
    unlink(g.contexts, c);
    delete c;
}

#if defined(VK_USE_PLATFORM_ANDROID_KHR)
// D34: drop the swapchain and VkSurfaceKHR of a window surface that is no longer current.
void release_window(Surface* s) {
    if (s->live) s->sc.destroy();  // waits idle
    s->live = false;
}
#endif

void destroy_pbuffer_images(Surface* s) {
    if (!s->image) return;
    vk::vkd.vkDeviceWaitIdle(vk::core.device);
    vk::vkd.vkDestroyImageView(vk::core.device, s->view, nullptr);
    vmaDestroyImage(vk::core.vma, s->image, s->alloc);
    vk::destroy_depth_target(s->depth);
    s->image = VK_NULL_HANDLE;
    s->view = VK_NULL_HANDLE;
    s->alloc = nullptr;
}

void free_surface(Surface* s) {
    unlink(g.surfaces, s);
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (s->kind == SurfaceKind::Window) {
        release_window(s);
        ANativeWindow_release(s->window);
    }
#endif
    destroy_pbuffer_images(s);
    delete s;
}

bool create_pbuffer_images(Surface* s) {
    VkImageCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = kPbufferFormat;
    ci.extent = {s->extent.width, s->extent.height, 1};
    ci.mipLevels = 1;
    ci.arrayLayers = 1;
    ci.samples = VK_SAMPLE_COUNT_1_BIT;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
               VK_IMAGE_USAGE_TRANSFER_DST_BIT;  // same usage as the swapchain images (D21)
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkResult r = vmaCreateImage(vk::core.vma, &ci, &ai, &s->image, &s->alloc, nullptr);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("pbuffer %ux%u: vmaCreateImage failed: %d", s->extent.width, s->extent.height, r);
        s->image = VK_NULL_HANDLE;
        return false;
    }
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = s->image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = kPbufferFormat;
    vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vk::vkd.vkCreateImageView(vk::core.device, &vi, nullptr, &s->view) != VK_SUCCESS ||
        !vk::create_depth_target(s->extent, s->depth)) {
        destroy_pbuffer_images(s);
        return false;
    }
    s->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

// ---- frame lifecycle --------------------------------------------------------------------------
void begin_frame() {
    if (g.frame_open) return;
    g.ring.begin();
    g.frame_open = true;
}

// Submit the recording frame without presenting (D33 pbuffer swap, surface switch). If the draw
// window holds an acquired image, the submit consumes its acquire semaphore.
VkResult flush_frame() {
    if (!g.frame_open) return VK_SUCCESS;
    VkSemaphore wait = VK_NULL_HANDLE;
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (g.draw && g.draw->kind == SurfaceKind::Window && g.draw->live) wait = g.draw->sc.take_wait();
#endif
    gl::frame_end();  // S6: closes the render pass (and runs a clear nothing was drawn after)
    g.frame_open = false;
    return g.ring.submit(wait, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_NULL_HANDLE);
}

// After the binding moved away from s: free it if its destruction was deferred, else (window)
// release its swapchain (D34). Pbuffers keep their images.
void release_unbound(Surface* s) {
    if (!s || s == g.draw || s == g.read) return;
    if (s->destroy_pending) {
        free_surface(s);
        return;
    }
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (s->kind == SurfaceKind::Window) release_window(s);
#endif
}

VkExtent2D logical_extent(const Surface* s);

void teardown() {
    while (g.surfaces) free_surface(g.surfaces);
    while (g.contexts) free_context(g.contexts);
    if (g.vk_alive) {
        gl::objects_shutdown();  // S5: buffers, lists, quad indices (shared namespace, D36)
        g.ring.destroy();
        vk::core_shutdown();
        g.vk_alive = false;
    }
}

void unbind() {
    if (!g.ctx) return;
    flush_frame();
    Surface* od = g.draw;
    Surface* orr = g.read;
    Context* oc = g.ctx;
    g.ctx = nullptr;
    gl::cur = nullptr;  // D45
    g.draw = g.read = nullptr;
    release_unbound(od);
    if (orr != od) release_unbound(orr);
    if (oc->destroy_pending) free_context(oc);
    if (!g.initialized) teardown();  // eglTerminate was deferred while current
}

void bind(Context* c, Surface* d, Surface* r) {
    Context* oc = g.ctx;
    const VkExtent2D e = logical_extent(d);  // GL viewport starts at the surface size (glspec30 2.12.1)
    gl::on_make_current(c->gl, static_cast<std::int32_t>(e.width), static_cast<std::int32_t>(e.height));
    gl::cur = &c->gl;
    if (oc && d == g.draw && r == g.read) {  // context switch only: the frame continues
        g.ctx = c;
        if (oc != c && oc->destroy_pending) free_context(oc);
        return;
    }
    flush_frame();
    Surface* od = g.draw;
    Surface* orr = g.read;
    g.ctx = c;
    g.draw = d;
    g.read = r;
    g.owner = pthread_self();
    release_unbound(od);
    if (orr != od) release_unbound(orr);
    if (oc && oc != c && oc->destroy_pending) free_context(oc);
    begin_frame();
}

// ---- config (D38) -----------------------------------------------------------------------------
bool config_attrib(EGLint a, EGLint& v) {
    const std::uint32_t max_dim = vk::core.props.limits.maxImageDimension2D;
    switch (a) {
        case EGL_BUFFER_SIZE: v = 32; return true;
        case EGL_RED_SIZE:
        case EGL_GREEN_SIZE:
        case EGL_BLUE_SIZE:
        case EGL_ALPHA_SIZE: v = 8; return true;
        case EGL_DEPTH_SIZE: v = 24; return true;  // D23
        case EGL_STENCIL_SIZE:                      // D23: no stencil
        case EGL_LUMINANCE_SIZE:
        case EGL_ALPHA_MASK_SIZE:
        case EGL_SAMPLE_BUFFERS:
        case EGL_SAMPLES:
        case EGL_LEVEL:
        case EGL_MIN_SWAP_INTERVAL:
        case EGL_TRANSPARENT_RED_VALUE:
        case EGL_TRANSPARENT_GREEN_VALUE:
        case EGL_TRANSPARENT_BLUE_VALUE: v = 0; return true;
        case EGL_MAX_SWAP_INTERVAL: v = 1; return true;  // D19: >= 1 is FIFO
        case EGL_BIND_TO_TEXTURE_RGB:
        case EGL_BIND_TO_TEXTURE_RGBA:
        case EGL_NATIVE_RENDERABLE: v = EGL_FALSE; return true;
        case EGL_COLOR_BUFFER_TYPE: v = EGL_RGB_BUFFER; return true;
        case EGL_CONFIG_CAVEAT:
        case EGL_TRANSPARENT_TYPE:
        case EGL_NATIVE_VISUAL_TYPE: v = EGL_NONE; return true;
        case EGL_CONFIG_ID: v = kConfigId; return true;
        case EGL_CONFORMANT:
        case EGL_RENDERABLE_TYPE: v = kRenderable; return true;
        case EGL_SURFACE_TYPE: v = EGL_WINDOW_BIT | EGL_PBUFFER_BIT; return true;
        case EGL_NATIVE_VISUAL_ID: v = kNativeVisualId; return true;  // D37
        case EGL_MAX_PBUFFER_WIDTH:
        case EGL_MAX_PBUFFER_HEIGHT: v = static_cast<EGLint>(max_dim); return true;
        case EGL_MAX_PBUFFER_PIXELS: {
            const std::uint64_t px = std::uint64_t{max_dim} * max_dim;
            v = px > INT_MAX ? INT_MAX : static_cast<EGLint>(px);
            return true;
        }
        default: return false;
    }
}

enum class Match : std::uint8_t { Exact, AtLeast, Mask, Ignore };

Match match_rule(EGLint a) {
    switch (a) {
        case EGL_BUFFER_SIZE:
        case EGL_RED_SIZE:
        case EGL_GREEN_SIZE:
        case EGL_BLUE_SIZE:
        case EGL_ALPHA_SIZE:
        case EGL_LUMINANCE_SIZE:
        case EGL_ALPHA_MASK_SIZE:
        case EGL_DEPTH_SIZE:
        case EGL_STENCIL_SIZE:
        case EGL_SAMPLE_BUFFERS:
        case EGL_SAMPLES: return Match::AtLeast;
        case EGL_CONFORMANT:
        case EGL_RENDERABLE_TYPE:
        case EGL_SURFACE_TYPE: return Match::Mask;
        case EGL_MAX_PBUFFER_WIDTH:
        case EGL_MAX_PBUFFER_HEIGHT:
        case EGL_MAX_PBUFFER_PIXELS:
        case EGL_NATIVE_VISUAL_ID: return Match::Ignore;
        default: return Match::Exact;
    }
}

// Window/pbuffer attributes shared by both create calls. Returns 0 or the error.
EGLint check_common_surface_attrib(EGLint a, EGLint v) {
    switch (a) {
        case EGL_RENDER_BUFFER: return v == EGL_BACK_BUFFER ? 0 : EGL_BAD_MATCH;
        case EGL_GL_COLORSPACE: return v == EGL_GL_COLORSPACE_LINEAR ? 0 : EGL_BAD_MATCH;  // D24
        default: return EGL_BAD_ATTRIBUTE;
    }
}

Surface* new_surface(SurfaceKind kind) {
    Surface* s = new (std::nothrow) Surface{};
    if (!s) return nullptr;
    s->kind = kind;
    s->swap_interval = 1;
    return s;
}

VkExtent2D logical_extent(const Surface* s) {
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (s->kind == SurfaceKind::Window) {
        if (s->live && s->sc.logical_extent().width) return s->sc.logical_extent();
        const int w = ANativeWindow_getWidth(s->window), h = ANativeWindow_getHeight(s->window);
        return {w > 0 ? static_cast<std::uint32_t>(w) : 0u, h > 0 ? static_cast<std::uint32_t>(h) : 0u};
    }
#endif
    return s->extent;
}

// D14 renderer string and D49 limits for the GL queries.
void capture_device_info() {
    static_assert(sizeof gl::device.renderer >= VK_MAX_PHYSICAL_DEVICE_NAME_SIZE);
    const VkPhysicalDeviceProperties& p = vk::core.props;
    std::memcpy(gl::device.renderer, p.deviceName, VK_MAX_PHYSICAL_DEVICE_NAME_SIZE);
    gl::device.renderer[sizeof gl::device.renderer - 1] = '\0';
    const auto clamp_int = [](std::uint32_t v) { return static_cast<gl::GLint>(v > INT_MAX ? INT_MAX : v); };
    gl::device.max_vertex_attribs = clamp_int(p.limits.maxVertexInputAttributes);
    gl::device.max_array_texture_layers = clamp_int(p.limits.maxImageArrayLayers);
    gl::device.max_uniform_components = clamp_int(p.limits.maxUniformBufferRange / 4);
    gl::textures_init_formats();  // D71: B8G8R8A8 texture support
}

}  // namespace

VkResult flush_wait() {
    if (!g.frame_open) return VK_ERROR_INITIALIZATION_FAILED;
    VkSemaphore wait = VK_NULL_HANDLE;
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (g.draw && g.draw->kind == SurfaceKind::Window && g.draw->live) wait = g.draw->sc.take_wait();
#endif
    gl::textures_before_submit();
    const VkResult r = g.ring.submit_wait(wait, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT);
    gl::after_flush();
    return r;
}

bool default_target(Surface* s, DefaultTarget& out) {
    if (!s || !g.frame_open) return false;
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (s->kind == SurfaceKind::Window) {
        // Only the draw window acquires (D35); a read-only window has no defined contents.
        if (s != g.draw || !s->live) return false;
        vk::Swapchain& sc = s->sc;
        if (!sc.has_image() && !sc.acquire(g.ring.current())) return false;
        vk::Swapchain::Image& im = sc.image();
        out = {im.image, im.view, &im.layout, &sc.depth(), sc.format(),
               sc.physical_extent(), sc.logical_extent(), sc.rotation()};
        return true;
    }
#endif
    if (!s->image) return false;
    out = {s->image, s->view, &s->layout, &s->depth, kPbufferFormat, s->extent, s->extent, vk::Rotation::R0};
    return true;
}

}  // namespace orionvk::egl

// =================================================================================================
// Entry points
// =================================================================================================
using namespace orionvk;
using namespace orionvk::egl;

extern "C" {

EGLDisplay EGLAPIENTRY eglGetDisplay(EGLNativeDisplayType display_id) {
    g.error = EGL_SUCCESS;
    return display_id == EGL_DEFAULT_DISPLAY ? display_handle() : EGL_NO_DISPLAY;
}

EGLBoolean EGLAPIENTRY eglInitialize(EGLDisplay dpy, EGLint* major, EGLint* minor) {
    if (dpy != display_handle()) return fail(EGL_BAD_DISPLAY, EGL_FALSE);
    if (!g.vk_alive) {  // D32
        if (!vk::core_init()) return fail(EGL_NOT_INITIALIZED, EGL_FALSE);
        if (!g.ring.init()) {
            vk::core_shutdown();
            return fail(EGL_NOT_INITIALIZED, EGL_FALSE);
        }
        g.vk_alive = true;
        capture_device_info();
    }
    g.initialized = true;
    if (major) *major = 1;
    if (minor) *minor = 4;
    return ok();
}

EGLBoolean EGLAPIENTRY eglTerminate(EGLDisplay dpy) {
    if (dpy != display_handle()) return fail(EGL_BAD_DISPLAY, EGL_FALSE);
    if (!g.initialized) return ok();
    g.initialized = false;
    // Handles become invalid now; what is current lives until released (then unbind() tears down).
    for (Context* c = g.contexts; c;) {
        Context* next = c->next;
        if (c == g.ctx) c->destroy_pending = true;
        else free_context(c);
        c = next;
    }
    for (Surface* s = g.surfaces; s;) {
        Surface* next = s->next;
        if (s == g.draw || s == g.read) s->destroy_pending = true;
        else free_surface(s);
        s = next;
    }
    if (!g.ctx) teardown();
    return ok();
}

EGLint EGLAPIENTRY eglGetError(void) {
    const EGLint e = g.error;
    g.error = EGL_SUCCESS;
    return e;
}

EGLBoolean EGLAPIENTRY eglBindAPI(EGLenum api) {
    if (api != EGL_OPENGL_API && api != EGL_OPENGL_ES_API) return fail(EGL_BAD_PARAMETER, EGL_FALSE);
    g.api = api;  // D36: both accepted, the context is desktop GL 3.0 either way (D11)
    return ok();
}

EGLBoolean EGLAPIENTRY eglChooseConfig(EGLDisplay dpy, const EGLint* attrib_list, EGLConfig* configs,
                                       EGLint config_size, EGLint* num_config) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_FALSE);
    if (!num_config) return fail(EGL_BAD_PARAMETER, EGL_FALSE);
    bool match = true;
    if (attrib_list) {
        for (const EGLint* p = attrib_list; *p != EGL_NONE; p += 2) {
            const EGLint a = p[0], want = p[1];
            EGLint have = 0;
            if (!config_attrib(a, have)) return fail(EGL_BAD_ATTRIBUTE, EGL_FALSE);
            if (want == EGL_DONT_CARE) continue;
            if (a == EGL_CONFIG_ID) {  // selects by id alone
                match = want == kConfigId;
                break;
            }
            switch (match_rule(a)) {
                case Match::AtLeast: match &= have >= want; break;
                case Match::Mask: match &= (have & want) == want; break;
                case Match::Exact: match &= have == want; break;
                case Match::Ignore: break;
            }
        }
    }
    if (!configs) {
        *num_config = match ? 1 : 0;
    } else {
        *num_config = (match && config_size > 0) ? 1 : 0;
        if (*num_config) configs[0] = config_handle();
    }
    return ok();
}

EGLBoolean EGLAPIENTRY eglGetConfigAttrib(EGLDisplay dpy, EGLConfig config, EGLint attribute, EGLint* value) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_FALSE);
    if (config != config_handle()) return fail(EGL_BAD_CONFIG, EGL_FALSE);
    if (!value) return fail(EGL_BAD_PARAMETER, EGL_FALSE);
    if (!config_attrib(attribute, *value)) return fail(EGL_BAD_ATTRIBUTE, EGL_FALSE);
    return ok();
}

EGLContext EGLAPIENTRY eglCreateContext(EGLDisplay dpy, EGLConfig config, EGLContext share_context,
                                        const EGLint* attrib_list) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_NO_CONTEXT);
    if (config != config_handle()) return fail(EGL_BAD_CONFIG, EGL_NO_CONTEXT);
    // D36: every context shares one namespace; share_context only has to be valid.
    if (share_context != EGL_NO_CONTEXT && !find_context(share_context)) return fail(EGL_BAD_CONTEXT, EGL_NO_CONTEXT);
    static_assert(EGL_CONTEXT_CLIENT_VERSION == EGL_CONTEXT_MAJOR_VERSION);
    EGLint version = 1;
    if (attrib_list) {
        for (const EGLint* p = attrib_list; *p != EGL_NONE; p += 2) {
            switch (p[0]) {
                case EGL_CONTEXT_CLIENT_VERSION: version = p[1]; break;  // D36: any value
                case EGL_CONTEXT_MINOR_VERSION:
                case EGL_CONTEXT_OPENGL_PROFILE_MASK:
                case EGL_CONTEXT_OPENGL_DEBUG:
                case EGL_CONTEXT_OPENGL_FORWARD_COMPATIBLE:
                case EGL_CONTEXT_OPENGL_ROBUST_ACCESS:
                case EGL_CONTEXT_OPENGL_RESET_NOTIFICATION_STRATEGY: break;
                default: return fail(EGL_BAD_ATTRIBUTE, EGL_NO_CONTEXT);
            }
        }
    }
    Context* c = new (std::nothrow) Context{};
    if (!c) return fail(EGL_BAD_ALLOC, EGL_NO_CONTEXT);
    gl::init_state(c->gl);
    c->api = g.api ? g.api : EGL_OPENGL_ES_API;  // EGL's initial API is OpenGL ES
    c->client_version = version;
    c->next = g.contexts;
    g.contexts = c;
    g.error = EGL_SUCCESS;
    return static_cast<EGLContext>(c);
}

EGLBoolean EGLAPIENTRY eglDestroyContext(EGLDisplay dpy, EGLContext ctx) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_FALSE);
    Context* c = find_context(ctx);
    if (!c) return fail(EGL_BAD_CONTEXT, EGL_FALSE);
    if (c == g.ctx) c->destroy_pending = true;
    else free_context(c);
    return ok();
}

EGLSurface EGLAPIENTRY eglCreateWindowSurface(EGLDisplay dpy, EGLConfig config, EGLNativeWindowType win,
                                              const EGLint* attrib_list) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_NO_SURFACE);
    if (config != config_handle()) return fail(EGL_BAD_CONFIG, EGL_NO_SURFACE);
    if (attrib_list)
        for (const EGLint* p = attrib_list; *p != EGL_NONE; p += 2)
            if (const EGLint e = check_common_surface_attrib(p[0], p[1])) return fail(e, EGL_NO_SURFACE);
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (!win) return fail(EGL_BAD_NATIVE_WINDOW, EGL_NO_SURFACE);
    for (Surface* s = g.surfaces; s; s = s->next)  // one live swapchain per window
        if (s->kind == SurfaceKind::Window && s->live && s->window == win) return fail(EGL_BAD_ALLOC, EGL_NO_SURFACE);
    Surface* s = new_surface(SurfaceKind::Window);
    if (!s) return fail(EGL_BAD_ALLOC, EGL_NO_SURFACE);
    if (!s->sc.create(win, s->swap_interval)) {
        delete s;
        return fail(EGL_BAD_NATIVE_WINDOW, EGL_NO_SURFACE);
    }
    ANativeWindow_acquire(win);
    s->window = win;
    s->live = true;
    s->next = g.surfaces;
    g.surfaces = s;
    g.error = EGL_SUCCESS;
    return static_cast<EGLSurface>(s);
#else
    (void)win;
    return fail(EGL_BAD_NATIVE_WINDOW, EGL_NO_SURFACE);  // host build: no window system
#endif
}

EGLSurface EGLAPIENTRY eglCreatePbufferSurface(EGLDisplay dpy, EGLConfig config, const EGLint* attrib_list) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_NO_SURFACE);
    if (config != config_handle()) return fail(EGL_BAD_CONFIG, EGL_NO_SURFACE);
    EGLint w = 0, h = 0;
    bool largest = false;
    if (attrib_list) {
        for (const EGLint* p = attrib_list; *p != EGL_NONE; p += 2) {
            switch (p[0]) {
                case EGL_WIDTH: w = p[1]; break;
                case EGL_HEIGHT: h = p[1]; break;
                case EGL_LARGEST_PBUFFER: largest = p[1] != EGL_FALSE; break;
                case EGL_TEXTURE_FORMAT:
                case EGL_TEXTURE_TARGET:
                    if (p[1] != EGL_NO_TEXTURE) return fail(EGL_BAD_MATCH, EGL_NO_SURFACE);  // no bind-to-texture
                    break;
                case EGL_MIPMAP_TEXTURE: break;
                default:
                    if (const EGLint e = check_common_surface_attrib(p[0], p[1])) return fail(e, EGL_NO_SURFACE);
            }
        }
    }
    if (w < 0 || h < 0) return fail(EGL_BAD_PARAMETER, EGL_NO_SURFACE);
    const auto max_dim = static_cast<EGLint>(vk::core.props.limits.maxImageDimension2D);
    if (w > max_dim || h > max_dim) {
        if (!largest) return fail(EGL_BAD_ALLOC, EGL_NO_SURFACE);
        if (w > max_dim) w = max_dim;
        if (h > max_dim) h = max_dim;
    }
    Surface* s = new_surface(SurfaceKind::Pbuffer);
    if (!s) return fail(EGL_BAD_ALLOC, EGL_NO_SURFACE);
    s->extent = {static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h)};
    if (w && h && !create_pbuffer_images(s)) {  // D33
        delete s;
        return fail(EGL_BAD_ALLOC, EGL_NO_SURFACE);
    }
    s->next = g.surfaces;
    g.surfaces = s;
    g.error = EGL_SUCCESS;
    return static_cast<EGLSurface>(s);
}

EGLBoolean EGLAPIENTRY eglDestroySurface(EGLDisplay dpy, EGLSurface surface) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_FALSE);
    Surface* s = find_surface(surface);
    if (!s) return fail(EGL_BAD_SURFACE, EGL_FALSE);
    if (s == g.draw || s == g.read) s->destroy_pending = true;
    else free_surface(s);
    return ok();
}

EGLBoolean EGLAPIENTRY eglMakeCurrent(EGLDisplay dpy, EGLSurface draw, EGLSurface read, EGLContext ctx) {
    if (dpy != display_handle()) return fail(EGL_BAD_DISPLAY, EGL_FALSE);
    const bool other_thread = g.ctx && !pthread_equal(g.owner, pthread_self());
    if (ctx == EGL_NO_CONTEXT) {
        if (draw != EGL_NO_SURFACE || read != EGL_NO_SURFACE) return fail(EGL_BAD_MATCH, EGL_FALSE);
        if (!other_thread) unbind();  // D29: another thread has nothing bound to release
        return ok();
    }
    if (!g.initialized) return fail(EGL_NOT_INITIALIZED, EGL_FALSE);
    Context* c = find_context(ctx);
    if (!c) return fail(EGL_BAD_CONTEXT, EGL_FALSE);
    if (other_thread) return fail(EGL_BAD_ACCESS, EGL_FALSE);  // D29: one GL thread at a time
    if (draw == EGL_NO_SURFACE || read == EGL_NO_SURFACE) return fail(EGL_BAD_MATCH, EGL_FALSE);
    Surface* d = find_surface(draw);
    Surface* r = find_surface(read);
    if (!d || !r) return fail(EGL_BAD_SURFACE, EGL_FALSE);
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    Surface* const bound[] = {d, r};
    for (Surface* s : bound) {  // D34: rebuild the swapchain of a window made current again
        if (s->kind != SurfaceKind::Window || s->live) continue;
        if (!s->sc.create(s->window, s->swap_interval)) return fail(EGL_BAD_NATIVE_WINDOW, EGL_FALSE);
        s->live = true;
    }
#endif
    bind(c, d, r);
    return ok();
}

EGLBoolean EGLAPIENTRY eglSwapBuffers(EGLDisplay dpy, EGLSurface surface) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_FALSE);
    Surface* s = find_surface(surface);
    if (!s || s != g.draw || !on_owner_thread()) return fail(EGL_BAD_SURFACE, EGL_FALSE);
    VkResult r;
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (s->kind == SurfaceKind::Window) {
        begin_frame();
        gl::frame_end();
        r = s->sc.present(g.ring);  // submits the frame (with or without an image) and presents
        g.frame_open = false;
        begin_frame();  // D35: the next frame starts now; its image is acquired on first use
        if (r == VK_ERROR_DEVICE_LOST) return fail(EGL_CONTEXT_LOST, EGL_FALSE);
        if (s->sc.lost()) return fail(EGL_BAD_SURFACE, EGL_FALSE);  // D39
        return ok();
    }
#endif
    r = flush_frame();  // D33: a pbuffer swap ends the frame
    begin_frame();
    if (r == VK_ERROR_DEVICE_LOST) return fail(EGL_CONTEXT_LOST, EGL_FALSE);
    return ok();
}

EGLBoolean EGLAPIENTRY eglSwapInterval(EGLDisplay dpy, EGLint interval) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_FALSE);
    if (!on_owner_thread()) return fail(EGL_BAD_CONTEXT, EGL_FALSE);
    Surface* s = g.draw;
    s->swap_interval = interval < 0 ? 0 : interval > 1 ? 1 : interval;  // [MIN, MAX]_SWAP_INTERVAL
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    if (s->kind == SurfaceKind::Window && s->live) s->sc.set_swap_interval(s->swap_interval);  // D19
#endif
    return ok();
}

EGLBoolean EGLAPIENTRY eglQuerySurface(EGLDisplay dpy, EGLSurface surface, EGLint attribute, EGLint* value) {
    if (const EGLint e = check_display(dpy)) return fail(e, EGL_FALSE);
    Surface* s = find_surface(surface);
    if (!s) return fail(EGL_BAD_SURFACE, EGL_FALSE);
    if (!value) return fail(EGL_BAD_PARAMETER, EGL_FALSE);
    switch (attribute) {
        case EGL_WIDTH: *value = static_cast<EGLint>(logical_extent(s).width); break;
        case EGL_HEIGHT: *value = static_cast<EGLint>(logical_extent(s).height); break;
        case EGL_CONFIG_ID: *value = kConfigId; break;
        case EGL_RENDER_BUFFER: *value = EGL_BACK_BUFFER; break;
        case EGL_SWAP_BEHAVIOR: *value = EGL_BUFFER_DESTROYED; break;
        case EGL_GL_COLORSPACE: *value = EGL_GL_COLORSPACE_LINEAR; break;
        case EGL_LARGEST_PBUFFER:
        case EGL_MIPMAP_TEXTURE: *value = EGL_FALSE; break;
        case EGL_TEXTURE_FORMAT:
        case EGL_TEXTURE_TARGET: *value = EGL_NO_TEXTURE; break;
        case EGL_HORIZONTAL_RESOLUTION:
        case EGL_VERTICAL_RESOLUTION:
        case EGL_PIXEL_ASPECT_RATIO: *value = EGL_UNKNOWN; break;
        default: return fail(EGL_BAD_ATTRIBUTE, EGL_FALSE);
    }
    return ok();
}

EGLContext EGLAPIENTRY eglGetCurrentContext(void) {
    g.error = EGL_SUCCESS;
    return on_owner_thread() ? static_cast<EGLContext>(g.ctx) : EGL_NO_CONTEXT;
}

EGLSurface EGLAPIENTRY eglGetCurrentSurface(EGLint readdraw) {
    if (readdraw != EGL_DRAW && readdraw != EGL_READ) return fail(EGL_BAD_PARAMETER, EGL_NO_SURFACE);
    g.error = EGL_SUCCESS;
    if (!on_owner_thread()) return EGL_NO_SURFACE;
    return static_cast<EGLSurface>(readdraw == EGL_DRAW ? g.draw : g.read);
}

EGLBoolean EGLAPIENTRY eglReleaseThread(void) {
    if (on_owner_thread()) unbind();
    return ok();
}

// The 19 names of Zalith's egl_loader.c + eglGetProcAddress itself (CLAUDE.md "EGL surface = 20").
#define ORIONVK_EGL_FUNCTIONS(X)                                                                  \
    X(eglBindAPI) X(eglChooseConfig) X(eglCreateContext) X(eglCreatePbufferSurface)              \
    X(eglCreateWindowSurface) X(eglDestroyContext) X(eglDestroySurface) X(eglGetConfigAttrib)    \
    X(eglGetCurrentContext) X(eglGetDisplay) X(eglGetError) X(eglInitialize) X(eglMakeCurrent)   \
    X(eglSwapBuffers) X(eglReleaseThread) X(eglSwapInterval) X(eglTerminate)                     \
    X(eglGetCurrentSurface) X(eglQuerySurface) X(eglGetProcAddress)

[[gnu::visibility("default")]] __eglMustCastToProperFunctionPointerType EGLAPIENTRY
eglGetProcAddress(const char* procname) {
    struct Entry {
        const char* name;
        __eglMustCastToProperFunctionPointerType fn;
    };
#define ORIONVK_EGL_ENTRY(n) {#n, reinterpret_cast<__eglMustCastToProperFunctionPointerType>(&n)},
    static const Entry kEntries[] = {ORIONVK_EGL_FUNCTIONS(ORIONVK_EGL_ENTRY)};
#undef ORIONVK_EGL_ENTRY
    if (!procname) return nullptr;
    for (const Entry& e : kEntries)
        if (std::strcmp(e.name, procname) == 0) return e.fn;
    return nullptr;
}

}  // extern "C"
