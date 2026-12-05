#pragma once
// VMA v3.5.0 (decisions D17/D17a/D17b). Same configuration in every TU that includes it.
// Functions are fetched by VMA itself through the vkGet*ProcAddr pointers we pass (D15).
#include "vk/dispatch.hpp"

#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#define VMA_VULKAN_VERSION 1001000  // Vulkan 1.1: the header has no VK_VERSION_1_2
#include <vk_mem_alloc.h>
