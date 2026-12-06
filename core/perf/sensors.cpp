#include "perf/sensors.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <string>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <type_traits>
#include <vector>
#else
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#endif

namespace mhf::perf {

namespace {

std::int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

} // namespace

#if defined(_WIN32)

struct Sensors::Impl {
    struct CloseQuery {
        void operator()(PDH_HQUERY query) const noexcept { PdhCloseQuery(query); }
    };
    std::unique_ptr<std::remove_pointer_t<PDH_HQUERY>, CloseQuery> query;
    PDH_HCOUNTER gpu_engines = nullptr; // owned by `query`
    std::vector<unsigned char> buffer;

    Impl() {
        PDH_HQUERY raw = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &raw) != ERROR_SUCCESS) return;
        query.reset(raw);
        // Every engine of every GPU this process uses ("pid_1234_luid_..._eng_0_engtype_3D").
        const std::wstring path = L"\\GPU Engine(pid_" + std::to_wstring(GetCurrentProcessId()) + L"_*)\\Utilization Percentage";
        if (PdhAddEnglishCounterW(query.get(), path.c_str(), 0, &gpu_engines) != ERROR_SUCCESS) {
            query.reset();
            return;
        }
        PdhCollectQueryData(query.get()); // a rate: the first value comes from the second collection
    }

    // Task Manager's measure: the busiest engine, not the sum of overlapping ones.
    std::optional<double> gpu_busy() {
        if (!query || PdhCollectQueryData(query.get()) != ERROR_SUCCESS) return std::nullopt;
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(gpu_engines, PDH_FMT_DOUBLE, &bytes, &count, nullptr) != PDH_MORE_DATA) return std::nullopt;
        buffer.resize(bytes);
        auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.data());
        if (PdhGetFormattedCounterArrayW(gpu_engines, PDH_FMT_DOUBLE, &bytes, &count, items) != ERROR_SUCCESS) return std::nullopt;
        double busiest = 0.0;
        for (DWORD i = 0; i < count; ++i) {
            if (items[i].FmtValue.CStatus == ERROR_SUCCESS) busiest = std::max(busiest, items[i].FmtValue.doubleValue);
        }
        return std::clamp(busiest, 0.0, 100.0);
    }
};

Sensors::Sensors() : impl_(std::make_unique<Impl>()) {}
Sensors::~Sensors() = default;

SensorReadings Sensors::read() {
    SensorReadings r;
    r.gpu_busy_percent = impl_->gpu_busy();
    return r;
}

#else

namespace fs = std::filesystem;

namespace {

std::optional<std::string> read_line(const fs::path &path) {
    std::ifstream in(path);
    std::string line;
    if (!std::getline(in, line)) return std::nullopt;
    return line;
}

std::optional<double> read_number(const fs::path &path) {
    const auto line = read_line(path);
    if (!line) return std::nullopt;
    try {
        return std::stod(*line);
    } catch (...) {
        return std::nullopt;
    }
}

// The first hwmon directory under `device` ("/sys/class/drm/renderD128/device/hwmon/hwmon7").
fs::path first_hwmon(const fs::path &device) {
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator(device / "hwmon", ec)) return entry.path();
    return {};
}

} // namespace

struct Sensors::Impl {
    std::int64_t last_wall_ns = 0;
    std::map<std::string, double> last_engine_ns; // DRM engine -> busy ns of this process's clients
    fs::path gpu_hwmon, cpu_hwmon;
    fs::path rapl;
    std::optional<double> last_energy_uj;
    double rapl_range_uj = 0.0;

    Impl() {
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator("/sys/class/hwmon", ec)) {
            const auto name = read_line(entry.path() / "name").value_or("");
            if (name == "k10temp" || name == "coretemp" || name == "zenpower") {
                cpu_hwmon = entry.path();
                break;
            }
        }
        // Readable only where the system allows it (root-only on current kernels).
        const fs::path package = "/sys/class/powercap/intel-rapl:0";
        if (read_number(package / "energy_uj")) {
            rapl = package;
            rapl_range_uj = read_number(package / "max_energy_range_uj").value_or(0.0);
        }
    }

    // This process's GPU clients: their busy time per engine, deduplicated by drm-client-id (several file descriptors
    // can share one client). Also finds the GPU's hwmon from the first render node.
    std::optional<double> gpu_busy(std::int64_t now_ns) {
        std::map<std::string, double> engine_ns, capacity;
        std::set<std::string> clients;
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator("/proc/self/fd", ec)) {
            const fs::path target = fs::read_symlink(entry.path(), ec);
            if (ec || !target.string().starts_with("/dev/dri/")) continue;
            if (gpu_hwmon.empty() && target.filename().string().starts_with("renderD"))
                gpu_hwmon = first_hwmon(fs::path("/sys/class/drm") / target.filename() / "device");
            std::ifstream info(fs::path("/proc/self/fdinfo") / entry.path().filename());
            std::string line, client;
            std::map<std::string, double> engines;
            while (std::getline(info, line)) {
                const auto colon = line.find(':');
                if (colon == std::string::npos) continue;
                const std::string key = line.substr(0, colon), value = line.substr(colon + 1);
                if (key == "drm-client-id") client = value;
                else if (key.starts_with("drm-engine-capacity-")) capacity[key.substr(20)] = std::atof(value.c_str());
                else if (key.starts_with("drm-engine-") && value.ends_with(" ns")) engines[key.substr(11)] = std::atof(value.c_str());
            }
            if (client.empty() || !clients.insert(client).second) continue;
            for (const auto &[engine, ns] : engines) engine_ns[engine] += ns;
        }
        std::optional<double> busiest;
        const double wall_ns = static_cast<double>(now_ns - last_wall_ns);
        for (const auto &[engine, ns] : engine_ns) {
            const auto last = last_engine_ns.find(engine);
            if (last == last_engine_ns.end() || last_wall_ns == 0 || wall_ns <= 0.0) continue;
            const double engines = std::max(1.0, capacity.contains(engine) ? capacity[engine] : 1.0);
            busiest = std::max(busiest.value_or(0.0), (ns - last->second) / (wall_ns * engines) * 100.0);
        }
        last_engine_ns = std::move(engine_ns);
        if (busiest) busiest = std::clamp(*busiest, 0.0, 100.0);
        return busiest;
    }

    std::optional<double> cpu_watts(std::int64_t now_ns) {
        if (rapl.empty()) return std::nullopt;
        const auto energy = read_number(rapl / "energy_uj");
        std::optional<double> watts;
        if (energy && last_energy_uj && now_ns > last_wall_ns && last_wall_ns != 0) {
            double used = *energy - *last_energy_uj;
            if (used < 0.0) used += rapl_range_uj; // the counter wrapped
            watts = used / (static_cast<double>(now_ns - last_wall_ns) / 1000.0);
        }
        last_energy_uj = energy;
        return watts;
    }

    static std::optional<double> battery_watts() {
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator("/sys/class/power_supply", ec)) {
            const fs::path p = entry.path();
            if (read_line(p / "type") != "Battery" || read_line(p / "status") != "Discharging") continue;
            if (const auto uw = read_number(p / "power_now")) return *uw / 1e6;
            const auto ua = read_number(p / "current_now"), uv = read_number(p / "voltage_now");
            if (ua && uv) return *ua * *uv / 1e12;
        }
        return std::nullopt;
    }
};

Sensors::Sensors() : impl_(std::make_unique<Impl>()) {}
Sensors::~Sensors() = default;

SensorReadings Sensors::read() {
    Impl &s = *impl_;
    const std::int64_t now_ns = steady_now_ns();
    SensorReadings r;
    r.gpu_busy_percent = s.gpu_busy(now_ns);
    r.cpu_watts = s.cpu_watts(now_ns);
    s.last_wall_ns = now_ns;
    if (!s.gpu_hwmon.empty()) {
        auto uw = read_number(s.gpu_hwmon / "power1_average");
        if (!uw) uw = read_number(s.gpu_hwmon / "power1_input");
        if (uw) r.gpu_watts = *uw / 1e6;
        if (const auto mc = read_number(s.gpu_hwmon / "temp1_input")) r.gpu_celsius = *mc / 1000.0;
    }
    if (!s.cpu_hwmon.empty()) {
        if (const auto mc = read_number(s.cpu_hwmon / "temp1_input")) r.cpu_celsius = *mc / 1000.0;
    }
    r.battery_watts = Impl::battery_watts();
    return r;
}

#endif

} // namespace mhf::perf
