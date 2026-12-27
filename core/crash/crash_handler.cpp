#include "crash/crash_handler.hpp"

#include "base/version.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <exception>
#include <string>
#include <string_view>
#include <system_error>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first
#include <dbghelp.h>
#include <signal.h>
#include <cwchar>
#else
#include <csignal>
#include <execinfo.h>
#include <fcntl.h>
#include <sys/types.h>
#include <ucontext.h>
#include <unistd.h>
#endif

namespace mhf::crash {

namespace {

// Everything the handler needs, ready before the crash: it allocates nothing.
// ponytail: the crash state is process-lifetime globals with raw OS handles, not RAII owners. The handlers run when the
// process is already broken (in a signal handler, or after an unhandled exception), and they must not depend on
// destructors or on the allocator. Nothing here is released before the process ends.
char g_program[64];
char g_version[48];
char g_reason[512]; // set by the terminate handler: what was thrown

void copy(char *to, std::size_t size, std::string_view from) {
    const std::size_t n = std::min(size - 1, from.size());
    std::memcpy(to, from.data(), n);
    to[n] = '\0';
}

// A fixed-size text buffer, filled without allocating (the crash handlers use it).
struct Text {
    char data[4096];
    std::size_t size = 0;
    void put(const char *s) {
        while (*s && size + 1 < sizeof data) data[size++] = *s++;
    }
    void hex(std::uint64_t v) {
        char b[19] = "0x";
        int n = 0;
        char digits[16];
        do {
            digits[n++] = "0123456789abcdef"[v & 15u];
            v >>= 4;
        } while (v != 0u);
        for (int i = 0; i < n; ++i) b[2 + i] = digits[n - 1 - i];
        b[2 + n] = '\0';
        put(b);
    }
    void dec(std::uint64_t v) {
        char digits[21];
        int n = 0;
        do {
            digits[n++] = static_cast<char>('0' + v % 10u);
            v /= 10u;
        } while (v != 0u);
        char b[21];
        for (int i = 0; i < n; ++i) b[i] = digits[n - 1 - i];
        b[n] = '\0';
        put(b);
    }
};

void header(Text &t) {
    t.put("MHForever crash report\nprogram: ");
    t.put(g_program);
    t.put("\nversion: ");
    t.put(g_version);
    t.put("\ntime: ");
    t.dec(static_cast<std::uint64_t>(std::time(nullptr)));
    t.put(" (unix seconds)\n");
}

void on_terminate() {
    // An exception nobody caught, or std::terminate called: say what, then abort (which the handlers below catch).
    copy(g_reason, sizeof g_reason, "std::terminate called");
    try {
        if (const auto e = std::current_exception()) std::rethrow_exception(e);
    } catch (const std::exception &e) {
        Text t;
        t.put("uncaught exception: ");
        t.put(e.what());
        const std::size_t n = std::min(t.size, sizeof g_reason - 1u);
        std::memcpy(g_reason, t.data, n);
        g_reason[n] = '\0';
    } catch (...) {
        copy(g_reason, sizeof g_reason, "uncaught exception of an unknown type");
    }
    std::abort();
}

#if defined(_WIN32)

wchar_t g_folder[MAX_PATH + 1];
HANDLE g_request = nullptr, g_done = nullptr;
EXCEPTION_POINTERS *g_exception = nullptr;
DWORD g_thread = 0;
const char *g_signal = nullptr; // abort(), when there is no exception
// abort(): where it was called, as an exception record of its own for the stack and the minidump.
CONTEXT g_abort_context;
EXCEPTION_RECORD g_abort_record;
EXCEPTION_POINTERS g_abort_pointers;
constexpr DWORD kCppException = 0xE06D7363; // MSVC's C++ throw

const char *exception_name(DWORD code) {
    switch (code) {
    case EXCEPTION_ACCESS_VIOLATION: return "access violation";
    case EXCEPTION_ARRAY_BOUNDS_EXCEEDED: return "array bounds exceeded";
    case EXCEPTION_DATATYPE_MISALIGNMENT: return "misaligned data";
    case EXCEPTION_FLT_DIVIDE_BY_ZERO: return "floating-point division by zero";
    case EXCEPTION_ILLEGAL_INSTRUCTION: return "illegal instruction";
    case EXCEPTION_IN_PAGE_ERROR: return "in-page error (the file behind the memory could not be read)";
    case EXCEPTION_INT_DIVIDE_BY_ZERO: return "integer division by zero";
    case EXCEPTION_PRIV_INSTRUCTION: return "privileged instruction";
    case EXCEPTION_STACK_OVERFLOW: return "stack overflow";
    case 0xC0000409: return "stack buffer overrun or fast fail";
    case 0xC0000374: return "heap corruption";
    case kCppException: return "uncaught C++ exception";
    default: return "exception";
    }
}

// The module `address` is in, and its offset there.
void put_module(Text &t, std::uint64_t address) {
    HMODULE module = nullptr;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(address), &module) && module != nullptr) {
        char path[MAX_PATH];
        const DWORD n = GetModuleFileNameA(module, path, MAX_PATH);
        const char *name = path;
        for (DWORD i = 0; i < n; ++i) {
            if (path[i] == '\\' || path[i] == '/') name = path + i + 1;
        }
        t.put(n ? name : "?");
        t.put("+");
        t.hex(address - reinterpret_cast<std::uint64_t>(module));
    } else {
        t.put("?");
    }
}

#if defined(_M_X64) || defined(__x86_64__)
// MSVC's description of a thrown object (x64: offsets from the module's base, ExceptionInformation[3]).
struct ThrowInfo64 {
    unsigned attributes;
    int unwind, forward_compat, catchable_types;
};
struct CatchableTypes64 {
    int count;
    int types[1];
};
struct CatchableType64 {
    unsigned properties;
    int type, member_offset, vbase_pointer, vbase_offset, size, copy;
};
struct TypeDescriptor64 {
    const void *vftable;
    void *spare;
    char name[1];
};

// An uncaught C++ exception reaches the filter before std::terminate: when it is a std::exception, its what() into
// g_reason. Anything unreadable is left out.
void read_cpp_exception(const EXCEPTION_RECORD &r) {
    if (r.ExceptionCode != kCppException || r.NumberParameters < 4) return;
    const auto base = static_cast<std::uintptr_t>(r.ExceptionInformation[3]);
    const auto *object = reinterpret_cast<const char *>(r.ExceptionInformation[1]);
    const auto *info = reinterpret_cast<const ThrowInfo64 *>(r.ExceptionInformation[2]);
    __try {
        const auto *types =
            reinterpret_cast<const CatchableTypes64 *>(base + static_cast<std::uintptr_t>(info->catchable_types));
        for (int i = 0; i < types->count; ++i) {
            const auto *type =
                reinterpret_cast<const CatchableType64 *>(base + static_cast<std::uintptr_t>(types->types[i]));
            const auto *descriptor =
                reinterpret_cast<const TypeDescriptor64 *>(base + static_cast<std::uintptr_t>(type->type));
            if (std::strcmp(descriptor->name, ".?AVexception@std@@") != 0) continue;
            const char *what = reinterpret_cast<const std::exception *>(object + type->member_offset)->what();
            static constexpr char kPrefix[] = "uncaught exception: ";
            std::size_t n = 0;
            for (const char *p = kPrefix; *p != '\0'; ++p) g_reason[n++] = *p;
            for (; what != nullptr && *what != '\0' && n + 1 < sizeof g_reason; ++what) g_reason[n++] = *what;
            g_reason[n] = '\0';
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}
#endif

void write_file(const wchar_t *path, const Text &t) {
    const HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f == INVALID_HANDLE_VALUE) return;
    DWORD written = 0;
    WriteFile(f, t.data, static_cast<DWORD>(t.size), &written, nullptr);
    CloseHandle(f);
}

// On a thread of its own: the crashed one may have no stack left.
void write_report() {
    wchar_t stem[MAX_PATH + 96];
    wchar_t program[64];
    MultiByteToWideChar(CP_UTF8, 0, g_program, -1, program, 64);
    swprintf(stem, MAX_PATH + 96, L"%ls\\crash-%ls-%llu", g_folder, program,
             static_cast<unsigned long long>(std::time(nullptr)));
    Text t;
    header(t);
#if defined(_M_X64) || defined(__x86_64__)
    if (g_exception != nullptr && g_reason[0] == '\0') read_cpp_exception(*g_exception->ExceptionRecord);
#endif
    if (g_exception != nullptr && g_signal == nullptr) {
        const EXCEPTION_RECORD &r = *g_exception->ExceptionRecord;
        t.put("crash: ");
        t.put(exception_name(r.ExceptionCode));
        t.put(" (");
        t.hex(r.ExceptionCode);
        t.put(")\nat: ");
        const auto at = reinterpret_cast<std::uint64_t>(r.ExceptionAddress);
        t.hex(at);
        t.put(" ");
        put_module(t, at);
        if (r.ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r.NumberParameters >= 2) {
            t.put(r.ExceptionInformation[0] == 0   ? "\nreading "
                  : r.ExceptionInformation[0] == 8 ? "\nexecuting "
                                                   : "\nwriting ");
            t.hex(r.ExceptionInformation[1]);
        }
        t.put("\n");
    } else {
        t.put("crash: ");
        t.put(g_signal ? g_signal : "abort");
        t.put("\n");
    }
    if (g_reason[0] != '\0') {
        t.put("reason: ");
        t.put(g_reason);
        t.put("\n");
    }
#if defined(_M_X64) || defined(__x86_64__)
    if (g_exception != nullptr) { // the crashed thread's stack, unwound from where it stopped
        t.put("stack:\n");
        CONTEXT context = *g_exception->ContextRecord;
        for (int frame = 0; frame < 48 && context.Rip != 0; ++frame) {
            t.put("  ");
            t.hex(context.Rip);
            t.put(" ");
            put_module(t, context.Rip);
            t.put("\n");
            DWORD64 base = 0;
            const PRUNTIME_FUNCTION fn = RtlLookupFunctionEntry(context.Rip, &base, nullptr);
            if (fn == nullptr) { // a leaf function: its return address is on top of the stack
                if (IsBadReadPtr(reinterpret_cast<void *>(context.Rsp), 8)) break;
                context.Rip = *reinterpret_cast<DWORD64 *>(context.Rsp);
                context.Rsp += 8;
                continue;
            }
            void *handler_data = nullptr;
            DWORD64 frame_pointer = 0;
            RtlVirtualUnwind(UNW_FLAG_NHANDLER, base, context.Rip, fn, &context, &handler_data, &frame_pointer,
                             nullptr);
        }
    }
#endif
    wchar_t path[MAX_PATH + 112];
    swprintf(path, MAX_PATH + 112, L"%ls.txt", stem);
    write_file(path, t);
    // Write to stderr via Win32 WriteFile instead of CRT fwrite(stderr) so a crashed thread holding the CRT lock
    // cannot deadlock report generation.
    const HANDLE err_h = GetStdHandle(STD_ERROR_HANDLE);
    if (err_h != nullptr && err_h != INVALID_HANDLE_VALUE) {
        DWORD written = 0;
        WriteFile(err_h, t.data, static_cast<DWORD>(t.size), &written, nullptr);
    }
    // The minidump: every thread's stack and registers and the loaded modules, enough for a debugger with the symbols.
    swprintf(path, MAX_PATH + 112, L"%ls.dmp", stem);
    const HANDLE f = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        MINIDUMP_EXCEPTION_INFORMATION info{};
        info.ThreadId = g_thread;
        info.ExceptionPointers = g_exception;
        info.ClientPointers = FALSE;
        MiniDumpWriteDump(GetCurrentProcess(), GetCurrentProcessId(), f,
                          static_cast<MINIDUMP_TYPE>(MiniDumpWithIndirectlyReferencedMemory | MiniDumpWithThreadInfo |
                                                     MiniDumpWithUnloadedModules),
                          g_exception != nullptr ? &info : nullptr, nullptr, nullptr);
        CloseHandle(f);
    }
}

DWORD WINAPI writer(void *) {
    WaitForSingleObject(g_request, INFINITE);
    write_report();
    SetEvent(g_done);
    return 0;
}

// Hands the report to the writer thread, once (a second crashing thread just ends with the first).
void report(EXCEPTION_POINTERS *exception, const char *signal) {
    static volatile LONG once = 0;
    if (InterlockedExchange(&once, 1) != 0) Sleep(INFINITE);
    if (exception == nullptr) { // abort(): the stack from here
        RtlCaptureContext(&g_abort_context);
        g_abort_record = {};
        g_abort_record.ExceptionCode = 0x40000015; // STATUS_FATAL_APP_EXIT
#if defined(_M_X64) || defined(__x86_64__)
        g_abort_record.ExceptionAddress = reinterpret_cast<void *>(g_abort_context.Rip);
#endif
        g_abort_pointers.ExceptionRecord = &g_abort_record;
        g_abort_pointers.ContextRecord = &g_abort_context;
        exception = &g_abort_pointers;
    }
    g_exception = exception;
    g_signal = signal;
    g_thread = GetCurrentThreadId();
    SetEvent(g_request);
    WaitForSingleObject(g_done, 60000); // ponytail: a writer stuck on a broken heap must not keep the process alive
}

LONG WINAPI on_exception(EXCEPTION_POINTERS *exception) {
    report(exception, nullptr);
    return EXCEPTION_EXECUTE_HANDLER; // the process ends with the exception's code
}

void on_abort(int) {
    report(nullptr, "abort");
    TerminateProcess(GetCurrentProcess(), 3);
}

void on_invalid_parameter(const wchar_t *, const wchar_t *, const wchar_t *, unsigned, std::uintptr_t) {
    copy(g_reason, sizeof g_reason, "invalid parameter passed to a C runtime function");
    std::abort();
}

void on_purecall() {
    copy(g_reason, sizeof g_reason, "pure virtual function call");
    std::abort();
}

void install_handlers(const std::filesystem::path &folder) {
    const std::wstring w = folder.wstring();
    if (w.size() >= MAX_PATH) return;
    std::wmemcpy(g_folder, w.c_str(), w.size() + 1);
    g_request = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    g_done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (g_request == nullptr || g_done == nullptr) {
        if (g_request != nullptr) { CloseHandle(g_request); g_request = nullptr; }
        if (g_done != nullptr) { CloseHandle(g_done); g_done = nullptr; }
        return;
    }
    const HANDLE thread = CreateThread(nullptr, 256 * 1024, writer, nullptr, 0, nullptr);
    if (thread == nullptr) {
        CloseHandle(g_request);
        g_request = nullptr;
        CloseHandle(g_done);
        g_done = nullptr;
        return;
    }
    CloseHandle(thread);
    LoadLibraryW(L"dbghelp.dll"); // now, not in the middle of a crash
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    ULONG guarantee = 64 * 1024; // room for the handler after a stack overflow on the main thread
    SetThreadStackGuarantee(&guarantee);
    SetUnhandledExceptionFilter(on_exception);
    _set_abort_behavior(0, _WRITE_ABORT_MSG | _CALL_REPORTFAULT);
    signal(SIGABRT, on_abort);
    _set_invalid_parameter_handler(on_invalid_parameter);
    _set_purecall_handler(on_purecall);
}

#else

char g_folder[1024];
constexpr int kSignals[] = {SIGSEGV, SIGBUS, SIGILL, SIGFPE, SIGABRT, SIGSYS, SIGTRAP};

const char *signal_name(int sig) {
    switch (sig) {
    case SIGSEGV: return "SIGSEGV (bad memory access)";
    case SIGBUS: return "SIGBUS (bad memory access)";
    case SIGILL: return "SIGILL (illegal instruction)";
    case SIGFPE: return "SIGFPE (arithmetic error)";
    case SIGABRT: return "SIGABRT (abort)";
    case SIGSYS: return "SIGSYS (bad system call)";
    case SIGTRAP: return "SIGTRAP (trap)";
    default: return "signal";
    }
}

void write_all(int fd, const char *data, std::size_t size) {
    while (size > 0) {
        const ssize_t n = write(fd, data, size);
        if (n <= 0) return;
        data += n;
        size -= static_cast<std::size_t>(n);
    }
}

// The executable mappings of /proc/self/maps: which file each address of the stack is in.
void copy_maps(int fd) {
    const int maps = open("/proc/self/maps", O_RDONLY);
    if (maps < 0) return;
    write_all(fd, "modules (executable mappings):\n", 31);
    char buffer[4096], line[1024];
    std::size_t length = 0;
    ssize_t n;
    while ((n = read(maps, buffer, sizeof buffer)) > 0) {
        for (ssize_t i = 0; i < n; ++i) {
            if (buffer[i] != '\n') {
                if (length + 1 < sizeof line) line[length++] = buffer[i];
                continue;
            }
            line[length] = '\0';
            // "start-end perms offset dev inode path": the executable ones with a file
            const char *perms = std::strchr(line, ' ');
            if (perms != nullptr && perms[1] != '\0' && perms[2] != '\0' && perms[3] == 'x' &&
                std::strchr(line, '/')) {
                write_all(fd, "  ", 2);
                write_all(fd, line, length);
                write_all(fd, "\n", 1);
            }
            length = 0;
        }
    }
    close(maps);
}

void on_signal(int sig, siginfo_t *info, void *context) {
    static std::atomic_flag once = ATOMIC_FLAG_INIT;
    if (once.test_and_set()) {
        // Another thread is already writing the crash report: park until it terminates the process.
        for (;;) pause();
    }
    {
        Text t;
        header(t);
        t.put("crash: ");
        t.put(signal_name(sig));
        t.put("\n");
        if (info != nullptr && (sig == SIGSEGV || sig == SIGBUS || sig == SIGILL || sig == SIGFPE)) {
            t.put("address: ");
            t.hex(reinterpret_cast<std::uintptr_t>(info->si_addr));
            t.put("\n");
        }
        std::uint64_t pc = 0;
        if (context != nullptr) {
#if defined(__x86_64__)
            pc = static_cast<std::uint64_t>(static_cast<ucontext_t *>(context)->uc_mcontext.gregs[REG_RIP]);
#elif defined(__aarch64__)
            pc = static_cast<ucontext_t *>(context)->uc_mcontext.pc;
#endif
        }
        if (pc != 0u) {
            t.put("at: ");
            t.hex(pc);
            t.put("\n");
        }
        if (g_reason[0] != '\0') {
            t.put("reason: ");
            t.put(g_reason);
            t.put("\n");
        }
        // crash-<program>-<seconds>.txt, named without allocating
        Text path;
        path.put(g_folder);
        path.put("/crash-");
        path.put(g_program);
        path.put("-");
        path.dec(static_cast<std::uint64_t>(std::time(nullptr)));
        path.put(".txt");
        path.data[path.size] = '\0';
        const int fd = open(path.data, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
        void *frames[64];
        const int count = backtrace(frames, 64);
        for (const int out : {STDERR_FILENO, fd}) {
            if (out < 0) continue;
            write_all(out, t.data, t.size);
            write_all(out, "stack:\n", 7);
            backtrace_symbols_fd(frames, count, out);
        }
        if (fd >= 0) {
            copy_maps(fd);
            close(fd);
        }
    }
    // The handler was reset when it ran (SA_RESETHAND): raising the signal again ends the program as it would have
    // ended, with the same signal.
    raise(sig);
}

void install_handlers(const std::filesystem::path &folder) {
    const std::string s = folder.string();
    if (s.size() >= sizeof g_folder) return;
    copy(g_folder, sizeof g_folder, s);
    void *warm[4];
    backtrace(warm, 4); // loads the unwinder now, not in the handler
    // A stack of its own for the handler: a stack overflow leaves none on the crashed thread.
    static char alternate[64 * 1024];
    stack_t stack{};
    stack.ss_sp = alternate;
    stack.ss_size = sizeof alternate;
    sigaltstack(&stack, nullptr);
    struct sigaction action{};
    action.sa_sigaction = on_signal;
    action.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_RESETHAND | SA_NODEFER;
    sigemptyset(&action.sa_mask);
    for (const int sig : kSignals) sigaction(sig, &action, nullptr);
}

#endif

} // namespace

void install(std::string_view program, const std::filesystem::path &fallback) {
    static bool installed = false;
    if (installed) return;
    installed = true;
    std::filesystem::path folder = fallback;
    if (const char *env = std::getenv(kFolderVariable); env != nullptr && *env != '\0') folder = env;
    std::error_code ec;
    std::filesystem::create_directories(folder, ec);
    copy(g_program, sizeof g_program, program);
    copy(g_version, sizeof g_version, mhf::version());
    std::set_terminate(on_terminate);
    install_handlers(folder);
}

} // namespace mhf::crash
