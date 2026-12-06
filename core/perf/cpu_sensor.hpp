#pragma once

// Windows' CPU temperature, which only the kernel can read. Like Steam's "kernel driver based metrics", it is opt-in:
// the launcher installs the PawnIO driver (pawnio.eu) and MHForever's sensor service (launcher/sensors), which runs as
// SYSTEM, reads the temperature through PawnIO's signed AMDFamily17 or IntelMSR module, and publishes it in a shared
// memory block. The game reads the block and starts the service when it is not running; the service stops on its own
// once nobody has read the block for a while. Only the temperature leaves the service.

#include <cstdint>
#include <optional>

namespace mhf::perf::cpu_sensor {

inline constexpr const wchar_t *kServiceName = L"MHForeverSensors";
inline constexpr const wchar_t *kBlockName = L"Global\\MHForeverCpuTemperature";
inline constexpr std::uint32_t kMagic = 0x4D484654u; // "MHFT"

// The shared block. The service writes `celsius_x10` and `written_ms`; readers write `read_ms`. Times: GetTickCount64.
struct Block {
    std::uint32_t magic;
    std::int32_t celsius_x10;    // INT32_MIN: no reading
    std::uint64_t written_ms;
    std::uint64_t read_ms;
};

// What the launcher downloads when the player says yes, pinned: PawnIO's official installer and its signed modules.
struct Download {
    const char *url;
    const wchar_t *file;
    const char *sha256;
};
inline constexpr Download kInstaller{"https://github.com/namazso/PawnIO.Setup/releases/download/2.2.0/PawnIO_setup.exe",
                                     L"PawnIO_setup.exe", "1f519a22e47187f70a1379a48ca604981c4fcf694f4e65b734aaa74a9fba3032"};
inline constexpr Download kModules{"https://github.com/namazso/PawnIO.Modules/releases/download/0.2.12/release_0_2_12.zip",
                                   L"PawnIO.Modules.zip", "09698897ce19b92f1043a2e322cfcf0b1fe823e0b576971b178a65244fb0af9d"};
// The modules the service uses, out of kModules (LGPL 2.1, its COPYING beside them).
inline constexpr Download kModuleFiles[] = {
    {nullptr, L"AMDFamily17.bin", "dae74615761b78bdf064dfb3e136252ddcc6fc727d88f14738d0e5800d427a91"},
    {nullptr, L"IntelMSR.bin", "30a5a302283de1e080dfee99e686eca91d7e53e911095cb91a320fb961f1ce12"},
    {nullptr, L"COPYING", "1e7e6bae5a5bde32f1ae5a7c37a082d1ab03cf89354f7f936ac40be9e39a6531"},
};

// A reading older than this is stale (the service stopped); a service no one has read for kIdleMs stops.
inline constexpr std::uint64_t kStaleMs = 3000, kIdleMs = 30000;

// AMD family 17h..1Ah: SMN THM_TCON_CUR_TMP (Tctl), as Linux's k10temp and LibreHardwareMonitor decode it.
inline constexpr std::uint32_t kAmdTemperatureSmn = 0x00059800u;
[[nodiscard]] constexpr double amd_tctl(std::uint32_t raw) noexcept {
    const double celsius = static_cast<double>(raw >> 21u) * 0.125;
    const bool range_select = (raw & 0x80000u) != 0u || (raw & 0x30000u) == 0x30000u; // -49..206 °C range
    return range_select ? celsius - 49.0 : celsius;
}

// Intel: IA32_PACKAGE_THERM_STATUS's digital readout, degrees below TjMax (IA32_TEMPERATURE_TARGET bits 23:16).
inline constexpr std::uint32_t kIntelPackageThermStatus = 0x1B1u, kIntelTemperatureTarget = 0x1A2u;
[[nodiscard]] constexpr std::optional<double> intel_package(std::uint64_t therm_status, std::uint64_t target) noexcept {
    const auto tj_max = static_cast<double>((target >> 16u) & 0xFFu);
    if (tj_max == 0.0) return std::nullopt;
    return tj_max - static_cast<double>((therm_status >> 16u) & 0x7Fu);
}

} // namespace mhf::perf::cpu_sensor
