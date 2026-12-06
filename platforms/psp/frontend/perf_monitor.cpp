#include "perf_monitor.hpp"

#include "perf/process_usage.hpp"
#include "perf/sensors.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <utility>
#include <vector>

namespace mhf::psp {

namespace {

using namespace std::chrono_literals;

constexpr const char *kFsrQualities[] = {"Native AA", "Ultra Quality", "Quality", "Balanced", "Performance",
                                         "Ultra Performance"};

std::int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

std::pair<int, int> unpack(std::uint64_t pixels) {
    return {static_cast<int>(pixels >> 32u), static_cast<int>(pixels & 0xFFFFFFFFu)};
}

// What the backend measured, as the panel shows it.
void read_backend(const LiveSettings &live, std::int64_t now_ns, overlay::PerfSnapshot &s) {
    const PerfOverlay &perf = live.perf;
    if (live.upscaler_mode.load(std::memory_order_relaxed) == LiveSettings::kUpscalerFsr4) {
        const int quality = std::clamp(live.fsr_quality.load(std::memory_order_relaxed), 0, 5);
        // Chosen is not running: FSR 4 counts only while it upscales frames.
        s.upscaler = now_ns - perf.upscaled_ns.load(std::memory_order_relaxed) < 1'000'000'000
                         ? std::string("FSR 4 ") + kFsrQualities[quality]
                         : "Native (FSR 4 not running)";
    } else {
        s.upscaler = "Native";
    }
    std::tie(s.render_w, s.render_h) = unpack(perf.render_pixels.load(std::memory_order_relaxed));
    std::tie(s.output_w, s.output_h) = unpack(perf.output_pixels.load(std::memory_order_relaxed));
    s.refresh_ms = perf.refresh_us.load(std::memory_order_relaxed) / 1000.0;
    if (const int us = perf.gpu_frame_us.load(std::memory_order_relaxed); us >= 0) s.gpu_ms = us / 1000.0;
    if (const int us = perf.latency_us.load(std::memory_order_relaxed); us >= 0) s.latency_ms = us / 1000.0;
    if (const auto budget = perf.vram_budget.load(std::memory_order_relaxed); budget != 0u) {
        s.vram_bytes = perf.vram_used.load(std::memory_order_relaxed);
        s.vram_total_bytes = budget;
    }
    s.integrated_gpu = perf.integrated_gpu.load(std::memory_order_relaxed);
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
    perf::ProcessSampler process;
    perf::Sensors sensors;
    perf::ProcessUsage usage;
    perf::SensorReadings readings;
    std::array<float, 120> real_graph{}, display_graph{};
    std::vector<std::uint32_t> pixels;
    perf.frames.skip();
    perf.on.store(true, std::memory_order_relaxed);

    for (unsigned cycle = 0; !stop.stop_requested(); ++cycle) {
        perf.frames.drain([&](perf::FrameEvent event) { stats.add(event); });
        const std::int64_t now = steady_now_ns();
        if (cycle % 4 == 0) {
            usage = process.sample();
            readings = sensors.read();
        }
        Style style;
        {
            std::lock_guard lock(mutex_);
            style = style_;
        }

        bool drawn = false;
        int width = 0, height = 0;
        if (!style.hidden) {
            overlay::PerfSnapshot s;
            s.frames = stats.summary(now);
            if (style.level == overlay::PerfLevel::full) {
                stats.graph(false, now, perf::FrameStats::kHistoryNs, real_graph);
                stats.graph(true, now, perf::FrameStats::kHistoryNs, display_graph);
                s.real_graph.assign(real_graph.begin(), real_graph.end());
                s.display_graph.assign(display_graph.begin(), display_graph.end());
            }
            read_backend(live_, now, s);
            s.frame_gen = style.frame_gen == 0 ? "Off" : style.frame_gen == 1 ? "Auto" : "x" + std::to_string(style.frame_gen);
            s.frame_gen_on = style.frame_gen != 0;
            s.cpu_percent = usage.cpu_percent;
            s.ram_bytes = usage.ram_bytes;
            s.ram_total_bytes = usage.ram_total_bytes;
            s.gpu_percent = readings.gpu_busy_percent;
            s.gpu_watts = readings.gpu_watts;
            s.gpu_celsius = readings.gpu_celsius;
            s.cpu_watts = readings.cpu_watts;
            s.cpu_celsius = readings.cpu_celsius;
            s.battery_watts = readings.battery_watts;
            // Its size follows the window's height (1080 lines: 100%), never below three quarters.
            const auto window_h = static_cast<float>(unpack(live_.window_pixels.load(std::memory_order_relaxed)).second);
            const float scale = static_cast<float>(style.size) / 100.0f * std::max(0.75f, window_h / 1080.0f);
            drawn = panel.draw(s, style.level, style.horizontal, scale, pixels, width, height);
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
