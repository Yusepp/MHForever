#include "perf/process_usage.hpp"

#include <algorithm>
#include <chrono>
#include <thread>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <psapi.h>
#else
#include <ctime>
#include <fstream>
#include <unistd.h>
#endif

namespace mhf::perf {

namespace {

std::optional<std::int64_t> process_cpu_ns() {
#if defined(_WIN32)
    FILETIME created, exited, kernel, user;
    if (!GetProcessTimes(GetCurrentProcess(), &created, &exited, &kernel, &user)) return std::nullopt;
    const auto ticks = [](FILETIME t) { return (static_cast<std::int64_t>(t.dwHighDateTime) << 32) | t.dwLowDateTime; };
    return (ticks(kernel) + ticks(user)) * 100; // 100 ns units
#else
    timespec t{};
    if (clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &t) != 0) return std::nullopt;
    return static_cast<std::int64_t>(t.tv_sec) * 1'000'000'000 + t.tv_nsec;
#endif
}

void read_memory(ProcessUsage &usage) {
#if defined(_WIN32)
    PROCESS_MEMORY_COUNTERS counters{};
    if (GetProcessMemoryInfo(GetCurrentProcess(), &counters, sizeof counters)) usage.ram_bytes = counters.WorkingSetSize;
    MEMORYSTATUSEX status{};
    status.dwLength = sizeof status;
    if (GlobalMemoryStatusEx(&status)) usage.ram_total_bytes = status.ullTotalPhys;
#else
    const long page = sysconf(_SC_PAGESIZE), pages = sysconf(_SC_PHYS_PAGES);
    if (page <= 0) return;
    if (pages > 0) usage.ram_total_bytes = static_cast<std::uint64_t>(pages) * static_cast<std::uint64_t>(page);
    std::ifstream statm("/proc/self/statm"); // size resident ... in pages
    std::uint64_t size = 0, resident = 0;
    if (statm >> size >> resident) usage.ram_bytes = resident * static_cast<std::uint64_t>(page);
#endif
}

} // namespace

ProcessUsage ProcessSampler::sample() {
    ProcessUsage usage;
    read_memory(usage);
    const auto cpu_ns = process_cpu_ns();
    const std::int64_t wall_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count();
    const unsigned cpus = std::max(1u, std::thread::hardware_concurrency());
    if (cpu_ns && last_cpu_ns_ >= 0 && wall_ns > last_wall_ns_) {
        const double share = static_cast<double>(*cpu_ns - last_cpu_ns_) /
                             (static_cast<double>(wall_ns - last_wall_ns_) * static_cast<double>(cpus));
        usage.cpu_percent = std::clamp(share * 100.0, 0.0, 100.0);
    }
    last_cpu_ns_ = cpu_ns.value_or(-1);
    last_wall_ns_ = wall_ns;
    return usage;
}

} // namespace mhf::perf
