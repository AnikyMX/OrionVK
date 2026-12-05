#pragma once
// Frame ring (D16: 2 frames in flight). Each slot owns a transient command pool + one primary
// command buffer, a fence (created signaled), the swapchain-acquire semaphore and a streaming arena.
// begin() waits only for the slot's own fence, i.e. for the frame submitted kFramesInFlight ago.
#include <cstdint>

#include "vk/arena.hpp"

namespace orionvk::vk {

inline constexpr std::uint32_t kFramesInFlight = 2;          // D16
inline constexpr VkDeviceSize kArenaInitialBytes = 4u << 20;  // per frame; grows on demand

struct Frame {
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkFence fence;          // signaled when the GPU finished this slot's last submission
    VkSemaphore acquired;   // signaled by vkAcquireNextImageKHR for this slot
    FrameArena arena;
    std::uint64_t serial;   // 1-based count of begin() calls that used this slot
    bool submitted;         // the last submit succeeded, so the fence will signal
};

class FrameRing {
public:
    bool init();
    void destroy();

    Frame& begin();  // wait + reset slot, begin its command buffer (ONE_TIME_SUBMIT)
    // End + submit the current slot's command buffer, then advance to the next slot.
    // wait may be VK_NULL_HANDLE; signal may be VK_NULL_HANDLE.
    VkResult submit(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal);

    Frame& current() { return frames_[index_]; }
    std::uint64_t serial() const { return serial_; }

private:
    Frame frames_[kFramesInFlight]{};
    std::uint32_t index_ = 0;
    std::uint64_t serial_ = 0;
};

}  // namespace orionvk::vk
