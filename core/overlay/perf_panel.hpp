#pragma once

// The performance overlay's panel, in the look of Steam's in-game performance monitor: one line on a black bar,
//   FSR4 | FG 212 | FPS 106 AVG 104 MAX 139 1% 83 9.4ms | CPU 55%/↑111% 4.47/↑5.11 GHz | GPU 62% 30°C 10.8/23.6 GB | RAM 31.7/61.6 GB
// at Steam's four detail levels. It draws into an image only as large as the bar; a value the system did not report is
// left out.

#include "overlay/painter.hpp"
#include "perf/frame_stats.hpp"
#include "perf/sensors.hpp"

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mhf::overlay {

enum class PerfLevel {
    single,  // FPS Single Value
    details, // FPS Details: the upscaler, frame generation, frame rates and the frame time
    summary, // FPS Details, CPU & GPU Utilization, and the battery on a laptop or handheld
    full,    // FPS, CPU, GPU & RAM Full Details: temperatures, power, clocks, memory, the battery's draw
};

struct PerfStyle {
    PerfLevel level = PerfLevel::single;
    float scale = 1.0f;        // pixels per logical unit
    float saturation = 1.0f;   // Text contrast/saturation, 0..1
    float opacity = 1.0f;      // Background opacity, 0..1
};

struct PerfSnapshot {
    perf::FrameSummary frames; // its `generated`: frame generation's rate (real and generated) comes first, as "FG"
    std::string upscaler;      // the upscaler at work ("FSR4"), empty for none
    perf::SystemReadings system;
};

class PerfPanel {
public:
    // `font_directory` holds the Selawik faces (and Liberation Sans for the arrows).
    explicit PerfPanel(const std::filesystem::path &font_directory);

    // Draws `s` into `pixels` (premultiplied RGBA, `width` x `height`, sized to the bar). False when no font loaded.
    bool draw(const PerfSnapshot &s, const PerfStyle &style, std::vector<std::uint32_t> &pixels, int &width, int &height);

private:
    Painter painter_;
};

} // namespace mhf::overlay
