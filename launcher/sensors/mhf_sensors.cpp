// mhf-sensors.exe: MHForever's Windows sensor service (perf/cpu_sensor.hpp). Three ways to run it:
//   --install <folder>   (elevated, by the launcher) <folder> holds PawnIO_setup.exe and the modules the launcher
//                        downloaded. Copies this program and the modules to %ProgramFiles%\MHForever Sensors, which
//                        only administrators can change, checks every file's pinned SHA-256 there, installs PawnIO
//                        unless it is installed already, and registers the service. Progress and errors go to
//                        <folder>\install.log.
//   --uninstall          (elevated) Removes the service and its folder, and PawnIO when this program installed it.
//   --service            (the service control manager) Reads the CPU temperature every second into the shared block
//                        while someone reads it; stops after cpu_sensor::kIdleMs without a reader.

#include "perf/cpu_sensor.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <winsvc.h>
#include <shlobj.h>

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace fs = std::filesystem;
namespace sensor = mhf::perf::cpu_sensor;

namespace {

struct CloseHandleDeleter {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using Handle = std::unique_ptr<void, CloseHandleDeleter>;

struct CloseServiceDeleter {
    void operator()(SC_HANDLE h) const noexcept {
        if (h != nullptr) CloseServiceHandle(h);
    }
};
using ServiceHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, CloseServiceDeleter>;

struct LocalFreeDeleter {
    void operator()(void *p) const noexcept { LocalFree(p); }
};

struct CoTaskMemFreeDeleter {
    void operator()(wchar_t *p) const noexcept { CoTaskMemFree(p); }
};

// --- Files -------------------------------------------------------------------------------------------------------

std::vector<unsigned char> read_file(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::string sha256_hex(const fs::path &path) {
    const std::vector<unsigned char> data = read_file(path);
    if (data.empty()) return {};
    std::array<unsigned char, 32> digest{};
    if (BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, const_cast<PUCHAR>(data.data()), static_cast<ULONG>(data.size()),
                   digest.data(), static_cast<ULONG>(digest.size())) < 0)
        return {};
    std::string hex;
    for (unsigned char b : digest) {
        char two[3];
        std::snprintf(two, sizeof two, "%02x", b);
        hex += two;
    }
    return hex;
}

// Where the service lives: a folder of Program Files, which only administrators can change.
fs::path service_dir() {
    PWSTR raw = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_ProgramFiles, 0, nullptr, &raw);
    const std::unique_ptr<wchar_t, CoTaskMemFreeDeleter> folder(raw); // freed on failure too
    return result == S_OK ? fs::path(folder.get()) / L"MHForever Sensors" : fs::path();
}

fs::path own_path() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (n < path.size()) return path.substr(0, n);
        path.resize(path.size() * 2);
    }
}

// --- Processes and the registry ----------------------------------------------------------------------------------

// Runs `command_line` and waits for it; its exit code, or nothing when it could not start.
std::optional<DWORD> run(std::wstring command_line) {
    STARTUPINFOW startup{};
    startup.cb = sizeof startup;
    PROCESS_INFORMATION info{};
    if (!CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &startup, &info))
        return std::nullopt;
    const Handle process(info.hProcess), thread(info.hThread);
    WaitForSingleObject(info.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(info.hProcess, &code);
    return code;
}

// A value of PawnIO's uninstall key ("DisplayVersion" tells it is installed), from the 64-bit registry.
std::optional<std::wstring> pawnio_value(const wchar_t *name) {
    wchar_t value[1024];
    DWORD size = sizeof value;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\PawnIO", name,
                     RRF_RT_REG_SZ | RRF_SUBKEY_WOW6464KEY, nullptr, value, &size) != ERROR_SUCCESS)
        return std::nullopt;
    return std::wstring(value);
}

// --- PawnIO ------------------------------------------------------------------------------------------------------

// PawnIO's device with one module loaded. The device takes ioctls: load a module, and run one of its functions by
// name (a 32-byte name, then 64-bit arguments in; 64-bit values out).
class PawnIo {
public:
    // The module at `module`, when PawnIO is installed and the module supports this CPU (each checks the vendor).
    static std::optional<PawnIo> open(const fs::path &module) {
        Handle device(CreateFileW(L"\\\\?\\GLOBALROOT\\Device\\PawnIO", GENERIC_READ | GENERIC_WRITE,
                                  FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr));
        if (device.get() == INVALID_HANDLE_VALUE) return std::nullopt;
        std::vector<unsigned char> blob = read_file(module);
        DWORD unused = 0;
        if (blob.empty() || !DeviceIoControl(device.get(), kLoad, blob.data(), static_cast<DWORD>(blob.size()), nullptr, 0, &unused, nullptr))
            return std::nullopt;
        return PawnIo(std::move(device));
    }

    std::optional<std::uint64_t> call(const char *function, std::uint64_t argument) const {
        unsigned char in[32 + 8]{};
        std::memcpy(in, function, std::min<std::size_t>(std::strlen(function), 31));
        std::memcpy(in + 32, &argument, sizeof argument);
        std::uint64_t out = 0;
        DWORD bytes = 0;
        if (!DeviceIoControl(device_.get(), kExecute, in, sizeof in, &out, sizeof out, &bytes, nullptr) || bytes != sizeof out)
            return std::nullopt;
        return out;
    }

private:
    static constexpr DWORD kDeviceType = 41394u << 16u;
    static constexpr DWORD kLoad = kDeviceType | (0x821u << 2u), kExecute = kDeviceType | (0x841u << 2u);

    explicit PawnIo(Handle device) : device_(std::move(device)) {}
    Handle device_;
};

// The CPU's temperature: AMD's Tctl, or Intel's package temperature.
class CpuThermometer {
public:
    explicit CpuThermometer(const fs::path &modules) {
        if ((io_ = PawnIo::open(modules / L"AMDFamily17.bin"))) {
            amd_ = true;
            // Other monitoring tools share the SMN index register; they take this mutex around it.
            pci_mutex_.reset(CreateMutexW(nullptr, FALSE, L"Global\\Access_PCI"));
        } else if ((io_ = PawnIo::open(modules / L"IntelMSR.bin"))) {
            target_ = io_->call("ioctl_read_msr", sensor::kIntelTemperatureTarget);
        }
    }

    std::optional<double> read() const {
        if (!io_) return std::nullopt;
        if (!amd_) {
            const auto status = io_->call("ioctl_read_msr", sensor::kIntelPackageThermStatus);
            return status && target_ ? sensor::intel_package(*status, *target_) : std::nullopt;
        }
        if (pci_mutex_) {
            const DWORD wr = WaitForSingleObject(pci_mutex_.get(), 10);
            if (wr != WAIT_OBJECT_0 && wr != WAIT_ABANDONED) return std::nullopt;
        }
        const auto raw = io_->call("ioctl_read_smn", sensor::kAmdTemperatureSmn);
        if (pci_mutex_) ReleaseMutex(pci_mutex_.get());
        return raw ? std::optional(sensor::amd_tctl(static_cast<std::uint32_t>(*raw))) : std::nullopt;
    }

private:
    std::optional<PawnIo> io_;
    bool amd_ = false;
    std::optional<std::uint64_t> target_;
    Handle pci_mutex_;
};

// --- The service -------------------------------------------------------------------------------------------------

SERVICE_STATUS_HANDLE g_status_handle = nullptr;
Handle g_stop;

void report(DWORD state) {
    SERVICE_STATUS status{};
    status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    status.dwCurrentState = state;
    status.dwControlsAccepted = state == SERVICE_RUNNING ? SERVICE_ACCEPT_STOP : 0u;
    SetServiceStatus(g_status_handle, &status);
}

DWORD WINAPI control(DWORD code, DWORD, void *, void *) {
    if (code == SERVICE_CONTROL_STOP || code == SERVICE_CONTROL_SHUTDOWN) {
        report(SERVICE_STOP_PENDING);
        SetEvent(g_stop.get());
    }
    return NO_ERROR;
}

// The shared block, readable and writable by the system, administrators and the logged-on user (who write only the
// time they read it).
struct UnmapDeleter {
    void operator()(sensor::Block *b) const noexcept { UnmapViewOfFile(b); }
};

void serve() {
    PSECURITY_DESCRIPTOR raw = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)", SDDL_REVISION_1, &raw, nullptr))
        return;
    const std::unique_ptr<void, LocalFreeDeleter> descriptor(raw);
    SECURITY_ATTRIBUTES attributes{sizeof attributes, raw, FALSE};
    const Handle mapping(CreateFileMappingW(INVALID_HANDLE_VALUE, &attributes, PAGE_READWRITE, 0, sizeof(sensor::Block), sensor::kBlockName));
    if (!mapping) return;
    const std::unique_ptr<sensor::Block, UnmapDeleter> block(
        static_cast<sensor::Block *>(MapViewOfFile(mapping.get(), FILE_MAP_ALL_ACCESS, 0, 0, sizeof(sensor::Block))));
    if (!block) return;

    const CpuThermometer thermometer(own_path().parent_path());
    const std::uint64_t started = GetTickCount64();
    block->magic = sensor::kMagic;
    do {
        const std::optional<double> celsius = thermometer.read();
        block->celsius_x10 = celsius ? static_cast<std::int32_t>(*celsius * 10.0) : INT32_MIN;
        const std::uint64_t now = GetTickCount64();
        block->written_ms = now;
        if (now - std::max(started, block->read_ms) > sensor::kIdleMs) break; // no one reads it
    } while (WaitForSingleObject(g_stop.get(), 1000) == WAIT_TIMEOUT);
    block->written_ms = 0;
}

void WINAPI service_main(DWORD, LPWSTR *) {
    g_status_handle = RegisterServiceCtrlHandlerExW(sensor::kServiceName, control, nullptr);
    if (g_status_handle == nullptr) return;
    g_stop.reset(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    report(SERVICE_RUNNING);
    serve();
    report(SERVICE_STOPPED);
}

// --- Install and uninstall ---------------------------------------------------------------------------------------

class Log {
public:
    explicit Log(const fs::path &path) : out_(path, std::ios::app) {}
    bool fail(const std::string &message) {
        out_ << "error: " << message << "\n";
        return false;
    }
    void note(const std::string &message) { out_ << message << "\n"; }

private:
    std::ofstream out_;
};

std::string narrow(const fs::path &p) { return p.string(); }

void stop_service(SC_HANDLE service) {
    SERVICE_STATUS status{};
    if (!ControlService(service, SERVICE_CONTROL_STOP, &status)) return;
    for (int i = 0; i < 50 && QueryServiceStatus(service, &status) && status.dwCurrentState != SERVICE_STOPPED; ++i) Sleep(100);
}

// Copies `name` from `from` to `to` and checks the copy against its pinned SHA-256 (the copy, in a folder only
// administrators can change, is what runs).
bool place(Log &log, const fs::path &from, const fs::path &to, const sensor::Download &file) {
    std::error_code error;
    fs::copy_file(from / file.file, to / file.file, fs::copy_options::overwrite_existing, error);
    if (error) return log.fail("cannot copy " + narrow(file.file) + ": " + error.message());
    if (sha256_hex(to / file.file) != file.sha256) {
        fs::remove(to / file.file, error);
        return log.fail(narrow(file.file) + " is not the file MHForever expects (SHA-256 mismatch)");
    }
    return true;
}

bool install(const fs::path &downloads) {
    Log log(downloads / L"install.log");
    const fs::path dir = service_dir();
    std::error_code error;
    if (dir.empty() || (fs::create_directories(dir, error), error)) return log.fail("cannot create the service folder");

    const ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS));
    if (!manager) return log.fail("cannot open the service manager");
    ServiceHandle service(OpenServiceW(manager.get(), sensor::kServiceName, SERVICE_ALL_ACCESS));
    if (service) stop_service(service.get()); // an update: its program is about to be replaced

    fs::copy_file(own_path(), dir / L"mhf-sensors.exe", fs::copy_options::overwrite_existing, error);
    if (error) return log.fail("cannot copy mhf-sensors.exe: " + error.message());
    for (const sensor::Download &file : sensor::kModuleFiles)
        if (!place(log, downloads, dir, file)) return false;

    if (!pawnio_value(L"DisplayVersion")) {
        log.note("installing PawnIO");
        if (!place(log, downloads, dir, sensor::kInstaller)) return false;
        const auto code = run(L"\"" + (dir / sensor::kInstaller.file).wstring() + L"\" -install -silent");
        fs::remove(dir / sensor::kInstaller.file, error);
        if (!code || (*code != ERROR_SUCCESS && *code != ERROR_SUCCESS_REBOOT_REQUIRED))
            return log.fail("PawnIO's installer failed (" + std::to_string(code.value_or(0xFFFFFFFFu)) + ")");
        std::ofstream(dir / L"installed-pawnio") << "MHForever installed PawnIO; uninstalling removes it.\n";
        if (*code == ERROR_SUCCESS_REBOOT_REQUIRED) log.note("restart Windows to finish PawnIO's install");
    }

    const std::wstring command = L"\"" + (dir / L"mhf-sensors.exe").wstring() + L"\" --service";
    if (!service) {
        service.reset(CreateServiceW(manager.get(), sensor::kServiceName, L"MHForever Sensors", SERVICE_ALL_ACCESS,
                                     SERVICE_WIN32_OWN_PROCESS, SERVICE_DEMAND_START, SERVICE_ERROR_NORMAL,
                                     command.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr));
        if (!service) return log.fail("cannot register the service (" + std::to_string(GetLastError()) + ")");
    } else if (!ChangeServiceConfigW(service.get(), SERVICE_NO_CHANGE, SERVICE_DEMAND_START, SERVICE_NO_CHANGE, command.c_str(),
                                     nullptr, nullptr, nullptr, nullptr, nullptr, nullptr)) {
        return log.fail("cannot update the service (" + std::to_string(GetLastError()) + ")");
    }
    SERVICE_DESCRIPTIONW description{const_cast<LPWSTR>(L"CPU temperature for MHForever's performance monitor, through PawnIO. "
                                                        L"Runs only while the game shows it.")};
    ChangeServiceConfig2W(service.get(), SERVICE_CONFIG_DESCRIPTION, &description);
    // Windows' default rights, plus starting it for the logged-on user (the game starts it when it needs it).
    PSECURITY_DESCRIPTOR raw = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;CCLCSWRPWPDTLOCRRC;;;SY)(A;;CCDCLCSWRPWPDTLOCRSDRCWDWO;;;BA)(A;;CCLCSWRPLOCRRC;;;IU)(A;;CCLCSWLOCRRC;;;SU)",
            SDDL_REVISION_1, &raw, nullptr))
        return log.fail("cannot build the service's rights");
    const std::unique_ptr<void, LocalFreeDeleter> descriptor(raw);
    if (!SetServiceObjectSecurity(service.get(), DACL_SECURITY_INFORMATION, raw)) return log.fail("cannot set the service's rights");
    log.note("installed");
    return true;
}

bool uninstall() {
    const fs::path dir = service_dir();
    if (const ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS)); manager) {
        if (const ServiceHandle service(OpenServiceW(manager.get(), sensor::kServiceName, SERVICE_ALL_ACCESS)); service) {
            stop_service(service.get());
            DeleteService(service.get());
        }
    }
    std::error_code error;
    if (!dir.empty() && fs::exists(dir / L"installed-pawnio", error)) {
        if (const auto command = pawnio_value(L"QuietUninstallString")) run(*command);
    }
    if (!dir.empty()) fs::remove_all(dir, error);
    return !error;
}

} // namespace

int wmain(int argc, wchar_t **argv) {
    const std::wstring mode = argc > 1 ? argv[1] : L"";
    if (mode == L"--service") {
        SERVICE_TABLE_ENTRYW table[] = {{const_cast<LPWSTR>(sensor::kServiceName), service_main}, {nullptr, nullptr}};
        return StartServiceCtrlDispatcherW(table) ? 0 : 1;
    }
    if (mode == L"--install" && argc > 2) return install(argv[2]) ? 0 : 1;
    if (mode == L"--uninstall") return uninstall() ? 0 : 1;
    std::fputs("usage: mhf-sensors --install <folder> | --uninstall | --service\n", stderr);
    return 2;
}
