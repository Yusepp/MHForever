#pragma once

// Operating-system services the launcher needs: paths, processes, randomness, window chrome. The window, its dialogs and
// the clipboard are SDL's (ui/app.cpp, ui/service_backend.cpp).

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace mhf::launcher::platform {

std::filesystem::path executable_dir();
std::string computer_name();

void random_bytes(std::uint8_t *out, std::size_t size);

// Windows: a dark title bar in the launcher's ground colour and the program's icon on `window` (an HWND). Elsewhere nothing.
void style_window(void *window);

class Process {
public:
    // Starts `program` with `args` in `cwd`; stdout and stderr go to `log_file`. No console window on Windows.
    // `own_group`: in a process group of its own (POSIX) or a job object (Windows), so stop() reaches what it starts too.
    static std::optional<Process> start(const std::filesystem::path &program, const std::vector<std::string> &args,
                                        const std::filesystem::path &cwd, const std::filesystem::path &log_file,
                                        std::string &error, bool own_group = false);
    Process(Process &&other) noexcept;
    Process &operator=(Process &&other) noexcept;
    Process(const Process &) = delete;
    Process &operator=(const Process &) = delete;
    ~Process();

    // Blocks until the process ends; returns its exit code.
    int wait();
    // Exit code if it has already ended.
    std::optional<int> poll();
    // Asks it to end (SIGTERM, to its group when it has one); Windows ends it (and its job's processes).
    void stop();

private:
    Process() = default;
#if defined(_WIN32)
    void *handle_{};
    void *job_{}; // (own_group) ends every process in it when closed
#else
    int pid_{-1};
    bool group_ = false;
#endif
};

// Sets an environment variable for this process and the programs it starts from now on.
void set_env(const char *name, const std::filesystem::path &value);

std::filesystem::path from_utf8(const std::string &s);
std::string to_utf8(const std::filesystem::path &p);

} // namespace mhf::launcher::platform
