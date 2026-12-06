#pragma once

// Windows' CPU temperature for the performance monitor (perf/cpu_sensor.hpp): installing and removing the PawnIO driver
// and MHForever's sensor service when the player turns "kernel driver based metrics" on or off. Elsewhere there is
// nothing to install: Linux reads the temperature itself.

#include <filesystem>
#include <functional>
#include <string>

namespace mhf::launcher::cpu_sensor {

// Whether this system needs the service for the CPU temperature (Windows).
[[nodiscard]] bool needed();
// Whether the sensor service is installed.
[[nodiscard]] bool installed();

// Downloads PawnIO's installer and modules into `downloads` (pinned SHA-256), then runs `base`/mhf-sensors.exe
// --install elevated: Windows asks the player for administrator rights. `phase` reports each step. Blocks. Returns an
// error message, empty on success ("Cancelled." when the player refused the rights).
std::string install(const std::filesystem::path &base, const std::filesystem::path &downloads, const std::filesystem::path &work,
                    const std::function<void(const std::string &)> &phase);
// Runs `base`/mhf-sensors.exe --uninstall elevated. Blocks. Returns an error message, empty on success.
std::string uninstall(const std::filesystem::path &base);

} // namespace mhf::launcher::cpu_sensor
