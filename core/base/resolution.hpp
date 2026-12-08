#pragma once

#include <string>

namespace mhf {

// The name of an internal resolution, `scale` times the PSP's 480x272, as a display's is named: by its height
// ("544p"), and by the usual name where it is that within 1% ("1080p" for 1088, "4K" for 2176).
[[nodiscard]] inline std::string resolution_name(int scale) {
    const int height = 272 * scale;
    if (height == 1088) return "1080p";
    if (height == 2176) return "4K";
    return std::to_string(height) + "p";
}

} // namespace mhf
