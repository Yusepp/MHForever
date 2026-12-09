// The crash handler (crash/crash_handler.hpp) in a child process that really crashes: a bad memory access, an uncaught
// exception and an abort each leave a report that says what happened, and the program still ends as the crash ends it.

#include "crash/crash_handler.hpp"

#include "check.hpp"

#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>

namespace fs = std::filesystem;

namespace {

[[noreturn]] void crash(const std::string &how) {
    if (how == "segv") {
        volatile std::uintptr_t address = 16;
        *reinterpret_cast<volatile int *>(address) = 1;
    } else if (how == "throw") {
        throw std::runtime_error("the quest board fell over");
    }
    std::abort();
}

std::string only_report(const fs::path &folder) {
    std::string text;
    int reports = 0;
    std::error_code ec;
    for (const auto &e : fs::directory_iterator(folder, ec)) {
        if (e.path().extension() != ".txt") continue;
        ++reports;
        std::ifstream in(e.path(), std::ios::binary);
        text.assign(std::istreambuf_iterator<char>(in), {});
    }
    return reports == 1 ? text : std::string();
}

} // namespace

int main(int argc, char **argv) {
    if (argc == 4 && std::string(argv[1]) == "--crash") { // the child
        mhf::crash::install("crashtest", argv[2]);
        crash(argv[3]);
    }
    const fs::path base = fs::temp_directory_path() / "mhf_test_crash";
    std::error_code ec;
    fs::remove_all(base, ec);
    for (const std::string how : {"segv", "throw", "abort"}) {
        const fs::path folder = base / how;
        std::string command = "\"" + std::string(argv[0]) + "\" --crash \"" + folder.string() + "\" " + how + " 2>\"" +
                              (base / (how + ".err")).string() + "\"";
#if defined(_WIN32)
        command = "\"" + command + "\""; // cmd /c takes away the outer quotes
#endif
        fs::create_directories(base, ec);
        const int code = std::system(command.c_str());
        MHF_CHECK(code != 0);
        const std::string report = only_report(folder);
        MHF_CHECK(report.find("MHForever crash report") != std::string::npos);
        MHF_CHECK(report.find("program: crashtest") != std::string::npos);
        MHF_CHECK(report.find("stack:") != std::string::npos);
        if (how == "segv") {
#if defined(_WIN32)
            MHF_CHECK(report.find("access violation") != std::string::npos);
            MHF_CHECK(report.find("writing 0x10") != std::string::npos);
#else
            MHF_CHECK(report.find("SIGSEGV") != std::string::npos);
            MHF_CHECK(report.find("address: 0x10") != std::string::npos);
#endif
        } else if (how == "throw") {
            MHF_CHECK(report.find("uncaught exception: the quest board fell over") != std::string::npos);
        } else {
            MHF_CHECK(report.find("abort") != std::string::npos);
        }
#if defined(_WIN32)
        bool dump = false;
        for (const auto &e : fs::directory_iterator(folder, ec)) dump = dump || e.path().extension() == ".dmp";
        MHF_CHECK(dump);
#endif
    }
    fs::remove_all(base, ec);
    return mhf::test::finish("crash");
}
