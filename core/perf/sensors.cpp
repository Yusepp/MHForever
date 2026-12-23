#include "perf/sensors.hpp"

#include "perf/cpu_sensor.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <string>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <winsvc.h>
#include <pdh.h>
#include <pdhmsg.h>
#include <cwchar>
#include <map>
#include <type_traits>
#else
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <sstream>
#endif

namespace mhf::perf {

#if defined(_WIN32)

namespace {

struct CloseQuery {
    void operator()(PDH_HQUERY query) const noexcept { PdhCloseQuery(query); }
};
struct CloseHandleDeleter {
    void operator()(HANDLE h) const noexcept { CloseHandle(h); }
};
struct UnmapDeleter {
    void operator()(cpu_sensor::Block *block) const noexcept { UnmapViewOfFile(block); }
};
struct CloseServiceDeleter {
    void operator()(SC_HANDLE h) const noexcept { CloseServiceHandle(h); }
};
using ServiceHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, CloseServiceDeleter>;

// An adapter opened for D3DKMT queries, closed with it.
class KmtAdapter {
public:
    explicit KmtAdapter(std::uint64_t luid) {
        D3DKMT_OPENADAPTERFROMLUID open{};
        open.AdapterLuid.LowPart = static_cast<DWORD>(luid & 0xFFFFFFFFu);
        open.AdapterLuid.HighPart = static_cast<LONG>(luid >> 32u);
        if (D3DKMTOpenAdapterFromLuid(&open) >= 0) handle_ = open.hAdapter;
    }
    ~KmtAdapter() {
        if (handle_ == 0) return;
        const D3DKMT_CLOSEADAPTER close{handle_};
        D3DKMTCloseAdapter(&close);
    }
    KmtAdapter(const KmtAdapter &) = delete;
    KmtAdapter &operator=(const KmtAdapter &) = delete;

    // Task Manager's GPU temperature.
    [[nodiscard]] std::optional<double> celsius() const {
        if (handle_ == 0) return std::nullopt;
        D3DKMT_ADAPTER_PERFDATA data{};
        D3DKMT_QUERYADAPTERINFO query{};
        query.hAdapter = handle_;
        query.Type = KMTQAITYPE_ADAPTERPERFDATA;
        query.pPrivateDriverData = &data;
        query.PrivateDriverDataSize = sizeof data;
        if (D3DKMTQueryAdapterInfo(&query) < 0 || data.Temperature == 0) return std::nullopt;
        return data.Temperature / 10.0;
    }

private:
    D3DKMT_HANDLE handle_ = 0;
};

// The sensor service's CPU temperature (perf/cpu_sensor.hpp). Reading marks the block read, which keeps the service
// running; when there is no fresh reading, the service is started (at most every ten seconds).
class CpuSensor {
public:
    std::optional<double> celsius() {
        namespace sensor = cpu_sensor;
        const std::uint64_t now = GetTickCount64();
        if (!block_) open();
        if (block_ && block_->magic == sensor::kMagic) {
            block_->read_ms = now;
            if (now - block_->written_ms < sensor::kStaleMs && block_->celsius_x10 != INT32_MIN)
                return block_->celsius_x10 / 10.0;
        }
        if (now - started_ms_ >= 10000u) {
            started_ms_ = now;
            start_service();
        }
        return std::nullopt;
    }

private:
    void open() {
        mapping_.reset(OpenFileMappingW(FILE_MAP_READ | FILE_MAP_WRITE, FALSE, cpu_sensor::kBlockName));
        if (!mapping_) return;
        block_.reset(static_cast<cpu_sensor::Block *>(
            MapViewOfFile(mapping_.get(), FILE_MAP_READ | FILE_MAP_WRITE, 0, 0, sizeof(cpu_sensor::Block))));
    }

    static void start_service() {
        const ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
        if (!manager) return;
        if (const ServiceHandle service(OpenServiceW(manager.get(), cpu_sensor::kServiceName, SERVICE_START)); service)
            StartServiceW(service.get(), 0, nullptr);
    }

    std::unique_ptr<void, CloseHandleDeleter> mapping_;
    std::unique_ptr<cpu_sensor::Block, UnmapDeleter> block_; // declared after mapping_: unmapped first
    std::uint64_t started_ms_ = 0;
};

// "luid_0x00000000_0x0000D1F0", as the GPU counters name an adapter.
std::wstring luid_tag(std::uint64_t luid) {
    wchar_t tag[40];
    std::swprintf(tag, std::size(tag), L"luid_0x%08X_0x%08X", static_cast<unsigned>(luid >> 32u),
                  static_cast<unsigned>(luid & 0xFFFFFFFFu));
    return tag;
}

} // namespace

struct Sensors::Impl {
    std::unique_ptr<std::remove_pointer_t<PDH_HQUERY>, CloseQuery> query;
    // Owned by `query`: per "Processor Information" instance ("0,3"; "_Total") and per GPU engine and adapter.
    PDH_HCOUNTER utility = nullptr, performance = nullptr, frequency = nullptr, engines = nullptr, dedicated = nullptr;
    std::vector<unsigned char> buffer;
    std::uint64_t luid = 0;
    std::unique_ptr<KmtAdapter> adapter;
    std::unique_ptr<CpuSensor> cpu_sensor; // while the kernel driver metrics are on

    Impl() {
        PDH_HQUERY raw = nullptr;
        if (PdhOpenQueryW(nullptr, 0, &raw) != ERROR_SUCCESS) return;
        query.reset(raw);
        const auto add = [&](const wchar_t *path, PDH_HCOUNTER &counter) {
            if (PdhAddEnglishCounterW(query.get(), path, 0, &counter) != ERROR_SUCCESS) counter = nullptr;
        };
        add(L"\\Processor Information(*)\\% Processor Utility", utility);
        add(L"\\Processor Information(*)\\% Processor Performance", performance);
        add(L"\\Processor Information(*)\\Processor Frequency", frequency);
        add(L"\\GPU Engine(*)\\Utilization Percentage", engines);
        add(L"\\GPU Adapter Memory(*)\\Dedicated Usage", dedicated);
        PdhCollectQueryData(query.get()); // rates: the first values come from the second collection
    }

    // Every instance's value (uncapped: utility and performance pass 100% while boosting).
    std::vector<std::pair<std::wstring, double>> values(PDH_HCOUNTER counter) {
        std::vector<std::pair<std::wstring, double>> out;
        if (counter == nullptr) return out;
        constexpr DWORD kFormat = PDH_FMT_DOUBLE | PDH_FMT_NOCAP100;
        DWORD bytes = 0, count = 0;
        if (PdhGetFormattedCounterArrayW(counter, kFormat, &bytes, &count, nullptr) != static_cast<PDH_STATUS>(PDH_MORE_DATA)) return out;
        buffer.resize(bytes);
        auto *items = reinterpret_cast<PDH_FMT_COUNTERVALUE_ITEM_W *>(buffer.data());
        if (PdhGetFormattedCounterArrayW(counter, kFormat, &bytes, &count, items) != ERROR_SUCCESS) return out;
        for (DWORD i = 0; i < count; ++i) {
            if (items[i].FmtValue.CStatus == PDH_CSTATUS_VALID_DATA || items[i].FmtValue.CStatus == PDH_CSTATUS_NEW_DATA)
                out.emplace_back(items[i].szName, items[i].FmtValue.doubleValue);
        }
        return out;
    }

    void read_cpu(SystemReadings &r) {
        std::map<std::wstring, double> mhz;
        for (const auto &[name, base] : values(frequency)) mhz[name] = base;
        for (const auto &[name, percent] : values(performance))
            if (auto it = mhz.find(name); it != mhz.end()) it->second *= percent / 100.0;
        double clock_sum = 0.0;
        int clocks = 0;
        for (const auto &[name, value] : mhz) {
            if (name.find(L"_Total") != std::wstring::npos || value <= 0.0) continue;
            clock_sum += value;
            ++clocks;
            r.cpu_peak_ghz = std::max(r.cpu_peak_ghz.value_or(0.0), value / 1000.0);
        }
        if (clocks > 0) r.cpu_ghz = clock_sum / clocks / 1000.0;
        for (const auto &[name, percent] : values(utility)) {
            if (name == L"_Total") {
                r.cpu_percent = percent;
            } else if (name.find(L"_Total") == std::wstring::npos) {
                r.cpu_peak_percent = std::max(r.cpu_peak_percent.value_or(0.0), percent);
            }
        }
    }

    // Task Manager's GPU use: each engine summed over the processes, the busiest engine of the adapter.
    void read_gpu(SystemReadings &r) {
        const std::wstring tag = luid != 0 ? luid_tag(luid) : L"";
        std::map<std::wstring, double> engine;
        for (const auto &[name, percent] : values(engines)) {
            const auto at = name.find(L"luid_");
            if (at == std::wstring::npos || (!tag.empty() && name.compare(at, tag.size(), tag) != 0)) continue;
            engine[name.substr(at)] += percent;
        }
        for (const auto &[name, percent] : engine) r.gpu_percent = std::clamp(std::max(r.gpu_percent.value_or(0.0), percent), 0.0, 100.0);
        if (!tag.empty()) {
            for (const auto &[name, bytes] : values(dedicated))
                if (name.starts_with(tag)) r.vram_used = r.vram_used.value_or(0u) + static_cast<std::uint64_t>(bytes);
            if (!adapter) adapter = std::make_unique<KmtAdapter>(luid);
            r.gpu_celsius = adapter->celsius();
        }
    }
};

Sensors::Sensors() : impl_(std::make_unique<Impl>()) {}
Sensors::~Sensors() = default;

SystemReadings Sensors::read(std::uint64_t adapter_luid, bool kernel_metrics) {
    Impl &s = *impl_;
    SystemReadings r;
    if (!kernel_metrics) s.cpu_sensor.reset();
    else if (!s.cpu_sensor) s.cpu_sensor = std::make_unique<CpuSensor>();
    if (s.cpu_sensor) r.cpu_celsius = s.cpu_sensor->celsius();
    if (adapter_luid != s.luid) {
        s.luid = adapter_luid;
        s.adapter.reset();
    }
    if (s.query && PdhCollectQueryData(s.query.get()) == ERROR_SUCCESS) {
        s.read_cpu(r);
        s.read_gpu(r);
    }
    MEMORYSTATUSEX memory{};
    memory.dwLength = sizeof memory;
    if (GlobalMemoryStatusEx(&memory)) {
        r.ram_total = memory.ullTotalPhys;
        r.ram_used = memory.ullTotalPhys - memory.ullAvailPhys;
    }
    // BatteryFlag 128: no system battery; 255: unknown. BatteryLifeTime is Windows' own estimate, -1 while plugged in.
    SYSTEM_POWER_STATUS power{};
    if (GetSystemPowerStatus(&power) && power.BatteryFlag != 255 && (power.BatteryFlag & 128) == 0 &&
        power.BatteryLifePercent <= 100) {
        SystemReadings::Battery battery;
        battery.percent = power.BatteryLifePercent;
        battery.plugged = power.ACLineStatus == 1;
        battery.charging = (power.BatteryFlag & 8) != 0;
        if (!battery.plugged && power.BatteryLifeTime != static_cast<DWORD>(-1))
            battery.minutes = power.BatteryLifeTime / 60.0;
        r.battery = battery;
    }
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

// A binary sysfs file, whole (gpu_metrics is a few hundred bytes).
std::string read_bytes(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// A little-endian field of a gpu_metrics table in milliwatts, as watts; none when the table is too short or the field
// holds its "not supported" value (all bits set).
template <typename T> std::optional<double> metrics_watts(const std::string &table, std::size_t offset) {
    if (table.size() < offset + sizeof(T)) return std::nullopt;
    T value = 0;
    for (std::size_t i = 0; i < sizeof(T); ++i)
        value |= static_cast<T>(static_cast<T>(static_cast<unsigned char>(table[offset + i])) << (8u * i));
    if (value == static_cast<T>(~T{})) return std::nullopt;
    return value / 1000.0;
}

std::int64_t steady_now_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

struct CpuTimes {
    std::uint64_t busy = 0, total = 0;
};

double busy_percent(const CpuTimes &now, const CpuTimes &before) {
    const std::uint64_t total = now.total - before.total;
    return total == 0 ? 0.0 : 100.0 * static_cast<double>(now.busy - before.busy) / static_cast<double>(total);
}

} // namespace

struct Sensors::Impl {
    CpuTimes last_all;
    std::vector<std::pair<int, CpuTimes>> last_cores; // (cpuN, times)
    fs::path cpu_hwmon;
    fs::path gpu_device; // /sys/class/drm/renderD128/device
    std::int64_t last_wall_ns = 0;
    std::map<std::string, double> last_engine_ns; // DRM engine -> busy ns of this process's clients
    fs::path battery;                             // /sys/class/power_supply/BAT0; empty on a desktop
    std::optional<double> battery_watts;          // the power drawn, smoothed over some ten seconds
    std::string battery_status;

    Impl() {
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator("/sys/class/hwmon", ec)) {
            const auto name = read_line(entry.path() / "name").value_or("");
            if (name == "k10temp" || name == "coretemp" || name == "zenpower") {
                cpu_hwmon = entry.path();
                break;
            }
        }
        // The system battery: a power supply of type Battery that does not power only a device (scope "Device":
        // a mouse's, a pad's).
        for (const auto &entry : fs::directory_iterator("/sys/class/power_supply", ec)) {
            if (read_line(entry.path() / "type").value_or("") != "Battery") continue;
            if (read_line(entry.path() / "scope").value_or("System") == "Device") continue;
            battery = entry.path();
            break;
        }
    }

    // Charge and power from energy (µWh, µW) or, on batteries that report none, charge (µAh, µA) and voltage (µV).
    // Read once a second; the time left follows the power averaged over some ten seconds, as it swings with the load.
    void read_battery(SystemReadings &r) {
        if (battery.empty()) return;
        const auto status = read_line(battery / "status");
        const auto capacity = read_number(battery / "capacity");
        const auto voltage = read_number(battery / "voltage_now");
        const auto scaled = [&](const char *energy, const char *charge) -> std::optional<double> {
            if (const auto v = read_number(battery / energy)) return *v / 1e6; // Wh or W
            if (const auto c = read_number(battery / charge); c && voltage) return *c / 1e6 * (*voltage / 1e6);
            return std::nullopt;
        };
        const auto now = scaled("energy_now", "charge_now"), full = scaled("energy_full", "charge_full");
        auto watts = scaled("power_now", "current_now");
        if (!status || (!capacity && !(now && full && *full > 0.0))) return;
        SystemReadings::Battery b;
        b.percent = capacity ? *capacity : *now / *full * 100.0;
        b.charging = *status == "Charging";
        b.plugged = *status != "Discharging";
        if (*status != battery_status) battery_watts.reset(); // from charging to discharging: a new average
        battery_status = *status;
        if (watts) {
            *watts = std::abs(*watts);
            battery_watts = battery_watts ? *battery_watts * 0.9 + *watts * 0.1 : *watts;
            b.watts = watts;
        }
        if (battery_watts && *battery_watts >= 0.5 && now && full) {
            if (*status == "Discharging") b.minutes = *now / *battery_watts * 60.0;
            else if (b.charging && *full > *now) b.minutes = (*full - *now) / *battery_watts * 60.0;
        }
        r.battery = b;
    }

    void read_cpu(SystemReadings &r) {
        std::ifstream stat("/proc/stat");
        std::string line;
        std::vector<std::pair<int, CpuTimes>> cores;
        CpuTimes all;
        while (std::getline(stat, line) && line.starts_with("cpu")) {
            std::istringstream in(line);
            std::string name;
            std::uint64_t user = 0, nice = 0, system = 0, idle = 0, iowait = 0, irq = 0, softirq = 0, steal = 0;
            in >> name >> user >> nice >> system >> idle >> iowait >> irq >> softirq >> steal;
            const std::uint64_t busy = user + nice + system + irq + softirq + steal;
            const CpuTimes times{busy, busy + idle + iowait};
            if (name == "cpu") all = times;
            else cores.emplace_back(std::atoi(name.c_str() + 3), times);
        }
        if (last_all.total != 0 && all.total > last_all.total && cores.size() == last_cores.size()) {
            r.cpu_percent = busy_percent(all, last_all);
            for (std::size_t i = 0; i < cores.size(); ++i) {
                const double percent = busy_percent(cores[i].second, last_cores[i].second);
                r.cpu_peak_percent = std::max(r.cpu_peak_percent.value_or(0.0), percent);
            }
        }
        last_all = all;
        double khz_sum = 0.0;
        int clocks = 0;
        for (const auto &[cpu, times] : cores) {
            const auto khz = read_number("/sys/devices/system/cpu/cpu" + std::to_string(cpu) + "/cpufreq/scaling_cur_freq");
            if (!khz || *khz <= 0.0) continue;
            khz_sum += *khz;
            ++clocks;
            r.cpu_peak_ghz = std::max(r.cpu_peak_ghz.value_or(0.0), *khz / 1e6);
        }
        if (clocks > 0) r.cpu_ghz = khz_sum / clocks / 1e6;
        last_cores = std::move(cores);
        if (!cpu_hwmon.empty())
            if (const auto mc = read_number(cpu_hwmon / "temp1_input")) r.cpu_celsius = *mc / 1000.0;
        // zenpower's power1 is the cores' (SVI2_P_Core); k10temp and coretemp report none.
        if (!cpu_hwmon.empty() && read_line(cpu_hwmon / "name").value_or("") == "zenpower")
            if (const auto uw = read_number(cpu_hwmon / "power1_input")) r.cpu_watts = *uw / 1e6;
    }

    static void read_memory(SystemReadings &r) {
        std::ifstream meminfo("/proc/meminfo");
        std::string key;
        std::uint64_t kb = 0, total = 0, available = 0;
        while (meminfo >> key >> kb) {
            if (key == "MemTotal:") total = kb;
            else if (key == "MemAvailable:") available = kb;
            meminfo.ignore(64, '\n');
        }
        if (total == 0) return;
        r.ram_total = total * 1024u;
        r.ram_used = (total - std::min(total, available)) * 1024u;
    }

    // This process's GPU clients: their busy time per engine, deduplicated by drm-client-id (several file descriptors
    // can share one client); the busiest engine. Also finds the GPU from the first render node.
    std::optional<double> fdinfo_busy(std::int64_t now_ns) {
        std::map<std::string, double> engine_ns, capacity;
        std::set<std::string> clients;
        std::error_code ec;
        for (const auto &entry : fs::directory_iterator("/proc/self/fd", ec)) {
            const fs::path target = fs::read_symlink(entry.path(), ec);
            if (ec || !target.string().starts_with("/dev/dri/")) continue;
            if (gpu_device.empty() && target.filename().string().starts_with("renderD"))
                gpu_device = fs::path("/sys/class/drm") / target.filename() / "device";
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
        last_wall_ns = now_ns;
        if (busiest) busiest = std::clamp(*busiest, 0.0, 100.0);
        return busiest;
    }

    void read_gpu(SystemReadings &r) {
        // The whole GPU where the driver reports it (amdgpu), else this process's share.
        const auto own = fdinfo_busy(steady_now_ns());
        if (gpu_device.empty()) return;
        r.gpu_percent = read_number(gpu_device / "gpu_busy_percent");
        if (!r.gpu_percent) r.gpu_percent = own;
        // An APU's gpu_metrics (format 2: Van Gogh, Rembrandt and older; 3: Strix and newer) splits its power into
        // the CPU cores and the graphics; its hwmon power is the whole package's. A discrete GPU's (format 1) does
        // not, and its hwmon power is the board's. Offsets as in the kernel's kgd_pp_interface.h.
        const std::string metrics = read_bytes(gpu_device / "gpu_metrics");
        const int format = metrics.size() >= 4 ? static_cast<unsigned char>(metrics[2]) : 0;
        const int content = metrics.size() >= 4 ? static_cast<unsigned char>(metrics[3]) : 0;
        std::optional<double> cpu_watts;
        if (format == 2) {
            cpu_watts = metrics_watts<std::uint16_t>(metrics, content == 0 ? 46 : 42);
            r.gpu_watts = metrics_watts<std::uint16_t>(metrics, content == 0 ? 50 : 46);
        } else if (format == 3 && content == 0) {
            cpu_watts = metrics_watts<std::uint32_t>(metrics, 132); // average_all_core_power
            r.gpu_watts = metrics_watts<std::uint32_t>(metrics, 124); // average_gfx_power
        }
        if (cpu_watts) r.cpu_watts = cpu_watts; // else zenpower's, when it has some
        std::error_code ec;
        for (const auto &hwmon : fs::directory_iterator(gpu_device / "hwmon", ec)) {
            if (const auto mc = read_number(hwmon.path() / "temp1_input")) r.gpu_celsius = *mc / 1000.0;
            if (const auto hz = read_number(hwmon.path() / "freq1_input")) r.gpu_mhz = *hz / 1e6;
            if (format == 1 || format == 0) {
                r.gpu_watts = read_number(hwmon.path() / "power1_average");
                if (!r.gpu_watts) r.gpu_watts = read_number(hwmon.path() / "power1_input");
                if (r.gpu_watts) *r.gpu_watts /= 1e6;
            }
            break;
        }
        const auto used = read_number(gpu_device / "mem_info_vram_used"), total = read_number(gpu_device / "mem_info_vram_total");
        if (used && total && *total > 0.0) {
            r.vram_used = static_cast<std::uint64_t>(*used);
            r.vram_total = static_cast<std::uint64_t>(*total);
        }
    }
};

Sensors::Sensors() : impl_(std::make_unique<Impl>()) {}
Sensors::~Sensors() = default;

SystemReadings Sensors::read(std::uint64_t, bool) {
    SystemReadings r;
    impl_->read_cpu(r);
    Impl::read_memory(r);
    impl_->read_gpu(r);
    impl_->read_battery(r);
    return r;
}

#endif

} // namespace mhf::perf
