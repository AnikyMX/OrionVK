#include "vk/upload.hpp"

#include "core/log.hpp"
#include "vk/core.hpp"

namespace orionvk::vk {

bool force_staging = false;

StaticWrite static_begin(FrameRing& ring, VkDeviceSize size, VkBufferUsageFlags usage, StaticBuffer& out) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = size;
    // TRANSFER_SRC: lets the host tests read contents back (no cost on the draw path).
    bi.usage = usage | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo ai{};
    ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (!force_staging) {
        // D56: VMA picks device-local + host-visible when it exists, else plain device-local.
        ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT |
                   VMA_ALLOCATION_CREATE_HOST_ACCESS_ALLOW_TRANSFER_INSTEAD_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    }
    VmaAllocationInfo info{};
    out = StaticBuffer{};
    const VkResult r = vmaCreateBuffer(core.vma, &bi, &ai, &out.buffer, &out.alloc, &info);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("static buffer of %llu bytes failed: %d", static_cast<unsigned long long>(size), r);
        out = StaticBuffer{};
        return StaticWrite{};
    }
    out.size = size;
    VkMemoryPropertyFlags props = 0;
    vmaGetAllocationMemoryProperties(core.vma, out.alloc, &props);
    if (!force_staging && (props & VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT) && info.pMappedData) {
        return {info.pMappedData, VK_NULL_HANDLE, 0, (props & VK_MEMORY_PROPERTY_HOST_COHERENT_BIT) == 0};
    }
    const ArenaAlloc st = ring.current().arena.alloc(size, 16);
    return {st.ptr, st.buffer, st.offset, false};
}

void static_end(FrameRing& ring, const StaticBuffer& b, const StaticWrite& w) {
    if (!w.staging) {
        if (w.flush) vmaFlushAllocation(core.vma, b.alloc, 0, VK_WHOLE_SIZE);
        return;
    }
    VkBufferCopy region{w.staging_offset, 0, b.size};
    vkd.vkCmdCopyBuffer(ring.upload_cmd(), w.staging, b.buffer, 1, &region);
}

void static_destroy(StaticBuffer& b) {
    if (b.buffer) vmaDestroyBuffer(core.vma, b.buffer, b.alloc);
    b = StaticBuffer{};
}

}  // namespace orionvk::vk
