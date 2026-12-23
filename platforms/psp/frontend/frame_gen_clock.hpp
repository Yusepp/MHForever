#pragma once

// The content clock of Auto frame generation: which moment each shown frame stands for. Real frames arrive at uneven
// times, the display takes one frame per period, and motion is even only when every frame advances by the same content
// time. So nothing is snapped or skipped: the step runs up to 3% long or short, which nobody sees, to keep the queue
// just long enough that the next real frame is ready before the display runs out.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

namespace mhf::psp {

class FrameGenClock {
public:
    static constexpr std::int64_t kMarginNs = 3'000'000; // how early a real frame should be ready

    // The next frames between real frames A and B (content times `a` < `b`), as positions from A (0) to B (1).
    // `now` and `queued`: the frames still waiting for the display, which may be more than this clock expects.
    // `slip`: how much further apart to show them, to drain what waits in the display itself (DisplayQueue).
    template <std::size_t N>
    std::uint32_t plan(std::int64_t a, std::int64_t b, std::int64_t period, std::int64_t now, std::size_t queued,
                       std::int64_t slip, std::array<float, N> &phases) noexcept {
        const auto waiting = static_cast<std::int64_t>(queued) - pending_;
        if (covered_until_ != 0 && now + waiting * period > covered_until_) {
            spare_ns_ += now + waiting * period - covered_until_; // the display fell behind
            covered_until_ = now + waiting * period;
        }
        // Only a stall leaves this much: drop it at once rather than show old frames for seconds.
        if (spare_ns_ > 4 * period) {
            content_ns_ += spare_ns_;
            spare_ns_ = 0;
        }
        const std::int64_t catch_up = std::clamp(spare_ns_ / 32, -period * 3 / 100, period * 3 / 100);
        const std::int64_t step = period + (slip > 0 ? std::max(catch_up, slip) : catch_up);
        content_ns_ = std::max(content_ns_, a - step); // content older than A can no longer be shown
        std::uint32_t count = 0;
        while (count < N && content_ns_ + step <= b + period / 32) {
            content_ns_ += step;
            const double t = static_cast<double>(content_ns_ - a) / static_cast<double>(b - a);
            phases[count++] = t >= 0.999 ? 1.0f : static_cast<float>(std::max(t, 0.0));
        }
        if (count == N && phases[N - 1u] < 1.0f) { // the bundle is full: B ends it
            phases[N - 1u] = 1.0f;
            content_ns_ = b;
        }
        spare_ns_ -= static_cast<std::int64_t>(count) * catch_up;
        pending_ += count;
        return count;
    }

    // A plan's `count` frames are done on the GPU: how long before the display would have run out?
    void on_ready(std::int64_t ready, std::uint32_t count, std::int64_t period) noexcept {
        if (covered_until_ != 0) {
            const std::int64_t spare = std::max<std::int64_t>(covered_until_ - ready, 0) - kMarginNs;
            // Follows the worst case at once and forgets it over a few seconds.
            spare_ns_ = spare < spare_ns_ ? spare : spare_ns_ + (spare - spare_ns_) / 256;
        }
        covered_until_ = std::max(covered_until_, ready) + static_cast<std::int64_t>(count) * period;
        pending_ -= count;
    }

    // Shows B itself next (no pair to generate from, or fewer images than planned).
    void restart_at(std::int64_t b) noexcept { content_ns_ = b; }
    void add_pending(std::int64_t frames) noexcept { pending_ += frames; }
    [[nodiscard]] bool started() const noexcept { return content_ns_ != 0; }

private:
    std::int64_t content_ns_ = 0;    // of the last frame planned
    std::int64_t covered_until_ = 0; // when the display has shown every frame that is ready
    std::int64_t spare_ns_ = 0;      // the least time a real frame was early, beyond the margin
    std::int64_t pending_ = 0;       // frames planned and not ready yet
};

// When each xN frame is shown: its content time plus one delay for all, so motion on screen advances as evenly as the
// content does. The delay settles where about one frame in fifty is late: one slow frame hardly moves it.
class FrameShowClock {
public:
    // `min_step`: the display's shortest frame, 0 where it queues them. A pause or a jump in the content starts again
    // at `ready`.
    std::int64_t due(std::int64_t content, std::int64_t ready, std::int64_t min_step,
                     std::int64_t nominal_step = 0) noexcept {
        const std::int64_t step = content - content_ns_;
        const bool first = content_ns_ == 0;
        const bool restart = first || step <= 0 || step > 100'000'000 || ready > due_ns_ + 100'000'000;
        content_ns_ = content;
        if (restart) {
            recovering_hold_ = step == 0 && !first;
            delay_ns_ = ready - content;
            return due_ns_ = ready;
        }
        // When a held sample advances again, the gap in content time includes time already
        // spent showing the hold. Keep the queue moving at its nominal cadence through that gap.
        if (recovering_hold_ && nominal_step > 0 && step / 2 > nominal_step) {
            due_ns_ = std::max(ready, due_ns_ + std::max(min_step, nominal_step));
            delay_ns_ = due_ns_ - content;
            return due_ns_;
        }
        recovering_hold_ = false;
        const std::int64_t late = ready - content - delay_ns_;
        delay_ns_ += late > 0 ? late / 4 : -step / 400;
        // After a late frame the next ones run up to a sixteenth short until they are back on time.
        due_ns_ = std::max({ready, content + delay_ns_, due_ns_ + std::max(min_step, step - step / 16)});
        return due_ns_;
    }
    void reset() noexcept { *this = {}; }

private:
    std::int64_t content_ns_ = 0, due_ns_ = 0; // of the last frame
    bool recovering_hold_ = false;
    std::int64_t delay_ns_ = 0;                // from content to screen
};

// How long frames wait in the display's FIFO. Made exactly as fast as they are shown, a queue once there never
// drains and only adds input delay: xN's real frames then start a little later each time, and Auto shows its frames a
// little further apart, until the wait is one refresh (and Auto's margin).
class DisplayQueue {
public:
    void add(std::int64_t wait) noexcept { waits_[count_++ % waits_.size()] = wait; }
    // How much later the next frame is, at most 1/64 of its `period`, which nobody sees.
    // `least`: the wait to keep.
    [[nodiscard]] std::int64_t slip(std::int64_t least, std::int64_t period) const noexcept {
        if (count_ < waits_.size()) return 0;
        const std::int64_t extra = *std::min_element(waits_.begin(), waits_.end()) - least;
        return std::clamp<std::int64_t>(extra / 32, 0, period / 64);
    }
    void reset() noexcept { count_ = 0; }

private:
    std::array<std::int64_t, 16> waits_{};
    std::size_t count_ = 0;
};

// Whether a display that reports VRR steps at its refresh all the same, as Gamescope's often does. Frames a little
// further apart than the refresh then stay up for one refresh or two; under real VRR they show at their own spacing.
class FixedRefreshCheck {
public:
    // The time between two shown frames, whose own spacing must not be a multiple of the refresh.
    void add(std::int64_t gap, std::int64_t refresh) noexcept {
        if (refresh <= 0 || gap <= 0 || gap > 4 * refresh) return; // a pause
        const std::int64_t steps = std::max<std::int64_t>((gap + refresh / 2) / refresh, 1);
        const std::int64_t off = gap - steps * refresh;
        on_refresh_ += off <= refresh / 100 && off >= -refresh / 100;
        if (++count_ < kWindow) return;
        fixed_ = fixed_ || on_refresh_ > kWindow / 2;
        count_ = on_refresh_ = 0;
    }
    // Stays set: frames shown one each refresh cannot tell the two apart.
    [[nodiscard]] bool fixed() const noexcept { return fixed_; }

private:
    static constexpr int kWindow = 120;
    int count_ = 0, on_refresh_ = 0;
    bool fixed_ = false;
};

} // namespace mhf::psp
