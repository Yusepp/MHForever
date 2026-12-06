#pragma once

// What this process uses, for the performance overlay: CPU time and resident memory.

#include <cstdint>
#include <optional>

namespace mhf::perf {

struct ProcessUsage {
    std::optional<double> cpu_percent;       // since the previous sample, of all logical CPUs: 0..100
    std::optional<std::uint64_t> ram_bytes;  // resident (Windows: working set)
    std::optional<std::uint64_t> ram_total_bytes; // physical memory of the computer
};

class ProcessSampler {
public:
    // The first sample has no CPU use: it needs a previous one.
    [[nodiscard]] ProcessUsage sample();

private:
    std::int64_t last_cpu_ns_ = -1, last_wall_ns_ = 0;
};

} // namespace mhf::perf
