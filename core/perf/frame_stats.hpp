#pragma once

// Frame rates for the performance overlay. The renderer pushes one FrameEvent per present into a FrameRing; the
// overlay's thread drains the ring into FrameStats a few times a second. Times are std::chrono::steady_clock nanoseconds.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <optional>

namespace mhf::perf {

enum class FrameKind : std::uint8_t {
    Real,          // a present with newly rendered content
    Generated,     // a present made by frame generation, of content already shown
    RealGenerated, // a generated present that is the first to show a newly rendered frame (Auto often skips the real
                   // image itself): a real frame, and frame generation at work
};

struct FrameEvent {
    std::int64_t ns;
    FrameKind kind;
};

// Any number of producers (the render and present threads) and one consumer (the overlay's thread). Each slot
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
    // Over the last second: the rate of the mean interval, as PresentMon reports it (a count in the window would gain
    // or lose a frame at its edges); 0 when there was none.
    double real_fps = 0.0;
    double presented_fps = 0.0; // real and generated
    bool generated = false;     // generated frames were presented: frame generation is at work
    std::optional<double> frame_ms; // the mean real frame time
    // Over FrameStats::kHistoryNs of real frames: the mean rate, the fastest frame's, and the 1% low (the rate of the
    // 99th percentile frame time, as PresentMon and CapFrameX give it).
    std::optional<double> avg_fps, max_fps, low_fps;
};

class FrameStats {
public:
    static constexpr std::int64_t kHistoryNs = 10'000'000'000;

    void add(FrameEvent event);
    [[nodiscard]] FrameSummary summary(std::int64_t now_ns) const;

private:
    struct Interval {
        std::int64_t end_ns;
        float ms;
    };
    static void push_interval(std::deque<Interval> &series, std::int64_t &last_ns, std::int64_t ns);

    std::deque<Interval> real_;      // the last kHistoryNs
    std::deque<Interval> presented_; // the last second
    std::int64_t last_real_ = 0, last_presented_ = 0, last_generated_ = 0;
};

} // namespace mhf::perf
