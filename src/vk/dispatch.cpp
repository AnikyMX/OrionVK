#include "vk/dispatch.hpp"

#include <dlfcn.h>

#include "core/log.hpp"

#ifndef ORIONVK_VULKAN_LIB
#error "ORIONVK_VULKAN_LIB must name the Vulkan loader (set by CMakeLists.txt)"
#endif

namespace orionvk::vk {

Dispatch vkd{};

namespace {
void* g_lib = nullptr;
}

bool load_global() {
    if (vkd.vkGetInstanceProcAddr) return true;
    g_lib = dlopen(ORIONVK_VULKAN_LIB, RTLD_NOW | RTLD_LOCAL);
    if (!g_lib) {
        ORIONVK_LOGE("dlopen(%s) failed: %s", ORIONVK_VULKAN_LIB, dlerror());
        return false;
    }
    vkd.vkGetInstanceProcAddr =
        reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(g_lib, "vkGetInstanceProcAddr"));
    if (!vkd.vkGetInstanceProcAddr) {
        ORIONVK_LOGE("vkGetInstanceProcAddr not exported by %s", ORIONVK_VULKAN_LIB);
        unload();
        return false;
    }
#define ORIONVK_X(n) vkd.n = reinterpret_cast<PFN_##n>(vkd.vkGetInstanceProcAddr(VK_NULL_HANDLE, #n));
    ORIONVK_VK_GLOBAL(ORIONVK_X)
#undef ORIONVK_X
    return true;
}

void load_instance(VkInstance instance) {
#define ORIONVK_X(n) vkd.n = reinterpret_cast<PFN_##n>(vkd.vkGetInstanceProcAddr(instance, #n));
    ORIONVK_VK_INSTANCE(ORIONVK_X)
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    ORIONVK_VK_ANDROID_INSTANCE(ORIONVK_X)
#endif
#undef ORIONVK_X
}

void load_device(VkDevice device) {
#define ORIONVK_X(n) vkd.n = reinterpret_cast<PFN_##n>(vkd.vkGetDeviceProcAddr(device, #n));
    ORIONVK_VK_DEVICE(ORIONVK_X)
#undef ORIONVK_X
}

void unload() {
    vkd = Dispatch{};
    if (g_lib) dlclose(g_lib);
    g_lib = nullptr;
}

}  // namespace orionvk::vk
