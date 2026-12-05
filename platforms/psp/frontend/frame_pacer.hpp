#pragma once

// Three clocks for host presentation (RT64-inspired): the authoritative 30 Hz PSP simulation clock
// (`sim_tick_id`), the host presentation counter (`render_seq_id`) and the continuous visual
// animation clock (`visual_time_sec`), plus the host FPS limit (0 = uncapped, 30..360 = cap).
// `on_sim_tick()` never blocks on presentation, so gameplay keeps 29.97 Hz through GPU stalls.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <optional>

namespace mhf::psp {

struct FrameClocks {
    std::uint64_t sim_tick_id{0};   // Authoritative 30 Hz guest tick counter (fluid, snow, hit spawns, exposure)
    std::uint64_t render_seq_id{0}; // Per-present monotonic counter (RT blue-noise seed, TAA Halton jitter)
    double visual_time_sec{0.0};    // Continuous game-space visual time in seconds (water, weather, fire, VFX)
    float phase{1.0f};              // Continuous interpolation alpha in [0.0, 1.0] between T_{n-1} and T_n
};

class FramePacer {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;

    static constexpr int kNativeFps = 30;
    static constexpr int kUncappedFps = 0;
    static constexpr long long kDefaultTickUs = 33367; // 29.97 Hz (2 PSP VBlanks)
    static constexpr long long kMinTickUs = 16000;
    static constexpr long long kMaxTickUs = 50000;

    explicit FramePacer(int fps_limit = kNativeFps) noexcept { set_fps_limit(fps_limit); }

    // Independent host FPS cap: 0 = Uncapped (VRR / full speed), 30..360 = host presentation cap.
    void set_fps_limit(int fps) noexcept {
        if (fps <= 0) {
            fps_limit_ = kUncappedFps;
            limit_period_ = Duration::zero();
        } else {
            fps_limit_ = std::clamp(fps, kNativeFps, 360);
            limit_period_ = std::chrono::microseconds(1'000'000LL / fps_limit_);
        }
    }

    [[nodiscard]] int fps_limit() const noexcept { return fps_limit_; }

    [[nodiscard]] TimePoint present_deadline(TimePoint now) const noexcept {
        return has_present_time_ ? std::max(now, last_present_at_ + limit_period_) : now;
    }

    // Called once per authoritative 30 Hz guest flip (after GE decode publishes SceneSnapshot).
    // Updates the EMA-smoothed guest tick period and resets the per-tick monotonic alpha floor.
    void on_sim_tick(TimePoint now, bool blendable) noexcept {
        if (has_tick_time_) {
            const auto dt = std::chrono::duration_cast<std::chrono::microseconds>(now - tick_time_).count();
            if (dt >= kMinTickUs && dt <= kMaxTickUs) {
                const auto ema = (tick_period_us_ * 85LL + dt * 15LL) / 100LL;
                tick_period_us_ = std::clamp(ema, kMinTickUs, kMaxTickUs);
            }
        }
        tick_time_ = now;
        has_tick_time_ = true;
        ++sim_tick_id_;
        blendable_ = blendable;
        last_alpha_ = 0.0f;
    }

    // Computes monotonic continuous alpha in [0.0, 1.0] for the current host wall-clock time.
    // Guarantees:
    // - Never steps backward within the same sim tick (immune to OS timer jitter).
    // - Returns 1.0f when unblendable (cuts, menus, single snapshot) so curr_snap is shown cleanly.
    [[nodiscard]] float compute_alpha(TimePoint now) const noexcept {
        if (!blendable_ || !has_tick_time_) return 1.0f;
        const auto elapsed_us = std::chrono::duration_cast<std::chrono::microseconds>(now - tick_time_).count();
        if (elapsed_us <= 0) return last_alpha_;
        const float raw = static_cast<float>(elapsed_us) / static_cast<float>(std::max(tick_period_us_, 1LL));
        return std::clamp(std::max(raw, last_alpha_), 0.0f, 1.0f);
    }

    // Builds the synchronized 3-clock snapshot for a host render at `now` (or explicit `phase_override`).
    [[nodiscard]] FrameClocks clocks_at(TimePoint now, bool paused = false,
                                        std::optional<float> phase_override = std::nullopt) const noexcept {
        FrameClocks c;
        c.sim_tick_id = sim_tick_id_;
        c.render_seq_id = render_seq_id_;
        c.phase = phase_override ? std::clamp(*phase_override, 0.0f, 1.0f) : compute_alpha(now);
        if (paused) {
            c.visual_time_sec = last_visual_time_sec_;
        } else {
            // Interpolating between T_{n-1} and T_n advances smoothly from (sim_tick_id - 1)/30 to sim_tick_id/30.
            const double base_tick = (blendable_ && sim_tick_id_ > 0u)
                                         ? static_cast<double>(sim_tick_id_ - 1u)
                                         : static_cast<double>(sim_tick_id_);
            const double t_sec = (base_tick + (blendable_ ? static_cast<double>(c.phase) : 0.0)) / 30.0;
            c.visual_time_sec = std::max(t_sec, last_visual_time_sec_);
        }
        return c;
    }

    // Records a completed host presentation at `now` with its actual synthesized `phase`.
    // Advances `render_seq_id` and updates monotonic `last_alpha_` and `last_visual_time_sec_`.
    void on_present(TimePoint now, float phase, bool paused = false) noexcept {
        const FrameClocks c = clocks_at(now, paused, phase);
        if (blendable_) {
            last_alpha_ = std::clamp(std::max(phase, last_alpha_), 0.0f, 1.0f);
        } else {
            last_alpha_ = 1.0f;
        }
        last_visual_time_sec_ = c.visual_time_sec;
        on_overlay_present(now);
    }

    void on_overlay_present(TimePoint now) noexcept {
        ++render_seq_id_;
        last_present_at_ = now;
        has_present_time_ = true;
    }

    [[nodiscard]] std::uint64_t sim_tick_id() const noexcept { return sim_tick_id_; }
    [[nodiscard]] std::uint64_t render_seq_id() const noexcept { return render_seq_id_; }
    [[nodiscard]] double visual_time_sec() const noexcept { return last_visual_time_sec_; }
    [[nodiscard]] long long tick_period_us() const noexcept { return tick_period_us_; }

    void reset() noexcept {
        has_tick_time_ = false;
        blendable_ = false;
        last_alpha_ = 0.0f;
    }

private:
    int fps_limit_{kNativeFps};
    Duration limit_period_{Duration::zero()};
    TimePoint tick_time_{};
    TimePoint last_present_at_{};
    bool has_tick_time_{false};
    bool has_present_time_{false};
    bool blendable_{false};
    long long tick_period_us_{kDefaultTickUs};
    std::uint64_t sim_tick_id_{0};
    std::uint64_t render_seq_id_{0};
    double last_visual_time_sec_{0.0};
    float last_alpha_{0.0f};
};

} // namespace mhf::psp
