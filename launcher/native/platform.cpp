#include "platform.hpp"

#include <cerrno>
#include <cstdlib>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <random>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <bcrypt.h>
#include <dwmapi.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace mhf::launcher::platform {

namespace fs = std::filesystem;

fs::path from_utf8(const std::string &s) {
    return fs::path(std::u8string(reinterpret_cast<const char8_t *>(s.data()), s.size()));
}

std::string to_utf8(const fs::path &p) {
    const std::u8string u = p.u8string();
    return std::string(reinterpret_cast<const char *>(u.data()), u.size());
}

std::string computer_name() {
#if defined(_WIN32)
    wchar_t name[MAX_COMPUTERNAME_LENGTH + 1]{};
    DWORD size = MAX_COMPUTERNAME_LENGTH + 1;
    return GetComputerNameW(name, &size) ? "win:" + to_utf8(name) : "windows";
#else
    char name[256]{};
    return gethostname(name, sizeof(name) - 1) == 0 ? std::string("unix:") + name : "unix";
#endif
}

void set_env(const char *name, const fs::path &value) {
#if defined(_WIN32)
    const std::wstring wide(name, name + std::strlen(name));
    _wputenv_s(wide.c_str(), value.wstring().c_str()); // the C runtime's copy and the process's (CreateProcessW)
#else
    setenv(name, value.c_str(), 1);
#endif
}

#if defined(_WIN32)

namespace {

std::wstring widen(const std::string &s) {
    if (s.empty()) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    std::wstring w(static_cast<std::size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), n);
    return w;
}

// Quotes one argument for CreateProcess (the rules of CommandLineToArgvW).
std::wstring quote(const std::wstring &arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\"") == std::wstring::npos) return arg;
    std::wstring out = L"\"";
    std::size_t slashes = 0;
    for (const wchar_t c : arg) {
        if (c == L'\\') {
            ++slashes;
        } else if (c == L'"') {
            out.append(slashes * 2 + 1, L'\\');
            out.push_back(L'"');
            slashes = 0;
            continue;
        } else {
            slashes = 0;
        }
        out.push_back(c);
    }
    out.append(slashes, L'\\');
    out.push_back(L'"');
    return out;
}

} // namespace

fs::path executable_dir() {
    std::wstring buf(MAX_PATH, L'\0');
    while (true) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (n < buf.size()) {
            buf.resize(n);
            break;
        }
        buf.resize(buf.size() * 2);
    }
    return fs::path(buf).parent_path();
}

void random_bytes(std::uint8_t *out, std::size_t size) {
    BCryptGenRandom(nullptr, out, static_cast<ULONG>(size), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
}

void style_window(void *window) {
    HWND hwnd = static_cast<HWND>(window);
    if (hwnd == nullptr) return;
    const BOOL dark = TRUE;
    DwmSetWindowAttribute(hwnd, 20 /* DWMWA_USE_IMMERSIVE_DARK_MODE */, &dark, sizeof dark);
    const COLORREF caption = RGB(0x0b, 0x0c, 0x10);
    DwmSetWindowAttribute(hwnd, 35 /* DWMWA_CAPTION_COLOR (Windows 11) */, &caption, sizeof caption);
    HICON icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(1));
    if (icon != nullptr) {
        SendMessageW(hwnd, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        SendMessageW(hwnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
    }
}

struct HandleDeleter {
    void operator()(HANDLE h) const noexcept {
        if (h != nullptr && h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
};
using HandlePtr = std::unique_ptr<void, HandleDeleter>;

std::optional<Process> Process::start(const fs::path &program, const std::vector<std::string> &args, const fs::path &cwd,
                                      const fs::path &log_file, std::string &error, bool own_group) {
    std::wstring cmd = quote(program.wstring());
    for (const auto &a : args) cmd += L" " + quote(widen(a));
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE raw_log = CreateFileW(log_file.wstring().c_str(), GENERIC_WRITE, FILE_SHARE_READ, &sa, CREATE_ALWAYS,
                                 FILE_ATTRIBUTE_NORMAL, nullptr);
    HandlePtr log(raw_log != INVALID_HANDLE_VALUE ? raw_log : nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (log) {
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        si.hStdOutput = log.get();
        si.hStdError = log.get();
    }
    // (own_group: started suspended, put in a job that ends its processes when stopped or closed, then let run)
    HandlePtr job(own_group ? CreateJobObjectW(nullptr, nullptr) : nullptr);
    if (job) {
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job.get(), JobObjectExtendedLimitInformation, &limits, sizeof limits);
    }
    PROCESS_INFORMATION pi{};
    const BOOL ok = CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, log != nullptr,
                                   CREATE_NO_WINDOW | (job ? CREATE_SUSPENDED : 0), nullptr,
                                   cwd.wstring().c_str(), &si, &pi);
    log.reset();
    if (!ok) {
        error = "Windows could not start " + to_utf8(program.filename()) + " (error " + std::to_string(GetLastError()) + ").";
        return std::nullopt;
    }
    HandlePtr proc(pi.hProcess);
    HandlePtr thread(pi.hThread);
    if (job) {
        if (!AssignProcessToJobObject(job.get(), proc.get())) job.reset();
        ResumeThread(thread.get());
    }
    Process p;
    p.handle_ = proc.release();
    p.job_ = job.release();
    return p;
}

Process::Process(Process &&other) noexcept : handle_(other.handle_), job_(other.job_) {
    other.handle_ = nullptr;
    other.job_ = nullptr;
}
Process &Process::operator=(Process &&other) noexcept {
    std::swap(handle_, other.handle_);
    std::swap(job_, other.job_);
    return *this;
}
Process::~Process() {
    if (handle_ != nullptr) CloseHandle(static_cast<HANDLE>(handle_));
    if (job_ != nullptr) CloseHandle(static_cast<HANDLE>(job_));
}

int Process::wait() {
    WaitForSingleObject(static_cast<HANDLE>(handle_), INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(static_cast<HANDLE>(handle_), &code);
    return static_cast<int>(code);
}

std::optional<int> Process::poll() {
    if (WaitForSingleObject(static_cast<HANDLE>(handle_), 0) != WAIT_OBJECT_0) return std::nullopt;
    DWORD code = 0;
    GetExitCodeProcess(static_cast<HANDLE>(handle_), &code);
    return static_cast<int>(code);
}

void Process::stop() {
    if (job_ != nullptr) TerminateJobObject(static_cast<HANDLE>(job_), 1);
    else if (handle_ != nullptr) TerminateProcess(static_cast<HANDLE>(handle_), 1);
}

#else // POSIX (Linux, Steam Deck)

fs::path executable_dir() {
    std::error_code ec;
    const fs::path self = fs::read_symlink("/proc/self/exe", ec);
    return ec ? fs::current_path() : self.parent_path();
}

void random_bytes(std::uint8_t *out, std::size_t size) {
    std::ifstream urandom("/dev/urandom", std::ios::binary);
    if (urandom) urandom.read(reinterpret_cast<char *>(out), static_cast<std::streamsize>(size));
    if (urandom && urandom.gcount() == static_cast<std::streamsize>(size)) return;
    std::random_device fallback; // no /dev/urandom (an unusual container): the standard device still works
    for (std::size_t i = 0; i < size; ++i) out[i] = static_cast<std::uint8_t>(fallback());
}

void style_window(void *) {} // the desktop draws the title bar; SDL sets the icon

std::optional<Process> Process::start(const fs::path &program, const std::vector<std::string> &args, const fs::path &cwd,
                                      const fs::path &log_file, std::string &error, bool own_group) {
    // The child changes to `cwd` before it starts the program, so a relative program must be resolved here.
    std::error_code ec;
    const fs::path absolute = fs::absolute(program, ec);
    std::vector<std::string> argv_store;
    argv_store.push_back((ec ? program : absolute).string());
    argv_store.insert(argv_store.end(), args.begin(), args.end());
    std::vector<char *> argv;
    for (auto &a : argv_store) argv.push_back(a.data());
    argv.push_back(nullptr);

    // A pipe tells us why exec failed: the child can only report it through its exit code otherwise.
    int report[2] = {-1, -1};
    if (pipe(report) != 0) {
        error = "Could not start the game process (" + std::string(std::strerror(errno)) + ").";
        return std::nullopt;
    }
    if (fcntl(report[1], F_SETFD, FD_CLOEXEC) != 0) {
        close(report[0]);
        close(report[1]);
        error = "Could not start the game process (" + std::string(std::strerror(errno)) + ").";
        return std::nullopt;
    }
    const pid_t pid = fork();
    if (pid < 0) {
        const int failed = errno;
        close(report[0]);
        close(report[1]);
        error = "Could not start the game process (" + std::string(std::strerror(failed)) + ").";
        return std::nullopt;
    }
    if (pid == 0) {
        close(report[0]);
        const auto report_failure = [&](int code) {
            const ssize_t ignored = write(report[1], &code, sizeof code);
            (void)ignored;
        };
        if (own_group) setpgid(0, 0);
        if (chdir(cwd.c_str()) != 0) {
            report_failure(errno);
            _exit(126);
        }
        const int fd = open(log_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
        if (fd >= 0) {
            dup2(fd, 1);
            dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        execv(argv[0], argv.data());
        report_failure(errno);
        _exit(127);
    }
    close(report[1]);
    int child_error = 0;
    ssize_t read_bytes = 0;
    do {
        read_bytes = read(report[0], &child_error, sizeof child_error);
    } while (read_bytes < 0 && errno == EINTR);
    close(report[0]);
    if (read_bytes == static_cast<ssize_t>(sizeof child_error)) {
        int status = 0;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
        }
        error = "Could not start " + to_utf8(program.filename()) + " (" + std::string(std::strerror(child_error)) + ").";
        return std::nullopt;
    }
    if (own_group) setpgid(pid, pid); // (also here: the group exists before stop() can be called)
    Process p;
    p.pid_ = pid;
    p.group_ = own_group;
    return p;
}

Process::Process(Process &&other) noexcept : pid_(other.pid_), group_(other.group_) { other.pid_ = -1; }
Process &Process::operator=(Process &&other) noexcept {
    std::swap(pid_, other.pid_);
    std::swap(group_, other.group_);
    return *this;
}
Process::~Process() = default;

int Process::wait() {
    if (pid_ <= 0) return -1;
    int status = 0;
    while (waitpid(pid_, &status, 0) < 0) {
        if (errno != EINTR) {
            pid_ = -1;
            return -1;
        }
    }
    pid_ = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

std::optional<int> Process::poll() {
    if (pid_ <= 0) return -1;
    int status = 0;
    const pid_t r = waitpid(pid_, &status, WNOHANG);
    if (r == 0) return std::nullopt;
    if (r < 0) {
        if (errno == EINTR) return std::nullopt;
        pid_ = -1;
        return -1;
    }
    pid_ = -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

void Process::stop() {
    if (pid_ > 0) kill(group_ ? -pid_ : pid_, SIGTERM);
}

#endif

} // namespace mhf::launcher::platform
