#pragma once

// The host's frame clocks: the game's own 30 Hz tick (`sim_tick_id`, with its measured period), a counter of
// presented frames (`render_seq_id`) and the host FPS limit (0 = uncapped, 60..360 = cap). Native frames take their
// position between two ticks from the render worker's camera window, not from here. `on_sim_tick()` never blocks on
// presentation, so gameplay keeps 29.97 Hz through GPU stalls.

#include <algorithm>
#include <chrono>
#include <cstdint>

namespace mhf::psp {

class FramePacer {
public:
    using Clock = std::chrono::steady_clock;
    using TimePoint = Clock::time_point;
    using Duration = Clock::duration;

    static constexpr int kNativeFps = 30;
    static constexpr int kUncappedFps = 0;
    static constexpr int kMinFpsLimit = 60, kMaxFpsLimit = 360;
    static constexpr long long kDefaultTickUs = 33367; // 29.97 Hz (2 PSP VBlanks)
    static constexpr long long kMinTickUs = 16000;
    static constexpr long long kMaxTickUs = 50000;

    explicit FramePacer(int fps_limit = kUncappedFps) noexcept { set_fps_limit(fps_limit); }

    // The FPS limit on native frames: 0 = Uncapped (VRR / full speed), 60..360 = cap.
    void set_fps_limit(int fps) noexcept {
        if (fps <= 0) {
            fps_limit_ = kUncappedFps;
            limit_period_ = Duration::zero();
        } else {
            fps_limit_ = std::clamp(fps, kMinFpsLimit, kMaxFpsLimit);
            limit_period_ = std::chrono::microseconds(1'000'000LL / fps_limit_);
        }
    }

    [[nodiscard]] int fps_limit() const noexcept { return fps_limit_; }

    [[nodiscard]] TimePoint present_deadline(TimePoint now) const noexcept {
        return has_present_time_ ? std::max(now, last_present_at_ + limit_period_) : now;
    }

    // Called once per 30 Hz guest flip: counts the tick and updates its EMA-smoothed period.
    void on_sim_tick(TimePoint now) noexcept {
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
    }

    // Records a present at `now`: the next one is due a limit period later.
    void on_present(TimePoint now) noexcept {
        ++render_seq_id_;
        last_present_at_ = now;
        has_present_time_ = true;
    }

    [[nodiscard]] std::uint64_t sim_tick_id() const noexcept { return sim_tick_id_; }
    [[nodiscard]] std::uint64_t render_seq_id() const noexcept { return render_seq_id_; }
    [[nodiscard]] long long tick_period_us() const noexcept { return tick_period_us_; }

    // Forgets the last tick (menus, area changes): the next tick does not count toward the period.
    void reset() noexcept { has_tick_time_ = false; }

private:
    int fps_limit_{kUncappedFps};
    Duration limit_period_{Duration::zero()};
    TimePoint tick_time_{};
    TimePoint last_present_at_{};
    bool has_tick_time_{false};
    bool has_present_time_{false};
    long long tick_period_us_{kDefaultTickUs};
    std::uint64_t sim_tick_id_{0};
    std::uint64_t render_seq_id_{0};
};

} // namespace mhf::psp
