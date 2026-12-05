#pragma once
// Swapchain on an ANativeWindow (Android only). The swapchain images are the GL default framebuffer
// (D21). Decisions: present mode D19, pre-rotation D20, color format D24, image count D26,
// depth D23/D28. The EGL shim (S3) owns one Swapchain per EGL window surface.
#include <cstdint>

#include "vk/core.hpp"
#include "vk/frame.hpp"
#include "vk/prerotate.hpp"

struct ANativeWindow;

namespace orionvk::vk {

class Swapchain {
public:
    static constexpr std::uint32_t kMaxImages = 8;

    struct Image {
        VkImage image;
        VkImageView view;
        VkSemaphore rendered;  // signaled by the submit, waited by vkQueuePresentKHR
        VkImageLayout layout;  // tracked by the recorder; UNDEFINED right after acquire
    };

    bool create(ANativeWindow* window, int swap_interval);
    void destroy();

    void set_swap_interval(int interval);  // applied at the next acquire if the mode changes

    // Acquire the image for frame f (f.acquired gets signaled). False: no presentable image this
    // frame (window gone / zero size); the frame must still be submitted through present().
    bool acquire(Frame& f);
    // Move the acquired image to PRESENT_SRC, submit the ring's current frame, present.
    VkResult present(FrameRing& ring);
    // The acquire semaphore the next submit must wait on (VK_NULL_HANDLE if none); clears it.
    // Used to flush a frame without presenting (EGL surface switch).
    VkSemaphore take_wait() {
        const VkSemaphore s = wait_;
        wait_ = VK_NULL_HANDLE;
        return s;
    }
    // D39: the surface is gone (VK_ERROR_SURFACE_LOST_KHR) or the swapchain could not be rebuilt.
    bool lost() const { return lost_; }

    bool has_image() const { return current_ != kNone; }
    Image& image() { return images_[current_]; }
    const DepthTarget& depth() const { return depth_; }
    VkFormat format() const { return format_; }
    VkExtent2D physical_extent() const { return phys_; }
    VkExtent2D logical_extent() const { return logical_; }  // what EGL_WIDTH/EGL_HEIGHT report
    Rotation rotation() const { return rot_; }
    VkPresentModeKHR present_mode() const { return mode_; }

private:
    static constexpr std::uint32_t kNone = UINT32_MAX;

    bool build();            // (re)create swapchain + views + semaphores + depth from the surface
    void release_images();   // views, semaphores, depth (not the swapchain handle)
    VkPresentModeKHR choose_mode(int interval) const;

    ANativeWindow* window_ = nullptr;
    VkSurfaceKHR surface_ = VK_NULL_HANDLE;
    VkSwapchainKHR swapchain_ = VK_NULL_HANDLE;
    VkFormat format_ = VK_FORMAT_UNDEFINED;
    VkExtent2D phys_{}, logical_{};
    Rotation rot_ = Rotation::R0;
    VkPresentModeKHR mode_ = VK_PRESENT_MODE_FIFO_KHR;
    int interval_ = 1;
    bool has_mailbox_ = false, has_immediate_ = false;
    bool dirty_ = false;
    bool lost_ = false;
    VkSemaphore wait_ = VK_NULL_HANDLE;  // acquire semaphore not yet waited on by a submit
    Image images_[kMaxImages]{};
    std::uint32_t n_images_ = 0;
    std::uint32_t current_ = kNone;
    DepthTarget depth_{};
};

}  // namespace orionvk::vk
