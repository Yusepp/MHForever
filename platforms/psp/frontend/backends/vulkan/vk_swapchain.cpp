#include "vk_swapchain.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace mhf::psp::vk {

bool Swapchain::create(const Context &ctx, int width, int height) {
    if (width <= 0 || height <= 0) return false;

    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(ctx.physical_device, ctx.surface, &caps) != VK_SUCCESS) return false;

    std::uint32_t fmt_count = 0;
    vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.physical_device, ctx.surface, &fmt_count, nullptr);
    if (fmt_count == 0) return false;
    std::vector<VkSurfaceFormatKHR> formats(fmt_count);
    vkGetPhysicalDeviceSurfaceFormatsKHR(ctx.physical_device, ctx.surface, &fmt_count, formats.data());

    // Prefer 10-bit SDR (A2B10G10R10_UNORM / A2R10G10B10_UNORM) when the display & compositor expose it
    // to eliminate 8-bit sky/fog/water gradient banding; fall back cleanly to 8-bit UNORM otherwise.
    static const bool s_force_8bit = [] {
        const char *v = std::getenv("MHF_VK_8BIT");
        return v != nullptr && v[0] == '1';
    }();
    VkSurfaceFormatKHR chosen = formats[0];
    bool found_10bit = false;
    if (!s_force_8bit) {
        for (const auto &f : formats) {
            if ((f.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 || f.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32) &&
                f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosen = f;
                found_10bit = true;
                break;
            }
        }
    }
    if (!found_10bit) {
        for (const auto &f : formats) {
            if ((f.format == VK_FORMAT_B8G8R8A8_UNORM || f.format == VK_FORMAT_R8G8B8A8_UNORM) &&
                f.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) {
                chosen = f;
                break;
            }
        }
    }

    std::uint32_t mode_count = 0;
    vkGetPhysicalDeviceSurfacePresentModesKHR(ctx.physical_device, ctx.surface, &mode_count, nullptr);
    std::vector<VkPresentModeKHR> modes(mode_count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(ctx.physical_device, ctx.surface, &mode_count, modes.data());

    // Low-latency tear-free pacing: FIFO_LATEST_READY -> MAILBOX -> IMMEDIATE -> FIFO; uncapped puts MAILBOX first.
    // FIFO is always supported.
    VkPresentModeKHR next_present_mode = VK_PRESENT_MODE_FIFO_KHR;
    std::vector<VkPresentModeKHR> preferred;
    if (prefer_mailbox) preferred.push_back(VK_PRESENT_MODE_MAILBOX_KHR);
    std::vector<VkPresentModeKHR> next_offered = modes;
    if (prefer_fifo) modes.clear();
#ifdef VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
    if (ctx.caps.present_fifo_latest_ready) {
        preferred.push_back(VK_PRESENT_MODE_FIFO_LATEST_READY_EXT);
    }
#endif
    preferred.push_back(VK_PRESENT_MODE_MAILBOX_KHR);
    preferred.push_back(VK_PRESENT_MODE_IMMEDIATE_KHR);
    for (VkPresentModeKHR want : preferred) {
        if (std::find(modes.begin(), modes.end(), want) != modes.end()) {
            next_present_mode = want;
            break;
        }
    }

    VkExtent2D next_extent{};
    if (caps.currentExtent.width != UINT32_MAX && caps.currentExtent.width > 0 && caps.currentExtent.height > 0) {
        next_extent = caps.currentExtent;
    } else {
        next_extent.width = std::clamp(static_cast<std::uint32_t>(width), caps.minImageExtent.width, caps.maxImageExtent.width);
        next_extent.height = std::clamp(static_cast<std::uint32_t>(height), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (next_extent.width == 0 || next_extent.height == 0) {
        return false;
    }

    std::uint32_t img_count = std::max<std::uint32_t>(caps.minImageCount + 1u, 3u) + frame_gen_images;
    if (caps.maxImageCount > 0 && img_count > caps.maxImageCount) img_count = caps.maxImageCount;

    // Ask the surface whether it can report when images reach the display.
    // A new swapchain may learn the refresh only with its first presents (Gamescope): keep the last answer until then,
    // so the limit and frame generation do not lose the display on each recreate.
    Timing next_timing{.refresh_ns = timing.refresh_ns, .vrr = timing.vrr, .logged_refresh_ns = timing.logged_refresh_ns};
    if (ctx.caps.present_timing) {
        VkPresentTimingSurfaceCapabilitiesEXT tcaps{}; tcaps.sType = VK_STRUCTURE_TYPE_PRESENT_TIMING_SURFACE_CAPABILITIES_EXT; tcaps.pNext = nullptr;
        VkSurfaceCapabilitiesPresentWait2KHR wait2caps{}; wait2caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR; wait2caps.pNext = &tcaps;
        VkSurfaceCapabilitiesPresentId2KHR id2caps{}; id2caps.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR; id2caps.pNext = &wait2caps;
        VkSurfaceCapabilities2KHR caps2{}; caps2.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR; caps2.pNext = &id2caps;
        const VkPhysicalDeviceSurfaceInfo2KHR surface_info{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, nullptr,
                                                           ctx.surface};
        if (vkGetPhysicalDeviceSurfaceCapabilities2KHR(ctx.physical_device, &surface_info, &caps2) == VK_SUCCESS &&
            tcaps.presentTimingSupported && id2caps.presentId2Supported) {
            constexpr VkPresentStageFlagsEXT kWanted = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT |
                                                       VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT |
                                                       VK_PRESENT_STAGE_REQUEST_DEQUEUED_BIT_EXT;
            next_timing.stages = tcaps.presentStageQueries & kWanted;
            next_timing.enabled = next_timing.stages != 0;
            next_timing.wait2 = next_timing.enabled && wait2caps.presentWait2Supported;
        }
        std::fprintf(stderr, "[vk][present-timing] surface_timing=%d surface_stages=0x%x absolute=%d relative=%d\n",
                     tcaps.presentTimingSupported, tcaps.presentStageQueries, tcaps.presentAtAbsoluteTimeSupported,
                     tcaps.presentAtRelativeTimeSupported);
    }

    VkSwapchainKHR old = handle;
    VkSwapchainCreateInfoKHR sci{};
    sci.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    sci.surface = ctx.surface;
    sci.minImageCount = img_count;
    sci.imageFormat = chosen.format;
    sci.imageColorSpace = chosen.colorSpace;
    sci.imageExtent = next_extent;
    sci.imageArrayLayers = 1;
    sci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT;
    sci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    sci.preTransform = caps.currentTransform;
    VkCompositeAlphaFlagBitsKHR composite_alpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    for (const VkCompositeAlphaFlagBitsKHR candidate :
         {VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR, VK_COMPOSITE_ALPHA_PRE_MULTIPLIED_BIT_KHR,
          VK_COMPOSITE_ALPHA_POST_MULTIPLIED_BIT_KHR, VK_COMPOSITE_ALPHA_INHERIT_BIT_KHR}) {
        if ((caps.supportedCompositeAlpha & candidate) != 0u) {
            composite_alpha = candidate;
            break;
        }
    }
    sci.compositeAlpha = composite_alpha;
    sci.presentMode = next_present_mode;
    sci.clipped = VK_TRUE;
    sci.oldSwapchain = old;
    if (next_timing.enabled) {
        sci.flags |= VK_SWAPCHAIN_CREATE_PRESENT_TIMING_BIT_EXT | VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR;
        if (next_timing.wait2) sci.flags |= VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
        next_timing.id2 = true;
    }

    VkSwapchainKHR next = VK_NULL_HANDLE;
    if (const VkResult r = vkCreateSwapchainKHR(ctx.device, &sci, nullptr, &next); r != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] vkCreateSwapchainKHR failed (%d)\n", static_cast<int>(r));
        if (old != VK_NULL_HANDLE) destroy(ctx);
        return false;
    }

    if (old != VK_NULL_HANDLE) {
        destroy(ctx);
    }
    present_mode = next_present_mode;
    offered = std::move(next_offered);
    next_present_id = 1;
    timing = next_timing;
    handle = next;
    format = chosen.format;
    extent = next_extent;
    if (timing.enabled) {
        if (vkSetSwapchainPresentTimingQueueSizeEXT(ctx.device, handle, 64u) != VK_SUCCESS) timing.enabled = false;
    }
    if (timing.enabled) {
#ifdef _WIN32
        constexpr VkTimeDomainKHR kSteadyDomain = VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR;
#else
        constexpr VkTimeDomainKHR kSteadyDomain = VK_TIME_DOMAIN_CLOCK_MONOTONIC_KHR;
#endif
        // Prefer the platform steady-clock domain so display times compare with std::chrono::steady_clock.
        VkSwapchainTimeDomainPropertiesEXT domains{}; domains.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIME_DOMAIN_PROPERTIES_EXT; domains.pNext = nullptr;
        std::uint64_t counter = 0;
        vkGetSwapchainTimeDomainPropertiesEXT(ctx.device, handle, &domains, &counter);
        std::vector<VkTimeDomainKHR> kinds(domains.timeDomainCount);
        std::vector<std::uint64_t> ids(domains.timeDomainCount);
        domains.pTimeDomains = kinds.data();
        domains.pTimeDomainIds = ids.data();
        if (!kinds.empty() &&
            vkGetSwapchainTimeDomainPropertiesEXT(ctx.device, handle, &domains, &counter) == VK_SUCCESS) {
            std::size_t pick = 0;
            for (std::size_t i = 0; i < kinds.size(); ++i)
                if (kinds[i] == kSteadyDomain) pick = i;
            timing.domain = kinds[pick];
            timing.domain_id = ids[pick];
        } else {
            timing.enabled = false;
        }
        // Map report times to the platform steady clock when the swapchain uses another domain.
        if (timing.enabled && timing.domain != kSteadyDomain && vkGetCalibratedTimestampsKHR != nullptr) {
            const VkSwapchainCalibratedTimestampInfoEXT swapchain_domain{
                VK_STRUCTURE_TYPE_SWAPCHAIN_CALIBRATED_TIMESTAMP_INFO_EXT, nullptr, handle,
                timing.stages & -timing.stages, timing.domain_id};
            const std::array<VkCalibratedTimestampInfoKHR, 2> infos{{
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, &swapchain_domain, timing.domain},
                {VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_KHR, nullptr, kSteadyDomain}}};
            std::array<std::uint64_t, 2> stamps{};
            std::uint64_t deviation = 0;
            if (vkGetCalibratedTimestampsKHR(ctx.device, 2u, infos.data(), stamps.data(), &deviation) == VK_SUCCESS)
                timing.steady_offset_ns = static_cast<std::int64_t>(time_domain_to_ns(timing.domain, stamps[0]) -
                                                                    time_domain_to_ns(kSteadyDomain, stamps[1]));
        }
        VkSwapchainTimingPropertiesEXT props{}; props.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT; props.pNext = nullptr;
        if (vkGetSwapchainTimingPropertiesEXT(ctx.device, handle, &props, &counter) == VK_SUCCESS) {
            timing.counter = counter;
            if (props.refreshDuration != 0u) timing.refresh_ns = timing.logged_refresh_ns = props.refreshDuration;
            if (const int vrr = vrr_from_interval(props.refreshInterval); vrr != -1) timing.vrr = vrr;
        }
        std::fprintf(stderr, "[vk][present-timing] enabled=%d stages=0x%x domain=%d refresh_ns=%llu steady_offset_ns=%lld\n",
                     timing.enabled, timing.stages, static_cast<int>(timing.domain),
                     static_cast<unsigned long long>(timing.refresh_ns), static_cast<long long>(timing.steady_offset_ns));
    }

    std::uint32_t actual = 0;
    if (vkGetSwapchainImagesKHR(ctx.device, handle, &actual, nullptr) != VK_SUCCESS || actual == 0u) {
        destroy(ctx);
        return false;
    }
    images.resize(actual);
    if (vkGetSwapchainImagesKHR(ctx.device, handle, &actual, images.data()) != VK_SUCCESS) {
        destroy(ctx);
        return false;
    }

    views.resize(actual, VK_NULL_HANDLE);
    render_finished.resize(actual, VK_NULL_HANDLE);
    VkSemaphoreCreateInfo sem_ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    for (std::uint32_t i = 0; i < actual; ++i) {
        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = images[i];
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = format;
        ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(ctx.device, &ivci, nullptr, &views[i]) != VK_SUCCESS ||
            vkCreateSemaphore(ctx.device, &sem_ci, nullptr, &render_finished[i]) != VK_SUCCESS) {
            destroy(ctx);
            return false;
        }
    }
    log_swapchain(*this, prefer_fifo      ? "frame generation: every frame shown"
                         : prefer_mailbox ? "no cap: as fast as the GPU allows"
                                          : "capped: each frame shown when done");
    return true;
}

const char *present_mode_name(VkPresentModeKHR mode) noexcept {
    switch (mode) {
    case VK_PRESENT_MODE_IMMEDIATE_KHR: return "immediate";
    case VK_PRESENT_MODE_MAILBOX_KHR: return "mailbox";
    case VK_PRESENT_MODE_FIFO_KHR: return "fifo";
    case VK_PRESENT_MODE_FIFO_RELAXED_KHR: return "fifo_relaxed";
#ifdef VK_EXT_PRESENT_MODE_FIFO_LATEST_READY_EXTENSION_NAME
    case VK_PRESENT_MODE_FIFO_LATEST_READY_EXT: return "fifo_latest_ready";
#endif
    default: return "other";
    }
}

void log_swapchain(const Swapchain &swapchain, const char *why) {
    std::string offered;
    for (const VkPresentModeKHR m : swapchain.offered) offered += std::string(offered.empty() ? "" : ",") + present_mode_name(m);
    const auto hz = swapchain.timing.refresh_ns ? 1e9 / static_cast<double>(swapchain.timing.refresh_ns) : 0.0;
    const char *fmt_name = swapchain.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? "A2B10G10R10_UNORM(10bit)"
                         : swapchain.format == VK_FORMAT_A2R10G10B10_UNORM_PACK32 ? "A2R10G10B10_UNORM(10bit)"
                         : swapchain.format == VK_FORMAT_B8G8R8A8_UNORM           ? "B8G8R8A8_UNORM(8bit)"
                         : swapchain.format == VK_FORMAT_R8G8B8A8_UNORM           ? "R8G8B8A8_UNORM(8bit)"
                                                                                   : "other";
    std::fprintf(stderr, "[vk][swapchain] %ux%u format=%s present=%s (%s) offered=%s images=%zu refresh=%.1f Hz vrr=%s\n",
                 swapchain.extent.width, swapchain.extent.height, fmt_name, present_mode_name(swapchain.present_mode), why,
                 offered.c_str(), swapchain.images.size(), hz,
                 swapchain.timing.vrr == 1 ? "yes" : swapchain.timing.vrr == 0 ? "no" : "unknown");
}

void Swapchain::destroy(const Context &ctx) {
    for (VkSemaphore s : render_finished) {
        if (s != VK_NULL_HANDLE) vkDestroySemaphore(ctx.device, s, nullptr);
    }
    render_finished.clear();
    for (VkImageView v : views) {
        if (v != VK_NULL_HANDLE) vkDestroyImageView(ctx.device, v, nullptr);
    }
    views.clear();
    images.clear();
    if (handle != VK_NULL_HANDLE) {
        vkDestroySwapchainKHR(ctx.device, handle, nullptr);
        handle = VK_NULL_HANDLE;
    }
}

bool Swapchain::recreate(const Context &ctx, int width, int height) {
    if (ctx.wait_idle() != VK_SUCCESS) return false;
    return create(ctx, width, height);
}

std::uint64_t time_domain_to_ns(VkTimeDomainKHR domain, std::uint64_t raw) noexcept {
#ifdef _WIN32
    if (domain == VK_TIME_DOMAIN_QUERY_PERFORMANCE_COUNTER_KHR) {
        static const std::uint64_t freq = []() noexcept {
            LARGE_INTEGER f{};
            return QueryPerformanceFrequency(&f) && f.QuadPart > 0 ? static_cast<std::uint64_t>(f.QuadPart) : 0ULL;
        }();
        if (freq == 0u) return raw;
        const std::uint64_t sec = raw / freq;
        const std::uint64_t rem = raw % freq;
        return sec * 1'000'000'000ULL + (rem * 1'000'000'000ULL) / freq;
    }
#else
    (void)domain;
#endif
    return raw;
}

} // namespace mhf::psp::vk
