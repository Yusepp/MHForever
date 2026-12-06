#include "cpu_sensor.hpp"

#include "perf/cpu_sensor.hpp"
#include "updater.hpp"

#include <fstream>
#include <memory>
#include <string>
#include <type_traits>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <winsvc.h>
#endif

namespace mhf::launcher::cpu_sensor {

namespace fs = std::filesystem;
namespace pinned = mhf::perf::cpu_sensor;

#if defined(_WIN32)

namespace {

struct CloseHandleDeleter {
    void operator()(HANDLE h) const noexcept { CloseHandle(h); }
};
struct CloseServiceDeleter {
    void operator()(SC_HANDLE h) const noexcept { CloseServiceHandle(h); }
};
using ServiceHandle = std::unique_ptr<std::remove_pointer_t<SC_HANDLE>, CloseServiceDeleter>;

// Runs `program` with `parameters` as administrator (Windows asks the player) and waits for it. Its exit code, or an
// error message.
std::string run_elevated(const fs::path &program, const std::wstring &parameters, DWORD &code) {
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof info;
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    const std::wstring file = program.wstring();
    info.lpFile = file.c_str();
    info.lpParameters = parameters.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info) || info.hProcess == nullptr)
        return GetLastError() == ERROR_CANCELLED ? "Cancelled." : "Cannot start mhf-sensors.exe (" + std::to_string(GetLastError()) + ").";
    const std::unique_ptr<void, CloseHandleDeleter> process(info.hProcess);
    WaitForSingleObject(process.get(), INFINITE);
    code = 1;
    GetExitCodeProcess(process.get(), &code);
    return {};
}

// The last "error: " line the service's install wrote.
std::string install_error(const fs::path &log) {
    std::ifstream in(log);
    std::string line, last;
    while (std::getline(in, line))
        if (line.starts_with("error: ")) last = line.substr(7);
    return last.empty() ? "The sensor service's install failed." : last;
}

// Downloads one pinned file into `to` and checks it.
std::string fetch(const pinned::Download &file, const fs::path &to, const fs::path &work) {
    if (std::string error = update::download(file.url, to, 0, {}, work); !error.empty()) return error;
    if (update::sha256_of(to) != file.sha256) return to.filename().string() + " is not the file MHForever expects.";
    return {};
}

} // namespace

bool needed() { return true; }

bool installed() {
    const ServiceHandle manager(OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT));
    return manager && ServiceHandle(OpenServiceW(manager.get(), pinned::kServiceName, SERVICE_QUERY_STATUS)) != nullptr;
}

std::string install(const fs::path &base, const fs::path &downloads, const fs::path &work,
                    const std::function<void(const std::string &)> &phase) {
    const fs::path helper = base / "mhf-sensors.exe";
    std::error_code ec;
    if (!fs::exists(helper, ec)) return "This MHForever has no mhf-sensors.exe.";
    fs::create_directories(downloads, ec);
    fs::create_directories(work, ec);
    phase("Downloading PawnIO");
    if (std::string error = fetch(pinned::kInstaller, downloads / pinned::kInstaller.file, work); !error.empty()) return error;
    const fs::path archive = downloads / pinned::kModules.file;
    if (std::string error = fetch(pinned::kModules, archive, work); !error.empty()) return error;
    if (std::string error = update::unpack(archive, downloads / "modules", work); !error.empty()) return error;
    for (const pinned::Download &file : pinned::kModuleFiles) {
        fs::copy_file(downloads / "modules" / file.file, downloads / file.file, fs::copy_options::overwrite_existing, ec);
        if (ec) return "PawnIO's modules are missing " + fs::path(file.file).string() + ".";
    }
    phase("Installing (Windows asks for administrator rights)");
    fs::remove(downloads / "install.log", ec);
    DWORD code = 1;
    if (std::string error = run_elevated(helper, L"--install \"" + downloads.wstring() + L"\"", code); !error.empty()) return error;
    const std::string result = code == 0 ? std::string() : install_error(downloads / "install.log");
    fs::remove_all(downloads, ec); // the service keeps its own copies
    return result;
}

std::string uninstall(const fs::path &base) {
    DWORD code = 1;
    if (std::string error = run_elevated(base / "mhf-sensors.exe", L"--uninstall", code); !error.empty()) return error;
    return code == 0 ? std::string() : "The sensor service could not be removed completely.";
}

#else

bool needed() { return false; }
bool installed() { return false; }
std::string install(const fs::path &, const fs::path &, const fs::path &, const std::function<void(const std::string &)> &) {
    return "Only Windows needs the sensor service.";
}
std::string uninstall(const fs::path &) { return {}; }

#endif

} // namespace mhf::launcher::cpu_sensor
