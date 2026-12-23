#pragma once

// Vulkan 1.3+ context: volk meta-loader (via SDL3), instance, surface, physical/logical device, queues,
// VMA allocator, timeline semaphores, persistent pipeline cache, and Synchronization2 barrier helpers.

#include <volk.h>
#include <vk_mem_alloc.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>

struct SDL_Window;

namespace mhf::psp::vk {

struct QueueFamilyIndices {
    std::uint32_t graphics = UINT32_MAX;
    std::uint32_t compute = UINT32_MAX;
    bool has_dedicated_compute() const noexcept { return compute != UINT32_MAX && compute != graphics; }
};

struct Capabilities {
    std::uint32_t api_version = 0;
    float max_anisotropy = 1.0f;
    bool extended_dynamic_state3 = false;
    bool memory_budget = false;
    bool checkpoints = false;
    bool bc_compression = false;
    bool present_fifo_latest_ready = false;
    bool present_id = false;
    bool present_wait = false;
    bool surface_capabilities2 = false; // instance: VK_KHR_get_surface_capabilities2
    bool present_id2 = false;           // present_id2 + present_wait2
    bool present_timing = false;        // VK_EXT_present_timing (needs a supporting surface too)
    bool ray_query = false;
    bool depth_clamp = false;
    bool fsr4_features = false;
    bool cooperative_matrix = false;
    bool int64_buffer_atomics = false; // shaderInt64 + shaderBufferInt64Atomics (frame generation splats)
    bool multi_draw_indirect = false;  // multiDrawIndirect + drawIndirectCount + shaderDrawParameters
    bool tessellation = false;         // tessellationShader (GPU Phong tessellation for skinned meshes)
    bool color_10bit = false;          // A2B10G10R10_UNORM post-lighting 3D color chain + untyped storage I/O
    bool integrated_gpu = false;       // VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU (unified memory)
    std::string device_name;
    std::uint32_t vendor_id = 0;
    std::uint32_t device_id = 0;
};

struct Context {
    SDL_Window *window = nullptr;
    VkInstance instance = VK_NULL_HANDLE;
    VkDebugUtilsMessengerEXT debug_messenger = VK_NULL_HANDLE;
    VkSurfaceKHR surface = VK_NULL_HANDLE;
    VkPhysicalDevice physical_device = VK_NULL_HANDLE;
    VkDevice device = VK_NULL_HANDLE;
    VmaAllocator allocator = VK_NULL_HANDLE;
    VkPipelineCache pipeline_cache = VK_NULL_HANDLE;
    std::filesystem::path pipeline_cache_path;

    QueueFamilyIndices families;
    VkQueue graphics_queue = VK_NULL_HANDLE;
    mutable std::mutex graphics_queue_mutex;
    VkQueue compute_queue = VK_NULL_HANDLE;
    mutable std::mutex compute_queue_mutex;

    VkSemaphore graphics_timeline = VK_NULL_HANDLE;
    std::uint64_t graphics_timeline_value = 0;
    VkSemaphore compute_timeline = VK_NULL_HANDLE;
    std::uint64_t compute_timeline_value = 0;

    [[nodiscard]] std::mutex &compute_mutex() const noexcept {
        return compute_queue == graphics_queue ? graphics_queue_mutex : compute_queue_mutex;
    }

    Capabilities caps;

    [[nodiscard]] VkFormat scene_color_format() const noexcept {
        return caps.color_10bit ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : VK_FORMAT_R8G8B8A8_UNORM;
    }

    bool init(SDL_Window *win);
    void shutdown();

    enum class Pass { Geometry, Probes, Rays, Denoise, Mist, Composite, Fire, FireBlend, Weather, Combat, Gathering, OverlayEnd, Upscale, Hud, Present };
    void checkpoint(VkCommandBuffer cmd, Pass pass) const;
    void report_checkpoints() const;
    // After a failed wait the GPU may still use what the caller waited for: it must not be reset, read or destroyed.
    // The first failure also stays in wait_error, so the renderer stops even when a subsystem only reports false.
    [[nodiscard]] VkResult wait_idle() const;
    [[nodiscard]] VkResult wait_timeline(VkSemaphore sem, std::uint64_t value) const;
    mutable std::atomic<VkResult> wait_error{VK_SUCCESS};
    [[nodiscard]] std::uint64_t query_timeline(VkSemaphore sem) const;
    void save_pipeline_cache() const;

    struct ScopedShaderModule {
        VkDevice dev = VK_NULL_HANDLE;
        VkShaderModule mod = VK_NULL_HANDLE;
        ScopedShaderModule() = default;
        ScopedShaderModule(VkDevice d, VkShaderModule m) noexcept : dev(d), mod(m) {}
        ~ScopedShaderModule() {
            if (mod != VK_NULL_HANDLE && dev != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod, nullptr);
        }
        ScopedShaderModule(const ScopedShaderModule &) = delete;
        ScopedShaderModule &operator=(const ScopedShaderModule &) = delete;
        ScopedShaderModule(ScopedShaderModule &&o) noexcept : dev(o.dev), mod(o.mod) { o.mod = VK_NULL_HANDLE; }
        ScopedShaderModule &operator=(ScopedShaderModule &&o) noexcept {
            if (this != &o) {
                if (mod != VK_NULL_HANDLE && dev != VK_NULL_HANDLE) vkDestroyShaderModule(dev, mod, nullptr);
                dev = o.dev;
                mod = o.mod;
                o.mod = VK_NULL_HANDLE;
            }
            return *this;
        }
        [[nodiscard]] explicit operator bool() const noexcept { return mod != VK_NULL_HANDLE; }
        [[nodiscard]] VkShaderModule get() const noexcept { return mod; }
        operator VkShaderModule() const noexcept { return mod; }
    };

    template <std::size_t N>
    [[nodiscard]] VkShaderModule create_shader_module(const std::array<std::uint32_t, N> &words) const noexcept {
        VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0,
                                    words.size() * sizeof(std::uint32_t), words.data()};
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(device, &ci, nullptr, &mod) != VK_SUCCESS) return VK_NULL_HANDLE;
        return mod;
    }

    template <std::size_t N>
    [[nodiscard]] ScopedShaderModule create_scoped_shader_module(const std::array<std::uint32_t, N> &words) const noexcept {
        return ScopedShaderModule{device, create_shader_module(words)};
    }

    // Synchronization2 helper for clean, explicit image layout transitions.
    static void cmd_transition_image(VkCommandBuffer cmd, VkImage image, VkImageAspectFlags aspect,
                                     VkImageLayout old_layout, VkImageLayout new_layout,
                                     VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                                     VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access,
                                     std::uint32_t base_mip = 0, std::uint32_t mip_count = 1);
};

} // namespace mhf::psp::vk
