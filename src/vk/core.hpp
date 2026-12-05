#pragma once
// Process-wide Vulkan core: instance, one physical device, one graphics queue, VMA allocator.
// Shared by every EGL context (contexts share objects through share_list). Single GL thread (D22).
#include <cstdint>

#include "vk/vma.hpp"

namespace orionvk::vk {

// Optional device features (D25): enabled when the GPU supports them, never required.
struct OptionalFeatures {
    bool wide_lines;           // glLineWidth != 1
    bool fill_mode_non_solid;  // glPolygonMode GL_LINE / GL_POINT
    bool logic_op;             // glLogicOp
};

struct Core {
    VkInstance instance;
    VkPhysicalDevice gpu;
    VkDevice device;
    VkQueue queue;  // graphics (+ present, checked per surface)
    std::uint32_t queue_family;
    VmaAllocator vma;
    VkPhysicalDeviceProperties props;
    OptionalFeatures features;
    VkFormat depth_format;  // default-framebuffer depth (D23)
    bool lazy_memory;       // a LAZILY_ALLOCATED memory type exists (D28)
    bool has_swapchain;     // VK_KHR_swapchain enabled (always on Android)
#if ORIONVK_VK_DEBUG
    VkDebugUtilsMessengerEXT messenger;
    std::uint32_t validation_errors;  // counted by the debug messenger (D18)
#endif
};

extern Core core;

bool core_init();      // idempotent; false (and logged) if no usable Vulkan 1.1 device
void core_shutdown();  // waits idle, destroys everything, unloads libvulkan

// Default-framebuffer depth target: transient, lazily allocated when possible (D23, D28).
struct DepthTarget {
    VkImage image;
    VmaAllocation alloc;
    VkImageView view;
    bool lazy;  // true if the memory is LAZILY_ALLOCATED
};
bool create_depth_target(VkExtent2D extent, DepthTarget& out);
void destroy_depth_target(DepthTarget& t);

}  // namespace orionvk::vk
