#pragma once

// Hardware readings for the performance overlay, only what the system reports (nothing estimated):
// - GPU busy: this process's share of the busiest GPU engine. Linux: DRM fdinfo of its own GPU file descriptors;
//   Windows: the "GPU Engine" performance counters of its process ID.
// - Linux only: the GPU's hwmon power and temperature (of the GPU this process has open), the CPU temperature
//   (k10temp, coretemp), CPU package power (RAPL, when readable without root) and battery discharge power.

#include <memory>
#include <optional>

namespace mhf::perf {

struct SensorReadings {
    std::optional<double> gpu_busy_percent; // since the previous read
    std::optional<double> gpu_watts, gpu_celsius;
    std::optional<double> cpu_watts, cpu_celsius;
    std::optional<double> battery_watts; // while discharging: what the whole computer draws
};

class Sensors {
public:
    Sensors();
    ~Sensors();
    Sensors(const Sensors &) = delete;
    Sensors &operator=(const Sensors &) = delete;

    // Rates (busy, RAPL power) cover the time since the previous read; the first read has none.
    [[nodiscard]] SensorReadings read();

    struct Impl;

private:
    std::unique_ptr<Impl> impl_;
};

} // namespace mhf::perf
