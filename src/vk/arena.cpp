#include "vk/arena.hpp"

#include <cstdlib>

#include "core/log.hpp"
#include "vk/core.hpp"

namespace orionvk::vk {

bool FrameArena::make_chunk(VkDeviceSize cap, Chunk& out) {
    VkBufferCreateInfo bi{};
    bi.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bi.size = cap;
    bi.usage = kUsage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    VmaAllocationCreateInfo ai{};
    ai.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    ai.usage = VMA_MEMORY_USAGE_AUTO;
    ai.requiredFlags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    VmaAllocationInfo info{};
    const VkResult r = vmaCreateBuffer(core.vma, &bi, &ai, &out.buf, &out.mem, &info);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("arena chunk of %llu bytes failed: %d", static_cast<unsigned long long>(cap), r);
        out = Chunk{};
        return false;
    }
    out.base = static_cast<std::uint8_t*>(info.pMappedData);
    out.cap = cap;
    return true;
}

void FrameArena::free_chunk(Chunk& c) {
    if (c.buf) vmaDestroyBuffer(core.vma, c.buf, c.mem);
    c = Chunk{};
}

bool FrameArena::init(VkDeviceSize capacity) {
    head_ = 0;
    n_retired_ = 0;
    return make_chunk(capacity, cur_);
}

void FrameArena::destroy() {
    reset();
    free_chunk(cur_);
}

void FrameArena::reset() {
    for (std::uint32_t i = 0; i < n_retired_; ++i) free_chunk(retired_[i]);
    n_retired_ = 0;
    head_ = 0;
}

void FrameArena::alloc_slow(VkDeviceSize size, VkDeviceSize align) {
    VkDeviceSize cap = cur_.cap * 2;
    while (cap < size + align) cap *= 2;
    Chunk next;
    if (n_retired_ == kMaxRetired || !make_chunk(cap, next)) {
        ORIONVK_LOGF("frame arena cannot grow to %llu bytes", static_cast<unsigned long long>(cap));
        std::abort();
    }
    ORIONVK_LOGI("frame arena grows %llu -> %llu bytes", static_cast<unsigned long long>(cur_.cap),
                 static_cast<unsigned long long>(cap));
    retired_[n_retired_++] = cur_;
    cur_ = next;
    head_ = 0;
    slow_ = alloc(size, align);  // fits: cap >= size + align
}

}  // namespace orionvk::vk
