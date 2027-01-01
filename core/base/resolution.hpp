#pragma once

#include <algorithm>
#include <cmath>
#include <string>

namespace mhf {

struct Resolution {
    int width;
    int height;
};

// Native 3D internal resolutions for scale tiers 1..11 (standard PC display heights, adapting width
// automatically when widescreen/ultrawide `aspect` exceeds the PSP's 480:272).
// Tier 11 (900p) is appended so existing saved scale indices 1..10 keep their exact meaning.
inline constexpr int kResolutionTierCount = 11;
inline constexpr int kResolutionOrder[kResolutionTierCount] = {1, 2, 3, 11, 4, 5, 6, 7, 8, 9, 10};

[[nodiscard]] inline int resolution_order_index(int scale) {
    const int clamped = std::clamp(scale, 1, kResolutionTierCount);
    for (int i = 0; i < kResolutionTierCount; ++i) {
        if (kResolutionOrder[i] == clamped) return i;
    }
    return 0;
}

[[nodiscard]] inline int resolution_scale_at(int index) {
    return kResolutionOrder[std::clamp(index, 0, kResolutionTierCount - 1)];
}

// Integer PSP guest-target multiplier (480*k x 272*k) for scale tiers 1..11.
// Tiers 1..10 use 1..10 directly; tier 11 (900p, 1600x900) sits between 720p (3x) and 1080p (4x) and uses 3x (1440x816).
[[nodiscard]] inline int guest_scale(int scale) {
    const int clamped = std::clamp(scale, 1, kResolutionTierCount);
    return clamped == 11 ? 3 : clamped;
}

[[nodiscard]] inline Resolution native_resolution(int scale, float aspect = 0.0f) {
    static constexpr Resolution kTiers[kResolutionTierCount] = {
        {480, 272},   // 1: 272p (PSP native)
        {960, 540},   // 2: 540p (qHD)
        {1280, 720},  // 3: 720p (HD)
        {1920, 1080}, // 4: 1080p (Full HD, default)
        {2560, 1440}, // 5: 1440p (QHD)
        {2880, 1620}, // 6: 1620p
        {3200, 1800}, // 7: 1800p (QHD+)
        {3840, 2160}, // 8: 4K (UHD)
        {4320, 2430}, // 9: 2430p
        {5120, 2880}, // 10: 5K
        {1600, 900},  // 11: 900p (HD+)
    };
    const Resolution base = kTiers[std::clamp(scale, 1, kResolutionTierCount) - 1];
    constexpr float kPspAspect = 480.0f / 272.0f;
    if (aspect > kPspAspect + 0.01f) {
        const int wide_w = (static_cast<int>(std::lround(static_cast<float>(base.height) * aspect)) + 1) & ~1;
        return {std::clamp(wide_w, base.width, 8192), base.height};
    }
    return base;
}

[[nodiscard]] inline std::string resolution_name(int scale) {
    static constexpr const char *kNames[kResolutionTierCount] = {
        "272p", "540p", "720p", "1080p", "1440p", "1620p", "1800p", "4K", "2430p", "5K", "900p",
    };
    return kNames[std::clamp(scale, 1, kResolutionTierCount) - 1];
}

} // namespace mhf
