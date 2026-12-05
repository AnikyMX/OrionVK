#pragma once
// Frame ring (D16: 2 frames in flight). Each slot owns a transient command pool + one primary
// command buffer, a fence (created signaled), the swapchain-acquire semaphore and a streaming arena.
// begin() waits only for the slot's own fence, i.e. for the frame submitted kFramesInFlight ago.
// S5: each slot also has an upload command buffer (staging copies, D56), begun on first use and
// submitted before the frame's own, and a list of buffers retired while it recorded (D55), freed
// once its fence has signaled (the fence covers every earlier submission too).
#include <cstdint>

#include "core/podvec.hpp"
#include "vk/arena.hpp"

namespace orionvk::vk {

inline constexpr std::uint32_t kFramesInFlight = 2;          // D16
inline constexpr VkDeviceSize kArenaInitialBytes = 4u << 20;  // per frame; grows on demand

// A Vulkan object freed once the GPU is done with the frame that retired it (D55; S7 images, views,
// framebuffers, descriptor sets, staging buffers). fn(a, b, c) frees it.
struct Retired {
    void (*fn)(std::uint64_t a, std::uint64_t b, std::uint64_t c);
    std::uint64_t a, b, c;
};

template <class T>
std::uint64_t handle_bits(T h) {
    return reinterpret_cast<std::uint64_t>(h);  // non-dispatchable handles are pointers on 64-bit targets
}
template <class T>
T bits_handle(std::uint64_t v) {
    return reinterpret_cast<T>(v);
}

struct Frame {
    VkCommandPool pool;
    VkCommandBuffer cmd;
    VkCommandBuffer upload;  // transfer work submitted ahead of cmd (D56)
    bool upload_open;
    VkFence fence;          // signaled when the GPU finished this slot's last submission
    VkSemaphore acquired;   // signaled by vkAcquireNextImageKHR for this slot
    FrameArena arena;
    std::uint64_t serial;   // 1-based count of begin() calls that used this slot
    bool submitted;         // the last submit succeeded, so the fence will signal
    PodVec<Retired> retired;  // freed at the next begin() of this slot (D55)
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
    // The current slot's upload command buffer, begun on first use (D56). Its end carries a barrier
    // from transfer writes to vertex-input reads.
    VkCommandBuffer upload_cmd() {
        Frame& f = frames_[index_];
        return f.upload_open ? f.upload : begin_upload(f);
    }
    // Free `buffer` once the GPU is done with every frame recorded so far (D55).
    void retire(VkBuffer buffer, VmaAllocation alloc);
    // Same for any object: fn(a, b, c) runs once the frames recorded so far have retired.
    void defer(void (*fn)(std::uint64_t, std::uint64_t, std::uint64_t), std::uint64_t a, std::uint64_t b = 0,
               std::uint64_t c = 0) {
        frames_[index_].retired.push_back({fn, a, b, c});
    }
    // D76: submit what the current slot recorded so far (upload + frame command buffers), wait for it, then
    // begin the slot's frame command buffer again; the frame continues (arena, retire list, serial kept).
    VkResult submit_wait(VkSemaphore wait, VkPipelineStageFlags wait_stage);
    std::uint64_t serial() const { return serial_; }
    std::uint32_t index() const { return index_; }  // slot of the frame being recorded

private:
    static VkCommandBuffer begin_upload(Frame& f);
    VkResult submit_slot(VkSemaphore wait, VkPipelineStageFlags wait_stage, VkSemaphore signal);
    static void free_retired(Frame& f);

    Frame frames_[kFramesInFlight]{};
    std::uint32_t index_ = 0;
    std::uint64_t serial_ = 0;
};

}  // namespace orionvk::vk
