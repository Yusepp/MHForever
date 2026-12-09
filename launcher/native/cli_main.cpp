// MHForever-cli: the launcher without a window, for where there is no display. See cli.hpp.

#include "cli.hpp"
#include "crash/crash_handler.hpp"
#include "install/data_dir.hpp"

#include <string>
#include <vector>

int main(int argc, char **argv) {
    mhf::crash::install("MHForever-cli", mhf::launcher::install::user_data_dir() / "crashes"); // crash_report.hpp
    return mhf::launcher::cli::run(std::vector<std::string>(argv, argv + argc));
}
