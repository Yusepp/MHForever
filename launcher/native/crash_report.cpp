#include "crash_report.hpp"

#include "platform.hpp"

#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <iterator>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <csignal>
#include <sys/utsname.h>
#endif

namespace mhf::launcher::crash_report {

namespace fs = std::filesystem;

namespace {

constexpr std::size_t kKeptReports = 10;
constexpr std::uintmax_t kLogLimit = 4u << 20;  // a longer log keeps its start and its end
constexpr std::uintmax_t kLogHead = 1u << 20;
constexpr std::uintmax_t kCrashFileLimit = 64u << 20; // a minidump larger than this is left out

std::string read_file(const fs::path &path, std::uintmax_t limit = kCrashFileLimit) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::error_code ec;
    const std::uintmax_t size = fs::file_size(path, ec);
    if (ec || size <= limit) return std::string(std::istreambuf_iterator<char>(in), {});
    // The start (how it was set up) and the end (where it stopped).
    const std::uintmax_t tail = limit - kLogHead;
    std::string head(kLogHead, '\0'), end(tail, '\0');
    in.read(head.data(), static_cast<std::streamsize>(head.size()));
    in.seekg(static_cast<std::streamoff>(size - tail));
    in.read(end.data(), static_cast<std::streamsize>(end.size()));
    return head + "\n[... " + std::to_string(size - limit) + " bytes of the log left out ...]\n" + end;
}

// The rest of the line from `from`, without its end (a file written in text mode on Windows ends lines with \r\n).
std::string line_at(const std::string &text, std::size_t from) {
    std::string line = text.substr(from, text.find('\n', from) - from);
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return line;
}

void replace_all(std::string &text, const std::string &from, const std::string &to) {
    if (from.empty()) return;
    for (std::size_t at = text.find(from); at != std::string::npos; at = text.find(from, at + to.size())) {
        text.replace(at, from.size(), to);
    }
}

std::string home_folder() {
#if defined(_WIN32)
    const char *home = std::getenv("USERPROFILE");
#else
    const char *home = std::getenv("HOME");
#endif
    return home != nullptr ? home : "";
}

std::string system_line() {
#if defined(_WIN32)
    using RtlGetVersion = LONG(WINAPI *)(OSVERSIONINFOW *);
    OSVERSIONINFOW v{};
    v.dwOSVersionInfoSize = sizeof v;
    if (const HMODULE ntdll = GetModuleHandleW(L"ntdll.dll")) {
        if (const auto get = reinterpret_cast<RtlGetVersion>(GetProcAddress(ntdll, "RtlGetVersion"))) get(&v);
    }
    SYSTEM_INFO si{};
    GetNativeSystemInfo(&si);
    return "Windows " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "." +
           std::to_string(v.dwBuildNumber) +
           (si.wProcessorArchitecture == PROCESSOR_ARCHITECTURE_ARM64 ? " arm64" : " x64");
#else
    utsname u{};
    if (uname(&u) != 0) return "Linux";
    return std::string(u.sysname) + " " + u.release + " " + u.machine;
#endif
}

std::string utc_now(const char *format) {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char b[40];
    std::strftime(b, sizeof b, format, &tm);
    return b;
}

std::uint32_t dos_now() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    return static_cast<std::uint32_t>(((tm.tm_year - 80) << 25) | ((tm.tm_mon + 1) << 21) | (tm.tm_mday << 16) |
                                      (tm.tm_hour << 11) | (tm.tm_min << 5) | (tm.tm_sec / 2));
}

void put16(std::string &out, std::uint32_t v) {
    out.push_back(static_cast<char>(v & 0xFFu));
    out.push_back(static_cast<char>((v >> 8) & 0xFFu));
}
void put32(std::string &out, std::uint32_t v) {
    put16(out, v & 0xFFFFu);
    put16(out, v >> 16);
}

// The crash files waiting, oldest first.
std::vector<fs::path> crash_files(const fs::path &data_dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto &e : fs::directory_iterator(crash_folder(data_dir), ec)) {
        const std::string name = platform::to_utf8(e.path().filename());
        if (e.is_regular_file(ec) && name.rfind("crash-", 0) == 0) files.push_back(e.path());
    }
    std::sort(files.begin(), files.end());
    return files;
}

} // namespace

fs::path crash_folder(const fs::path &data_dir) { return data_dir / "crashes"; }
fs::path reports_folder(const fs::path &data_dir) { return data_dir / "crash-reports"; }

bool is_crash_exit(int code) {
#if defined(_WIN32)
    return code == 3 || (static_cast<std::uint32_t>(code) & 0xC0000000u) == 0xC0000000u; // an error's severity
#else
    if (code <= 128) return false;
    const int sig = code - 128;
    return sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE || sig == SIGABRT || sig == SIGSYS ||
           sig == SIGTRAP;
#endif
}

std::string describe_exit(int code) {
#if defined(_WIN32)
    const auto status = static_cast<std::uint32_t>(code);
    if ((status & 0xC0000000u) == 0xC0000000u) {
        char hex[16];
        std::snprintf(hex, sizeof hex, "0x%08X", status);
        const char *name = status == 0xC0000005u   ? "access violation"
                           : status == 0xC00000FDu ? "stack overflow"
                           : status == 0xC000001Du ? "illegal instruction"
                           : status == 0xC0000094u ? "integer division by zero"
                           : status == 0xC0000409u ? "stack buffer overrun or fast fail"
                           : status == 0xC0000374u ? "heap corruption"
                           : status == 0xE06D7363u ? "uncaught C++ exception"
                                                   : "exception";
        return std::string(hex) + " (" + name + ")";
    }
    if (code == 3) return "code 3 (abort)";
#else
    if (code > 128 && code < 128 + 65) {
        const int sig = code - 128;
        const char *name = sig == SIGSEGV   ? "SIGSEGV, bad memory access"
                           : sig == SIGBUS  ? "SIGBUS, bad memory access"
                           : sig == SIGILL  ? "SIGILL, illegal instruction"
                           : sig == SIGFPE  ? "SIGFPE, arithmetic error"
                           : sig == SIGABRT ? "SIGABRT, abort"
                           : sig == SIGKILL ? "SIGKILL, killed"
                           : sig == SIGTERM ? "SIGTERM, asked to end"
                                            : nullptr;
        return "signal " + std::to_string(sig) + (name ? std::string(" (") + name + ")" : std::string());
    }
#endif
    return "code " + std::to_string(code);
}

bool pending(const fs::path &data_dir) { return !crash_files(data_dir).empty(); }

std::string scrub(std::string text, const std::vector<std::string> &private_words) {
    std::string home = home_folder();
    while (home.size() > 1 && (home.back() == '/' || home.back() == '\\')) home.pop_back();
    if (home.size() > 1) {
        replace_all(text, home, "~");
        std::string other = home; // the same folder written with the other slash
        std::replace(other.begin(), other.end(), '\\', '/');
        replace_all(text, other, "~");
        std::replace(other.begin(), other.end(), '/', '\\');
        replace_all(text, other, "~");
    }
    for (const std::string &word : private_words) {
        if (word.size() >= 3) replace_all(text, word, "<private>");
    }
    return text;
}

Json sanitized_settings(const Json &settings) {
    Json out;
    if (!settings.is_object()) return out;
    for (const auto &[key, value] : settings.as_object()) {
        // Where the player meets others, and through what.
        if (key == "adhocServer" || key == "adhocRoom" || key == "friendRelays") continue;
        if (value.is_string() && value.as_string().find_first_of("/\\") != std::string::npos) {
            out[key] = "(a path)";
            continue;
        }
        out[key] = value;
    }
    return out;
}

std::uint32_t crc32(std::string_view data) {
    static const auto table = [] {
        std::array<std::uint32_t, 256> t{};
        for (std::uint32_t i = 0; i < 256; ++i) {
            std::uint32_t c = i;
            for (int k = 0; k < 8; ++k) c = (c & 1u) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    std::uint32_t c = 0xFFFFFFFFu;
    for (const char ch : data) c = table[(c ^ static_cast<unsigned char>(ch)) & 0xFFu] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

std::string zip(const std::vector<std::pair<std::string, std::string>> &entries, std::uint32_t dos_time) {
    std::string out, central;
    for (const auto &[name, data] : entries) {
        const std::uint32_t crc = crc32(data);
        const auto size = static_cast<std::uint32_t>(data.size());
        const auto offset = static_cast<std::uint32_t>(out.size());
        // Local file header: version 2.0, UTF-8 names (bit 11), stored.
        put32(out, 0x04034B50u);
        put16(out, 20);
        put16(out, 0x0800);
        put16(out, 0);
        put32(out, dos_time);
        put32(out, crc);
        put32(out, size);
        put32(out, size);
        put16(out, static_cast<std::uint32_t>(name.size()));
        put16(out, 0);
        out += name;
        out += data;
        // Its central directory entry.
        put32(central, 0x02014B50u);
        put16(central, 20);
        put16(central, 20);
        put16(central, 0x0800);
        put16(central, 0);
        put32(central, dos_time);
        put32(central, crc);
        put32(central, size);
        put32(central, size);
        put16(central, static_cast<std::uint32_t>(name.size()));
        put16(central, 0);
        put16(central, 0);
        put16(central, 0);
        put16(central, 0);
        put32(central, 0);
        put32(central, offset);
        central += name;
    }
    const auto central_offset = static_cast<std::uint32_t>(out.size());
    out += central;
    put32(out, 0x06054B50u); // end of central directory
    put16(out, 0);
    put16(out, 0);
    put16(out, static_cast<std::uint32_t>(entries.size()));
    put16(out, static_cast<std::uint32_t>(entries.size()));
    put32(out, static_cast<std::uint32_t>(central.size()));
    put32(out, central_offset);
    put16(out, 0);
    return out;
}

Report build(const Input &input) {
    Report r;
    const std::vector<fs::path> files = crash_files(input.data_dir);
    std::vector<std::pair<std::string, std::string>> entries;
    // What happened: the crash file's own line, or the exit code.
    for (const fs::path &f : files) {
        if (f.extension() != ".txt") continue;
        const std::string text = read_file(f);
        const std::size_t at = text.find("\ncrash: ");
        if (at == std::string::npos) continue;
        const std::size_t end = text.find('\n', at + 8);
        r.what = line_at(text, at + 8);
        if (const std::size_t why = text.find("\nreason: "); why != std::string::npos) {
            r.what += ": " + line_at(text, why + 9);
        }
    }
    if (r.what.empty() && input.exit_code) r.what = describe_exit(*input.exit_code);
    if (r.what.empty()) r.what = "an unknown crash";

    std::string summary = "MHForever " MHF_VERSION_STRING " crash report\n";
    summary += "created: " + utc_now("%Y-%m-%d %H:%M:%S UTC") + "\n";
    summary += "system: " + system_line() + "\n";
    if (!input.game.empty()) {
        summary += "game: " + input.game + (input.disc_id.empty() ? "" : " (" + input.disc_id + ")") + "\n";
    }
    if (!input.program.empty()) summary += "program: " + input.program + "\n";
    if (input.exit_code) summary += "ended with: " + describe_exit(*input.exit_code) + "\n";
    if (input.seconds >= 0) summary += "session: " + std::to_string(input.seconds) + " s\n";
    summary += "what happened: " + r.what + "\n";
    summary += "files:";

    std::error_code ec;
    if (!input.log.empty() && fs::is_regular_file(input.log, ec)) {
        entries.emplace_back("game.log", scrub(read_file(input.log, kLogLimit), input.private_words));
        summary += " game.log";
    }
    entries.emplace_back("settings.json", sanitized_settings(input.settings).dump(true) + "\n");
    summary += " settings.json";
    for (const fs::path &f : files) {
        const std::string name = platform::to_utf8(f.filename());
        if (fs::file_size(f, ec) > kCrashFileLimit) continue;
        std::string data = read_file(f);
        if (f.extension() == ".txt") data = scrub(std::move(data), input.private_words);
        entries.emplace_back(name, std::move(data));
        summary += " " + name;
    }
    entries.insert(entries.begin(), {"report.txt", summary + "\n"});

    const fs::path folder = reports_folder(input.data_dir);
    fs::create_directories(folder, ec);
    // A second report in the same second gets a name of its own (the first may still be open on Windows).
    const std::string stem = "MHForever-crash-" + utc_now("%Y%m%d-%H%M%S");
    fs::path out = folder / (stem + ".zip");
    for (int n = 2; fs::exists(out, ec); ++n) out = folder / (stem + "-" + std::to_string(n) + ".zip");
    const fs::path partial = out.string() + ".part";
    {
        std::ofstream f(partial, std::ios::binary | std::ios::trunc);
        const std::string bytes = zip(entries, dos_now());
        f.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
        if (!f) {
            r.error = "could not write " + platform::to_utf8(partial);
            fs::remove(partial, ec);
            return r;
        }
    }
    fs::rename(partial, out, ec);
    if (ec) {
        r.error = "could not write " + platform::to_utf8(out) + ": " + ec.message();
        fs::remove(partial, ec);
        return r;
    }
    r.zip = out;
    for (const fs::path &f : files) fs::remove(f, ec); // they are in the report now
    // The ten newest reports stay.
    std::vector<fs::path> reports;
    for (const auto &e : fs::directory_iterator(folder, ec)) {
        if (e.path().extension() == ".zip") reports.push_back(e.path());
    }
    std::sort(reports.begin(), reports.end());
    for (std::size_t i = 0; i + kKeptReports < reports.size(); ++i) fs::remove(reports[i], ec);
    return r;
}

Report build_for(Launcher &launcher, const std::string &game_id, const fs::path &program, const fs::path &log,
                 std::optional<int> exit_code, std::int64_t seconds) {
    const Json state = launcher.state();
    Input in;
    in.data_dir = launcher.data_dir();
    in.log = log;
    if (exit_code) {
        in.disc_id = launcher.disc_id_for(game_id);
        for (const auto &e : catalog()) {
            if (in.disc_id == e.disc_id) in.game = e.game;
        }
    }
    in.program = platform::to_utf8(program.filename());
    in.exit_code = exit_code;
    in.seconds = seconds;
    in.settings = state["settings"];
    in.private_words.push_back(state["pseudonym"].as_string());
    return build(in);
}

} // namespace mhf::launcher::crash_report
