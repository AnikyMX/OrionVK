#pragma once
// Static GPU buffers written once from the CPU (VBO storage, display-list vertex data, the shared quad
// index buffer). D56: device-local + host-visible mapped memory when the device has it (written in
// place), else device-local filled from a staging range of the frame arena through the frame's upload
// command buffer. D55: a replaced buffer goes through FrameRing::retire.
#include <cstdint>

#include "vk/frame.hpp"

namespace orionvk::vk {

struct StaticBuffer {
    VkBuffer buffer;
    VmaAllocation alloc;
    VkDeviceSize size;
};

// Pending write into a StaticBuffer being created: write `size` bytes at ptr, then static_end().
struct StaticWrite {
    void* ptr;
    VkBuffer staging;          // VK_NULL_HANDLE when ptr is the buffer's own mapping
    VkDeviceSize staging_offset;
    bool flush;                // mapped but not HOST_COHERENT
};

// Creates `out` (size > 0) with usage | TRANSFER_DST and returns where to write its contents.
// ptr == nullptr: allocation failed (logged; out is empty).
StaticWrite static_begin(FrameRing& ring, VkDeviceSize size, VkBufferUsageFlags usage, StaticBuffer& out);
void static_end(FrameRing& ring, const StaticBuffer& b, const StaticWrite& w);
// Frees now (caller guarantees the GPU no longer uses it, e.g. after vkDeviceWaitIdle).
void static_destroy(StaticBuffer& b);

// Test hook: when true, static_begin ignores host-visible memory and always stages (D56 fallback).
extern bool force_staging;

}  // namespace orionvk::vk
