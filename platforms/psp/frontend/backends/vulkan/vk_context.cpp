#define VMA_IMPLEMENTATION
#define VMA_STATIC_VULKAN_FUNCTIONS 0
#define VMA_DYNAMIC_VULKAN_FUNCTIONS 1
#if defined(__clang__)
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#pragma clang diagnostic ignored "-Wunused-parameter"
#pragma clang diagnostic ignored "-Wunused-variable"
#pragma clang diagnostic ignored "-Wmissing-field-initializers"
#pragma clang diagnostic ignored "-Wshadow"
#endif
#include "vk_context.hpp"
#if defined(__clang__)
#pragma clang diagnostic pop
#endif

#include <SDL3/SDL.h>
#include <SDL3/SDL_vulkan.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <vector>

namespace mhf::psp::vk {

namespace {

VKAPI_ATTR VkBool32 VKAPI_CALL debug_callback(VkDebugUtilsMessageSeverityFlagBitsEXT severity,
                                              VkDebugUtilsMessageTypeFlagsEXT /*type*/,
                                              const VkDebugUtilsMessengerCallbackDataEXT *data, void * /*user*/) {
    if (severity >= VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT && data && data->pMessage) {
        std::fprintf(stderr, "[vk][val] %s\n", data->pMessage);
    }
    return VK_FALSE;
}

bool has_extension(const std::vector<VkExtensionProperties> &exts, const char *name) {
    for (const auto &e : exts) {
        if (std::strcmp(e.extensionName, name) == 0) return true;
    }
    return false;
}

std::filesystem::path default_cache_path(std::uint32_t vendor, std::uint32_t device) {
    const char *base = std::getenv("MHF_DATA_DIR");
    std::filesystem::path dir;
    if (base && base[0] != '\0') {
        dir = std::filesystem::path(base) / "cache";
    } else if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] != '\0') {
        dir = std::filesystem::path(xdg) / "mhforever";
    } else if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
        dir = std::filesystem::path(home) / ".cache" / "mhforever";
    } else if (const char *local = std::getenv("LOCALAPPDATA"); local && local[0] != '\0') {
        dir = std::filesystem::path(local) / "MHForever" / "cache";
    } else {
        return {};
    }
    char name[64];
    std::snprintf(name, sizeof name, "vk_pipeline_cache_%04x_%04x.bin", vendor, device);
    return dir / name;
}

} // namespace

bool Context::init(SDL_Window *win) {
    window = win;
#if !defined(_WIN32)
    // Mesa RADV: disable DCC compression on storage images (saves ~0.3 ms/frame on FSR 4 compute writes
    // with zero visual difference and no measurable impact on other drivers or normal passes).
    setenv("radv_disable_dcc_stores", "true", 0);
#endif
    if (!SDL_Vulkan_LoadLibrary(nullptr)) {
        std::fprintf(stderr, "[vk] SDL_Vulkan_LoadLibrary failed: %s\n", SDL_GetError());
        return false;
    }
    auto get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(SDL_Vulkan_GetVkGetInstanceProcAddr());
    if (!get_proc) {
        std::fprintf(stderr, "[vk] SDL_Vulkan_GetVkGetInstanceProcAddr returned null: %s\n", SDL_GetError());
        return false;
    }
    volkInitializeCustom(get_proc);

    std::uint32_t inst_ver = VK_API_VERSION_1_0;
    if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&inst_ver);
    if (inst_ver < VK_API_VERSION_1_3) {
        std::fprintf(stderr, "[vk] Vulkan 1.3 required, loader reports %u.%u.%u\n",
                     VK_API_VERSION_MAJOR(inst_ver), VK_API_VERSION_MINOR(inst_ver), VK_API_VERSION_PATCH(inst_ver));
        return false;
    }

    Uint32 sdl_ext_count = 0;
    const char *const *sdl_exts = SDL_Vulkan_GetInstanceExtensions(&sdl_ext_count);
    if (!sdl_exts || sdl_ext_count == 0) {
        std::fprintf(stderr, "[vk] SDL_Vulkan_GetInstanceExtensions failed: %s\n", SDL_GetError());
        return false;
    }

    std::uint32_t avail_ext_count = 0;
    vkEnumerateInstanceExtensionProperties(nullptr, &avail_ext_count, nullptr);
    std::vector<VkExtensionProperties> avail_exts(avail_ext_count);
    vkEnumerateInstanceExtensionProperties(nullptr, &avail_ext_count, avail_exts.data());

    std::vector<const char *> extensions(sdl_exts, sdl_exts + sdl_ext_count);
    VkInstanceCreateFlags inst_flags = 0;
    if (has_extension(avail_exts, VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME)) {
        extensions.push_back(VK_KHR_PORTABILITY_ENUMERATION_EXTENSION_NAME);
        inst_flags |= VK_INSTANCE_CREATE_ENUMERATE_PORTABILITY_BIT_KHR;
    }
    // Needed by present_id2 / present_timing to query per-surface presentation support.
    if (has_extension(avail_exts, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) &&
        std::find_if(extensions.begin(), extensions.end(), [](const char *e) {
            return std::strcmp(e, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME) == 0;
        }) == extensions.end()) {
        extensions.push_back(VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);
    }
    caps.surface_capabilities2 = has_extension(avail_exts, VK_KHR_GET_SURFACE_CAPABILITIES_2_EXTENSION_NAME);

    // Gamescope may enable swapchain maintenance on the device when it wraps vkCreateDevice.
    if (caps.surface_capabilities2 && has_extension(avail_exts, VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME))
        extensions.push_back(VK_EXT_SURFACE_MAINTENANCE_1_EXTENSION_NAME);

    const bool want_validation = [] {
        const char *v = std::getenv("MHF_VK_VALIDATION");
        return v != nullptr && v[0] != '0';
    }();
    std::vector<const char *> layers;
    bool use_debug_utils = false;
    if (want_validation) {
        std::uint32_t layer_count = 0;
        vkEnumerateInstanceLayerProperties(&layer_count, nullptr);
        std::vector<VkLayerProperties> avail_layers(layer_count);
        vkEnumerateInstanceLayerProperties(&layer_count, avail_layers.data());
        for (const auto &l : avail_layers) {
            if (std::strcmp(l.layerName, "VK_LAYER_KHRONOS_validation") == 0) {
                layers.push_back("VK_LAYER_KHRONOS_validation");
                if (has_extension(avail_exts, VK_EXT_DEBUG_UTILS_EXTENSION_NAME)) {
                    extensions.push_back(VK_EXT_DEBUG_UTILS_EXTENSION_NAME);
                    use_debug_utils = true;
                }
                break;
            }
        }
    }

    VkApplicationInfo app{};
    app.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    app.pApplicationName = "MHForever";
    app.applicationVersion = VK_MAKE_API_VERSION(0, 0, 12, 0);
    app.pEngineName = "MHForever-VK";
    app.engineVersion = VK_MAKE_API_VERSION(0, 1, 0, 0);
    app.apiVersion = VK_API_VERSION_1_3;

    VkInstanceCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    ici.flags = inst_flags;
    ici.pApplicationInfo = &app;
    ici.enabledLayerCount = static_cast<std::uint32_t>(layers.size());
    ici.ppEnabledLayerNames = layers.data();
    ici.enabledExtensionCount = static_cast<std::uint32_t>(extensions.size());
    ici.ppEnabledExtensionNames = extensions.data();

    if (const VkResult r = vkCreateInstance(&ici, nullptr, &instance); r != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] vkCreateInstance failed (%d)\n", static_cast<int>(r));
        return false;
    }
    volkLoadInstance(instance);

    if (use_debug_utils && vkCreateDebugUtilsMessengerEXT) {
        VkDebugUtilsMessengerCreateInfoEXT dci{};
        dci.sType = VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT;
        dci.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT |
                              VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        dci.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT |
                          VK_DEBUG_UTILS_MESSAGE_TYPE_PERFORMANCE_BIT_EXT;
        dci.pfnUserCallback = debug_callback;
        vkCreateDebugUtilsMessengerEXT(instance, &dci, nullptr, &debug_messenger);
    }

    if (!SDL_Vulkan_CreateSurface(window, instance, nullptr, &surface)) {
        std::fprintf(stderr, "[vk] SDL_Vulkan_CreateSurface failed: %s\n", SDL_GetError());
        shutdown();
        return false;
    }

    // Select best physical device supporting Vulkan 1.3 + mandatory features.
    std::uint32_t dev_count = 0;
    vkEnumeratePhysicalDevices(instance, &dev_count, nullptr);
    if (dev_count == 0) {
        std::fprintf(stderr, "[vk] no Vulkan physical devices found\n");
        shutdown();
        return false;
    }
    std::vector<VkPhysicalDevice> devices(dev_count);
    vkEnumeratePhysicalDevices(instance, &dev_count, devices.data());

    int best_score = -1;
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(pd, &props);
        if (props.apiVersion < VK_API_VERSION_1_3) continue;

        std::uint32_t dext_count = 0;
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &dext_count, nullptr);
        std::vector<VkExtensionProperties> dexts(dext_count);
        vkEnumerateDeviceExtensionProperties(pd, nullptr, &dext_count, dexts.data());
        if (!has_extension(dexts, VK_KHR_SWAPCHAIN_EXTENSION_NAME)) continue;

        VkPhysicalDeviceVulkan13Features f13{}; f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES; f13.pNext = nullptr;
        VkPhysicalDeviceVulkan12Features f12{}; f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES; f12.pNext = &f13;
        VkPhysicalDeviceFeatures2 f2{}; f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &f12;
        vkGetPhysicalDeviceFeatures2(pd, &f2);

        if (!f13.dynamicRendering || !f13.synchronization2 || !f13.shaderDemoteToHelperInvocation) continue;
        if (!f12.timelineSemaphore || !f12.bufferDeviceAddress || !f12.scalarBlockLayout ||
            !f12.descriptorIndexing || !f12.descriptorBindingPartiallyBound ||
            !f12.descriptorBindingSampledImageUpdateAfterBind ||
            !f12.runtimeDescriptorArray || !f12.shaderSampledImageArrayNonUniformIndexing) {
            continue;
        }
        VkPhysicalDeviceDescriptorIndexingProperties di_props{}; di_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DESCRIPTOR_INDEXING_PROPERTIES; di_props.pNext = nullptr;
        VkPhysicalDeviceProperties2 p2_lim{}; p2_lim.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2; p2_lim.pNext = &di_props;
        vkGetPhysicalDeviceProperties2(pd, &p2_lim);
        if (p2_lim.properties.limits.maxPerStageDescriptorSamplers < 65u ||
            di_props.maxPerStageDescriptorUpdateAfterBindSampledImages < 16384u) {
            continue;
        }

        std::uint32_t qcount = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, nullptr);
        std::vector<VkQueueFamilyProperties> qprops(qcount);
        vkGetPhysicalDeviceQueueFamilyProperties(pd, &qcount, qprops.data());
        QueueFamilyIndices qf;
        for (std::uint32_t i = 0; i < qcount; ++i) {
            VkBool32 present = VK_FALSE;
            vkGetPhysicalDeviceSurfaceSupportKHR(pd, i, surface, &present);
            if ((qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present && qf.graphics == UINT32_MAX) {
                qf.graphics = i;
            }
            if ((qprops[i].queueFlags & VK_QUEUE_COMPUTE_BIT) && !(qprops[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) &&
                qf.compute == UINT32_MAX) {
                qf.compute = i;
            }
        }
        if (qf.graphics == UINT32_MAX) continue;
        if (qf.compute == UINT32_MAX) qf.compute = qf.graphics;

        int score = 0;
        if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU) score += 1000;
        else if (props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU) score += 500;
        if (has_extension(dexts, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) score += 100;
        if (score > best_score) {
            best_score = score;
            physical_device = pd;
            families = qf;
            caps.api_version = props.apiVersion;
            caps.max_anisotropy = f2.features.samplerAnisotropy ? std::clamp(props.limits.maxSamplerAnisotropy, 1.0f, 16.0f) : 1.0f;
            caps.bc_compression = f2.features.textureCompressionBC == VK_TRUE;
            caps.integrated_gpu = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU;
            caps.device_name = props.deviceName;
            caps.vendor_id = props.vendorID;
            caps.device_id = props.deviceID;
        }
    }

    if (physical_device == VK_NULL_HANDLE) {
        std::fprintf(stderr, "[vk] no GPU meets Vulkan 1.3 requirements (dynamicRendering, sync2, shader demote, BDA, bindless)\n");
        shutdown();
        return false;
    }

    // Query optional extensions on selected GPU.
    std::uint32_t dext_count = 0;
    vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &dext_count, nullptr);
    std::vector<VkExtensionProperties> dexts(dext_count);
    vkEnumerateDeviceExtensionProperties(physical_device, nullptr, &dext_count, dexts.data());

    std::vector<const char *> dev_exts = {VK_KHR_SWAPCHAIN_EXTENSION_NAME};
    if (has_extension(dexts, VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME)) {
        dev_exts.push_back(VK_NV_DEVICE_DIAGNOSTIC_CHECKPOINTS_EXTENSION_NAME);
        caps.checkpoints = true;
    }
    if (has_extension(dexts, "VK_KHR_portability_subset")) dev_exts.push_back("VK_KHR_portability_subset");
    if (has_extension(dexts, VK_EXT_MEMORY_BUDGET_EXTENSION_NAME)) {
        dev_exts.push_back(VK_EXT_MEMORY_BUDGET_EXTENSION_NAME);
        caps.memory_budget = true;
    }

    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_query{}; eds3_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT; eds3_query.pNext = nullptr;
    VkPhysicalDeviceExtendedDynamicState3FeaturesEXT eds3_enable{}; eds3_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_EXTENDED_DYNAMIC_STATE_3_FEATURES_EXT; eds3_enable.pNext = nullptr;
    if (has_extension(dexts, VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &eds3_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (eds3_query.extendedDynamicState3ColorBlendEnable &&
            eds3_query.extendedDynamicState3ColorBlendEquation &&
            eds3_query.extendedDynamicState3ColorWriteMask) {
            dev_exts.push_back(VK_EXT_EXTENDED_DYNAMIC_STATE_3_EXTENSION_NAME);
            caps.extended_dynamic_state3 = true;
            eds3_enable.extendedDynamicState3ColorBlendEnable = VK_TRUE;
            eds3_enable.extendedDynamicState3ColorBlendEquation = VK_TRUE;
            eds3_enable.extendedDynamicState3ColorWriteMask = VK_TRUE;
        }
    }

    VkPhysicalDeviceVulkan13Features f13{}; f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES; f13.pNext = nullptr;
    void **pnext_tail = &f13.pNext;
    if (caps.extended_dynamic_state3) {
        *pnext_tail = &eds3_enable;
        pnext_tail = &eds3_enable.pNext;
    }

    // Optional hardware ray queries (VK_KHR_acceleration_structure + VK_KHR_ray_query + VK_KHR_deferred_host_operations).
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_query{}; as_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR; as_query.pNext = nullptr;
    VkPhysicalDeviceRayQueryFeaturesKHR rq_query{}; rq_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR; rq_query.pNext = &as_query;
    VkPhysicalDeviceAccelerationStructureFeaturesKHR as_enable{}; as_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_FEATURES_KHR; as_enable.pNext = nullptr;
    VkPhysicalDeviceRayQueryFeaturesKHR rq_enable{}; rq_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_RAY_QUERY_FEATURES_KHR; rq_enable.pNext = nullptr;
    if (has_extension(dexts, VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME) &&
        has_extension(dexts, VK_KHR_RAY_QUERY_EXTENSION_NAME) &&
        has_extension(dexts, VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &rq_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (as_query.accelerationStructure && rq_query.rayQuery) {
            dev_exts.push_back(VK_KHR_ACCELERATION_STRUCTURE_EXTENSION_NAME);
            dev_exts.push_back(VK_KHR_RAY_QUERY_EXTENSION_NAME);
            dev_exts.push_back(VK_KHR_DEFERRED_HOST_OPERATIONS_EXTENSION_NAME);
            caps.ray_query = true;
            as_enable.accelerationStructure = VK_TRUE;
            rq_enable.rayQuery = VK_TRUE;
            *pnext_tail = &as_enable;
            pnext_tail = &as_enable.pNext;
            *pnext_tail = &rq_enable;
            pnext_tail = &rq_enable.pNext;
        }
    }

#ifdef VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
    VkPhysicalDevicePresentModeFifoLatestReadyFeaturesEXT fifo_lr_query{}; fifo_lr_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_EXT; fifo_lr_query.pNext = nullptr;
    VkPhysicalDevicePresentModeFifoLatestReadyFeaturesEXT fifo_lr_enable{}; fifo_lr_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_MODE_FIFO_LATEST_READY_FEATURES_EXT; fifo_lr_enable.pNext = nullptr;
    if (has_extension(dexts, VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &fifo_lr_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (fifo_lr_query.presentModeFifoLatestReady) {
            dev_exts.push_back(VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME);
            caps.present_fifo_latest_ready = true;
            fifo_lr_enable.presentModeFifoLatestReady = VK_TRUE;
            *pnext_tail = &fifo_lr_enable;
            pnext_tail = &fifo_lr_enable.pNext;
        }
    }
#endif

#if defined(VK_KHR_PRESENT_ID_EXTENSION_NAME) && defined(VK_KHR_PRESENT_WAIT_EXTENSION_NAME)
    VkPhysicalDevicePresentIdFeaturesKHR present_id_query{}; present_id_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR; present_id_query.pNext = nullptr;
    VkPhysicalDevicePresentWaitFeaturesKHR present_wait_query{}; present_wait_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR; present_wait_query.pNext = &present_id_query;
    VkPhysicalDevicePresentIdFeaturesKHR present_id_enable{}; present_id_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_FEATURES_KHR; present_id_enable.pNext = nullptr;
    VkPhysicalDevicePresentWaitFeaturesKHR present_wait_enable{}; present_wait_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_FEATURES_KHR; present_wait_enable.pNext = nullptr;
    if (has_extension(dexts, VK_KHR_PRESENT_ID_EXTENSION_NAME) &&
        has_extension(dexts, VK_KHR_PRESENT_WAIT_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &present_wait_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (present_id_query.presentId && present_wait_query.presentWait) {
            dev_exts.push_back(VK_KHR_PRESENT_ID_EXTENSION_NAME);
            dev_exts.push_back(VK_KHR_PRESENT_WAIT_EXTENSION_NAME);
            caps.present_id = true;
            caps.present_wait = true;
            present_id_enable.presentId = VK_TRUE;
            present_wait_enable.presentWait = VK_TRUE;
            *pnext_tail = &present_id_enable;
            pnext_tail = &present_id_enable.pNext;
            *pnext_tail = &present_wait_enable;
            pnext_tail = &present_wait_enable.pNext;
        }
    }
#endif

    // Display timing feedback: present IDs v2, present wait v2 and VK_EXT_present_timing.
    VkPhysicalDevicePresentId2FeaturesKHR present_id2_query{}; present_id2_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR; present_id2_query.pNext = nullptr;
    VkPhysicalDevicePresentWait2FeaturesKHR present_wait2_query{}; present_wait2_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR; present_wait2_query.pNext = &present_id2_query;
    VkPhysicalDevicePresentTimingFeaturesEXT timing_query{}; timing_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT; timing_query.pNext = &present_wait2_query;
    VkPhysicalDevicePresentId2FeaturesKHR present_id2_enable{}; present_id2_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_ID_2_FEATURES_KHR; present_id2_enable.pNext = nullptr;
    VkPhysicalDevicePresentWait2FeaturesKHR present_wait2_enable{}; present_wait2_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_WAIT_2_FEATURES_KHR; present_wait2_enable.pNext = nullptr;
    VkPhysicalDevicePresentTimingFeaturesEXT timing_enable{}; timing_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PRESENT_TIMING_FEATURES_EXT; timing_enable.pNext = nullptr;
    if (caps.surface_capabilities2 && has_extension(dexts, VK_KHR_PRESENT_ID_2_EXTENSION_NAME) &&
        has_extension(dexts, VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &timing_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (present_id2_query.presentId2 && present_wait2_query.presentWait2) {
            dev_exts.push_back(VK_KHR_PRESENT_ID_2_EXTENSION_NAME);
            dev_exts.push_back(VK_KHR_PRESENT_WAIT_2_EXTENSION_NAME);
            caps.present_id2 = true;
            present_id2_enable.presentId2 = VK_TRUE;
            present_wait2_enable.presentWait2 = VK_TRUE;
            *pnext_tail = &present_id2_enable;
            pnext_tail = &present_id2_enable.pNext;
            *pnext_tail = &present_wait2_enable;
            pnext_tail = &present_wait2_enable.pNext;
            if (timing_query.presentTiming && has_extension(dexts, VK_EXT_PRESENT_TIMING_EXTENSION_NAME) &&
                has_extension(dexts, VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME)) {
                dev_exts.push_back(VK_EXT_PRESENT_TIMING_EXTENSION_NAME);
                dev_exts.push_back(VK_KHR_CALIBRATED_TIMESTAMPS_EXTENSION_NAME);
                caps.present_timing = true;
                timing_enable.presentTiming = VK_TRUE;
                timing_enable.presentAtAbsoluteTime = timing_query.presentAtAbsoluteTime;
                timing_enable.presentAtRelativeTime = timing_query.presentAtRelativeTime;
                *pnext_tail = &timing_enable;
                pnext_tail = &timing_enable.pNext;
            }
        }
    }

    f13.shaderDemoteToHelperInvocation = VK_TRUE; // offline fragment shaders use demote for discard
    f13.dynamicRendering = VK_TRUE;
    f13.synchronization2 = VK_TRUE;

    // Query full Vulkan 1.1/1.2/1.3 core features so optional FSR 4 compute features
    // (FP16/INT8, DP4a dot product, 8/16-bit storage, subgroup size control, storage image without format)
    // are enabled whenever advertised by the GPU.
    VkPhysicalDeviceVulkan13Features avail_f13{}; avail_f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES; avail_f13.pNext = nullptr;
    VkPhysicalDeviceVulkan12Features avail_f12{}; avail_f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES; avail_f12.pNext = &avail_f13;
    VkPhysicalDeviceVulkan11Features avail_f11{}; avail_f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES; avail_f11.pNext = &avail_f12;
    VkPhysicalDeviceFeatures2 avail_f2{}; avail_f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; avail_f2.pNext = &avail_f11;
    vkGetPhysicalDeviceFeatures2(physical_device, &avail_f2);

    f13.shaderIntegerDotProduct = avail_f13.shaderIntegerDotProduct;
    f13.subgroupSizeControl = avail_f13.subgroupSizeControl;
    f13.computeFullSubgroups = avail_f13.computeFullSubgroups;
    f13.maintenance4 = avail_f13.maintenance4;

#ifdef VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd_query{}; csd_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR; csd_query.pNext = nullptr;
    VkPhysicalDeviceComputeShaderDerivativesFeaturesKHR csd_enable{}; csd_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COMPUTE_SHADER_DERIVATIVES_FEATURES_KHR; csd_enable.pNext = nullptr;
    if (has_extension(dexts, VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &csd_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (csd_query.computeDerivativeGroupQuads || csd_query.computeDerivativeGroupLinear) {
            dev_exts.push_back(VK_KHR_COMPUTE_SHADER_DERIVATIVES_EXTENSION_NAME);
            csd_enable.computeDerivativeGroupQuads = csd_query.computeDerivativeGroupQuads;
            csd_enable.computeDerivativeGroupLinear = csd_query.computeDerivativeGroupLinear;
            *pnext_tail = &csd_enable;
            pnext_tail = &csd_enable.pNext;
        }
    }
#endif

#ifdef VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_query{}; cm_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR; cm_query.pNext = nullptr;
    VkPhysicalDeviceCooperativeMatrixFeaturesKHR cm_enable{}; cm_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COOPERATIVE_MATRIX_FEATURES_KHR; cm_enable.pNext = nullptr;
    if (has_extension(dexts, VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &cm_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (cm_query.cooperativeMatrix) {
            dev_exts.push_back(VK_KHR_COOPERATIVE_MATRIX_EXTENSION_NAME);
            caps.cooperative_matrix = true;
            cm_enable.cooperativeMatrix = VK_TRUE;
            *pnext_tail = &cm_enable;
            pnext_tail = &cm_enable.pNext;
        }
    }
#endif

#if defined(_WIN32) && defined(VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME)
    VkPhysicalDeviceCoherentMemoryFeaturesAMD coh_query{}; coh_query.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD; coh_query.pNext = nullptr;
    VkPhysicalDeviceCoherentMemoryFeaturesAMD coh_enable{}; coh_enable.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_COHERENT_MEMORY_FEATURES_AMD; coh_enable.pNext = nullptr;
    if (has_extension(dexts, VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME)) {
        VkPhysicalDeviceFeatures2 qf2{}; qf2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; qf2.pNext = &coh_query;
        vkGetPhysicalDeviceFeatures2(physical_device, &qf2);
        if (coh_query.deviceCoherentMemory) {
            dev_exts.push_back(VK_AMD_DEVICE_COHERENT_MEMORY_EXTENSION_NAME);
            coh_enable.deviceCoherentMemory = VK_TRUE;
            *pnext_tail = &coh_enable;
            pnext_tail = &coh_enable.pNext;
        }
    }
#endif

    VkPhysicalDeviceVulkan12Features f12{}; f12.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES; f12.pNext = &f13;
    f12.timelineSemaphore = VK_TRUE;
    f12.bufferDeviceAddress = VK_TRUE;
    f12.scalarBlockLayout = VK_TRUE;
    f12.descriptorIndexing = VK_TRUE;
    f12.descriptorBindingPartiallyBound = VK_TRUE;
    f12.descriptorBindingSampledImageUpdateAfterBind = VK_TRUE;
    f12.runtimeDescriptorArray = VK_TRUE;
    f12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;
    f12.shaderFloat16 = avail_f12.shaderFloat16;
    f12.shaderInt8 = avail_f12.shaderInt8;
    f12.storageBuffer8BitAccess = avail_f12.storageBuffer8BitAccess;
    f12.uniformAndStorageBuffer8BitAccess = avail_f12.uniformAndStorageBuffer8BitAccess;
    f12.vulkanMemoryModel = avail_f12.vulkanMemoryModel;
    f12.vulkanMemoryModelDeviceScope = avail_f12.vulkanMemoryModelDeviceScope;
    f12.samplerFilterMinmax = avail_f12.samplerFilterMinmax;
    f12.shaderBufferInt64Atomics = avail_f12.shaderBufferInt64Atomics;
    f12.drawIndirectCount = avail_f12.drawIndirectCount;

    VkPhysicalDeviceVulkan11Features f11{}; f11.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES; f11.pNext = &f12;
    f11.storageBuffer16BitAccess = avail_f11.storageBuffer16BitAccess;
    f11.uniformAndStorageBuffer16BitAccess = avail_f11.uniformAndStorageBuffer16BitAccess;
    f11.shaderDrawParameters = avail_f11.shaderDrawParameters;

    VkPhysicalDeviceFeatures2 f2{}; f2.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; f2.pNext = &f11;
    f2.features.depthClamp = avail_f2.features.depthClamp;
    f2.features.multiDrawIndirect = avail_f2.features.multiDrawIndirect;
    f2.features.tessellationShader = avail_f2.features.tessellationShader;
    f2.features.shaderClipDistance = avail_f2.features.shaderClipDistance; // planar water mirror
    f2.features.samplerAnisotropy = avail_f2.features.samplerAnisotropy;
    f2.features.textureCompressionBC = avail_f2.features.textureCompressionBC;
    f2.features.independentBlend = avail_f2.features.independentBlend;
    f2.features.shaderStorageImageExtendedFormats = avail_f2.features.shaderStorageImageExtendedFormats;
    f2.features.shaderInt16 = avail_f2.features.shaderInt16;
    f2.features.shaderInt64 = avail_f2.features.shaderInt64;
    f2.features.shaderStorageImageWriteWithoutFormat = avail_f2.features.shaderStorageImageWriteWithoutFormat;
    f2.features.shaderStorageImageReadWithoutFormat = avail_f2.features.shaderStorageImageReadWithoutFormat;

    caps.fsr4_features = (f12.shaderFloat16 == VK_TRUE && f12.shaderInt8 == VK_TRUE &&
                          f12.storageBuffer8BitAccess == VK_TRUE && f11.storageBuffer16BitAccess == VK_TRUE &&
                          f13.shaderIntegerDotProduct == VK_TRUE &&
                          f2.features.shaderStorageImageWriteWithoutFormat == VK_TRUE);

    caps.depth_clamp = avail_f2.features.depthClamp == VK_TRUE;
    caps.int64_buffer_atomics = f2.features.shaderInt64 == VK_TRUE && f12.shaderBufferInt64Atomics == VK_TRUE;
    caps.multi_draw_indirect = (f2.features.multiDrawIndirect == VK_TRUE && f12.drawIndirectCount == VK_TRUE &&
                                f11.shaderDrawParameters == VK_TRUE);
    caps.tessellation = (f2.features.tessellationShader == VK_TRUE);
    {
        const char *force_8bit = std::getenv("MHF_VK_8BIT");
        const bool want_8bit = (force_8bit != nullptr && force_8bit[0] == '1');
        VkFormatProperties fp10{};
        vkGetPhysicalDeviceFormatProperties(physical_device, VK_FORMAT_A2B10G10R10_UNORM_PACK32, &fp10);
        constexpr VkFormatFeatureFlags kNeed10Bit =
            VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT | VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT |
            VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT | VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BIT |
            VK_FORMAT_FEATURE_COLOR_ATTACHMENT_BLEND_BIT | VK_FORMAT_FEATURE_TRANSFER_SRC_BIT |
            VK_FORMAT_FEATURE_TRANSFER_DST_BIT | VK_FORMAT_FEATURE_BLIT_SRC_BIT;
        caps.color_10bit = !want_8bit &&
                           (fp10.optimalTilingFeatures & kNeed10Bit) == kNeed10Bit &&
                           f2.features.shaderStorageImageWriteWithoutFormat == VK_TRUE &&
                           f2.features.shaderStorageImageReadWithoutFormat == VK_TRUE;
    }

    const bool dedicated_compute = families.has_dedicated_compute();
    if (!dedicated_compute) families.compute = families.graphics;
    const float prio = 1.0f;
    std::array<VkDeviceQueueCreateInfo, 2> qcis{};
    std::uint32_t qci_count = 1u;
    qcis[0].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    qcis[0].queueFamilyIndex = families.graphics;
    qcis[0].queueCount = 1;
    qcis[0].pQueuePriorities = &prio;
    if (dedicated_compute) {
        qcis[1].sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
        qcis[1].queueFamilyIndex = families.compute;
        qcis[1].queueCount = 1;
        qcis[1].pQueuePriorities = &prio;
        qci_count = 2u;
    }

    VkDeviceCreateInfo dci{};
    dci.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    dci.pNext = &f2;
    dci.queueCreateInfoCount = qci_count;
    dci.pQueueCreateInfos = qcis.data();
    dci.enabledExtensionCount = static_cast<std::uint32_t>(dev_exts.size());
    dci.ppEnabledExtensionNames = dev_exts.data();

    if (const VkResult r = vkCreateDevice(physical_device, &dci, nullptr, &device); r != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] vkCreateDevice failed (%d)\n", static_cast<int>(r));
        shutdown();
        return false;
    }
    volkLoadDevice(device);
    caps.checkpoints = caps.checkpoints && vkCmdSetCheckpointNV && vkGetQueueCheckpointDataNV;

    vkGetDeviceQueue(device, families.graphics, 0, &graphics_queue);
    if (dedicated_compute) {
        vkGetDeviceQueue(device, families.compute, 0, &compute_queue);
    } else {
        compute_queue = graphics_queue;
    }

    // Initialize VMA with volk dynamic pointers + BDA (+ optional memory budget).
    VmaVulkanFunctions vma_funcs{};
    vma_funcs.vkGetInstanceProcAddr = vkGetInstanceProcAddr;
    vma_funcs.vkGetDeviceProcAddr = vkGetDeviceProcAddr;

    VmaAllocatorCreateInfo aci{};
    aci.flags = VMA_ALLOCATOR_CREATE_BUFFER_DEVICE_ADDRESS_BIT;
    if (caps.memory_budget) aci.flags |= VMA_ALLOCATOR_CREATE_EXT_MEMORY_BUDGET_BIT;
    aci.physicalDevice = physical_device;
    aci.device = device;
    aci.instance = instance;
    aci.vulkanApiVersion = VK_API_VERSION_1_3;
    aci.pVulkanFunctions = &vma_funcs;
    if (const VkResult r = vmaCreateAllocator(&aci, &allocator); r != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] vmaCreateAllocator failed (%d)\n", static_cast<int>(r));
        shutdown();
        return false;
    }

    // Timeline semaphores for graphics and async compute queues.
    VkSemaphoreTypeCreateInfo stci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    VkSemaphoreCreateInfo sci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &stci, 0};
    if (vkCreateSemaphore(device, &sci, nullptr, &graphics_timeline) != VK_SUCCESS ||
        vkCreateSemaphore(device, &sci, nullptr, &compute_timeline) != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] failed to create timeline semaphores\n");
        shutdown();
        return false;
    }

    // Load persistent pipeline cache if present.
    pipeline_cache_path = default_cache_path(caps.vendor_id, caps.device_id);
    std::vector<std::uint8_t> cache_bytes;
    if (!pipeline_cache_path.empty()) {
        std::ifstream in(pipeline_cache_path, std::ios::binary | std::ios::ate);
        if (in) {
            const auto sz = in.tellg();
            if (sz > 0 && sz < 64 * 1024 * 1024) {
                cache_bytes.resize(static_cast<std::size_t>(sz));
                in.seekg(0);
                in.read(reinterpret_cast<char *>(cache_bytes.data()), sz);
            }
        }
    }
    VkPipelineCacheCreateInfo pcci{VK_STRUCTURE_TYPE_PIPELINE_CACHE_CREATE_INFO, nullptr, 0,
                                   cache_bytes.size(), cache_bytes.empty() ? nullptr : cache_bytes.data()};
    vkCreatePipelineCache(device, &pcci, nullptr, &pipeline_cache);

    std::fprintf(stderr,
                 "[vk] %s (Vulkan %u.%u.%u, EDS3=%s, BC=%s, RayQuery=%s, AsyncCompute=%s, MemBudget=%s, "
                 "FifoLatestReady=%s, PresentWait=%s, Color10Bit=%s)\n",
                 caps.device_name.c_str(),
                 VK_API_VERSION_MAJOR(caps.api_version), VK_API_VERSION_MINOR(caps.api_version),
                 VK_API_VERSION_PATCH(caps.api_version),
                 caps.extended_dynamic_state3 ? "yes" : "no",
                 caps.bc_compression ? "yes" : "no",
                 caps.ray_query ? "yes" : "no",
                 families.has_dedicated_compute() ? "dedicated" : "shared",
                 caps.memory_budget ? "yes" : "no",
                 caps.present_fifo_latest_ready ? "yes" : "no",
                 caps.present_wait ? "yes" : "no",
                 caps.color_10bit ? "yes" : "no");
    return true;
}

void Context::save_pipeline_cache() const {
    if (device == VK_NULL_HANDLE || pipeline_cache == VK_NULL_HANDLE || pipeline_cache_path.empty()) return;
    std::size_t size = 0;
    if (vkGetPipelineCacheData(device, pipeline_cache, &size, nullptr) != VK_SUCCESS || size == 0) return;
    std::vector<std::uint8_t> data(size);
    if (vkGetPipelineCacheData(device, pipeline_cache, &size, data.data()) != VK_SUCCESS) return;
    std::error_code ec;
    std::filesystem::create_directories(pipeline_cache_path.parent_path(), ec);
    std::ofstream out(pipeline_cache_path, std::ios::binary | std::ios::trunc);
    if (out) out.write(reinterpret_cast<const char *>(data.data()), static_cast<std::streamsize>(size));
}

namespace {
constexpr const char *kPassNames[] = {"geometry", "GI probes", "RT shadows", "denoise", "mist", "composite",
                                     "fire volume", "fire blend", "weather", "combat", "gathering",
                                     "overlay end", "FSR", "HUD", "present"};
}

void Context::checkpoint(VkCommandBuffer cmd, Pass pass) const {
    if (caps.checkpoints) vkCmdSetCheckpointNV(cmd, &kPassNames[static_cast<std::size_t>(pass)]);
}

void Context::report_checkpoints() const {
    if (!caps.checkpoints) return;
    std::uint32_t count = 0;
    vkGetQueueCheckpointDataNV(graphics_queue, &count, nullptr);
    if (!count) return;
    std::vector<VkCheckpointDataNV> data(count);
    for (auto &entry : data) entry.sType = VK_STRUCTURE_TYPE_CHECKPOINT_DATA_NV;
    vkGetQueueCheckpointDataNV(graphics_queue, &count, data.data());
    for (std::uint32_t i = 0; i < count; ++i) {
        // A plugin can supply its own opaque marker. Only interpret our own addresses.
        const char *pass = "external";
        for (const auto &name : kPassNames)
            if (data[i].pCheckpointMarker == &name) pass = name;
        std::fprintf(stderr, "[vk][device-lost] stage=0x%x last checkpoint=%s\n",
                     static_cast<unsigned>(data[i].stage), pass);
    }
}

static VkResult note_wait(const Context &ctx, VkResult result) {
    if (auto none = VK_SUCCESS; result != VK_SUCCESS) ctx.wait_error.compare_exchange_strong(none, result);
    return result;
}

VkResult Context::wait_idle() const {
    std::scoped_lock lock(graphics_queue_mutex, compute_queue_mutex);
    return device != VK_NULL_HANDLE ? note_wait(*this, vkDeviceWaitIdle(device)) : VK_SUCCESS;
}

VkResult Context::wait_timeline(VkSemaphore sem, std::uint64_t value) const {
    if (value == 0 || sem == VK_NULL_HANDLE) return VK_SUCCESS;
    VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &sem, &value};
    return note_wait(*this, vkWaitSemaphores(device, &wi, UINT64_MAX));
}

std::uint64_t Context::query_timeline(VkSemaphore sem) const {
    std::uint64_t v = 0;
    // A failed query confirms no completed work.
    if (sem != VK_NULL_HANDLE && vkGetSemaphoreCounterValue(device, sem, &v) != VK_SUCCESS) return 0;
    return v;
}

void Context::shutdown() {
    if (device != VK_NULL_HANDLE) {
        vkDeviceWaitIdle(device);
        save_pipeline_cache();
        if (pipeline_cache != VK_NULL_HANDLE) {
            vkDestroyPipelineCache(device, pipeline_cache, nullptr);
            pipeline_cache = VK_NULL_HANDLE;
        }
        if (compute_timeline != VK_NULL_HANDLE) {
            vkDestroySemaphore(device, compute_timeline, nullptr);
            compute_timeline = VK_NULL_HANDLE;
        }
        compute_queue = VK_NULL_HANDLE;
        if (graphics_timeline != VK_NULL_HANDLE) {
            vkDestroySemaphore(device, graphics_timeline, nullptr);
            graphics_timeline = VK_NULL_HANDLE;
        }
        if (allocator != VK_NULL_HANDLE) {
            vmaDestroyAllocator(allocator);
            allocator = VK_NULL_HANDLE;
        }
        vkDestroyDevice(device, nullptr);
        device = VK_NULL_HANDLE;
    }
    if (surface != VK_NULL_HANDLE && instance != VK_NULL_HANDLE) {
        vkDestroySurfaceKHR(instance, surface, nullptr);
        surface = VK_NULL_HANDLE;
    }
    if (debug_messenger != VK_NULL_HANDLE && instance != VK_NULL_HANDLE && vkDestroyDebugUtilsMessengerEXT) {
        vkDestroyDebugUtilsMessengerEXT(instance, debug_messenger, nullptr);
        debug_messenger = VK_NULL_HANDLE;
    }
    if (instance != VK_NULL_HANDLE) {
        vkDestroyInstance(instance, nullptr);
        instance = VK_NULL_HANDLE;
    }
    graphics_queue = VK_NULL_HANDLE;
    physical_device = VK_NULL_HANDLE;
    window = nullptr;
    graphics_timeline_value = 0;
    compute_timeline_value = 0;
}

void Context::cmd_transition_image(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
                                   VkImageLayout old_layout, VkImageLayout new_layout,
                                   VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                   VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access,
                                   std::uint32_t base_mip, std::uint32_t mip_count) {
    VkImageMemoryBarrier2 b{};
    b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
    b.srcStageMask = src_stage;
    b.srcAccessMask = src_access;
    b.dstStageMask = dst_stage;
    b.dstAccessMask = dst_access;
    b.oldLayout = old_layout;
    b.newLayout = new_layout;
    b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = image;
    b.subresourceRange = {aspect, base_mip, mip_count, 0, 1};

    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.imageMemoryBarrierCount = 1;
    dep.pImageMemoryBarriers = &b;
    vkCmdPipelineBarrier2(cmd, &dep);
}

} // namespace mhf::psp::vk
