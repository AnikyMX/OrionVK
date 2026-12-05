#include "vk/frame.hpp"

#include <cstdint>

#include "core/log.hpp"
#include "vk/core.hpp"

namespace orionvk::vk {

bool FrameRing::init() {
    for (Frame& f : frames_) {
        VkCommandPoolCreateInfo pi{};
        pi.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
        pi.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
        pi.queueFamilyIndex = core.queue_family;
        VkCommandBufferAllocateInfo ai{};
        ai.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
        ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
        ai.commandBufferCount = 1;
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VkSemaphoreCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkd.vkCreateCommandPool(core.device, &pi, nullptr, &f.pool) != VK_SUCCESS) goto fail;
        ai.commandPool = f.pool;
        if (vkd.vkAllocateCommandBuffers(core.device, &ai, &f.cmd) != VK_SUCCESS) goto fail;
        if (vkd.vkCreateFence(core.device, &fi, nullptr, &f.fence) != VK_SUCCESS) goto fail;
        if (vkd.vkCreateSemaphore(core.device, &si, nullptr, &f.acquired) != VK_SUCCESS) goto fail;
        if (!f.arena.init(kArenaInitialBytes)) goto fail;
    }
    index_ = 0;
    serial_ = 0;
    return true;
fail:
    ORIONVK_LOGE("frame ring init failed");
    destroy();
    return false;
}

void FrameRing::destroy() {
    if (!core.device) return;
    vkd.vkDeviceWaitIdle(core.device);
    for (Frame& f : frames_) {
        f.arena.destroy();
        if (f.acquired) vkd.vkDestroySemaphore(core.device, f.acquired, nullptr);
        if (f.fence) vkd.vkDestroyFence(core.device, f.fence, nullptr);
        if (f.pool) vkd.vkDestroyCommandPool(core.device, f.pool, nullptr);  // frees f.cmd
        f = Frame{};
    }
}

Frame& FrameRing::begin() {
    Frame& f = frames_[index_];
    // A failed submit leaves the fence reset and never signaled: do not wait on it.
    if (f.submitted) vkd.vkWaitForFences(core.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    vkd.vkResetCommandPool(core.device, f.pool, 0);
    f.arena.reset();
    f.serial = ++serial_;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkd.vkBeginCommandBuffer(f.cmd, &bi);
    return f;
}

VkResult FrameRing::submit(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal) {
    Frame& f = frames_[index_];
    vkd.vkEndCommandBuffer(f.cmd);
    // Reset just before the submit that will signal it, so a skipped frame never leaves an
    // unsignaled fence behind for the next begin() to wait on.
    vkd.vkResetFences(core.device, 1, &f.fence);
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = wait ? 1u : 0u;
    si.pWaitSemaphores = &wait;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = 1;
    si.pCommandBuffers = &f.cmd;
    si.signalSemaphoreCount = signal ? 1u : 0u;
    si.pSignalSemaphores = &signal;
    const VkResult r = vkd.vkQueueSubmit(core.queue, 1, &si, f.fence);
    if (r != VK_SUCCESS) ORIONVK_LOGE("vkQueueSubmit failed: %d", r);
    f.submitted = r == VK_SUCCESS;
    index_ = (index_ + 1) % kFramesInFlight;
    return r;
}

}  // namespace orionvk::vk
