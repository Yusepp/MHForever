#pragma once

// The computer's readings for the performance overlay, as the system reports them (nothing estimated):
// - CPU use of each logical core and its clock. Linux: /proc/stat and cpufreq; Windows: the "Processor Information"
//   performance counters (% Processor Utility, Task Manager's measure, which passes 100% while the core boosts).
// - Memory in use: Linux /proc/meminfo, Windows GlobalMemoryStatusEx.
// - GPU busy (the busiest engine), temperature, clock (Linux only) and dedicated memory in use. Linux: the amdgpu sysfs files of the GPU
//   this process renders on (busy falls back to this process's own DRM fdinfo); Windows: the "GPU Engine" and "GPU
//   Adapter Memory" counters and D3DKMT adapter performance data, of the adapter with the given LUID.
// - The CPU temperature. Linux: k10temp, coretemp, zenpower. Windows: only through a kernel driver, so only when the
//   player opted in and MHForever's sensor service is installed (perf/cpu_sensor.hpp).
// - CPU and GPU power (Linux): an AMD APU's CPU cores and graphics from amdgpu's gpu_metrics, a discrete AMD GPU's
//   board power, zenpower's core power. None on Windows, which reports it to no unprivileged program.
// - The system battery, which only laptops and handhelds have: charge, charging, power drawn and time left. Linux:
//   /sys/class/power_supply (device batteries, a mouse's or a pad's, are not it); Windows: GetSystemPowerStatus.

#include <cstdint>
#include <memory>
#include <optional>

namespace mhf::perf {

struct SystemReadings {
    std::optional<double> cpu_percent, cpu_peak_percent; // all cores; the busiest one
    std::optional<double> cpu_ghz, cpu_peak_ghz;         // the cores' mean clock; the fastest
    std::optional<double> cpu_celsius;
    std::optional<std::uint64_t> ram_used, ram_total;
    std::optional<double> gpu_percent, gpu_celsius, gpu_mhz;
    std::optional<std::uint64_t> vram_used, vram_total;
    std::optional<double> cpu_watts, gpu_watts;

    struct Battery {
        double percent = 0.0;
        bool plugged = false;            // on the charger (charging, full, or held at a charge limit)
        bool charging = false;
        std::optional<double> watts;     // drawn from the battery, or put into it while charging
        std::optional<double> minutes;   // to empty on battery, to full while charging
    };
    std::optional<Battery> battery; // none: a desktop
};

class Sensors {
public:
    Sensors();
    ~Sensors();
    Sensors(const Sensors &) = delete;
    Sensors &operator=(const Sensors &) = delete;

    // Use and busy cover the time since the previous read; the first read has none. `adapter_luid` (Windows: the
    // Vulkan device's LUID, high part in the upper 32 bits; 0 when not known yet) picks the GPU. `kernel_metrics`
    // (Windows): read the CPU temperature from the sensor service, starting it when it is not running.
    [[nodiscard]] SystemReadings read(std::uint64_t adapter_luid, bool kernel_metrics = false);

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace mhf::perf
