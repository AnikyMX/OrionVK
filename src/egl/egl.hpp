#pragma once
// EGL shim state (S3). The 20 EGL entry points Zalith's ctxbridges resolve live in egl.cpp; this
// header is what the GL layer reads on its hot path.
//
// Decisions: D29 one process-wide current context (not thread_local: emutls on API 26), D30 only
// eglGetProcAddress is exported, D31 EGL types from the NDK r30 sysroot headers, D32 Vulkan core at
// eglInitialize, D33 pbuffers are real offscreen images and eglSwapBuffers on one ends the frame,
// D34 a window surface keeps its swapchain only while current, D35 swapchain images are acquired
// lazily at the first default-framebuffer use, D36 every context shares one object namespace.
#include <pthread.h>

#include <cstdint>

#include <EGL/egl.h>

#include "gl/state.hpp"
#include "vk/core.hpp"
#include "vk/frame.hpp"
#include "vk/prerotate.hpp"
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
#include "vk/swapchain.hpp"
#endif

namespace orionvk::egl {

struct Context {
    Context* next;          // registry (State::contexts)
    EGLenum api;            // API bound when created (EGL_OPENGL_API or EGL_OPENGL_ES_API, D36)
    EGLint client_version;  // EGL_CONTEXT_CLIENT_VERSION / MAJOR_VERSION as given (D36: any)
    bool destroy_pending;   // eglDestroyContext while current: freed when released
    gl::State gl;           // S4: this context's GL state (gl::cur points here while current)
};

enum class SurfaceKind : std::uint8_t { Window, Pbuffer };

struct Surface {
    Surface* next;  // registry (State::surfaces)
    SurfaceKind kind;
    bool destroy_pending;  // eglDestroySurface while current: freed when released
    int swap_interval;     // EGL default 1; clamped to [0, 1] (D19)
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    ANativeWindow* window;  // acquired from eglCreateWindowSurface to eglDestroySurface
    vk::Swapchain sc;
    bool live;  // swapchain + VkSurfaceKHR exist (D34: only while current)
#endif
    // Pbuffer (D33): color R8G8B8A8_UNORM + depth, no images when the size is 0.
    VkExtent2D extent;
    VkImage image;
    VmaAllocation alloc;
    VkImageView view;
    VkImageLayout layout;
    vk::DepthTarget depth;
};

struct State {
    // Current binding (D29: process-wide, bound to thread `owner`).
    Context* ctx;
    Surface* draw;
    Surface* read;
    pthread_t owner;
    bool frame_open;  // ring.current() is recording (begun at bind / after each swap, D35)
    EGLint error;     // D29: process-wide eglGetError value
    EGLenum api;      // eglBindAPI
    bool initialized;
    bool vk_alive;  // core + ring exist (D32); torn down once terminated and nothing is current
    vk::FrameRing ring;
    Context* contexts;
    Surface* surfaces;
};

extern State g;

// The default framebuffer of surface s for the frame being recorded. For a window this acquires the
// swapchain image on first use in the frame (D35). False: nothing to render into this frame (window
// lost or zero-sized, zero-sized pbuffer); the GL layer drops default-framebuffer work.
struct DefaultTarget {
    VkImage image;
    VkImageView view;
    VkImageLayout* layout;  // tracked by the GL layer; UNDEFINED after acquire
    const vk::DepthTarget* depth;
    VkFormat format;
    VkExtent2D physical;  // image size
    VkExtent2D logical;   // what EGL_WIDTH / EGL_HEIGHT report
    vk::Rotation rotation;
};
bool default_target(Surface* s, DefaultTarget& out);

// D76: submit what the current frame recorded so far and wait for it; the frame then continues (the GL layer
// already ended its render pass). The window's acquire wait, if pending, is consumed by this submit.
VkResult flush_wait();

}  // namespace orionvk::egl
