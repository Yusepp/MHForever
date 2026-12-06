#pragma once

// Swapchain management for SDL3 Vulkan surfaces (MAILBOX -> IMMEDIATE -> FIFO, clean live resize/fullscreen).

#include "vk_context.hpp"

#include <cstdint>
#include <vector>

namespace mhf::psp::vk {

struct Swapchain {
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent{0, 0};
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    bool prefer_fifo = false; // frame generation Auto: every image shown for one refresh, none replaced
    std::uint32_t frame_gen_images = 0; // images frame generation keeps in flight beyond the usual count
    std::vector<VkImage> images;
    std::vector<VkImageView> views;
    std::vector<VkSemaphore> render_finished; // per swapchain image for safe vkQueuePresentKHR
    std::uint64_t next_present_id = 1;        // monotonically increasing ID for VK_KHR_present_wait
    // VK_EXT_present_timing feedback (present IDs v2 on this swapchain when enabled).
    struct Timing {
        bool enabled = false;
        bool id2 = false;                    // created with PRESENT_ID_2: presents use VkPresentId2KHR
        bool wait2 = false;                  // created with PRESENT_WAIT_2: backpressure uses vkWaitForPresent2KHR
        VkPresentStageFlagsEXT stages = 0;   // stages whose times are queried per present
        std::uint64_t domain_id = 0;
        VkTimeDomainKHR domain = VK_TIME_DOMAIN_DEVICE_KHR;
        std::uint64_t refresh_ns = 0;        // 0 when unknown or variable
        std::int64_t steady_offset_ns = 0;   // report time minus std::chrono::steady_clock, from calibration
    } timing;

    bool create(const Context &ctx, int width, int height);
    void destroy(const Context &ctx);
    bool recreate(const Context &ctx, int width, int height);
};

} // namespace mhf::psp::vk
