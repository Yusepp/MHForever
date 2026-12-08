#pragma once

// The launcher's command-line modes: `--install`, `--list`, `--set`, `--play`, `--check-update`, `--update`, `--version`.
// They run without a window: MHForever runs them when given one of these options, and MHForever-cli, which opens no
// window, offers all of them where there is no display (a terminal, a server, Steam's game mode).

#include <string>
#include <vector>

namespace mhf::launcher::cli {

// True for the first argument of a command-line mode.
bool handles(const std::string &first_argument);

// Runs the mode named by args[1]; returns the program's exit code.
int run(const std::vector<std::string> &args);

} // namespace mhf::launcher::cli
