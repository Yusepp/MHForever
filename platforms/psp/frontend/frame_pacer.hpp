#pragma once

// Decoupled Independent Frame Pacing & Three-Clock Engine Scheduler (RT64-inspired).
//
// Separates the authoritative 30 Hz PSP simulation clock (`sim_tick_id`) from the unlocked
// host presentation clock (`render_seq_id`) and continuous visual animation clock (`visual_time_sec`):
//
// - `target_fps == 30`:  Native 30 Hz (no intermediate synthesis).
// - `target_fps == 0`:   Uncapped / VRR (synthesizes as fast as GPU + shallow swapchain allow).
// - `target_fps > 30`:   Any arbitrary FPS cap (45, 60, 75, 90, 120, 144, 165, 180, 240, ...),
//                        using drift-free monotonic deadlines instead of rigid 30-multiple subframes.
//
// Stall immunity: `on_sim_tick()` never blocks on presentation, and `should_present()` yields
// immediately when GPU slots are busy or guest GE work is queued, keeping gameplay at 29.97 Hz
// even during severe GPU/swapchain stalls (<30 FPS).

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
    static constexpr int kFrameGenOff = 0;
    static constexpr int kFrameGenAuto = -1; // Continuous unlocked 3D interpolation
    static constexpr long long kDefaultTickUs = 33367; // 29.97 Hz (2 PSP VBlanks)
    static constexpr long long kMinTickUs = 16000;
    static constexpr long long kMaxTickUs = 50000;

    explicit FramePacer(int target_fps = kNativeFps, int frame_gen = -2) noexcept {
        if (frame_gen == -2) {
            set_target_fps(target_fps);
        } else {
            set_frame_gen(frame_gen);
            set_fps_limit(target_fps);
        }
    }

    // Legacy combined setter (maps fps=0 -> Auto+Uncapped, fps=30 -> Off+30, fps>30 -> Auto+fps).
    void set_target_fps(int fps) noexcept {
        if (fps <= 0) {
            set_frame_gen(kFrameGenAuto);
            set_fps_limit(kUncappedFps);
        } else if (fps <= kNativeFps) {
            set_frame_gen(kFrameGenOff);
            set_fps_limit(kNativeFps);
        } else {
            set_frame_gen(kFrameGenAuto);
            set_fps_limit(fps);
        }
    }

    // Frame generation mode: 0 = Off, 2..6 = x2..x6 (1..5 additional interpolated frames per tick), -1 = Auto (unlocked).
    void set_frame_gen(int mode) noexcept {
        if (mode < 0) frame_gen_ = kFrameGenAuto;
        else if (mode <= 1) frame_gen_ = kFrameGenOff;
        else frame_gen_ = std::clamp(mode, 2, 6);
        next_present_at_ = TimePoint{};
    }

    // Independent host FPS cap: 0 = Uncapped (VRR / full speed), 30..360 = host presentation cap.
    void set_fps_limit(int fps) noexcept {
        if (fps <= 0) {
            fps_limit_ = kUncappedFps;
            limit_period_ = Duration::zero();
        } else {
            fps_limit_ = std::clamp(fps, kNativeFps, 360);
            limit_period_ = std::chrono::microseconds(1'000'000LL / fps_limit_);
        }
        next_present_at_ = TimePoint{};
    }

    [[nodiscard]] int frame_gen() const noexcept { return frame_gen_; }
    [[nodiscard]] int fps_limit() const noexcept { return fps_limit_; }
    [[nodiscard]] int target_fps() const noexcept { return fps_limit_; }

    // True when 3D frame generation (x2..x6 or Auto) is enabled.
    [[nodiscard]] bool decoupled() const noexcept { return frame_gen_ != kFrameGenOff; }
    [[nodiscard]] bool uncapped() const noexcept { return frame_gen_ == kFrameGenAuto && fps_limit_ == kUncappedFps; }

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
        presents_in_tick_ = 0u;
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
    // Advances `render_seq_id`, updates monotonic `last_alpha_` and `last_visual_time_sec_`,
    // and schedules the next drift-free presentation deadline (for capped arbitrary FPS).
    void on_present(TimePoint now, float phase, bool paused = false) noexcept {
        const FrameClocks c = clocks_at(now, paused, phase);
        if (blendable_) {
            last_alpha_ = std::clamp(std::max(phase, last_alpha_), 0.0f, 1.0f);
        } else {
            last_alpha_ = 1.0f;
        }
        last_visual_time_sec_ = c.visual_time_sec;
        ++presents_in_tick_;
        on_overlay_present(now);
        const Duration pace_period = effective_period();
        if (pace_period > Duration::zero()) {
            if (next_present_at_.time_since_epoch().count() == 0 || now > next_present_at_ + pace_period * 2) {
                next_present_at_ = now + pace_period;
            } else {
                next_present_at_ += pace_period;
            }
        }
    }

    void on_overlay_present(TimePoint now) noexcept {
        ++render_seq_id_;
        last_present_at_ = now;
        has_present_time_ = true;
    }

    // Returns when the GE/render worker should next wake to synthesize a frame, or std::nullopt if
    // frame generation is off, its per-tick budget is complete, or no blendable scene is available.
    [[nodiscard]] std::optional<TimePoint> next_wakeup(TimePoint now, bool active, bool gpu_slot_ready) const noexcept {
        if (!active || !decoupled() || !blendable_ || !has_tick_time_) return std::nullopt;
        // For fixed multiplier modes (x2..x6), stop once the requested count for this 30 Hz tick is emitted.
        if (frame_gen_ >= 2 && presents_in_tick_ >= static_cast<std::uint32_t>(frame_gen_)) return std::nullopt;
        // Stop synthesizing extra frames once we've already presented the endpoint (alpha >= 0.999)
        // for this sim tick — prevents wasting GPU power presenting identical duplicates during a guest pause.
        if (presents_in_tick_ > 0u && last_alpha_ >= 0.999f) return std::nullopt;
        if (!gpu_slot_ready) {
            // Brief backoff while GPU finishes an in-flight frame; guest GE work still wakes immediately!
            return now + std::chrono::microseconds(500);
        }
        if (effective_period() == Duration::zero()) {
            return present_deadline(now);
        }
        if (next_present_at_.time_since_epoch().count() == 0) {
            return present_deadline(now);
        }
        return std::max(next_present_at_, present_deadline(now));
    }

    // Returns true if a synthesized frame is due right now without starving queued guest GE work.
    [[nodiscard]] bool should_present(TimePoint now, bool active, bool gpu_slot_ready,
                                      bool guest_work_pending) const noexcept {
        if (guest_work_pending || !gpu_slot_ready) return false;
        const auto due = next_wakeup(now, active, gpu_slot_ready);
        return due.has_value() && now >= *due;
    }

    [[nodiscard]] std::uint64_t sim_tick_id() const noexcept { return sim_tick_id_; }
    [[nodiscard]] std::uint64_t render_seq_id() const noexcept { return render_seq_id_; }
    [[nodiscard]] double visual_time_sec() const noexcept { return last_visual_time_sec_; }
    [[nodiscard]] long long tick_period_us() const noexcept { return tick_period_us_; }
    [[nodiscard]] std::uint32_t presents_in_tick() const noexcept { return presents_in_tick_; }
    [[nodiscard]] float last_alpha() const noexcept { return last_alpha_; }

    void reset() noexcept {
        has_tick_time_ = false;
        blendable_ = false;
        last_alpha_ = 0.0f;
        presents_in_tick_ = 0u;
        next_present_at_ = TimePoint{};
    }

private:
    [[nodiscard]] Duration effective_period() const noexcept {
        Duration mult_period = Duration::zero();
        if (frame_gen_ >= 2) {
            mult_period = std::chrono::microseconds(tick_period_us_ / frame_gen_);
        }
        if (limit_period_ > Duration::zero()) {
            return std::max(mult_period, limit_period_);
        }
        return mult_period;
    }

    int frame_gen_{kFrameGenOff};
    int fps_limit_{kNativeFps};
    Duration limit_period_{Duration::zero()};
    TimePoint tick_time_{};
    TimePoint last_present_at_{};
    TimePoint next_present_at_{};
    bool has_tick_time_{false};
    bool has_present_time_{false};
    bool blendable_{false};
    long long tick_period_us_{kDefaultTickUs};
    std::uint64_t sim_tick_id_{0};
    std::uint64_t render_seq_id_{0};
    double last_visual_time_sec_{0.0};
    float last_alpha_{0.0f};
    std::uint32_t presents_in_tick_{0u};
};

} // namespace mhf::psp
