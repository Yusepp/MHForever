#pragma once

// Swapchain management for SDL3 Vulkan surfaces (present mode choice, clean live resize/fullscreen).

#include "vk_context.hpp"

#include <cstdint>
#include <vector>

namespace mhf::psp::vk {

struct Swapchain {
    VkSwapchainKHR handle = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_B8G8R8A8_UNORM;
    VkExtent2D extent{0, 0};
    VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
    bool prefer_fifo = false; // frame generation (VkBackend::fg_wants_fifo): every image shown, none replaced
    // Uncapped: MAILBOX first, so the game renders as fast as the GPU allows and each refresh shows the newest frame.
    // FIFO_LATEST_READY (offered by NVIDIA, not by RADV) would hold it at the refresh rate.
    bool prefer_mailbox = false;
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
        std::uint64_t refresh_ns = 0;        // 0 when unknown; under VRR the shortest refresh
        int vrr = -1;                        // the display's refresh: 1 variable, 0 fixed, -1 unknown
        std::uint64_t logged_refresh_ns = 0; // the last refresh written to the log
        std::uint64_t counter = 0;           // this swapchain's timing-properties counter when they were last read
        std::int64_t steady_offset_ns = 0;   // report time minus std::chrono::steady_clock, from calibration
    } timing;

    std::vector<VkPresentModeKHR> offered; // the present modes the surface offers

    Swapchain() = default;
    Swapchain(const Swapchain &) = delete;
    Swapchain &operator=(const Swapchain &) = delete;

    bool create(const Context &ctx, int width, int height);
    void destroy(const Context &ctx);
    bool recreate(const Context &ctx, int width, int height);
    [[nodiscard]] bool is_10bit() const noexcept {
        return format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || format == VK_FORMAT_A2R10G10B10_UNORM_PACK32;
    }
};

// The present mode's name for logs ("fifo_latest_ready", "mailbox"...).
const char *present_mode_name(VkPresentModeKHR mode) noexcept;
// VRR from VkSwapchainTimingPropertiesEXT::refreshInterval: UINT64_MAX variable, 0 unknown, otherwise fixed.
inline int vrr_from_interval(std::uint64_t interval) noexcept {
    return interval == UINT64_MAX ? 1 : interval == 0 ? -1 : 0;
}
// Writes the swapchain's settings to the log: size, present mode and the ones offered, images, refresh and VRR.
void log_swapchain(const Swapchain &swapchain, const char *why);
// Converts a timestamp from `domain` into nanoseconds (scales QPC ticks on Windows).
std::uint64_t time_domain_to_ns(VkTimeDomainKHR domain, std::uint64_t raw) noexcept;

} // namespace mhf::psp::vk
