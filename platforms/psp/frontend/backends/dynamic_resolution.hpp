#pragma once

// GPU-timestamp-driven Dynamic Resolution Scaling (DRS) controller.
//
// Industry-standard proportional + asymmetric-hysteresis feedback control (Insomniac / UE5 / FidelityFX DRS):
// - Driven strictly by measured GPU execution time (never wall-clock CPU/compositor waits).
// - Deadband [kUpscaleThreshold, kDownscaleThreshold] prevents ping-pong oscillation under steady load.
// - Fast quadratic downscale (pixel workload ~ scale^2) reacts in 1-2 frames (or 1 frame on panic > 105%) to
//   absorb heavy VFX / fog / combat / RT spikes before frames drop.
// - Conservative upscale waits for sustained headroom (dwell hold + step cooldown) and steps up gently (+2.5%)
//   to keep FSR4 and temporal AO/GI/shadow histories rock-solid.
// - Output render extents are quantized to discrete scale steps and aligned to multiples of 4 pixels so half-res
//   (GTAO, RT, ground mist, water reflections, FG motion field) and quarter-res (Bloom, SSGI) stay exact.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <utility>

namespace mhf::psp {

class DynamicResolutionController {
public:
    struct Config {
        float downscale_threshold = 0.92f; // GPU util fraction of frame budget to start scaling down
        float panic_threshold = 1.02f;     // immediate single-frame downscale when GPU exceeds budget
        float upscale_threshold = 0.82f;   // smoothed GPU util fraction of budget required to step back up
        float target_utilization = 0.87f;  // target util inside deadband when solving proportional scale
        float fast_ema_alpha = 0.35f;      // fast tracker for spikes (~2 frames)
        float slow_ema_alpha = 0.12f;      // smoothed baseline for conservative upscaling
        float max_down_step = 0.12f;       // max scale drop per normal step
        float panic_down_step = 0.20f;     // max scale drop on a budget-exceeding spike
        float max_up_step = 0.025f;        // gentle step-up (+2.5%) to preserve temporal stability
        float step_quant = 0.025f;         // discrete notch size (2.5% = 40 clean levels)
        float upscale_hold_sec = 0.75f;    // sustained headroom required after a downscale before stepping up
        float upscale_cooldown_sec = 0.20f; // minimum interval between consecutive upscale steps
        int downscale_confirm_frames = 2;  // consecutive over-threshold frames before normal downscale
        float downscale_damp = 0.75f;      // damping toward proportional target (accounts for fixed-cost passes)
    };

    DynamicResolutionController() = default;
    explicit DynamicResolutionController(const Config &cfg) noexcept : cfg_(cfg) {}

    void reset() noexcept {
        scale_ = 1.0f;
        fast_util_ = 0.0f;
        slow_util_ = 0.0f;
        initialized_ = false;
        over_budget_streak_ = 0;
        under_budget_sec_ = 0.0f;
        since_downscale_sec_ = 0.0f;
        since_upscale_sec_ = 0.0f;
        last_gpu_us_ = 0.0;
        last_target_us_ = 0.0;
    }

    // Feeds one retired native frame's measured GPU busy time (in microseconds) and active frame budget
    // (in microseconds), advancing the dynamic resolution scale within [min_scale, 1.0].
    // Returns true when the active scale changed.
    bool update(double gpu_busy_us, double target_frame_us, float dt_sec, float min_scale) noexcept {
        const float clamped_min = std::clamp(min_scale, 0.50f, 1.0f);
        const float prev_scale = scale_;
        if (scale_ < clamped_min) scale_ = clamped_min;

        if (!(gpu_busy_us > 0.0) || !(target_frame_us > 0.0) || !std::isfinite(gpu_busy_us) ||
            !std::isfinite(target_frame_us)) {
            return scale_ != prev_scale;
        }
        // Ignore implausible outliers (e.g. compositor stall / resume from sleep > 100 ms).
        if (gpu_busy_us > 100'000.0) return scale_ != prev_scale;

        const float dt = std::clamp(std::isfinite(dt_sec) ? dt_sec : 0.016f, 0.001f, 0.25f);
        const float util = static_cast<float>(gpu_busy_us / target_frame_us);
        last_gpu_us_ = gpu_busy_us;
        last_target_us_ = target_frame_us;

        if (!initialized_) {
            fast_util_ = util;
            slow_util_ = util;
            initialized_ = true;
        } else {
            fast_util_ += (util - fast_util_) * cfg_.fast_ema_alpha;
            slow_util_ += (util - slow_util_) * cfg_.slow_ema_alpha;
        }

        since_downscale_sec_ += dt;
        since_upscale_sec_ += dt;

        const bool panic = util >= cfg_.panic_threshold;
        const bool over_budget = panic || fast_util_ >= cfg_.downscale_threshold || util >= cfg_.downscale_threshold;

        if (over_budget) {
            ++over_budget_streak_;
            under_budget_sec_ = 0.0f;
            if (panic || over_budget_streak_ >= cfg_.downscale_confirm_frames) {
                const float measured_util = panic ? std::max(util, fast_util_) : std::max(fast_util_, util * 0.95f);
                // Pixel count scales as scale^2 -> scale_goal = scale * sqrt(target_util / measured_util).
                const float ratio = std::sqrt(cfg_.target_utilization / std::max(measured_util, 1e-4f));
                const float raw_target = scale_ * ratio;
                const float damp = panic ? 1.0f : cfg_.downscale_damp;
                const float desired = scale_ + (raw_target - scale_) * damp;
                const float max_drop = panic ? cfg_.panic_down_step : cfg_.max_down_step;
                const float min_drop = cfg_.step_quant;
                const float drop = std::clamp(scale_ - desired, min_drop, max_drop);
                const float next = quantize_down(std::max(clamped_min, scale_ - drop), clamped_min);
                if (next < scale_) {
                    scale_ = next;
                    since_downscale_sec_ = 0.0f;
                    over_budget_streak_ = 0;
                    // Pull EMAs down proportionally to the pixel reduction we just requested so we don't
                    // double-react while the previous in-flight frame retires at the old resolution.
                    const float area_ratio = (scale_ * scale_) / std::max(prev_scale * prev_scale, 1e-4f);
                    const float pred_mul = std::clamp(0.30f + 0.70f * area_ratio, 0.50f, 1.0f);
                    fast_util_ *= pred_mul;
                    slow_util_ *= pred_mul;
                }
            }
            return scale_ != prev_scale;
        }

        over_budget_streak_ = 0;

        // Inside deadband or still recovering from a spike: hold steady (zero oscillation).
        // Gate upscaling on smoothed utilization so single-frame jitter does not stall climbing back to max res.
        if (slow_util_ <= cfg_.upscale_threshold && fast_util_ <= cfg_.upscale_threshold + 0.03f) {
            under_budget_sec_ += dt;
            if (scale_ < 1.0f && under_budget_sec_ >= cfg_.upscale_hold_sec &&
                since_downscale_sec_ >= cfg_.upscale_hold_sec &&
                since_upscale_sec_ >= cfg_.upscale_cooldown_sec) {
                const float next = quantize_up(std::min(1.0f, scale_ + cfg_.max_up_step), clamped_min);
                if (next > scale_) {
                    scale_ = next;
                    since_upscale_sec_ = 0.0f;
                    // Anticipate the slight workload increase from stepping up.
                    const float area_ratio = (scale_ * scale_) / std::max(prev_scale * prev_scale, 1e-4f);
                    const float pred_mul = std::clamp(0.30f + 0.70f * area_ratio, 1.0f, 1.25f);
                    fast_util_ *= pred_mul;
                    slow_util_ *= pred_mul;
                }
            }
        } else {
            // In deadband: gently decay under-budget timer instead of hard-resetting on a single noisy frame.
            under_budget_sec_ = std::max(0.0f, under_budget_sec_ - dt);
        }

        return scale_ != prev_scale;
    }

    // Resolves active render dimensions inside ceiling [max_w x max_h], aligned to multiples of 4 pixels so
    // half-resolution (GTAO, RT, ground mist, water reflections, FG motion field) and quarter-resolution
    // (Bloom, SSGI) buffers divide evenly without fractional drift.
    // `min_w_floor` / `min_h_floor` enforce hard external floors (e.g. FSR4's 3.0x max upscale ratio).
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> resolve_extent(
        std::uint32_t max_w, std::uint32_t max_h, float min_scale,
        std::uint32_t min_w_floor = 64u, std::uint32_t min_h_floor = 64u) const noexcept {
        if (max_w <= 64u || max_h <= 64u) return {std::max(max_w, 1u), std::max(max_h, 1u)};
        const float clamped_min = std::clamp(min_scale, 0.50f, 1.0f);
        const float s = std::clamp(scale_, clamped_min, 1.0f);
        if (s >= 0.999f) return {max_w, max_h};

        auto align4 = [](std::uint32_t v, std::uint32_t lo, std::uint32_t hi) noexcept -> std::uint32_t {
            if (lo >= hi) return hi;
            const std::uint32_t rounded = (v + 2u) & ~3u;
            const std::uint32_t lo_a = std::min((lo + 3u) & ~3u, hi);
            return std::clamp(rounded, lo_a, hi);
        };

        const std::uint32_t min_w = std::max({64u, min_w_floor,
                                              static_cast<std::uint32_t>(std::ceil(static_cast<float>(max_w) * clamped_min))});
        const std::uint32_t min_h = std::max({64u, min_h_floor,
                                              static_cast<std::uint32_t>(std::ceil(static_cast<float>(max_h) * clamped_min))});
        const auto target_w = static_cast<std::uint32_t>(std::lround(static_cast<float>(max_w) * s));
        const auto target_h = static_cast<std::uint32_t>(std::lround(static_cast<float>(max_h) * s));
        return {align4(target_w, min_w, max_w), align4(target_h, min_h, max_h)};
    }

    [[nodiscard]] float scale() const noexcept { return scale_; }
    [[nodiscard]] float fast_utilization() const noexcept { return fast_util_; }
    [[nodiscard]] float slow_utilization() const noexcept { return slow_util_; }
    [[nodiscard]] double last_gpu_us() const noexcept { return last_gpu_us_; }
    [[nodiscard]] double last_target_us() const noexcept { return last_target_us_; }
    [[nodiscard]] const Config &config() const noexcept { return cfg_; }

private:
    [[nodiscard]] float quantize_down(float v, float min_scale) const noexcept {
        const float q = cfg_.step_quant;
        if (q <= 0.0f) return std::clamp(v, min_scale, 1.0f);
        const float stepped = std::floor((v + 1e-4f) / q) * q;
        return std::clamp(stepped, min_scale, 1.0f);
    }

    [[nodiscard]] float quantize_up(float v, float min_scale) const noexcept {
        const float q = cfg_.step_quant;
        if (q <= 0.0f) return std::clamp(v, min_scale, 1.0f);
        const float stepped = std::ceil((v - 1e-4f) / q) * q;
        return std::clamp(stepped, min_scale, 1.0f);
    }

    Config cfg_{};
    float scale_ = 1.0f;
    float fast_util_ = 0.0f;
    float slow_util_ = 0.0f;
    bool initialized_ = false;
    int over_budget_streak_ = 0;
    float under_budget_sec_ = 0.0f;
    float since_downscale_sec_ = 0.0f;
    float since_upscale_sec_ = 0.0f;
    double last_gpu_us_ = 0.0;
    double last_target_us_ = 0.0;
};

} // namespace mhf::psp
