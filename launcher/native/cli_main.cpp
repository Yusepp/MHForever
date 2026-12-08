// MHForever-cli: the launcher without a window, for where there is no display. See cli.hpp.

#include "cli.hpp"

#include <string>
#include <vector>

int main(int argc, char **argv) {
    return mhf::launcher::cli::run(std::vector<std::string>(argv, argv + argc));
}
