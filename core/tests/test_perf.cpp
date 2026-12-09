// The performance overlay's frame statistics (perf/frame_stats.hpp) and panel (overlay/perf_panel.hpp).

#include "overlay/perf_panel.hpp"
#include "perf/cpu_sensor.hpp"
#include "perf/frame_stats.hpp"

#include "check.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

namespace {

using mhf::perf::FrameEvent;
using mhf::perf::FrameKind;
using mhf::perf::FrameRing;
using mhf::perf::FrameStats;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kStart = 1'000'000'000'000;

bool near(double a, double b, double tolerance = 1.0) { return std::abs(a - b) <= tolerance; }

// `seconds` of real frames at `fps`, each followed by `generated` evenly spaced generated presents.
FrameStats run(int fps, int generated, int seconds) {
    FrameStats stats;
    const std::int64_t period = 1'000'000'000 / fps, step = period / (generated + 1);
    for (std::int64_t t = kStart; t < kStart + seconds * 1'000'000'000LL; t += period)
        for (int i = 0; i <= generated; ++i) stats.add({t + i * step, i == 0 ? FrameKind::Real : FrameKind::Generated});
    return stats;
}

} // namespace

int main() {
    const std::int64_t end = kStart + 3'000'000'000LL;

    // Frame generation off, x2 and x4: the real rate stays, the presented rate multiplies, and generated frames are seen.
    auto s = run(60, 0, 3).summary(end);
    MHF_CHECK(near(s.real_fps, 60) && near(s.presented_fps, 60) && !s.generated);
    MHF_CHECK(s.avg_fps && s.max_fps && s.low_fps && near(*s.avg_fps, 60) && near(*s.max_fps, 60) && near(*s.low_fps, 60));
    MHF_CHECK(s.frame_ms && near(*s.frame_ms, 16.7, 0.1));
    s = run(60, 1, 3).summary(end);
    MHF_CHECK(near(s.real_fps, 60) && near(s.presented_fps, 120) && s.generated);
    s = run(60, 3, 3).summary(end);
    MHF_CHECK(near(s.real_fps, 60) && near(s.presented_fps, 240) && s.generated);
    // Frame generation that stepped aside (Auto at the refresh rate): a second later FG is gone.
    MHF_CHECK(!run(60, 1, 3).summary(end + 2'000'000'000LL).generated);
    // Auto at the refresh rate, every present generated and the first of its frame: still 60 real, and FG at work.
    {
        FrameStats stats;
        for (std::int64_t t = kStart; t < end; t += 1'000'000'000 / 60) stats.add({t, FrameKind::RealGenerated});
        const auto r = stats.summary(end);
        MHF_CHECK(near(r.real_fps, 60) && near(r.presented_fps, 60) && r.generated);
    }

    // Five 100 ms stutters among 300 frames of 16.7 ms: the 1% low shows them, the average barely.
    {
        FrameStats stats;
        std::int64_t t = kStart;
        for (int i = 0; i < 300; ++i) {
            const bool stutter = i % 60 == 30;
            t += stutter ? 100 * kMs : 16 * kMs + 666'667;
            stats.add({t, FrameKind::Real});
        }
        const auto r = stats.summary(t);
        MHF_CHECK(r.low_fps && near(*r.low_fps, 10.0, 0.01) && r.max_fps && near(*r.max_fps, 60));
        MHF_CHECK(r.avg_fps && *r.avg_fps > 50.0);
    }

    // The ring hands over events in order, and a new consumer skips what came before it.
    {
        static FrameRing ring;
        ring.push({5, FrameKind::Real});
        ring.skip();
        ring.push({7, FrameKind::Generated});
        ring.push({9, FrameKind::Real});
        std::vector<FrameEvent> got;
        ring.drain([&](FrameEvent e) { got.push_back(e); });
        MHF_CHECK(got.size() == 2 && got[0].ns == 7 && got[0].kind == FrameKind::Generated && got[1].kind == FrameKind::Real);
        for (std::size_t i = 0; i < FrameRing::kSize + 10; ++i) ring.push({static_cast<std::int64_t>(i), FrameKind::Real});
        got.clear();
        ring.drain([&](FrameEvent e) { got.push_back(e); });
        MHF_CHECK(got.size() == FrameRing::kSize && got.back().ns == static_cast<std::int64_t>(FrameRing::kSize + 9));
    }

    // The bar: one line whose width grows with the detail level and the upscaler's tag, whose height follows the scale.
    {
        using namespace mhf::overlay;
        PerfPanel panel(MHF_FONT_DIR);
        PerfSnapshot snap;
        snap.frames = run(60, 1, 3).summary(end);
        snap.system.cpu_percent = 23.0;
        snap.system.gpu_percent = 62.0;
        snap.system.ram_used = 8ull << 30;
        snap.system.ram_total = 32ull << 30;
        std::vector<std::uint32_t> pixels;
        PerfStyle style;
        int widths[4]{}, h = 0, plain_h = 0;
        for (int level = 0; level < 4; ++level) {
            style.level = static_cast<PerfLevel>(level);
            MHF_CHECK(panel.draw(snap, style, pixels, widths[level], h));
            MHF_CHECK(pixels.size() == static_cast<std::size_t>(widths[level]) * static_cast<std::size_t>(h));
            if (level == 0) plain_h = h;
            MHF_CHECK(h == plain_h); // one line at every level
        }
        MHF_CHECK(widths[0] < widths[1] && widths[1] < widths[2] && widths[2] < widths[3]);
        int w = 0;
        snap.upscaler = "FSR4";
        MHF_CHECK(panel.draw(snap, style, pixels, w, h) && w > widths[3]);
        style.scale = 2.0f;
        int big_w = 0, big_h = 0;
        MHF_CHECK(panel.draw(snap, style, pixels, big_w, big_h) && big_h >= plain_h * 2 - 1);
    }

    // The widest bar there is (every reading, a battery, frame generation and the upscaler, three-digit values) fits a
    // 1080p screen at 100%: the monitor shrinks a bar wider than its window, but not on a common screen.
    {
        using namespace mhf::overlay;
        PerfPanel panel(MHF_FONT_DIR);
        PerfSnapshot snap;
        snap.frames = run(60, 1, 3).summary(end);
        snap.upscaler = "FSR4";
        auto &sys = snap.system;
        sys.cpu_percent = sys.cpu_peak_percent = 100.0;
        sys.cpu_ghz = sys.cpu_peak_ghz = 5.75;
        sys.cpu_celsius = sys.gpu_celsius = 105.0;
        sys.ram_used = sys.ram_total = 128ull << 30;
        sys.gpu_percent = 100.0;
        sys.vram_used = sys.vram_total = 32ull << 30;
        sys.cpu_watts = sys.gpu_watts = 575.0;
        sys.battery = mhf::perf::SystemReadings::Battery{.percent = 100.0, .plugged = true, .charging = true, .watts = 100.0, .minutes = 600.0};
        std::vector<std::uint32_t> pixels;
        PerfStyle style;
        style.level = PerfLevel::full;
        int w = 0, h = 0;
        MHF_CHECK(panel.draw(snap, style, pixels, w, h));
        MHF_CHECK(w <= 1920);
    }

    // A laptop or handheld: the battery widens the summary and full bars, and power widens the full one.
    {
        using namespace mhf::overlay;
        PerfPanel panel(MHF_FONT_DIR);
        PerfSnapshot snap;
        snap.frames = run(60, 0, 3).summary(end);
        std::vector<std::uint32_t> pixels;
        PerfStyle style;
        int desk[4]{}, portable[4]{}, h = 0;
        for (int level = 0; level < 4; ++level) {
            style.level = static_cast<PerfLevel>(level);
            snap.system.battery.reset();
            MHF_CHECK(panel.draw(snap, style, pixels, desk[level], h));
            snap.system.battery = mhf::perf::SystemReadings::Battery{72.0, false, false, 11.8, 112.0};
            MHF_CHECK(panel.draw(snap, style, pixels, portable[level], h));
        }
        MHF_CHECK(desk[0] == portable[0] && desk[1] == portable[1]);
        MHF_CHECK(portable[2] > desk[2] && portable[3] > desk[3]);
        style.level = PerfLevel::full;
        int powered = 0;
        snap.system.cpu_watts = 9.4;
        snap.system.gpu_watts = 14.0;
        MHF_CHECK(panel.draw(snap, style, pixels, powered, h) && powered > portable[3]);
    }

    // Windows' sensor service decodes the CPU's registers as Linux's k10temp and coretemp do.
    {
        namespace cs = mhf::perf::cpu_sensor;
        MHF_CHECK(near(cs::amd_tctl(672u << 21u), 84.0, 0.01));             // 672 / 8
        MHF_CHECK(near(cs::amd_tctl((672u << 21u) | 0x80000u), 35.0, 0.01)); // the -49 °C range
        MHF_CHECK(near(cs::amd_tctl((672u << 21u) | 0x30000u), 35.0, 0.01));
        const auto intel = cs::intel_package(35u << 16u, 100u << 16u);       // 35 °C below a TjMax of 100
        MHF_CHECK(intel && near(*intel, 65.0, 0.01));
        MHF_CHECK(!cs::intel_package(35u << 16u, 0u));
    }

    return mhf::test::finish("perf");
}
