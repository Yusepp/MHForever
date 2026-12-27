#pragma once

// The host's frame clocks: the game's own 30 Hz tick (`sim_tick_id`, with its measured period), a counter of
// presented frames (`render_seq_id`) and the host FPS limit (1 = Auto, 0 = uncapped, 30..360 = cap). Native frames take their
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
    static constexpr int kAutoFps = 1; // VRR: a cap just under the refresh; a fixed or unknown refresh: uncapped
    static constexpr int kMinFpsLimit = 30, kMaxFpsLimit = 360;
    static constexpr long long kDefaultTickUs = 33367; // 29.97 Hz (2 PSP VBlanks)
    static constexpr long long kMinTickUs = 16000;
    static constexpr long long kMaxTickUs = 50000;

    explicit FramePacer(int fps_limit = kUncappedFps) noexcept { set_fps_limit(fps_limit); }

    // The FPS limit on native frames: 1 = Auto, 0 = Off (full speed), 30..360 = cap.
    void set_fps_limit(int fps) noexcept {
        fps_limit_ = fps == kAutoFps ? kAutoFps : fps <= 0 ? kUncappedFps : std::clamp(fps, kMinFpsLimit, kMaxFpsLimit);
        update_period();
    }

    // The display, for Auto: under VRR it caps at refresh - refresh^2/3600 (NVIDIA Reflex's margin: 171 fps at
    // 180 Hz, 138 at 144 Hz), so frames stay inside the VRR range and never queue behind V-Sync.
    // On fixed-refresh displays (vrr=false), cap at refresh_hz so Auto does not burn GPU rendering dropped frames.
    void set_display(bool vrr, double refresh_hz) noexcept {
        auto_cap_fps_ = refresh_hz >= 30.0 ? (vrr ? refresh_hz - refresh_hz * refresh_hz / 3600.0 : refresh_hz) : 0.0;
        refresh_fps_ = refresh_hz;
        display_fps_ = auto_cap_fps_ > 0.0 ? auto_cap_fps_ : refresh_hz;
        update_period();
    }

    // The setting (Auto, Uncapped or a cap) and the cap in force (0 = none; Auto's depends on the display).
    [[nodiscard]] int fps_limit() const noexcept { return fps_limit_; }
    [[nodiscard]] double cap_fps() const noexcept {
        return fps_limit_ == kAutoFps ? auto_cap_fps_ : static_cast<double>(fps_limit_);
    }
    [[nodiscard]] bool capped() const noexcept { return limit_period_ > Duration::zero(); }

    // The cap on the frames shown with frame generation, unless past_refresh() lets it be the limit alone: the limit,
    // and never more than the display shows (its refresh, or Auto's cap under VRR). Frames past that are dropped
    // unevenly, so motion judders and their cost is wasted. 0 = none (no limit and an unknown refresh).
    // `every_refresh`: the display itself spaces the frames, one each refresh, so only a set limit is below that. The
    // VRR cap there would leave a refresh without a new frame several times a second.
    [[nodiscard]] double generated_cap_fps(bool every_refresh) const noexcept {
        const double cap = every_refresh && fps_limit_ == kAutoFps ? 0.0 : cap_fps();
        const double display = every_refresh ? refresh_fps_ : display_fps_;
        return cap > 0.0 && display > 0.0 ? std::min(cap, display) : std::max(cap, display);
    }

    // Whether the limit lets xN make more frames than the display shows: none at all, or one above the refresh. Lower
    // input delay, as in games without V-Sync, for less even motion: each refresh shows the newest frame.
    [[nodiscard]] bool past_refresh() const noexcept {
        return fps_limit_ == kUncappedFps ||
               (fps_limit_ != kAutoFps && refresh_fps_ > 0.0 && fps_limit_ > refresh_fps_ * 1.005);
    }

    // When to start rendering the next frame so it is done just as the cap lets it show: the deadline less the
    // measured render time. Sampling the camera that late, rather than rendering early and holding the finished frame,
    // keeps the shown frame as new as possible (the latency NVIDIA Reflex removes). Uncapped: now.
    [[nodiscard]] TimePoint render_start_due(TimePoint now, Duration render_cost) const noexcept {
        if (!capped() || !has_present_time_) return now;
        return std::max(now, last_present_at_ + limit_period_ - render_cost);
    }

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

    // Records a present at `now`: the next one is due a limit period later. One a little past its deadline keeps the
    // grid, so late wake-ups and single slow frames do not add up to a rate below the limit.
    void on_present(TimePoint now) noexcept {
        ++render_seq_id_;
        const auto due = last_present_at_ + limit_period_;
        const bool on_time = capped() && has_present_time_ && now >= due && now - due < present_slack_;
        last_present_at_ = on_time ? due : now;
        has_present_time_ = true;
    }

    [[nodiscard]] std::uint64_t sim_tick_id() const noexcept { return sim_tick_id_; }
    [[nodiscard]] std::uint64_t render_seq_id() const noexcept { return render_seq_id_; }
    [[nodiscard]] long long tick_period_us() const noexcept { return tick_period_us_; }

    // Forgets the last tick (menus, area changes): the next tick does not count toward the period.
    void reset() noexcept { has_tick_time_ = false; }

private:
    void update_period() noexcept {
        set_limit_period();
        // How late a present may be and still let the next one catch up to the grid: never so late that the two would
        // be less than a refresh apart, since the display could not show both.
        const Duration refresh = display_fps_ > 0.0
            ? std::chrono::duration_cast<Duration>(std::chrono::duration<double>(1.0 / display_fps_)) : limit_period_;
        present_slack_ = std::clamp<Duration>(limit_period_ - refresh, std::chrono::milliseconds(1),
                                              std::max<Duration>(limit_period_ / 2, std::chrono::milliseconds(1)));
    }
    void set_limit_period() noexcept {
        if (fps_limit_ >= kMinFpsLimit) {
            limit_period_ = std::chrono::microseconds(1'000'000LL / fps_limit_);
        } else {
            const double fps = cap_fps();
            limit_period_ = fps > 0.0 ? std::chrono::duration_cast<Duration>(std::chrono::duration<double>(1.0 / fps))
                                      : Duration::zero();
        }
    }

    int fps_limit_{kUncappedFps};
    double auto_cap_fps_{0.0};
    double display_fps_{0.0}; // the most frames the display shows evenly: Auto's cap under VRR, else its refresh
    double refresh_fps_ = 0.0; // the display's refresh, 0 = unknown
    Duration limit_period_{Duration::zero()};
    Duration present_slack_{std::chrono::milliseconds(1)};
    TimePoint tick_time_{};
    TimePoint last_present_at_{};
    bool has_tick_time_{false};
    bool has_present_time_{false};
    long long tick_period_us_{kDefaultTickUs};
    std::uint64_t sim_tick_id_{0};
    std::uint64_t render_seq_id_{0};
};

} // namespace mhf::psp
