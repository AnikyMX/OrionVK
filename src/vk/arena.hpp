#pragma once
// Per-frame streaming arena: one persistently mapped, host-coherent buffer, bump-allocated.
// Hot path = align + compare + add, no locks, no flushes. Overflow (slow path) moves to a chunk
// twice as large; the old chunk is retired and freed at the next reset(), i.e. once the GPU has
// finished the frame that used it. The grown size is kept, so steady state never allocates.
#include <cstdint>

#include "vk/vma.hpp"

namespace orionvk::vk {

struct ArenaAlloc {
    VkBuffer buffer;
    VkDeviceSize offset;
    void* ptr;
};

class FrameArena {
public:
    static constexpr VkBufferUsageFlags kUsage =
        VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT |
        VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT;

    bool init(VkDeviceSize capacity);
    void destroy();
    void reset();  // call only when the GPU is done with this frame

    // align must be a power of two.
    ArenaAlloc alloc(VkDeviceSize size, VkDeviceSize align) {
        const VkDeviceSize off = (head_ + align - 1) & ~(align - 1);
        if (off + size <= cur_.cap) [[likely]] {
            head_ = off + size;
            return {cur_.buf, off, cur_.base + off};
        }
        alloc_slow(size, align);  // result in slow_: no struct returned through the caller's stack
        return slow_;
    }

    VkDeviceSize capacity() const { return cur_.cap; }
    std::uint32_t retired_count() const { return n_retired_; }

private:
    struct Chunk {
        VkBuffer buf;
        VmaAllocation mem;
        std::uint8_t* base;
        VkDeviceSize cap;
    };
    static constexpr std::uint32_t kMaxRetired = 16;

    static bool make_chunk(VkDeviceSize cap, Chunk& out);
    static void free_chunk(Chunk& c);
    void alloc_slow(VkDeviceSize size, VkDeviceSize align);

    Chunk cur_{};
    VkDeviceSize head_ = 0;
    ArenaAlloc slow_{};
    Chunk retired_[kMaxRetired]{};
    std::uint32_t n_retired_ = 0;
};

}  // namespace orionvk::vk
