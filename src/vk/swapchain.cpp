#include "vk/swapchain.hpp"

#include <android/native_window.h>

#include "core/log.hpp"

namespace orionvk::vk {

namespace {

bool is_unorm8(VkFormat f) { return f == VK_FORMAT_R8G8B8A8_UNORM || f == VK_FORMAT_B8G8R8A8_UNORM; }

VkCompositeAlphaFlagBitsKHR choose_alpha(VkCompositeAlphaFlagsKHR supported) {
    if (supported & VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR) return VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    if (supported & VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR) return VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR;
    return static_cast<VkCompositeAlphaFlagBitsKHR>(supported & (~supported + 1));  // lowest bit
}

bool fits(VkExtent2D e, const VkSurfaceCapabilitiesKHR& c) {
    return e.width >= c.minImageExtent.width && e.width <= c.maxImageExtent.width &&
           e.height >= c.minImageExtent.height && e.height <= c.maxImageExtent.height;
}

}  // namespace

bool Swapchain::create(ANativeWindow* window, int swap_interval) {
    window_ = window;
    interval_ = swap_interval;
    lost_ = false;
    wait_ = VK_NULL_HANDLE;
    VkAndroidSurfaceCreateInfoKHR si{};
    si.sType = VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;
    si.window = window;
    VkResult r = vkd.vkCreateAndroidSurfaceKHR(core.instance, &si, nullptr, &surface_);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("vkCreateAndroidSurfaceKHR failed: %d", r);
        surface_ = VK_NULL_HANDLE;
        return false;
    }
    VkBool32 present = VK_FALSE;
    vkd.vkGetPhysicalDeviceSurfaceSupportKHR(core.gpu, core.queue_family, surface_, &present);
    if (!present) {
        ORIONVK_LOGE("queue family %u cannot present to this window", core.queue_family);
        destroy();
        return false;
    }
    VkSurfaceFormatKHR fmts[64];
    std::uint32_t n = 64;
    vkd.vkGetPhysicalDeviceSurfaceFormatsKHR(core.gpu, surface_, &n, fmts);
    format_ = VK_FORMAT_UNDEFINED;
    if (n == 1 && fmts[0].format == VK_FORMAT_UNDEFINED) {
        format_ = VK_FORMAT_R8G8B8A8_UNORM;
    } else {
        for (std::uint32_t i = 0; i < n && format_ == VK_FORMAT_UNDEFINED; ++i)
            if (is_unorm8(fmts[i].format) && fmts[i].colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
                format_ = fmts[i].format;
    }
    if (format_ == VK_FORMAT_UNDEFINED) {
        ORIONVK_LOGE("surface offers neither R8G8B8A8_UNORM nor B8G8R8A8_UNORM (D24)");
        destroy();
        return false;
    }
    VkPresentModeKHR modes[16];
    n = 16;
    vkd.vkGetPhysicalDeviceSurfacePresentModesKHR(core.gpu, surface_, &n, modes);
    has_mailbox_ = has_immediate_ = false;
    for (std::uint32_t i = 0; i < n; ++i) {
        has_mailbox_ |= modes[i] == VK_PRESENT_MODE_MAILBOX_KHR;
        has_immediate_ |= modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR;
    }
    if (!build()) {
        destroy();
        return false;
    }
    return true;
}

// D19: interval 0 -> MAILBOX > IMMEDIATE > FIFO; >= 1 -> FIFO (always supported).
VkPresentModeKHR Swapchain::choose_mode(int interval) const {
    if (interval >= 1) return VK_PRESENT_MODE_FIFO_KHR;
    return has_mailbox_ ? VK_PRESENT_MODE_MAILBOX_KHR
         : has_immediate_ ? VK_PRESENT_MODE_IMMEDIATE_KHR
                          : VK_PRESENT_MODE_FIFO_KHR;
}

bool Swapchain::build() {
    VkSurfaceCapabilitiesKHR caps;
    VkResult r = vkd.vkGetPhysicalDeviceSurfaceCapabilitiesKHR(core.gpu, surface_, &caps);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("surface capabilities failed: %d", r);
        lost_ = true;  // D39
        return false;
    }
    // Extent (D20): logical = window size as the game sees it; physical = rotated for 90/270.
    rot_ = rotation_of(caps.currentTransform);
    const VkExtent2D win{static_cast<std::uint32_t>(ANativeWindow_getWidth(window_)),
                         static_cast<std::uint32_t>(ANativeWindow_getHeight(window_))};
    VkExtent2D phys = swaps_axes(rot_) ? VkExtent2D{win.height, win.width} : win;
    if (!fits(phys, caps)) {
        if (caps.currentExtent.width != UINT32_MAX) phys = caps.currentExtent;
        ORIONVK_LOGW("window %ux%u (transform 0x%x) outside surface limits; using %ux%u", win.width,
                     win.height, caps.currentTransform, phys.width, phys.height);
    }
    if (phys.width == 0 || phys.height == 0) return false;
    phys_ = phys;
    logical_ = swaps_axes(rot_) ? VkExtent2D{phys.height, phys.width} : phys;

    std::uint32_t count = caps.minImageCount < 3 ? 3 : caps.minImageCount;  // D26
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    if (count > kMaxImages) count = kMaxImages;

    VkImageUsageFlags usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                              VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    if ((caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) == 0)
        ORIONVK_LOGW("swapchain images cannot be TRANSFER_SRC: default-framebuffer readback unavailable");
    usage &= caps.supportedUsageFlags | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;

    mode_ = choose_mode(interval_);
    const VkSwapchainKHR old = swapchain_;
    VkSwapchainCreateInfoKHR ci{};
    ci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    ci.surface = surface_;
    ci.minImageCount = count;
    ci.imageFormat = format_;
    ci.imageColorSpace = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    ci.imageExtent = phys_;
    ci.imageArrayLayers = 1;
    ci.imageUsage = usage;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;  // D20
    ci.compositeAlpha = choose_alpha(caps.supportedCompositeAlpha);
    ci.presentMode = mode_;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    r = vkd.vkCreateSwapchainKHR(core.device, &ci, nullptr, &swapchain_);
    if (old) vkd.vkDestroySwapchainKHR(core.device, old, nullptr);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("vkCreateSwapchainKHR failed: %d", r);
        swapchain_ = VK_NULL_HANDLE;
        lost_ = true;  // D39: the swapchain cannot be rebuilt
        return false;
    }

    VkImage imgs[kMaxImages];
    n_images_ = kMaxImages;
    r = vkd.vkGetSwapchainImagesKHR(core.device, swapchain_, &n_images_, imgs);
    if (r != VK_SUCCESS && r != VK_INCOMPLETE) {
        lost_ = true;
        return false;
    }
    for (std::uint32_t i = 0; i < n_images_; ++i) {
        Image& im = images_[i];
        im.image = imgs[i];
        im.layout = VK_IMAGE_LAYOUT_UNDEFINED;
        VkImageViewCreateInfo vi{};
        vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        vi.image = imgs[i];
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format_;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        VkSemaphoreCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkd.vkCreateImageView(core.device, &vi, nullptr, &im.view) != VK_SUCCESS ||
            vkd.vkCreateSemaphore(core.device, &si, nullptr, &im.rendered) != VK_SUCCESS) {
            lost_ = true;
            return false;
        }
    }
    if (!create_depth_target(phys_, depth_)) {
        lost_ = true;
        return false;
    }
    dirty_ = false;
    current_ = kNone;
    ORIONVK_LOGI("swapchain %ux%u (logical %ux%u, rot %d) fmt %d mode %d images %u depth %s", phys_.width,
                 phys_.height, logical_.width, logical_.height, static_cast<int>(rot_) * 90, format_,
                 mode_, n_images_, depth_.lazy ? "lazy" : "device-local");
    return true;
}

void Swapchain::release_images() {
    for (std::uint32_t i = 0; i < n_images_; ++i) {
        if (images_[i].view) vkd.vkDestroyImageView(core.device, images_[i].view, nullptr);
        if (images_[i].rendered) vkd.vkDestroySemaphore(core.device, images_[i].rendered, nullptr);
        images_[i] = Image{};
    }
    n_images_ = 0;
    current_ = kNone;
    wait_ = VK_NULL_HANDLE;
    destroy_depth_target(depth_);
}

void Swapchain::destroy() {
    if (core.device) vkd.vkDeviceWaitIdle(core.device);
    release_images();
    if (swapchain_) vkd.vkDestroySwapchainKHR(core.device, swapchain_, nullptr);
    if (surface_) vkd.vkDestroySurfaceKHR(core.instance, surface_, nullptr);
    swapchain_ = VK_NULL_HANDLE;
    surface_ = VK_NULL_HANDLE;
    window_ = nullptr;
}

void Swapchain::set_swap_interval(int interval) {
    interval_ = interval;
    if (surface_ && choose_mode(interval) != mode_) dirty_ = true;
}

bool Swapchain::acquire(Frame& f) {
    current_ = kNone;
    if (!surface_ || lost_) return false;
    for (int attempt = 0; attempt < 2; ++attempt) {
        if (dirty_ || !swapchain_) {  // slow path: recreate
            vkd.vkDeviceWaitIdle(core.device);
            release_images();
            if (!build()) return false;
        }
        std::uint32_t idx = 0;
        const VkResult r =
            vkd.vkAcquireNextImageKHR(core.device, swapchain_, UINT64_MAX, f.acquired, VK_NULL_HANDLE, &idx);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            if (r == VK_SUBOPTIMAL_KHR) dirty_ = true;  // present this one, rebuild next frame
            current_ = idx;
            wait_ = f.acquired;
            images_[idx].layout = VK_IMAGE_LAYOUT_UNDEFINED;  // previous contents are not preserved
            return true;
        }
        if (r != VK_ERROR_OUT_OF_DATE_KHR) {
            ORIONVK_LOGE("vkAcquireNextImageKHR failed: %d", r);
            lost_ |= r == VK_ERROR_SURFACE_LOST_KHR;  // D39
            return false;
        }
        dirty_ = true;
    }
    return false;
}

VkResult Swapchain::present(FrameRing& ring) {
    Frame& f = ring.current();
    if (current_ == kNone) return ring.submit(take_wait(), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_NULL_HANDLE);
    Image& im = images_[current_];
    if (im.layout != VK_IMAGE_LAYOUT_PRESENT_SRC_KHR) {
        VkImageMemoryBarrier b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        b.srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
        b.dstAccessMask = 0;
        b.oldLayout = im.layout;
        b.newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = im.image;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        vkd.vkCmdPipelineBarrier(f.cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, 0, 0, nullptr, 0, nullptr, 1, &b);
        im.layout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;
    }
    VkResult r = ring.submit(take_wait(), VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, im.rendered);
    if (r != VK_SUCCESS) return r;
    VkPresentInfoKHR pi{};
    pi.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &im.rendered;
    pi.swapchainCount = 1;
    pi.pSwapchains = &swapchain_;
    pi.pImageIndices = &current_;
    r = vkd.vkQueuePresentKHR(core.queue, &pi);
    current_ = kNone;
    if (r == VK_SUBOPTIMAL_KHR || r == VK_ERROR_OUT_OF_DATE_KHR) {
        dirty_ = true;
        return VK_SUCCESS;
    }
    if (r != VK_SUCCESS) ORIONVK_LOGE("vkQueuePresentKHR failed: %d", r);
    lost_ |= r == VK_ERROR_SURFACE_LOST_KHR;  // D39
    return r;
}

}  // namespace orionvk::vk
