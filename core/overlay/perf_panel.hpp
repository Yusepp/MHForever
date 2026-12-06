#pragma once

// The performance overlay's panel: draws a PerfSnapshot at one of three detail levels, as a column (MangoHud-like) or a
// row (Steam-like), into an image only as large as the panel. Values a source did not report are drawn as N/A.

#include "overlay/painter.hpp"
#include "perf/frame_stats.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mhf::overlay {

enum class PerfLevel { off, fps, medium, full };

struct PerfSnapshot {
    perf::FrameSummary frames;
    std::vector<float> real_graph, display_graph; // FrameStats::graph columns of the last 10 seconds (Full)
    double refresh_ms = 0.0;                      // the graphs' reference line, 0 when unknown
    std::string upscaler;                         // "FSR 4 Quality", "Native", "Native (FSR 4 not running)"
    std::string upscaler_detail;                  // the FSR provider (Full), empty when none
    std::string frame_gen;                        // "Off", "Auto", "x2"
    bool frame_gen_on = false;
    int render_w = 0, render_h = 0, output_w = 0, output_h = 0;
    std::optional<double> cpu_percent, gpu_percent, gpu_ms, latency_ms;
    std::optional<std::uint64_t> ram_bytes, ram_total_bytes, vram_bytes, vram_total_bytes;
    bool integrated_gpu = false; // its "VRAM" is shared memory and its power reading covers the whole chip
    std::optional<double> gpu_watts, gpu_celsius, cpu_watts, cpu_celsius, battery_watts;
};

class PerfPanel {
public:
    // `font_directory` as for Painter.
    explicit PerfPanel(const std::filesystem::path &font_directory);

    // Draws `s` into `pixels` (premultiplied RGBA, `width` x `height`, sized to the panel) at `scale` pixels per
    // logical unit. False when the level is off or no font could be loaded.
    bool draw(const PerfSnapshot &s, PerfLevel level, bool horizontal, float scale, std::vector<std::uint32_t> &pixels,
              int &width, int &height);

private:
    Painter painter_;
};

} // namespace mhf::overlay
