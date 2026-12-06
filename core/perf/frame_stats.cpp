#include "perf/frame_stats.hpp"

#include <algorithm>
#include <cmath>
#include <type_traits>
#include <vector>

namespace mhf::perf {

namespace {

constexpr std::int64_t kSecondNs = 1'000'000'000;

template <typename T> void drop_before(std::deque<T> &series, std::int64_t oldest_ns) {
    while (!series.empty()) {
        std::int64_t ns;
        if constexpr (std::is_same_v<T, std::int64_t>) ns = series.front();
        else ns = series.front().end_ns;
        if (ns >= oldest_ns) break;
        series.pop_front();
    }
}

std::size_t count_since(const std::deque<std::int64_t> &times, std::int64_t oldest_ns) {
    return static_cast<std::size_t>(std::ranges::count_if(times, [&](std::int64_t ns) { return ns > oldest_ns; }));
}

} // namespace

void FrameStats::push_interval(std::deque<Interval> &series, std::int64_t &last_ns, std::int64_t ns) {
    if (last_ns != 0 && ns > last_ns) series.push_back({ns, static_cast<float>(static_cast<double>(ns - last_ns) / 1e6)});
    last_ns = ns;
}

void FrameStats::add(FrameEvent event) {
    switch (event.kind) {
    case FrameKind::Real:
        push_interval(real_, last_real_, event.ns);
        push_interval(presented_, last_presented_, event.ns);
        break;
    case FrameKind::Generated:
        generated_.push_back(event.ns);
        push_interval(presented_, last_presented_, event.ns);
        break;
    case FrameKind::Repeated:
        repeated_.push_back(event.ns);
        push_interval(presented_, last_presented_, event.ns);
        break;
    case FrameKind::Shown: push_interval(shown_, last_shown_, event.ns); break;
    case FrameKind::Tick: ticks_.push_back(event.ns); break;
    }
    const std::int64_t history = event.ns - kHistoryNs, second = event.ns - kSecondNs;
    drop_before(real_, history);
    drop_before(presented_, history);
    drop_before(shown_, history);
    drop_before(generated_, second);
    drop_before(repeated_, second);
    drop_before(ticks_, second);
}

bool FrameStats::display_measured(std::int64_t now_ns) const {
    return !shown_.empty() && shown_.back().end_ns > now_ns - kSecondNs;
}

FrameSummary FrameStats::summary(std::int64_t now_ns) const {
    const std::int64_t second = now_ns - kSecondNs;
    const auto last_second = [&](const std::deque<Interval> &series, double &fps, double &mean_ms) {
        double sum = 0.0;
        std::size_t n = 0;
        for (const Interval &i : series) {
            if (i.end_ns <= second) continue;
            sum += i.ms;
            ++n;
        }
        // The rate of the mean interval, as PresentMon reports it: a count in the window would gain or lose a frame at
        // its edges.
        mean_ms = n ? sum / static_cast<double>(n) : 0.0;
        fps = mean_ms > 0.0 ? 1000.0 / mean_ms : 0.0;
    };

    FrameSummary s;
    last_second(real_, s.real_fps, s.real_ms);
    s.display_measured = display_measured(now_ns);
    last_second(s.display_measured ? shown_ : presented_, s.display_fps, s.display_ms);
    s.generated_fps = static_cast<double>(count_since(generated_, second));
    s.repeated_fps = static_cast<double>(count_since(repeated_, second));
    s.tick_hz = static_cast<double>(count_since(ticks_, second));

    std::vector<float> times;
    times.reserve(real_.size());
    for (const Interval &i : real_) times.push_back(i.ms);
    const auto low = [&](double fraction) -> std::optional<double> {
        if (times.size() < 20) return std::nullopt;
        const auto rank = static_cast<std::size_t>(std::ceil(fraction * static_cast<double>(times.size()))) - 1;
        const auto nth = times.begin() + static_cast<std::ptrdiff_t>(std::min(rank, times.size() - 1));
        std::ranges::nth_element(times, nth);
        return *nth > 0.0f ? std::optional(1000.0 / *nth) : std::nullopt;
    };
    s.low1_fps = low(0.99);
    s.low01_fps = low(0.999);
    return s;
}

void FrameStats::graph(bool display, std::int64_t now_ns, std::int64_t span_ns, std::span<float> columns) const {
    std::ranges::fill(columns, 0.0f);
    if (columns.empty() || span_ns <= 0) return;
    const auto &series = !display ? real_ : display_measured(now_ns) ? shown_ : presented_;
    const std::int64_t start = now_ns - span_ns;
    for (const Interval &i : series) {
        if (i.end_ns <= start || i.end_ns > now_ns) continue;
        const auto column = static_cast<std::size_t>((i.end_ns - start - 1) * static_cast<std::int64_t>(columns.size()) / span_ns);
        float &slot = columns[std::min(column, columns.size() - 1)];
        slot = std::max(slot, i.ms);
    }
}

} // namespace mhf::perf
