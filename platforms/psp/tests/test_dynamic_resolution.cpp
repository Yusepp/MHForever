#include "dynamic_resolution.hpp"

#include "check.hpp"

#include <cmath>
#include <cstdint>

int main() {
    using mhf::psp::DynamicResolutionController;

    // 1. Steady load inside deadband (82%..92%) stays rock-solid at 1.0 (zero oscillation).
    {
        DynamicResolutionController drs;
        for (int i = 0; i < 300; ++i) {
            const bool changed = drs.update(7250.0, 8333.3, 1.0f / 120.0f, 0.50f); // ~87.0%
            MHF_CHECK(!changed);
            MHF_CHECK(drs.scale() == 1.0f);
        }
        auto [w, h] = drs.resolve_extent(1920u, 1080u, 0.50f);
        MHF_CHECK(w == 1920u && h == 1080u);
    }

    // 2. Single mild over-budget frame does NOT trigger spurious downscale; 2 consecutive frames do.
    {
        DynamicResolutionController drs;
        // Establish baseline inside deadband.
        for (int i = 0; i < 5; ++i) drs.update(7100.0, 8333.3, 1.0f / 120.0f, 0.50f);
        MHF_CHECK(drs.scale() == 1.0f);

        // One mild over-threshold frame (~95%) should wait for confirmation.
        MHF_CHECK(!drs.update(7900.0, 8333.3, 1.0f / 120.0f, 0.50f));
        MHF_CHECK(drs.scale() == 1.0f);

        // Returning to deadband clears the streak.
        MHF_CHECK(!drs.update(7100.0, 8333.3, 1.0f / 120.0f, 0.50f));
        MHF_CHECK(drs.scale() == 1.0f);

        // Two consecutive mild over-threshold frames trigger a downscale.
        MHF_CHECK(!drs.update(7900.0, 8333.3, 1.0f / 120.0f, 0.50f));
        MHF_CHECK(drs.update(7900.0, 8333.3, 1.0f / 120.0f, 0.50f));
        MHF_CHECK(drs.scale() < 1.0f);
        MHF_CHECK(drs.scale() >= 0.85f);
    }

    // 3. Panic spike (>102% of frame budget) reacts immediately on the very first frame.
    {
        DynamicResolutionController drs;
        drs.update(6000.0, 8333.3, 1.0f / 120.0f, 0.50f);
        const bool dropped = drs.update(11000.0, 8333.3, 1.0f / 120.0f, 0.50f); // 132%
        MHF_CHECK(dropped);
        MHF_CHECK(drs.scale() <= 0.90f);
        MHF_CHECK(drs.scale() >= 0.75f);
    }

    // 4. Sustained overload clamps cleanly at min_scale floor, then recovers smoothly after dwell hold.
    {
        DynamicResolutionController drs;
        constexpr float kMin = 0.70f;
        for (int i = 0; i < 60; ++i) {
            drs.update(14000.0, 8333.3, 1.0f / 60.0f, kMin);
        }
        MHF_CHECK(std::fabs(drs.scale() - kMin) < 1e-4f);

        // Light load (<82%): must NOT step up immediately during the 0.75s dwell window.
        for (int i = 0; i < 36; ++i) { // 0.6s at 60 Hz
            drs.update(4000.0, 8333.3, 1.0f / 60.0f, kMin);
        }
        MHF_CHECK(std::fabs(drs.scale() - kMin) < 1e-4f);

        // Continue light load for 4 seconds: should smoothly climb all the way back to 1.0 without overshooting.
        float prev = drs.scale();
        int step_ups = 0;
        for (int i = 0; i < 240; ++i) {
            if (drs.update(4000.0, 8333.3, 1.0f / 60.0f, kMin)) {
                MHF_CHECK(drs.scale() > prev);
                MHF_CHECK(drs.scale() - prev <= 0.03f); // gentle steps (2.5%)
                prev = drs.scale();
                ++step_ups;
            }
        }
        MHF_CHECK(step_ups >= 8);
        MHF_CHECK(std::fabs(drs.scale() - 1.0f) < 1e-4f);
    }

    // 5. Closed-loop convergence: quadratic pixel workload converges inside [82%, 92%] deadband with zero ping-pong,
    //    maximizing resolution even with mild frame-to-frame jitter.
    {
        DynamicResolutionController drs;
        const double target_us = 8333.3;
        // Workload: 1500 us fixed (BVH/froxels) + 10500 us * scale^2 (12000 us at 1.0x -> ~0.74x..0.775x gives ~87%).
        int changes_in_steady_state = 0;
        for (int i = 0; i < 400; ++i) {
            const float s = drs.scale();
            const double jitter = (i % 5 == 0) ? 250.0 : -60.0;
            const double gpu_us = 1500.0 + 10500.0 * static_cast<double>(s) * static_cast<double>(s) + jitter;
            const bool changed = drs.update(gpu_us, target_us, 1.0f / 120.0f, 0.50f);
            if (i >= 160 && changed) ++changes_in_steady_state;
        }
        MHF_CHECK(drs.scale() >= 0.725f && drs.scale() <= 0.825f);
        MHF_CHECK(changes_in_steady_state == 0);
    }

    // 6. Extent alignment (multiples of 4), FSR4 3.0x floor enforcement, and outlier/invalid input immunity.
    {
        DynamicResolutionController drs;
        for (int i = 0; i < 40; ++i) drs.update(12000.0, 8333.3, 1.0f / 60.0f, 0.50f);
        MHF_CHECK(drs.scale() < 0.75f);

        auto [w, h] = drs.resolve_extent(1920u, 1080u, 0.50f);
        MHF_CHECK(w % 4u == 0u && h % 4u == 0u);
        MHF_CHECK(w >= 960u && w <= 1920u);
        MHF_CHECK(h >= 540u && h <= 1080u);

        // External floor (e.g. FSR4 max 3.0x upscale: disp 1920x1080 -> min 640x360).
        auto [fw, fh] = drs.resolve_extent(960u, 540u, 0.50f, 640u, 360u);
        MHF_CHECK(fw % 4u == 0u && fh % 4u == 0u);
        MHF_CHECK(fw >= 640u && fh >= 360u);

        // Outlier (>100ms stall) and NaN/zero inputs must be ignored without corrupting state.
        const float before = drs.scale();
        MHF_CHECK(!drs.update(250'000.0, 8333.3, 1.0f / 60.0f, 0.50f));
        MHF_CHECK(!drs.update(0.0, 8333.3, 1.0f / 60.0f, 0.50f));
        MHF_CHECK(!drs.update(NAN, 8333.3, 1.0f / 60.0f, 0.50f));
        MHF_CHECK(drs.scale() == before);

        // Reset restores 1.0.
        drs.reset();
        MHF_CHECK(drs.scale() == 1.0f);
    }

    return 0;
}
