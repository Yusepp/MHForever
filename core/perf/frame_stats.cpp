#include "perf/frame_stats.hpp"

#include <algorithm>
#include <vector>

namespace mhf::perf {

namespace {

constexpr std::int64_t kSecondNs = 1'000'000'000;

template <typename Interval> void drop_before(std::deque<Interval> &series, std::int64_t oldest_ns) {
    while (!series.empty() && series.front().end_ns < oldest_ns) series.pop_front();
}

} // namespace

void FrameStats::push_interval(std::deque<Interval> &series, std::int64_t &last_ns, std::int64_t ns) {
    if (last_ns != 0 && ns > last_ns) series.push_back({ns, static_cast<float>(static_cast<double>(ns - last_ns) / 1e6)});
    last_ns = ns;
}

void FrameStats::add(FrameEvent event) {
    if (event.kind != FrameKind::Generated) push_interval(real_, last_real_, event.ns);
    if (event.kind != FrameKind::Real) last_generated_ = event.ns;
    push_interval(presented_, last_presented_, event.ns);
    drop_before(real_, event.ns - kHistoryNs);
    drop_before(presented_, event.ns - kSecondNs);
}

FrameSummary FrameStats::summary(std::int64_t now_ns) const {
    const std::int64_t second = now_ns - kSecondNs;
    // The mean interval of the frames that ended after `from`: its rate, and the interval itself.
    const auto mean_ms = [](const std::deque<Interval> &series, std::int64_t from) {
        double sum = 0.0;
        std::size_t n = 0;
        for (const Interval &i : series) {
            if (i.end_ns <= from) continue;
            sum += i.ms;
            ++n;
        }
        return n > 0 && sum > 0.0 ? std::optional(sum / static_cast<double>(n)) : std::nullopt;
    };
    FrameSummary s;
    if (const auto ms = mean_ms(real_, second)) {
        s.real_fps = 1000.0 / *ms;
        s.frame_ms = ms;
    }
    if (const auto ms = mean_ms(presented_, second)) s.presented_fps = 1000.0 / *ms;
    s.generated = last_generated_ > second;

    std::vector<float> history;
    history.reserve(real_.size());
    for (const Interval &i : real_)
        if (i.end_ns > now_ns - kHistoryNs && i.ms > 0.0f) history.push_back(i.ms);
    if (history.empty()) return s;
    if (const auto ms = mean_ms(real_, now_ns - kHistoryNs)) s.avg_fps = 1000.0 / *ms;
    s.max_fps = 1000.0 / *std::ranges::min_element(history);
    const auto p99 = history.begin() + static_cast<std::ptrdiff_t>((history.size() - 1) * 99 / 100);
    std::ranges::nth_element(history, p99);
    s.low_fps = 1000.0 / *p99;
    return s;
}

} // namespace mhf::perf
