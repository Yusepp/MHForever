#include "win32_services.h"

#include "pe.h"
#include "teb.h"

#include <unistd.h>

#include <atomic>
#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <fstream>
#include <iterator>
#include <string>

#define WINAPI __attribute__((ms_abi))

namespace ffxvk {
namespace {

constexpr uint32_t invalidParameter = 87, notEnoughMemory = 8, fileNotFound = 2, noMoreItems = 259,
                   resourceTypeNotFound = 1813, resourceNameNotFound = 1814;

std::u16string upper16(std::u16string s) {
    for (char16_t& c : s)
        if (c < 0x80) c = char16_t(std::toupper(c));
    return s;
}
std::string narrow(const char16_t* s) { // (ASCII names and paths; anything else as UTF-8)
    std::string out;
    for (size_t i = 0; s && s[i]; ++i) {
        const uint32_t c = s[i];
        if (c < 0x80) out += char(c);
        else if (c < 0x800) out += char(0xc0 | c >> 6), out += char(0x80 | (c & 63));
        else out += char(0xe0 | c >> 12), out += char(0x80 | ((c >> 6) & 63)), out += char(0x80 | (c & 63));
    }
    return out;
}

// ---- module resources (IMAGE_RESOURCE_DIRECTORY): type, then name, then language (the first one)
// A resource id is a number (MAKEINTRESOURCE, or "#123") or a name, matched without case as Windows does.
struct ResourceId {
    bool number = false;
    uint16_t id = 0;
    std::u16string name;
};
ResourceId idOf(const void* p, bool wide) {
    ResourceId r;
    if (reinterpret_cast<uintptr_t>(p) < 0x10000) return r.number = true, r.id = uint16_t(reinterpret_cast<uintptr_t>(p)), r;
    std::u16string s;
    if (wide) s = static_cast<const char16_t*>(p);
    else for (const char* c = static_cast<const char*>(p); *c; ++c) s += char16_t(static_cast<unsigned char>(*c));
    if (!s.empty() && s[0] == u'#') return r.number = true, r.id = uint16_t(std::atoi(narrow(s.c_str() + 1).c_str())), r;
    r.name = upper16(s);
    return r;
}
struct ResourceDataEntry {
    uint32_t rva, size, codePage, reserved;
};
// the entry of `dir` (an offset in the section) for `want`; its offset (high bit: a subdirectory), or 0
uint32_t resourceChild(const uint8_t* root, uint32_t dir, const ResourceId* want) {
    const uint16_t named = *reinterpret_cast<const uint16_t*>(root + dir + 12), ids = *reinterpret_cast<const uint16_t*>(root + dir + 14);
    const uint32_t* entries = reinterpret_cast<const uint32_t*>(root + dir + 16);
    for (uint32_t i = 0; i < uint32_t(named) + ids; ++i) {
        const uint32_t name = entries[2 * i], at = entries[2 * i + 1];
        if (!want) return at; // (the language: the first)
        if (name & 0x80000000u) {
            if (want->number) continue;
            const auto* s = reinterpret_cast<const uint16_t*>(root + (name & 0x7fffffffu));
            if (upper16(std::u16string(reinterpret_cast<const char16_t*>(s + 1), s[0])) == want->name) return at;
        } else if (want->number && (name & 0xffff) == want->id) {
            return at;
        }
    }
    return 0;
}
PeImage* moduleOf(void* module) {
    for (PeImage* img : loadedImages())
        if (img->base == module || (!module && img == loadedImages().front())) return img;
    return nullptr;
}
void* findResource(void* module, const ResourceId& name, const ResourceId& type) {
    PeImage* img = moduleOf(module);
    if (!img) return lastError() = invalidParameter, nullptr;
    const uint32_t* dirs = reinterpret_cast<const uint32_t*>(img->base + *reinterpret_cast<const uint32_t*>(img->base + 0x3c) + 24 + 112);
    if (!dirs[2 * 2]) return lastError() = resourceTypeNotFound, nullptr;
    const uint8_t* root = img->base + dirs[2 * 2];
    const uint32_t types = resourceChild(root, 0, &type);
    if (!(types & 0x80000000u)) return lastError() = resourceTypeNotFound, nullptr;
    const uint32_t names = resourceChild(root, types & 0x7fffffffu, &name);
    if (!(names & 0x80000000u)) return lastError() = resourceNameNotFound, nullptr;
    uint32_t data = resourceChild(root, names & 0x7fffffffu, nullptr);
    if (!data || (data & 0x80000000u)) return lastError() = resourceNameNotFound, nullptr;
    return const_cast<uint8_t*>(root + data); // (the HRSRC: its data entry)
}
WINAPI void* findResourceA(void* module, const char* name, const char* type) { return findResource(module, idOf(name, false), idOf(type, false)); }
WINAPI void* findResourceW(void* module, const char16_t* name, const char16_t* type) { return findResource(module, idOf(name, true), idOf(type, true)); }
WINAPI void* loadResource(void* module, void* resource) {
    PeImage* img = moduleOf(module);
    if (!img || !resource) return lastError() = invalidParameter, nullptr;
    return img->base + static_cast<const ResourceDataEntry*>(resource)->rva;
}
WINAPI void* lockResource(void* loaded) { return loaded; }
WINAPI uint32_t sizeofResource(void*, void* resource) { return resource ? static_cast<const ResourceDataEntry*>(resource)->size : 0; }

// ---- INI files: read whole on each call (UTF-8, or UTF-16 with its byte-order mark); sections and keys without case
std::string trim(const std::string& s) {
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}
std::string lowerAscii(std::string s) {
    for (char& c : s) c = char(std::tolower(static_cast<unsigned char>(c)));
    return s;
}
bool iniValue(const char16_t* file, const char16_t* section, const char16_t* key, std::string& value) {
    std::string path = narrow(file);
    for (char& c : path)
        if (c == '\\') c = '/';
    if (path.find('/') == std::string::npos) return false; // (no folder: Windows' own folder, none here)
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (text.size() >= 2 && uint8_t(text[0]) == 0xff && uint8_t(text[1]) == 0xfe) {
        std::u16string w((text.size() - 2) / 2, u'\0');
        std::memcpy(w.data(), text.data() + 2, w.size() * 2);
        text = narrow(w.c_str());
    } else if (text.rfind("\xef\xbb\xbf", 0) == 0) {
        text.erase(0, 3);
    }
    const std::string wantSection = lowerAscii(narrow(section)), wantKey = lowerAscii(narrow(key));
    bool inSection = false;
    size_t at = 0;
    while (at <= text.size()) {
        size_t end = text.find('\n', at);
        if (end == std::string::npos) end = text.size();
        const std::string line = trim(text.substr(at, end - at));
        at = end + 1;
        if (line.empty() || line[0] == ';' || line[0] == '#') continue;
        if (line[0] == '[') {
            const size_t close = line.find(']');
            inSection = close != std::string::npos && lowerAscii(trim(line.substr(1, close - 1))) == wantSection;
            continue;
        }
        const size_t eq = line.find('=');
        if (!inSection || eq == std::string::npos || lowerAscii(trim(line.substr(0, eq))) != wantKey) continue;
        value = trim(line.substr(eq + 1));
        if (value.size() >= 2 && (value[0] == '"' || value[0] == '\'') && value.back() == value[0]) value = value.substr(1, value.size() - 2);
        return true;
    }
    return false;
}
WINAPI uint32_t getPrivateProfileStringW(const char16_t* section, const char16_t* key, const char16_t* fallback,
                                         char16_t* out, uint32_t size, const char16_t* file) {
    if (!out || !size) return 0;
    if (!section || !key) { // (the lists of sections or keys: none given here)
        out[0] = 0;
        if (size > 1) out[1] = 0;
        return 0;
    }
    std::string value;
    std::u16string w;
    if (iniValue(file, section, key, value)) {
        for (size_t i = 0; i < value.size();) { // (UTF-8 to UTF-16, the basic plane)
            uint32_t c = uint8_t(value[i++]);
            int more = c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
            if (more) c &= 0x3fu >> more;
            for (; more && i < value.size(); --more) c = c << 6 | (uint8_t(value[i++]) & 0x3f);
            w += char16_t(c);
        }
        lastError() = 0;
    } else {
        if (fallback) w = fallback;
        lastError() = fileNotFound;
    }
    const size_t n = std::min<size_t>(w.size(), size - 1);
    std::memcpy(out, w.data(), n * 2);
    out[n] = 0;
    return uint32_t(n);
}
WINAPI uint32_t getPrivateProfileIntW(const char16_t* section, const char16_t* key, int fallback, const char16_t* file) {
    std::string value;
    if (!section || !key || !iniValue(file, section, key, value)) return uint32_t(fallback);
    return uint32_t(std::strtol(value.c_str(), nullptr, 0));
}

// ---- thread-local slots (TlsAlloc): per thread, not reused once freed
constexpr uint32_t kTlsSlots = 1088;
std::atomic<uint32_t> tlsUsed{0};
thread_local void* tlsValues[kTlsSlots];
WINAPI uint32_t tlsAlloc() {
    const uint32_t i = tlsUsed.fetch_add(1);
    if (i >= kTlsSlots) return lastError() = notEnoughMemory, 0xffffffffu; // (TLS_OUT_OF_INDEXES)
    return i;
}
WINAPI int tlsFree(uint32_t i) { return i < kTlsSlots ? 1 : (lastError() = invalidParameter, 0); }
WINAPI void* tlsGetValue(uint32_t i) {
    if (i >= kTlsSlots) return lastError() = invalidParameter, nullptr;
    return lastError() = 0, tlsValues[i];
}
WINAPI int tlsSetValue(uint32_t i, void* v) {
    if (i >= kTlsSlots) return lastError() = invalidParameter, 0;
    tlsValues[i] = v;
    return 1;
}

// ---- system facts
struct CpInfo {
    uint32_t maxCharSize;
    uint8_t defaultChar[2];
    uint8_t leadByte[12];
};
WINAPI int getCpInfo(uint32_t codePage, CpInfo* info) {
    if (!info) return lastError() = invalidParameter, 0;
    std::memset(info, 0, sizeof *info);
    info->maxCharSize = codePage == 65001 || codePage == 0 || codePage == 3 ? 4 : 1; // (UTF-8: the ANSI code page here)
    info->defaultChar[0] = '?';
    return 1;
}
WINAPI void getLocalTime(uint16_t* t) { // (SYSTEMTIME: year, month, day of week, day, hour, minute, second, ms)
    timespec now;
    clock_gettime(CLOCK_REALTIME, &now);
    tm local{};
    localtime_r(&now.tv_sec, &local);
    const uint16_t v[8] = {uint16_t(local.tm_year + 1900), uint16_t(local.tm_mon + 1), uint16_t(local.tm_wday), uint16_t(local.tm_mday),
                           uint16_t(local.tm_hour), uint16_t(local.tm_min), uint16_t(local.tm_sec), uint16_t(now.tv_nsec / 1000000)};
    std::memcpy(t, v, sizeof v);
}
WINAPI uint32_t getActiveProcessorCount(uint16_t) {
    const long n = sysconf(_SC_NPROCESSORS_ONLN);
    return n > 0 ? uint32_t(n) : 1;
}

// ---- Windows' device enumeration: none here (no device list, no registry, no DXGI), each reported as not found
void* const invalidHandleValue = reinterpret_cast<void*>(intptr_t(-1));
WINAPI void* setupDiGetClassDevsA(const void*, const char*, void*, uint32_t) { return lastError() = noMoreItems, invalidHandleValue; }
WINAPI int setupDiEnumDeviceInfo(void*, uint32_t, void*) { return lastError() = noMoreItems, 0; }
WINAPI int setupDiGetDeviceRegistryPropertyA(void*, void*, uint32_t, uint32_t*, uint8_t*, uint32_t, uint32_t*) { return lastError() = noMoreItems, 0; }
WINAPI int setupDiDestroyDeviceInfoList(void*) { return 1; }
WINAPI int32_t regOpenKeyExA(void*, const char*, uint32_t, uint32_t, void** key) {
    if (key) *key = nullptr;
    return int32_t(fileNotFound);
}
WINAPI int32_t regEnumKeyA(void*, uint32_t, char*, uint32_t) { return int32_t(noMoreItems); }
WINAPI int32_t regQueryValueExA(void*, const char*, uint32_t*, uint32_t*, uint8_t*, uint32_t*) { return int32_t(fileNotFound); }
WINAPI int32_t regCloseKey(void*) { return 0; }
WINAPI int32_t createDxgiFactory1(const void*, void** factory) {
    if (factory) *factory = nullptr;
    return int32_t(0x80004005u); // (E_FAIL)
}

} // namespace

void* servicesStandIn(const std::string& dll, const std::string& name) {
#define ENTRY(text, function) if (name == text) return reinterpret_cast<void*>(&function)
    if (dll == "kernel32.dll") {
        ENTRY("FindResourceA", findResourceA);
        ENTRY("FindResourceW", findResourceW);
        ENTRY("LoadResource", loadResource);
        ENTRY("LockResource", lockResource);
        ENTRY("SizeofResource", sizeofResource);
        ENTRY("GetPrivateProfileStringW", getPrivateProfileStringW);
        ENTRY("GetPrivateProfileIntW", getPrivateProfileIntW);
        ENTRY("TlsAlloc", tlsAlloc);
        ENTRY("TlsFree", tlsFree);
        ENTRY("TlsGetValue", tlsGetValue);
        ENTRY("TlsSetValue", tlsSetValue);
        ENTRY("GetCPInfo", getCpInfo);
        ENTRY("GetLocalTime", getLocalTime);
        ENTRY("GetActiveProcessorCount", getActiveProcessorCount);
    } else if (dll == "setupapi.dll") {
        ENTRY("SetupDiGetClassDevsA", setupDiGetClassDevsA);
        ENTRY("SetupDiEnumDeviceInfo", setupDiEnumDeviceInfo);
        ENTRY("SetupDiGetDeviceRegistryPropertyA", setupDiGetDeviceRegistryPropertyA);
        ENTRY("SetupDiDestroyDeviceInfoList", setupDiDestroyDeviceInfoList);
    } else if (dll == "advapi32.dll") {
        ENTRY("RegOpenKeyExA", regOpenKeyExA);
        ENTRY("RegEnumKeyA", regEnumKeyA);
        ENTRY("RegQueryValueExA", regQueryValueExA);
        ENTRY("RegCloseKey", regCloseKey);
    } else if (dll == "dxgi.dll") {
        ENTRY("CreateDXGIFactory1", createDxgiFactory1);
    }
#undef ENTRY
    return nullptr;
}

} // namespace ffxvk
