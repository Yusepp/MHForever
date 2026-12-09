#pragma once

// What a program writes when it crashes, for the launcher's crash reports (launcher/native/crash_report.hpp).
//
// install() catches the crash: a bad memory access, an illegal instruction, a division by zero, an abort or an uncaught
// C++ exception. It then writes crash-<program>-<unix seconds>.txt into the crash folder. The file holds the program
// and its version, the signal or exception and its address, and the stack's return addresses, each with its module and
// offset. On Linux it also lists the executable mappings, and on Windows a minidump (.dmp) is written next to it. The
// summary goes to stderr as well (the game's log). The program then ends as the crash would have ended it, so its exit
// code still says what happened.
//
// Nothing is sent anywhere: the files stay on this computer until the player shares a report.

#include <filesystem>
#include <string_view>

namespace mhf::crash {

// The folder is $MHF_CRASH_DIR when set (the launcher sets it for the games it starts), otherwise `fallback`. Call it
// once, early in main. `program` is a short name used in the files' names.
void install(std::string_view program, const std::filesystem::path &fallback);

// Environment variable naming the crash folder.
inline constexpr const char *kFolderVariable = "MHF_CRASH_DIR";

} // namespace mhf::crash
