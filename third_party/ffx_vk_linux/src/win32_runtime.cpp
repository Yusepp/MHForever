#include "win32_runtime.h"

#include "teb.h"

#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <thread>
#include <unordered_map>

#define WINAPI __attribute__((ms_abi))

namespace ffxvk {
namespace {

constexpr uint32_t invalidHandle = 6, invalidParameter = 87, notEnoughMemory = 8,
                   notSupported = 50;
constexpr uint32_t infinite = 0xffffffffu, waitFailed = 0xffffffffu, waitTimeout = 258;

struct Handle {
    enum Kind { event, thread, file } kind;
    std::mutex mutex;
    std::condition_variable changed;
    bool signaled = false;
    bool manualReset = false;
    bool started = false;
    uint32_t tid = 0;
    uint32_t exitCode = 0;
    int fd = -1;
    explicit Handle(Kind k) : kind(k) {}
    ~Handle() {
        if (fd >= 0) ::close(fd);
    }
};

std::mutex handlesMutex;
std::unordered_map<uintptr_t, std::shared_ptr<Handle>> handles;
// Never recycle an ID: a stale caller handle cannot refer to a later object.
uintptr_t nextHandle = 0x10000;

void* insert(const std::shared_ptr<Handle>& object) {
    std::lock_guard lock(handlesMutex);
    if (nextHandle > std::numeric_limits<uintptr_t>::max() - 4) return nullptr;
    const uintptr_t id = nextHandle;
    nextHandle += 4;
    handles.emplace(id, object);
    return reinterpret_cast<void*>(id);
}

std::shared_ptr<Handle> lookup(void* handle) {
    std::lock_guard lock(handlesMutex);
    const auto found = handles.find(reinterpret_cast<uintptr_t>(handle));
    return found == handles.end() ? nullptr : found->second;
}

WINAPI void* localAlloc(uint32_t flags, size_t size) {
    // LMEM_MOVEABLE requires a separate movable-memory API; these DLLs use fixed blocks.
    if (flags & ~0x40u) return lastError() = notSupported, nullptr;
    void* p = (flags & 0x40) ? std::calloc(1, size ? size : 1) : std::malloc(size ? size : 1);
    if (!p) lastError() = notEnoughMemory;
    return p;
}

WINAPI void* createEvent(void* security, int manualReset, int initialState, const char16_t* name) {
    // Named interprocess objects and inheritable handles have no native-host equivalent.
    if (security || (name && *name)) return lastError() = notSupported, nullptr;
    try {
        auto object = std::make_shared<Handle>(Handle::event);
        object->manualReset = manualReset != 0;
        object->signaled = initialState != 0;
        void* handle = insert(object);
        if (!handle) lastError() = notEnoughMemory;
        else lastError() = 0;
        return handle;
    } catch (const std::bad_alloc&) {
        return lastError() = notEnoughMemory, nullptr;
    }
}

WINAPI int setEvent(void* handle) {
    const auto object = lookup(handle);
    if (!object || object->kind != Handle::event) return lastError() = invalidHandle, 0;
    std::lock_guard lock(object->mutex);
    object->signaled = true;
    if (object->manualReset) object->changed.notify_all();
    else object->changed.notify_one();
    return 1;
}

WINAPI int resetEvent(void* handle) {
    const auto object = lookup(handle);
    if (!object || object->kind != Handle::event) return lastError() = invalidHandle, 0;
    std::lock_guard lock(object->mutex);
    object->signaled = false;
    return 1;
}

WINAPI uint32_t waitForSingleObject(void* handle, uint32_t timeout) {
    const auto object = lookup(handle);
    if (!object) return lastError() = invalidHandle, waitFailed;
    std::unique_lock lock(object->mutex);
    if (timeout == infinite) object->changed.wait(lock, [&] { return object->signaled; });
    else if (!object->changed.wait_for(lock, std::chrono::milliseconds(timeout), [&] { return object->signaled; }))
        return waitTimeout;
    if (object->kind == Handle::event && !object->manualReset) object->signaled = false;
    return 0;
}

WINAPI int closeHandle(void* handle) {
    std::lock_guard lock(handlesMutex);
    if (!handles.erase(reinterpret_cast<uintptr_t>(handle))) return lastError() = invalidHandle, 0;
    // Running threads and existing waiters retain shared ownership of the state.
    return 1;
}

using ThreadEntry = uint32_t WINAPI (*)(void*);
struct ThreadStart {
    std::shared_ptr<Handle> object;
    ThreadEntry entry;
    void* argument;
};

void* startThread(void* raw) {
    std::unique_ptr<ThreadStart> start(static_cast<ThreadStart*>(raw));
    auto object = start->object;
    ensureThread();
    {
        std::lock_guard lock(object->mutex);
        object->tid = uint32_t(syscall(SYS_gettid));
        object->started = true;
        object->changed.notify_all();
    }
    const uint32_t code = start->entry(start->argument);
    {
        std::lock_guard lock(object->mutex);
        object->exitCode = code;
        object->signaled = true;
        object->changed.notify_all();
    }
    return nullptr;
}

WINAPI void* createThread(void* security, size_t stackSize, ThreadEntry entry, void* argument,
                          uint32_t flags, uint32_t* threadId) {
    // CREATE_SUSPENDED cannot be represented by a normally running pthread.
    if (security || flags) return lastError() = notSupported, nullptr;
    if (!entry) return lastError() = invalidParameter, nullptr;
    try {
        auto object = std::make_shared<Handle>(Handle::thread);
        auto start = std::make_unique<ThreadStart>(ThreadStart{object, entry, argument});
        pthread_attr_t attr;
        if (pthread_attr_init(&attr)) return lastError() = notEnoughMemory, nullptr;
        pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (stackSize) {
            const size_t page = size_t(sysconf(_SC_PAGESIZE));
            const size_t minimum = std::max(stackSize, size_t(PTHREAD_STACK_MIN));
            if (minimum > std::numeric_limits<size_t>::max() - page + 1 ||
                pthread_attr_setstacksize(&attr, (minimum + page - 1) / page * page)) {
                pthread_attr_destroy(&attr);
                return lastError() = invalidParameter, nullptr;
            }
        }
        void* handle = insert(object);
        if (!handle) {
            pthread_attr_destroy(&attr);
            return lastError() = notEnoughMemory, nullptr;
        }
        pthread_t native;
        const int error = pthread_create(&native, &attr, startThread, start.get());
        pthread_attr_destroy(&attr);
        if (error) {
            closeHandle(handle);
            return lastError() = notEnoughMemory, nullptr;
        }
        start.release();
        std::unique_lock lock(object->mutex);
        object->changed.wait(lock, [&] { return object->started; });
        if (threadId) *threadId = object->tid;
        return handle;
    } catch (const std::bad_alloc&) {
        return lastError() = notEnoughMemory, nullptr;
    }
}

WINAPI int getExitCodeThread(void* handle, uint32_t* code) {
    const auto object = lookup(handle);
    if (!object || object->kind != Handle::thread) return lastError() = invalidHandle, 0;
    if (!code) return lastError() = invalidParameter, 0;
    std::lock_guard lock(object->mutex);
    *code = object->signaled ? object->exitCode : 259; // STILL_ACTIVE
    return 1;
}

uint32_t currentOrHandleTid(void* handle) {
    if (handle == reinterpret_cast<void*>(intptr_t(-2))) return uint32_t(syscall(SYS_gettid));
    const auto object = lookup(handle);
    if (!object || object->kind != Handle::thread) return 0;
    std::lock_guard lock(object->mutex);
    return object->signaled ? 0 : object->tid;
}

WINAPI int setThreadPriority(void* handle, int priority) {
    const uint32_t tid = currentOrHandleTid(handle);
    if (!tid) return lastError() = invalidHandle, 0;
    // Win32 priority classes have no exact Linux equivalent; nice preserves the direction.
    int niceValue;
    if (priority == -15) niceValue = 19; // THREAD_PRIORITY_IDLE
    else if (priority == 15) niceValue = -20; // THREAD_PRIORITY_TIME_CRITICAL
    else if (priority >= -2 && priority <= 2) niceValue = -priority * 5;
    else return lastError() = invalidParameter, 0;
    if (setpriority(PRIO_PROCESS, id_t(tid), niceValue) != 0)
        return lastError() = errno == EPERM || errno == EACCES ? 5 : invalidParameter, 0;
    return 1;
}

WINAPI int32_t setThreadDescription(void* handle, const char16_t* description) {
    const uint32_t tid = currentOrHandleTid(handle);
    if (!tid || !description) return int32_t(0x80070057u); // E_INVALIDARG
    std::string name;
    for (size_t i = 0; description[i]; ++i) {
        uint32_t c = description[i];
        if (c >= 0xd800 && c <= 0xdbff && description[i + 1] >= 0xdc00 && description[i + 1] <= 0xdfff)
            c = 0x10000 + ((c - 0xd800) << 10) + description[++i] - 0xdc00;
        std::string piece;
        if (c < 0x80) piece += char(c);
        else if (c < 0x800) piece += char(0xc0 | c >> 6), piece += char(0x80 | (c & 63));
        else if (c < 0x10000) piece += char(0xe0 | c >> 12), piece += char(0x80 | ((c >> 6) & 63)), piece += char(0x80 | (c & 63));
        else piece += char(0xf0 | c >> 18), piece += char(0x80 | ((c >> 12) & 63)), piece += char(0x80 | ((c >> 6) & 63)), piece += char(0x80 | (c & 63));
        if (name.size() + piece.size() > 15) break;
        name += piece;
    }
    FILE* file = std::fopen(("/proc/self/task/" + std::to_string(tid) + "/comm").c_str(), "w");
    if (!file) return int32_t(0x80070000u | uint32_t(errno));
    const bool wrote = std::fwrite(name.data(), 1, name.size(), file) == name.size();
    const bool closed = std::fclose(file) == 0;
    return wrote && closed ? 0 : int32_t(0x80004005u);
}

// ---- files: a handle owns a Linux descriptor; paths come as UTF-16 Windows paths
std::string unixPath(const char16_t* p) {
    std::string out;
    for (size_t i = 0; p && p[i]; ++i) {
        uint32_t c = p[i];
        if (c >= 0xd800 && c <= 0xdbff && p[i + 1] >= 0xdc00 && p[i + 1] <= 0xdfff)
            c = 0x10000 + ((c - 0xd800) << 10) + p[++i] - 0xdc00;
        if (c == '\\') c = '/';
        if (c < 0x80) out += char(c);
        else if (c < 0x800) out += char(0xc0 | c >> 6), out += char(0x80 | (c & 63));
        else if (c < 0x10000) out += char(0xe0 | c >> 12), out += char(0x80 | ((c >> 6) & 63)), out += char(0x80 | (c & 63));
        else out += char(0xf0 | c >> 18), out += char(0x80 | ((c >> 12) & 63)), out += char(0x80 | ((c >> 6) & 63)), out += char(0x80 | (c & 63));
    }
    if (out.rfind("//?/", 0) == 0) out.erase(0, 4); // (the long-path prefix)
    return out;
}
uint32_t errorOf(int e) {
    switch (e) {
    case ENOENT: return 2;  // ERROR_FILE_NOT_FOUND
    case ENOTDIR: return 3; // ERROR_PATH_NOT_FOUND
    case EACCES: case EPERM: case EROFS: return 5;
    case EEXIST: return 80; // ERROR_FILE_EXISTS
    default: return 31;     // ERROR_GEN_FAILURE
    }
}
void* const invalidHandleValue = reinterpret_cast<void*>(intptr_t(-1));

WINAPI void* createFile(const char16_t* path, uint32_t access, uint32_t, void*, uint32_t disposition, uint32_t, void*) {
    const bool read = access & 0x80000000u, write = access & 0x40000000u;
    int flags = read && write ? O_RDWR : write ? O_WRONLY : O_RDONLY;
    switch (disposition) {
    case 1: flags |= O_CREAT | O_EXCL; break; // CREATE_NEW
    case 2: flags |= O_CREAT | O_TRUNC; break; // CREATE_ALWAYS
    case 3: break;                             // OPEN_EXISTING
    case 4: flags |= O_CREAT; break;           // OPEN_ALWAYS
    case 5: flags |= O_TRUNC; break;           // TRUNCATE_EXISTING
    default: return lastError() = invalidParameter, invalidHandleValue;
    }
    const int fd = ::open(unixPath(path).c_str(), flags | O_CLOEXEC, 0644);
    if (fd < 0) return lastError() = errorOf(errno), invalidHandleValue;
    try {
        auto object = std::make_shared<Handle>(Handle::file);
        object->fd = fd;
        void* handle = insert(object);
        if (!handle) return lastError() = notEnoughMemory, invalidHandleValue;
        return lastError() = 0, handle;
    } catch (const std::bad_alloc&) {
        ::close(fd);
        return lastError() = notEnoughMemory, invalidHandleValue;
    }
}
// the narrow forms: the text as UTF-8, widened (the basic plane)
std::u16string widened(const char* s) {
    std::u16string out;
    for (size_t i = 0; s && s[i];) {
        uint32_t c = static_cast<unsigned char>(s[i++]);
        int more = c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (more) c &= 0x3fu >> more;
        for (; more && s[i]; --more) c = c << 6 | (static_cast<unsigned char>(s[i++]) & 0x3f);
        out += char16_t(c);
    }
    return out;
}
WINAPI void* createFileA(const char* path, uint32_t access, uint32_t share, void* security, uint32_t disposition, uint32_t flags, void* source) {
    return createFile(widened(path).c_str(), access, share, security, disposition, flags, source);
}
WINAPI void* createEventA(void* security, int manualReset, int initialState, const char* name) {
    const std::u16string w = widened(name);
    return createEvent(security, manualReset, initialState, name ? w.c_str() : nullptr);
}
int fileOf(void* handle) {
    const auto object = lookup(handle);
    return object && object->kind == Handle::file ? object->fd : -1;
}
WINAPI int readFile(void* handle, void* buf, uint32_t n, uint32_t* done, void* overlapped) {
    const int fd = fileOf(handle);
    if (done) *done = 0;
    if (fd < 0 || overlapped) return lastError() = fd < 0 ? invalidHandle : notSupported, 0;
    size_t total = 0;
    while (total < n) {
        const ssize_t r = ::read(fd, static_cast<char*>(buf) + total, n - total);
        if (r < 0 && errno == EINTR) continue;
        if (r < 0) return lastError() = errorOf(errno), 0;
        if (r == 0) break;
        total += size_t(r);
    }
    if (done) *done = uint32_t(total);
    return 1;
}
WINAPI int writeFile(void* handle, const void* buf, uint32_t n, uint32_t* done, void* overlapped) {
    const int fd = fileOf(handle);
    if (done) *done = 0;
    if (fd < 0 || overlapped) return lastError() = fd < 0 ? invalidHandle : notSupported, 0;
    size_t total = 0;
    while (total < n) {
        const ssize_t w = ::write(fd, static_cast<const char*>(buf) + total, n - total);
        if (w < 0 && errno == EINTR) continue;
        if (w < 0) return lastError() = errorOf(errno), 0;
        total += size_t(w);
    }
    if (done) *done = uint32_t(total);
    return 1;
}
WINAPI int getFileSizeEx(void* handle, int64_t* size) {
    struct stat st;
    const int fd = fileOf(handle);
    if (fd < 0 || fstat(fd, &st) != 0) return lastError() = invalidHandle, 0;
    *size = st.st_size;
    return 1;
}
WINAPI int setFilePointerEx(void* handle, int64_t distance, int64_t* position, uint32_t method) {
    const int fd = fileOf(handle);
    if (fd < 0 || method > 2) return lastError() = fd < 0 ? invalidHandle : invalidParameter, 0;
    const off_t at = ::lseek(fd, distance, method == 0 ? SEEK_SET : method == 1 ? SEEK_CUR : SEEK_END);
    if (at < 0) return lastError() = errorOf(errno), 0;
    if (position) *position = at;
    return 1;
}
WINAPI int deleteFile(const char16_t* path) {
    if (::unlink(unixPath(path).c_str()) != 0) return lastError() = errorOf(errno), 0;
    return 1;
}

// ---- fiber-local storage: no fibers here, so per thread (no destructor callbacks at thread exit)
constexpr uint32_t kFlsSlots = 128;
std::atomic<uint32_t> flsUsed{0};
thread_local void* flsValues[kFlsSlots];
WINAPI uint32_t flsAlloc(void*) {
    const uint32_t i = flsUsed.fetch_add(1);
    if (i >= kFlsSlots) return lastError() = notEnoughMemory, 0xffffffffu; // (FLS_OUT_OF_INDEXES)
    return i;
}
WINAPI void* flsGetValue(uint32_t i) {
    if (i >= kFlsSlots) return lastError() = invalidParameter, nullptr;
    return lastError() = 0, flsValues[i];
}
WINAPI int flsSetValue(uint32_t i, void* v) {
    if (i >= kFlsSlots) return lastError() = invalidParameter, 0;
    flsValues[i] = v;
    return 1;
}

// ---- one-time initialization: INIT_ONCE is a pointer-sized word, 0 to begin with, 2 once done
using InitOnceFn = int WINAPI (*)(void*, void*, void**);
std::recursive_mutex initOnceMutex; // (recursive: a callback may run another one-time init)
WINAPI int initOnceExecuteOnce(void* once, InitOnceFn fn, void* parameter, void** context) {
    auto* state = static_cast<std::atomic<uintptr_t>*>(once);
    if (state->load(std::memory_order_acquire) == 2) return 1;
    std::lock_guard lock(initOnceMutex);
    if (state->load(std::memory_order_acquire) == 2) return 1;
    if (!fn(once, parameter, context)) return 0;
    state->store(2, std::memory_order_release);
    return 1;
}

WINAPI uint8_t tryAcquireSrwLockExclusive(void* lock) {
    uint32_t expected = 0;
    return static_cast<std::atomic<uint32_t>*>(lock)->compare_exchange_strong(expected, 1);
}
WINAPI int switchToThread() { return sched_yield(), 1; }
WINAPI uint32_t getThreadId(void* handle) { return currentOrHandleTid(handle); }
WINAPI uint32_t waitForSingleObjectEx(void* handle, uint32_t timeout, int) { return waitForSingleObject(handle, timeout); }

WINAPI uint32_t getEnvironmentVariableA(const char* name, char* buf, uint32_t size) {
    const char* v = name ? std::getenv(name) : nullptr;
    if (!v) return lastError() = 203, 0; // ERROR_ENVVAR_NOT_FOUND
    const size_t n = std::strlen(v);
    if (!buf || size <= n) return uint32_t(n + 1);
    std::memcpy(buf, v, n + 1);
    return uint32_t(n);
}

// ---- virtual memory: the mapping of an address from /proc/self/maps (MinGW's start-up relocator)
struct Region {
    uintptr_t from = 0, to = 0;
    int prot = 0;
};
bool regionOf(uintptr_t at, Region* r) {
    std::ifstream maps("/proc/self/maps");
    std::string line;
    while (std::getline(maps, line)) {
        unsigned long long from, to;
        char perms[5] = {};
        if (std::sscanf(line.c_str(), "%llx-%llx %4s", &from, &to, perms) != 3) continue;
        if (at < from || at >= to) continue;
        r->from = from, r->to = to;
        r->prot = (perms[0] == 'r' ? PROT_READ : 0) | (perms[1] == 'w' ? PROT_WRITE : 0) | (perms[2] == 'x' ? PROT_EXEC : 0);
        return true;
    }
    return false;
}
uint32_t windowsProt(int prot) {
    if (prot & PROT_EXEC) return prot & PROT_WRITE ? 0x40 : prot & PROT_READ ? 0x20 : 0x10;
    return prot & PROT_WRITE ? 0x04 : prot & PROT_READ ? 0x02 : 0x01;
}
int linuxProt(uint32_t p) {
    switch (p & 0xff) {
    case 0x01: return PROT_NONE;
    case 0x02: return PROT_READ;
    case 0x04: case 0x08: return PROT_READ | PROT_WRITE;
    case 0x10: return PROT_EXEC;
    case 0x20: return PROT_READ | PROT_EXEC;
    case 0x40: case 0x80: return PROT_READ | PROT_WRITE | PROT_EXEC;
    default: return -1;
    }
}
struct MemoryBasicInformation {
    void* baseAddress;
    void* allocationBase;
    uint32_t allocationProtect;
    uint16_t partitionId;
    size_t regionSize;
    uint32_t state, protect, type;
};
WINAPI size_t virtualQuery(const void* at, MemoryBasicInformation* info, size_t length) {
    Region r;
    if (!info || length < sizeof *info) return lastError() = 24, 0; // ERROR_BAD_LENGTH
    if (!regionOf(reinterpret_cast<uintptr_t>(at), &r)) return lastError() = invalidParameter, 0;
    const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE));
    const uintptr_t base = reinterpret_cast<uintptr_t>(at) & ~(page - 1);
    *info = {};
    info->baseAddress = reinterpret_cast<void*>(base);
    info->allocationBase = reinterpret_cast<void*>(r.from);
    info->allocationProtect = windowsProt(r.prot);
    info->regionSize = r.to - base;
    info->state = 0x1000; // MEM_COMMIT
    info->protect = windowsProt(r.prot);
    info->type = 0x1000000; // MEM_IMAGE
    return sizeof *info;
}
WINAPI int virtualProtect(void* at, size_t size, uint32_t protect, uint32_t* old) {
    Region r;
    const int prot = linuxProt(protect);
    if (prot < 0 || !old) return lastError() = invalidParameter, 0;
    if (!regionOf(reinterpret_cast<uintptr_t>(at), &r)) return lastError() = 487, 0; // ERROR_INVALID_ADDRESS
    *old = windowsProt(r.prot);
    const uintptr_t page = uintptr_t(sysconf(_SC_PAGESIZE));
    const uintptr_t from = reinterpret_cast<uintptr_t>(at) & ~(page - 1);
    const uintptr_t to = (reinterpret_cast<uintptr_t>(at) + size + page - 1) & ~(page - 1);
    if (mprotect(reinterpret_cast<void*>(from), to - from, prot) != 0) return lastError() = errorOf(errno), 0;
    return 1;
}

// ---- exceptions: none are unwound here; a thread name (MSVC's 0x406d1388) is ignored, anything else stops
[[noreturn]] void stop(const char* what) {
    std::fprintf(stderr, "ffx-vk-linux: %s\n", what);
    std::fflush(stderr);
    std::abort();
}
WINAPI void raiseException(uint32_t code, uint32_t, uint32_t, const uintptr_t*) {
    if (code == 0x406d1388u) return;
    char text[96];
    std::snprintf(text, sizeof text, "RaiseException(0x%08x) in a DLL (no unwinding here)", code);
    stop(text);
}
WINAPI void rtlUnwindEx(void*, void*, void*, void*, void*, void*) { stop("a C++ exception was thrown in a DLL (RtlUnwindEx: no unwinding here)"); }
WINAPI void rtlRestoreContext(void*, void*) { stop("RtlRestoreContext (no unwinding here)"); }

using BeginThreadEntry = uint32_t WINAPI (*)(void*);
WINAPI uintptr_t beginThreadEx(void* security, uint32_t stackSize, BeginThreadEntry entry, void* argument, uint32_t flags, uint32_t* threadId) {
    return reinterpret_cast<uintptr_t>(createThread(security, stackSize, entry, argument, flags, threadId));
}

struct CriticalSection { std::recursive_mutex mutex; };
CriticalSection* criticalSection(void* storage) {
    CriticalSection* pointer;
    std::memcpy(&pointer, storage, sizeof pointer);
    return pointer;
}
WINAPI void initializeCriticalSection(void* storage) {
    auto* object = new CriticalSection;
    std::memset(storage, 0, 40); // sizeof(CRITICAL_SECTION), x86-64 Windows
    std::memcpy(storage, &object, sizeof object);
    const int32_t unlocked = -1;
    std::memcpy(static_cast<char*>(storage) + 8, &unlocked, sizeof unlocked);
}
WINAPI void enterCriticalSection(void* storage) { criticalSection(storage)->mutex.lock(); }
WINAPI void leaveCriticalSection(void* storage) { criticalSection(storage)->mutex.unlock(); }
WINAPI int tryEnterCriticalSection(void* storage) { return criticalSection(storage)->mutex.try_lock(); }
WINAPI void deleteCriticalSection(void* storage) {
    delete criticalSection(storage);
    std::memset(storage, 0, 40);
}
WINAPI void sleep(uint32_t ms) { std::this_thread::sleep_for(std::chrono::milliseconds(ms)); }

} // namespace

void* runtimeStandIn(const std::string& dll, const std::string& name) {
#define ENTRY(text, function) if (name == text) return reinterpret_cast<void*>(&function)
    if (dll == "api-ms-win-crt-runtime-l1-1-0.dll") {
        ENTRY("_beginthreadex", beginThreadEx);
        return nullptr;
    }
    if (dll != "kernel32.dll") return nullptr;
    ENTRY("LocalAlloc", localAlloc);
    ENTRY("CreateEventW", createEvent);
    ENTRY("SetEvent", setEvent);
    ENTRY("ResetEvent", resetEvent);
    ENTRY("WaitForSingleObject", waitForSingleObject);
    ENTRY("CloseHandle", closeHandle);
    ENTRY("CreateThread", createThread);
    ENTRY("GetExitCodeThread", getExitCodeThread);
    ENTRY("SetThreadPriority", setThreadPriority);
    ENTRY("SetThreadDescription", setThreadDescription);
    ENTRY("InitializeCriticalSection", initializeCriticalSection);
    ENTRY("EnterCriticalSection", enterCriticalSection);
    ENTRY("LeaveCriticalSection", leaveCriticalSection);
    ENTRY("DeleteCriticalSection", deleteCriticalSection);
    ENTRY("Sleep", sleep);
    ENTRY("TryEnterCriticalSection", tryEnterCriticalSection);
    ENTRY("CreateFileW", createFile);
    ENTRY("CreateFileA", createFileA);
    ENTRY("CreateEventA", createEventA);
    ENTRY("ReadFile", readFile);
    ENTRY("WriteFile", writeFile);
    ENTRY("GetFileSizeEx", getFileSizeEx);
    ENTRY("SetFilePointerEx", setFilePointerEx);
    ENTRY("DeleteFileW", deleteFile);
    ENTRY("FlsAlloc", flsAlloc);
    ENTRY("FlsGetValue", flsGetValue);
    ENTRY("FlsSetValue", flsSetValue);
    ENTRY("InitOnceExecuteOnce", initOnceExecuteOnce);
    ENTRY("TryAcquireSRWLockExclusive", tryAcquireSrwLockExclusive);
    ENTRY("SwitchToThread", switchToThread);
    ENTRY("GetThreadId", getThreadId);
    ENTRY("WaitForSingleObjectEx", waitForSingleObjectEx);
    ENTRY("GetEnvironmentVariableA", getEnvironmentVariableA);
    ENTRY("VirtualQuery", virtualQuery);
    ENTRY("VirtualProtect", virtualProtect);
    ENTRY("RaiseException", raiseException);
    ENTRY("RtlUnwindEx", rtlUnwindEx);
    ENTRY("RtlRestoreContext", rtlRestoreContext);
#undef ENTRY
    return nullptr;
}

} // namespace ffxvk
