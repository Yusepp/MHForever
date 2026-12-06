#pragma once

// Frame rates and frame times for the performance overlay. The renderer pushes one FrameEvent per present, display
// report and game tick into a FrameRing; the overlay's thread drains the ring into FrameStats a few times a second.
// Times are std::chrono::steady_clock nanoseconds.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>

namespace mhf::perf {

enum class FrameKind : std::uint8_t {
    Real,      // a present with newly rendered content
    Generated, // a present made by frame generation
    Repeated,  // a present of a picture already shown
    Shown,     // a display report: a present reached the screen
    Tick,      // a game simulation tick
};

struct FrameEvent {
    std::int64_t ns;
    FrameKind kind;
};

// Any number of producers (the render, present and game threads) and one consumer (the overlay's thread). Each slot
// carries the number of its event, so the consumer never reads a slot whose producer has not finished it. A consumer
// that falls more than kSize events behind loses the oldest ones; draining four times a second, that takes over 16000
// events a second.
class FrameRing {
public:
    static constexpr std::size_t kSize = 4096;

    void push(FrameEvent event) noexcept {
        const std::uint64_t n = head_.fetch_add(1, std::memory_order_relaxed);
        Slot &slot = slots_[n % kSize];
        slot.event.store(static_cast<std::uint64_t>(event.ns) << 3 | static_cast<std::uint64_t>(event.kind),
                         std::memory_order_relaxed);
        slot.number.store(n + 1, std::memory_order_release);
    }

    // Calls `f` with every finished event pushed since the last drain, oldest first.
    template <typename F> void drain(F &&f) {
        const std::uint64_t head = head_.load(std::memory_order_acquire);
        if (head - tail_ > kSize) tail_ = head - kSize;
        for (; tail_ < head; ++tail_) {
            const Slot &slot = slots_[tail_ % kSize];
            if (slot.number.load(std::memory_order_acquire) != tail_ + 1) break; // still being written: next drain
            const std::uint64_t packed = slot.event.load(std::memory_order_relaxed);
            f(FrameEvent{static_cast<std::int64_t>(packed >> 3), static_cast<FrameKind>(packed & 7u)});
        }
    }

    // Drops what was pushed before now (a new consumer starts fresh).
    void skip() noexcept { tail_ = head_.load(std::memory_order_acquire); }

private:
    struct Slot {
        std::atomic<std::uint64_t> event{0}, number{0};
    };
    std::array<Slot, kSize> slots_{};
    std::atomic<std::uint64_t> head_{0};
    std::uint64_t tail_ = 0; // consumer only
};

struct FrameSummary {
    // Over the last second.
    double real_fps = 0.0, generated_fps = 0.0, repeated_fps = 0.0, display_fps = 0.0, tick_hz = 0.0;
    bool display_measured = false;    // display rate and times from display reports, else from presents
    double real_ms = 0.0, display_ms = 0.0; // mean frame time, 0 when there was none
    // 1000 / P99 and 1000 / P99.9 (nearest rank) of the real frame times of the last 10 seconds.
    std::optional<double> low1_fps, low01_fps;
};

class FrameStats {
public:
    static constexpr std::int64_t kHistoryNs = 10'000'000'000;

    void add(FrameEvent event);
    [[nodiscard]] FrameSummary summary(std::int64_t now_ns) const;
    // The largest frame time in ms (real, or display) that ends in each of `columns.size()` equal slices of the last
    // `span_ns`, 0 where none ends. The largest, so a single stutter is never averaged away.
    void graph(bool display, std::int64_t now_ns, std::int64_t span_ns, std::span<float> columns) const;

private:
    struct Interval {
        std::int64_t end_ns;
        float ms;
    };
    [[nodiscard]] bool display_measured(std::int64_t now_ns) const;
    static void push_interval(std::deque<Interval> &series, std::int64_t &last_ns, std::int64_t ns);

    std::deque<Interval> real_, presented_, shown_;          // the last kHistoryNs
    std::deque<std::int64_t> generated_, repeated_, ticks_;  // the last second
    std::int64_t last_real_ = 0, last_presented_ = 0, last_shown_ = 0;
};

} // namespace mhf::perf
