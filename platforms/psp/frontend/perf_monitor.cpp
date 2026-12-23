#include "perf_monitor.hpp"

#include "perf/sensors.hpp"

#include <algorithm>
#include <chrono>
#include <utility>
#include <vector>

namespace mhf::psp {

namespace {

using namespace std::chrono_literals;

std::int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

PerfMonitor::PerfMonitor(LiveSettings &live, std::filesystem::path font_directory, const Style &style)
    : live_(live), font_directory_(std::move(font_directory)), style_(style),
      thread_([this](std::stop_token stop) { run(stop); }) {}

void PerfMonitor::set_style(const Style &style) {
    {
        std::lock_guard lock(mutex_);
        if (style == style_) return;
        style_ = style;
        restyled_ = true;
    }
    wake_.notify_one();
}

void PerfMonitor::run(std::stop_token stop) {
    PerfOverlay &perf = live_.perf;
    overlay::PerfPanel panel(font_directory_);
    perf::FrameStats stats;
    perf::Sensors sensors;
    perf::SystemReadings readings;
    std::vector<std::uint32_t> pixels;
    perf.frames.skip();
    perf.on.store(true, std::memory_order_relaxed);

    for (unsigned cycle = 0; !stop.stop_requested(); ++cycle) {
        perf.frames.drain([&](perf::FrameEvent event) { stats.add(event); });
        const std::int64_t now = steady_now_ns();
        Style style;
        {
            std::lock_guard lock(mutex_);
            style = style_;
        }
        if (cycle % 4 == 0) {
            const bool kernel = style.kernel_metrics && style.level == overlay::PerfLevel::full; // only it shows °C
            readings = sensors.read(perf.adapter_luid.load(std::memory_order_relaxed), kernel);
            perf.gpu_mhz.store(static_cast<int>(readings.gpu_mhz.value_or(0.0)), std::memory_order_relaxed);
            perf.gpu_watts.store(static_cast<float>(readings.gpu_watts.value_or(0.0)), std::memory_order_relaxed);
            perf.cpu_watts.store(static_cast<float>(readings.cpu_watts.value_or(0.0)), std::memory_order_relaxed);
            // What the system does not report, the backend's own memory does.
            if (!readings.vram_used) readings.vram_used = perf.vram_used.load(std::memory_order_relaxed);
            if (!readings.vram_total) readings.vram_total = perf.vram_total.load(std::memory_order_relaxed);
            if (readings.vram_total == 0u) readings.vram_used = readings.vram_total = std::nullopt;
        }

        bool drawn = false;
        int width = 0, height = 0;
        if (!style.hidden) {
            overlay::PerfSnapshot s;
            s.frames = stats.summary(now);
            // As Steam detects frame generation from the frames it sees: only what is at work right now.
            if (perf.upscaling.load(std::memory_order_relaxed)) s.upscaler = "FSR4";
            s.system = readings;
            // Its size follows the window's height (1080 lines: 100%), but never wider than the window.
            const std::uint64_t window = live_.window_pixels.load(std::memory_order_relaxed);
            const auto window_w = static_cast<float>(window >> 32u), window_h = static_cast<float>(window & 0xFFFFFFFFu);
            overlay::PerfStyle look{style.level,
                                    static_cast<float>(style.size) / 100.0f * std::max(0.5f, window_h / 1080.0f),
                                    static_cast<float>(style.saturation) / 100.0f,
                                    static_cast<float>(style.opacity) / 100.0f};
            drawn = panel.draw(s, look, pixels, width, height);
            if (drawn && window_w > 0.0f && static_cast<float>(width) > window_w) {
                look.scale *= window_w / static_cast<float>(width);
                drawn = panel.draw(s, look, pixels, width, height);
            }
        }
        {
            std::lock_guard lock(perf.panel.mutex);
            perf.panel.visible = drawn;
            if (drawn) {
                std::swap(perf.panel.pixels, pixels);
                perf.panel.width = width;
                perf.panel.height = height;
                ++perf.panel.generation;
            }
        }

        std::unique_lock lock(mutex_);
        wake_.wait_for(lock, stop, 250ms, [this] { return std::exchange(restyled_, false); });
    }

    perf.on.store(false, std::memory_order_relaxed);
    std::lock_guard lock(perf.panel.mutex);
    perf.panel.visible = false;
}

} // namespace mhf::psp
