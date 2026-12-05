#include "gpu_probe.hpp"

#include <volk.h>

#include <cstdint>
#include <vector>

namespace mhf::launcher {

std::string probe_gpu_vendor() {
    if (volkInitialize() != VK_SUCCESS) return {};
    const VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO, nullptr, "MHForever launcher", 1, nullptr, 0,
                                VK_API_VERSION_1_1};
    const VkInstanceCreateInfo info{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO, nullptr, 0, &app, 0, nullptr, 0, nullptr};
    VkInstance instance = VK_NULL_HANDLE;
    if (vkCreateInstance(&info, nullptr, &instance) != VK_SUCCESS) {
        volkFinalize();
        return {};
    }
    volkLoadInstanceOnly(instance);
    std::uint32_t count = 0;
    vkEnumeratePhysicalDevices(instance, &count, nullptr);
    std::vector<VkPhysicalDevice> devices(count);
    if (count != 0) vkEnumeratePhysicalDevices(instance, &count, devices.data());
    // The game's choice (vk_context.cpp): Vulkan 1.3, discrete before integrated; software rasterizers never win.
    std::uint32_t vendor = 0;
    int best = 0;
    for (VkPhysicalDevice pd : devices) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(pd, &props);
        if (props.apiVersion < VK_API_VERSION_1_3) continue;
        const int score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU     ? 1000
                          : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 500
                                                                                       : 0;
        if (score > best) {
            best = score;
            vendor = props.vendorID;
        }
    }
    vkDestroyInstance(instance, nullptr);
    volkFinalize();
    switch (vendor) {
    case 0x1002: return "amd";
    case 0x10DE: return "nvidia";
    case 0x8086: return "intel";
    default: return {};
    }
}

} // namespace mhf::launcher
