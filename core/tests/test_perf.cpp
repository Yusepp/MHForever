// The performance overlay's frame statistics (perf/frame_stats.hpp) and panel (overlay/perf_panel.hpp).

#include "overlay/perf_panel.hpp"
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

// `seconds` of real frames at `fps`, each followed by `generated` evenly spaced generated presents, all reaching the
// screen when `shown`.
FrameStats run(int fps, int generated, int seconds, bool shown) {
    FrameStats stats;
    const std::int64_t period = 1'000'000'000 / fps, step = period / (generated + 1);
    for (std::int64_t t = kStart; t < kStart + seconds * 1'000'000'000LL; t += period) {
        for (int i = 0; i <= generated; ++i) {
            const std::int64_t ns = t + i * step;
            stats.add({ns, i == 0 ? FrameKind::Real : FrameKind::Generated});
            if (shown) stats.add({ns + 2 * kMs, FrameKind::Shown});
        }
    }
    return stats;
}

} // namespace

int main() {
    // Display reports arrive 2 ms after their present.
    const std::int64_t end = kStart + 3'000'000'000LL + 2 * kMs;

    // Frame generation off: real = display, nothing generated.
    auto s = run(60, 0, 3, true).summary(end);
    MHF_CHECK(near(s.real_fps, 60) && near(s.generated_fps, 0) && near(s.display_fps, 60) && s.display_measured);
    MHF_CHECK(near(s.real_ms, 16.67, 0.1) && near(s.display_ms, 16.67, 0.1));

    // x2 and x4: one and three generated presents per real frame.
    s = run(60, 1, 3, true).summary(end);
    MHF_CHECK(near(s.real_fps, 60) && near(s.generated_fps, 60) && near(s.display_fps, 120));
    s = run(60, 3, 3, true).summary(end);
    MHF_CHECK(near(s.real_fps, 60) && near(s.generated_fps, 180) && near(s.display_fps, 240));
    MHF_CHECK(near(s.real_ms, 16.67, 0.1) && near(s.display_ms, 4.17, 0.1));

    // Without display reports the display rate comes from the presents, and says so.
    s = run(60, 1, 3, false).summary(end);
    MHF_CHECK(!s.display_measured && near(s.display_fps, 120));

    // Repeated presents are neither real nor generated.
    {
        FrameStats stats;
        for (int i = 0; i < 120; ++i) {
            stats.add({kStart + i * 16 * kMs, FrameKind::Real});
            stats.add({kStart + i * 16 * kMs + 8 * kMs, FrameKind::Repeated});
        }
        const auto r = stats.summary(kStart + 120 * 16 * kMs);
        MHF_CHECK(near(r.generated_fps, 0) && r.repeated_fps > 50 && near(r.display_fps, r.real_fps + r.repeated_fps, 2));
    }

    // One 100 ms stutter among 16.7 ms frames: kept whole in the graph and the 0.1% low, not in the mean.
    {
        FrameStats stats;
        std::int64_t t = kStart;
        for (int i = 0; i < 300; ++i) {
            t += (i == 200 ? 100 : 16) * kMs + (i == 200 ? 0 : 666'667);
            stats.add({t, FrameKind::Real});
        }
        const auto r = stats.summary(t);
        MHF_CHECK(r.low01_fps && near(*r.low01_fps, 10.0, 0.5));
        MHF_CHECK(r.low1_fps && *r.low1_fps > 50.0);
        std::array<float, 120> columns{};
        stats.graph(false, t, FrameStats::kHistoryNs, columns);
        float peak = 0.0f;
        for (const float c : columns) peak = std::max(peak, c);
        MHF_CHECK(near(peak, 100.0, 0.01));
    }

    // Game ticks.
    {
        FrameStats stats;
        for (int i = 0; i < 90; ++i) stats.add({kStart + i * 33'367'000LL, FrameKind::Tick});
        MHF_CHECK(near(stats.summary(kStart + 89 * 33'367'000LL).tick_hz, 30));
    }

    // The ring hands over events in order, and a new consumer skips what came before it.
    {
        static FrameRing ring;
        ring.push({5, FrameKind::Real});
        ring.skip();
        ring.push({7, FrameKind::Generated});
        ring.push({9, FrameKind::Shown});
        std::vector<FrameEvent> got;
        ring.drain([&](FrameEvent e) { got.push_back(e); });
        MHF_CHECK(got.size() == 2 && got[0].ns == 7 && got[0].kind == FrameKind::Generated && got[1].kind == FrameKind::Shown);
        for (std::size_t i = 0; i < FrameRing::kSize + 10; ++i) ring.push({static_cast<std::int64_t>(i), FrameKind::Real});
        got.clear();
        ring.drain([&](FrameEvent e) { got.push_back(e); });
        MHF_CHECK(got.size() == FrameRing::kSize && got.back().ns == static_cast<std::int64_t>(FrameRing::kSize + 9));
    }

    // The panel: every level and layout draws a panel of its own size; Off draws nothing; N/A where unreported.
    {
        using namespace mhf::overlay;
        PerfPanel panel(MHF_FONT_DIR);
        PerfSnapshot snap;
        snap.frames = run(60, 1, 3, true).summary(end);
        snap.upscaler = "FSR 4 Quality";
        snap.frame_gen = "x2";
        snap.frame_gen_on = true;
        snap.real_graph.assign(120, 16.7f);
        snap.display_graph.assign(120, 8.3f);
        std::vector<std::uint32_t> pixels;
        int w = 0, h = 0;
        MHF_CHECK(!panel.draw(snap, PerfLevel::off, false, 1.0f, pixels, w, h));
        int fps_w = 0, medium_h = 0, full_h = 0, strip_w = 0, strip_h = 0;
        MHF_CHECK(panel.draw(snap, PerfLevel::fps, false, 1.0f, pixels, fps_w, h));
        MHF_CHECK(panel.draw(snap, PerfLevel::medium, false, 1.0f, pixels, w, medium_h));
        MHF_CHECK(panel.draw(snap, PerfLevel::full, false, 1.0f, pixels, w, full_h));
        MHF_CHECK(pixels.size() == static_cast<std::size_t>(w) * static_cast<std::size_t>(full_h));
        MHF_CHECK(panel.draw(snap, PerfLevel::full, true, 1.0f, pixels, strip_w, strip_h));
        MHF_CHECK(fps_w > 0 && medium_h > h && full_h > medium_h && strip_w > w && strip_h < medium_h);
        int big_w = 0, big_h = 0;
        MHF_CHECK(panel.draw(snap, PerfLevel::medium, false, 2.0f, pixels, big_w, big_h) && big_h >= medium_h * 2 - 1);
    }

    return mhf::test::finish("perf");
}
