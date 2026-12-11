#pragma once

// Crash reports: when a game ends in a crash, or the launcher finds crash files an earlier run left, everything that
// helps fix it goes into one zip under <data>/crash-reports. The zip holds:
//  - report.txt: the version, the system, the game and copy, how the program ended, and how long it ran;
//  - game.log: the game's log, with the home folder and the player's name taken out;
//  - settings.json: the launcher's settings, without the online room, the servers, the relays or any path;
//  - the crash files (crash/crash_handler.hpp): where it crashed, and on Windows a minidump.
// Nothing is sent: the player opens the folder and shares the zip if they want to.

#include "json.hpp"
#include "launcher.hpp"

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mhf::launcher::crash_report {

// Where the programs write their crash files (MHF_CRASH_DIR for the games), and where the reports go.
[[nodiscard]] std::filesystem::path crash_folder(const std::filesystem::path &data_dir);
[[nodiscard]] std::filesystem::path reports_folder(const std::filesystem::path &data_dir);

// An exit code that only a crash gives: POSIX 128 + SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGSYS or SIGTRAP (as
// platform::Process reports a signal); on Windows an exception code of error severity (0xC..., 0xE... for C++) or
// abort's 3.
[[nodiscard]] bool is_crash_exit(int code);
// That code for a person: "signal 11 (SIGSEGV, bad memory access)", "0xC0000005 (access violation)", "code 1".
[[nodiscard]] std::string describe_exit(int code);
// Crash files are waiting to be put in a report.
[[nodiscard]] bool pending(const std::filesystem::path &data_dir);

struct Input {
    std::filesystem::path data_dir;
    std::filesystem::path log;   // the game's log; empty or missing: none
    std::string game, disc_id;   // empty when it is not about a game session
    std::string program;         // the program's file name
    std::optional<int> exit_code;
    std::int64_t seconds = -1;   // how long the session ran; -1 unknown
    Json settings;               // the launcher's settings
    std::vector<std::string> private_words; // taken out of every text, as well as the home folder
};

struct Report {
    std::filesystem::path zip; // empty: none was written (`error` says why)
    std::string what;          // what happened, in a line: the crash file's, or the exit code's
    std::string error;
};

// Writes the zip; the crash files it took are removed from the crash folder. Keeps the ten newest reports.
[[nodiscard]] Report build(const Input &input);

// build() for the launcher's player: their settings, and their pseudonym taken out. With `exit_code`, of a session of
// `game_id` (the chosen copy for ""); without, of crash files an earlier run left.
[[nodiscard]] Report build_for(Launcher &launcher, const std::string &game_id, const std::filesystem::path &program,
                               const std::filesystem::path &log, std::optional<int> exit_code, std::int64_t seconds);

// For the tests: what goes into the report.
[[nodiscard]] std::string scrub(std::string text, const std::vector<std::string> &private_words);
[[nodiscard]] Json sanitized_settings(const Json &settings);
// A stored (uncompressed) zip of `entries` (name, bytes).
[[nodiscard]] std::string zip(const std::vector<std::pair<std::string, std::string>> &entries,
                              std::uint32_t dos_time = 0);
[[nodiscard]] std::uint32_t crc32(std::string_view data);

} // namespace mhf::launcher::crash_report
