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
    template <std::size_t N>
    std::uint32_t plan(std::int64_t a, std::int64_t b, std::int64_t period, std::int64_t now, std::size_t queued,
                       std::array<float, N> &phases) noexcept {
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
        const std::int64_t step = period + std::clamp(spare_ns_ / 32, -period * 3 / 100, period * 3 / 100);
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
        spare_ns_ -= static_cast<std::int64_t>(count) * (step - period);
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
    [[nodiscard]] std::int64_t spare_ns() const noexcept { return spare_ns_; }

private:
    std::int64_t content_ns_ = 0;    // of the last frame planned
    std::int64_t covered_until_ = 0; // when the display has shown every frame that is ready
    std::int64_t spare_ns_ = 0;      // the least time a real frame was early, beyond the margin
    std::int64_t pending_ = 0;       // frames planned and not ready yet
};

} // namespace mhf::psp
