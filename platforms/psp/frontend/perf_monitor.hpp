#pragma once

// The performance overlay's worker (LiveSettings::perf). While it lives, the Vulkan backend records frames; four times
// a second the worker reads them, once a second the computer's readings, and draws the bar the backend shows over the
// game. Destroying it takes the bar down.

#include "backends/gpu_common.hpp"
#include "overlay/perf_panel.hpp"

#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <stop_token>
#include <thread>

namespace mhf::psp {

class PerfMonitor {
public:
    struct Style {
        overlay::PerfLevel level = overlay::PerfLevel::single;
        bool kernel_metrics = false; // Windows: the CPU temperature from the sensor service (perf/cpu_sensor.hpp)
        int size = 100, saturation = 100, opacity = 100; // percent
        bool hidden = false;    // the in-game menu is open
        bool operator==(const Style &) const = default;
    };

    PerfMonitor(LiveSettings &live, std::filesystem::path font_directory, const Style &style);
    PerfMonitor(const PerfMonitor &) = delete;
    PerfMonitor &operator=(const PerfMonitor &) = delete;

    // Redraws at once when the style changed.
    void set_style(const Style &style);

private:
    void run(std::stop_token stop);

    LiveSettings &live_;
    std::filesystem::path font_directory_;
    std::mutex mutex_;
    std::condition_variable_any wake_;
    Style style_;          // mutex_
    bool restyled_ = false; // mutex_
    std::jthread thread_;  // last: stopped and joined before the rest is destroyed
};

} // namespace mhf::psp
