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
        ai.commandBufferCount = 2;
        VkFenceCreateInfo fi{};
        fi.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
        fi.flags = VK_FENCE_CREATE_SIGNALED_BIT;
        VkSemaphoreCreateInfo si{};
        si.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
        if (vkd.vkCreateCommandPool(core.device, &pi, nullptr, &f.pool) != VK_SUCCESS) goto fail;
        ai.commandPool = f.pool;
        VkCommandBuffer bufs[2];
        if (vkd.vkAllocateCommandBuffers(core.device, &ai, bufs) != VK_SUCCESS) goto fail;
        f.cmd = bufs[0];
        f.upload = bufs[1];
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
        free_retired(f);
        f.retired.reset();
        f.arena.destroy();
        if (f.acquired) vkd.vkDestroySemaphore(core.device, f.acquired, nullptr);
        if (f.fence) vkd.vkDestroyFence(core.device, f.fence, nullptr);
        if (f.pool) vkd.vkDestroyCommandPool(core.device, f.pool, nullptr);  // frees cmd + upload
        f.pool = VK_NULL_HANDLE;
        f.cmd = f.upload = VK_NULL_HANDLE;
        f.fence = VK_NULL_HANDLE;
        f.acquired = VK_NULL_HANDLE;
        f.upload_open = f.submitted = false;
        f.serial = 0;
    }
}

Frame& FrameRing::begin() {
    Frame& f = frames_[index_];
    // A failed submit leaves the fence reset and never signaled: do not wait on it.
    if (f.submitted) vkd.vkWaitForFences(core.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    vkd.vkResetCommandPool(core.device, f.pool, 0);
    f.arena.reset();
    free_retired(f);
    f.upload_open = false;
    f.serial = ++serial_;
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkd.vkBeginCommandBuffer(f.cmd, &bi);
    return f;
}

void FrameRing::free_retired(Frame& f) {
    for (const Retired& r : f.retired) r.fn(r.a, r.b, r.c);
    f.retired.clear();
}

namespace {
void destroy_buffer(std::uint64_t buffer, std::uint64_t alloc, std::uint64_t) {
    vmaDestroyBuffer(core.vma, bits_handle<VkBuffer>(buffer), bits_handle<VmaAllocation>(alloc));
}
}  // namespace

void FrameRing::retire(VkBuffer buffer, VmaAllocation alloc) {
    defer(destroy_buffer, handle_bits(buffer), handle_bits(alloc));
}

VkCommandBuffer FrameRing::begin_upload(Frame& f) {
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkd.vkBeginCommandBuffer(f.upload, &bi);
    f.upload_open = true;
    return f.upload;
}

VkResult FrameRing::submit(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal) {
    const VkResult r = submit_slot(wait, wait_stage, signal);
    index_ = (index_ + 1) % kFramesInFlight;
    return r;
}

VkResult FrameRing::submit_wait(VkSemaphore wait, VkPipelineStageFlags wait_stage) {
    Frame& f = frames_[index_];
    const VkResult r = submit_slot(wait, wait_stage, VK_NULL_HANDLE);
    if (r == VK_SUCCESS) vkd.vkWaitForFences(core.device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    else vkd.vkDeviceWaitIdle(core.device);
    vkd.vkResetCommandPool(core.device, f.pool, 0);
    VkCommandBufferBeginInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkd.vkBeginCommandBuffer(f.cmd, &bi);
    return r;
}

VkResult FrameRing::submit_slot(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal) {
    Frame& f = frames_[index_];
    VkCommandBuffer cmds[2];
    std::uint32_t n = 0;
    if (f.upload_open) {
        // Copies (D56) must land before any vertex / index fetch later in submission order.
        VkMemoryBarrier mb{};
        mb.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER;
        mb.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        mb.dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_INDEX_READ_BIT;
        vkd.vkCmdPipelineBarrier(f.upload, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_VERTEX_INPUT_BIT, 0, 1,
                                 &mb, 0, nullptr, 0, nullptr);
        vkd.vkEndCommandBuffer(f.upload);
        f.upload_open = false;
        cmds[n++] = f.upload;
    }
    vkd.vkEndCommandBuffer(f.cmd);
    cmds[n++] = f.cmd;
    // Reset just before the submit that will signal it, so a skipped frame never leaves an
    // unsignaled fence behind for the next begin() to wait on.
    vkd.vkResetFences(core.device, 1, &f.fence);
    VkSubmitInfo si{};
    si.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    si.waitSemaphoreCount = wait ? 1u : 0u;
    si.pWaitSemaphores = &wait;
    si.pWaitDstStageMask = &wait_stage;
    si.commandBufferCount = n;
    si.pCommandBuffers = cmds;
    si.signalSemaphoreCount = signal ? 1u : 0u;
    si.pSignalSemaphores = &signal;
    const VkResult r = vkd.vkQueueSubmit(core.queue, 1, &si, f.fence);
    if (r != VK_SUCCESS) ORIONVK_LOGE("vkQueueSubmit failed: %d", r);
    f.submitted = r == VK_SUCCESS;
    return r;
}

}  // namespace orionvk::vk
