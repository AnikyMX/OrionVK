#include "vk/core.hpp"

#include <cstring>

#include "core/log.hpp"

namespace orionvk::vk {

Core core{};

namespace {

constexpr std::uint32_t kMaxProps = 256;

[[maybe_unused]] bool instance_ext_available(const char* name) {
    VkExtensionProperties props[kMaxProps];
    std::uint32_t n = kMaxProps;
    if (vkd.vkEnumerateInstanceExtensionProperties(nullptr, &n, props) < 0) return false;
    for (std::uint32_t i = 0; i < n; ++i)
        if (std::strcmp(props[i].extensionName, name) == 0) return true;
    return false;
}

[[maybe_unused]] bool device_ext_available(VkPhysicalDevice gpu, const char* name) {
    VkExtensionProperties props[kMaxProps];
    std::uint32_t n = kMaxProps;
    if (vkd.vkEnumerateDeviceExtensionProperties(gpu, nullptr, &n, props) < 0) return false;
    for (std::uint32_t i = 0; i < n; ++i)
        if (std::strcmp(props[i].extensionName, name) == 0) return true;
    return false;
}

#if ORIONVK_VK_DEBUG
constexpr const char* kValidationLayer = "VK_LAYER_KHRONOS_validation";

bool layer_available(const char* name) {
    VkLayerProperties props[64];
    std::uint32_t n = 64;
    if (vkd.vkEnumerateInstanceLayerProperties(&n, props) < 0) return false;
    for (std::uint32_t i = 0; i < n; ++i)
        if (std::strcmp(props[i].layerName, name) == 0) return true;
    return false;
}

VKAPI_ATTR VkBool32 VKAPI_CALL debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                              VkDebugUtilsMessageTypeFlagsEXT,
                                              const VkDebugUtilsMessengerCallbackDataEXT* data, void*) {
    if (severity & VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT) {
        ++core.validation_errors;
        ORIONVK_LOGE("vk: %s", data->pMessage);
    } else {
        ORIONVK_LOGW("vk: %s", data->pMessage);
    }
    return VK_FALSE;
}
#endif

bool create_instance() {
    std::uint32_t version = 0;
    if (!vkd.vkEnumerateInstanceVersion || vkd.vkEnumerateInstanceVersion(&version) != VK_SUCCESS ||
        version < VK_API_VERSION_1_1) {
        ORIONVK_LOGE("Vulkan 1.1 instance not available (loader version 0x%x)", version);
        return false;
    }
    const char* exts[4];
    std::uint32_t n_ext = 0;
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    exts[n_ext++] = VK_KHR_SURFACE_EXTENSION_NAME;
    exts[n_ext++] = VK_KHR_ANDROID_SURFACE_EXTENSION_NAME;
    for (std::uint32_t i = 0; i < n_ext; ++i)
        if (!instance_ext_available(exts[i])) {
            ORIONVK_LOGE("instance extension %s missing", exts[i]);
            return false;
        }
#endif
    const char* layers[1];
    std::uint32_t n_layer = 0;
#if ORIONVK_VK_DEBUG
    const bool debug_utils = instance_ext_available(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
    if (debug_utils) exts[n_ext++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    if (layer_available(kValidationLayer)) layers[n_layer++] = kValidationLayer;
    ORIONVK_LOGI("debug: validation layer %s, debug_utils %s", n_layer ? "on" : "absent",
                 debug_utils ? "on" : "absent");
#endif
    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "Minecraft";
    app.pEngineName = "OrionVK";
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ci.pApplicationInfo = &app;
    ci.enabledLayerCount = n_layer;
    ci.ppEnabledLayerNames = layers;
    ci.enabledExtensionCount = n_ext;
    ci.ppEnabledExtensionNames = exts;
    VkResult r = vkd.vkCreateInstance(&ci, nullptr, &core.instance);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("vkCreateInstance failed: %d", r);
        return false;
    }
    load_instance(core.instance);
#if ORIONVK_VK_DEBUG
    if (debug_utils && vkd.vkCreateDebugUtilsMessengerEXT) {
        VkDebugUtilsMessengerCreateInfoEXT mi{};
        mi.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                             VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                         VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        mi.pfnUserCallback = debug_callback;
        vkd.vkCreateDebugUtilsMessengerEXT(core.instance, &mi, nullptr, &core.messenger);
    }
#endif
    return true;
}

// First physical device with apiVersion >= 1.1 and a GRAPHICS queue family.
bool pick_gpu() {
    VkPhysicalDevice gpus[16];
    std::uint32_t n = 16;
    if (vkd.vkEnumeratePhysicalDevices(core.instance, &n, gpus) < 0 || n == 0) {
        ORIONVK_LOGE("no Vulkan physical device");
        return false;
    }
    for (std::uint32_t g = 0; g < n; ++g) {
        VkPhysicalDeviceProperties p;
        vkd.vkGetPhysicalDeviceProperties(gpus[g], &p);
        if (p.apiVersion < VK_API_VERSION_1_1) continue;
        VkQueueFamilyProperties qf[32];
        std::uint32_t nq = 32;
        vkd.vkGetPhysicalDeviceQueueFamilyProperties(gpus[g], &nq, qf);
        for (std::uint32_t q = 0; q < nq; ++q) {
            if (qf[q].queueCount && (qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT)) {
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
                if (!device_ext_available(gpus[g], VK_KHR_SWAPCHAIN_EXTENSION_NAME)) break;
#endif
                core.gpu = gpus[g];
                core.queue_family = q;
                core.props = p;
                ORIONVK_LOGI("GPU: %s (Vulkan %u.%u.%u, driver 0x%x, queue family %u)", p.deviceName,
                             VK_VERSION_MAJOR(p.apiVersion), VK_VERSION_MINOR(p.apiVersion),
                             VK_VERSION_PATCH(p.apiVersion), p.driverVersion, q);
                return true;
            }
        }
    }
    ORIONVK_LOGE("no Vulkan 1.1 device with a graphics queue%s",
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
                 " and VK_KHR_swapchain"
#else
                 ""
#endif
    );
    return false;
}

bool create_device() {
    VkPhysicalDeviceFeatures avail;
    vkd.vkGetPhysicalDeviceFeatures(core.gpu, &avail);
    VkPhysicalDeviceFeatures en{};
    en.wideLines = avail.wideLines;
    en.fillModeNonSolid = avail.fillModeNonSolid;
    en.logicOp = avail.logicOp;
    core.features = {en.wideLines == VK_TRUE, en.fillModeNonSolid == VK_TRUE, en.logicOp == VK_TRUE};
    ORIONVK_LOGI("features: wideLines=%d fillModeNonSolid=%d logicOp=%d", core.features.wide_lines,
                 core.features.fill_mode_non_solid, core.features.logic_op);

    const char* exts[2];
    std::uint32_t n_ext = 0;
#if defined(VK_USE_PLATFORM_ANDROID_KHR)
    // Requires VK_KHR_surface, which only the Android instance enables (pick_gpu checked support).
    core.has_swapchain = true;
    exts[n_ext++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
#else
    core.has_swapchain = false;  // headless host build
#endif

    const float prio = 1.0f;
    VkDeviceQueueCreateInfo qi{};
    qi.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qi.queueFamilyIndex = core.queue_family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    VkDeviceCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    ci.queueCreateInfoCount = 1;
    ci.pQueueCreateInfos = &qi;
    ci.enabledExtensionCount = n_ext;
    ci.ppEnabledExtensionNames = exts;
    ci.pEnabledFeatures = &en;
    VkResult r = vkd.vkCreateDevice(core.gpu, &ci, nullptr, &core.device);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("vkCreateDevice failed: %d", r);
        return false;
    }
    load_device(core.device);
    vkd.vkGetDeviceQueue(core.device, core.queue_family, 0, &core.queue);
    return true;
}

bool create_allocator() {
    VmaVulkanFunctions fn{};
    fn.vkGetInstanceProcAddr = vkd.vkGetInstanceProcAddr;
    fn.vkGetDeviceProcAddr = vkd.vkGetDeviceProcAddr;
    VmaAllocatorCreateInfo ci{};
    ci.flags = VMA_ALLOCATOR_CREATE_EXTERNALLY_SYNCHRONIZED_BIT;  // single GL thread (D22): no locks
    ci.physicalDevice = core.gpu;
    ci.device = core.device;
    ci.pVulkanFunctions = &fn;
    ci.instance = core.instance;
    ci.vulkanApiVersion = VK_API_VERSION_1_1;
    VkResult r = vmaCreateAllocator(&ci, &core.vma);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("vmaCreateAllocator failed: %d", r);
        return false;
    }
    return true;
}

// D23: X8_D24_UNORM_PACK32 > D32_SFLOAT, as an optimal-tiling depth attachment.
// D28: note whether a LAZILY_ALLOCATED memory type exists.
bool pick_formats() {
    const VkFormat candidates[] = {VK_FORMAT_X8_D24_UNORM_PACK32, VK_FORMAT_D32_SFLOAT};
    core.depth_format = VK_FORMAT_UNDEFINED;
    for (VkFormat f : candidates) {
        VkFormatProperties fp;
        vkd.vkGetPhysicalDeviceFormatProperties(core.gpu, f, &fp);
        if (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_DEPTH_STENCIL_ATTACHMENT_BIT) {
            core.depth_format = f;
            break;
        }
    }
    if (core.depth_format == VK_FORMAT_UNDEFINED) {
        ORIONVK_LOGE("neither X8_D24_UNORM_PACK32 nor D32_SFLOAT is a depth attachment format");
        return false;
    }
    VkPhysicalDeviceMemoryProperties mp;
    vkd.vkGetPhysicalDeviceMemoryProperties(core.gpu, &mp);
    core.lazy_memory = false;
    for (std::uint32_t i = 0; i < mp.memoryTypeCount; ++i)
        if (mp.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_LAZILY_ALLOCATED_BIT) core.lazy_memory = true;
    ORIONVK_LOGI("depth format %d, lazily-allocated memory %s", core.depth_format,
                 core.lazy_memory ? "yes" : "no");
    return true;
}

}  // namespace

bool core_init() {
    if (core.device) return true;
    if (!load_global()) return false;
    if (create_instance() && pick_gpu() && create_device() && create_allocator() && pick_formats())
        return true;
    core_shutdown();
    return false;
}

void core_shutdown() {
    if (core.device) vkd.vkDeviceWaitIdle(core.device);
    if (core.vma) vmaDestroyAllocator(core.vma);
    if (core.device) vkd.vkDestroyDevice(core.device, nullptr);
#if ORIONVK_VK_DEBUG
    if (core.messenger) vkd.vkDestroyDebugUtilsMessengerEXT(core.instance, core.messenger, nullptr);
#endif
    if (core.instance) vkd.vkDestroyInstance(core.instance, nullptr);
#if ORIONVK_VK_DEBUG
    const std::uint32_t errors = core.validation_errors;
    core = Core{};
    core.validation_errors = errors;  // kept for the host test's final check
#else
    core = Core{};
#endif
    unload();
}

bool create_depth_target(VkExtent2D extent, DepthTarget& out) {
    out = DepthTarget{};
    VkImageCreateInfo ii{};
    ii.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ii.imageType = VK_IMAGE_TYPE_2D;
    ii.format = core.depth_format;
    ii.extent = {extent.width, extent.height, 1};
    ii.mipLevels = 1;
    ii.arrayLayers = 1;
    ii.samples = VK_SAMPLE_COUNT_1_BIT;
    ii.tiling = VK_IMAGE_TILING_OPTIMAL;
    ii.usage = VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSIENT_ATTACHMENT_BIT;
    ii.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ii.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    VmaAllocationCreateInfo ai{};
    ai.usage = core.lazy_memory ? VMA_MEMORY_USAGE_GPU_LAZILY_ALLOCATED : VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    VkResult r = vmaCreateImage(core.vma, &ii, &ai, &out.image, &out.alloc, nullptr);
    if (r != VK_SUCCESS && core.lazy_memory) {
        ORIONVK_LOGW("lazily-allocated depth failed (%d), using device-local memory", r);
        ai.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        r = vmaCreateImage(core.vma, &ii, &ai, &out.image, &out.alloc, nullptr);
    } else {
        out.lazy = core.lazy_memory;
    }
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("depth image %ux%u failed: %d", extent.width, extent.height, r);
        out = DepthTarget{};
        return false;
    }
    VkImageViewCreateInfo vi{};
    vi.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    vi.image = out.image;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = core.depth_format;
    vi.subresourceRange = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1};
    r = vkd.vkCreateImageView(core.device, &vi, nullptr, &out.view);
    if (r != VK_SUCCESS) {
        ORIONVK_LOGE("depth view failed: %d", r);
        destroy_depth_target(out);
        return false;
    }
    return true;
}

void destroy_depth_target(DepthTarget& t) {
    if (t.view) vkd.vkDestroyImageView(core.device, t.view, nullptr);
    if (t.image) vmaDestroyImage(core.vma, t.image, t.alloc);
    t = DepthTarget{};
}

}  // namespace orionvk::vk
