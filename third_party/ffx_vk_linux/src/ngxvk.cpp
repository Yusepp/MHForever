// NVIDIA's NGX API for Vulkan exported to Linux code from a Windows NGX DLL (HelixSR's helixsr.dll): each call entered
// on a thread with its TEB, the program's Vulkan function pointers swapped for bridged ones, and passed to the DLL's
// own entry point (Microsoft x64 calling convention). The parameter object is the DLL's: its methods are reached
// through its vtable, laid out as MSVC lays out NVSDK_NGX_Parameter (an NGX DLL is called by MSVC-built programs) -
// overloads of a name together, in the reverse of their declared order.
#include "ngx_vk_linux.h"

#include "pe.h"
#include "teb.h"
#include "vk_thunks.h"
#include "win32.h"

#include <filesystem>
#include <mutex>
#include <string>

#define WINAPI __attribute__((ms_abi))

namespace {

constexpr NgxvkResult kFail = 0xBAD00000u, kInvalidParameter = 0xBAD00005u, kNotInitialized = 0xBAD00007u, kOutOfDate = 0xBAD0000Cu;
constexpr int kApiVersion = 0x15; // (NVSDK_NGX_Version_API: NGX 1.5)

struct Entries {
    NgxvkResult WINAPI (*init)(unsigned long long, const char16_t*, VkInstance, VkPhysicalDevice, VkDevice, void*, void*, int, const void*) = nullptr;
    NgxvkResult WINAPI (*shutdown)(VkDevice) = nullptr;
    NgxvkResult WINAPI (*getCapabilityParameters)(NgxvkParameter**) = nullptr;
    NgxvkResult WINAPI (*allocateParameters)(NgxvkParameter**) = nullptr;
    NgxvkResult WINAPI (*destroyParameters)(NgxvkParameter*) = nullptr;
    NgxvkResult WINAPI (*getScratchBufferSize)(int, const NgxvkParameter*, size_t*) = nullptr;
    NgxvkResult WINAPI (*createFeature)(VkDevice, VkCommandBuffer, int, NgxvkParameter*, NgxvkHandle**) = nullptr;
    NgxvkResult WINAPI (*evaluateFeature)(VkCommandBuffer, const NgxvkHandle*, const NgxvkParameter*, void*) = nullptr;
    NgxvkResult WINAPI (*releaseFeature)(NgxvkHandle*) = nullptr;
} entries;
std::string error;
std::mutex loadMutex;

// NVSDK_NGX_Parameter's vtable slots (MSVC's order: see above)
enum Slot {
    setVoidPointer = 0, setI = 3, setUI = 4, setD = 5, setF = 6, setULL = 7,
    getVoidPointer = 8, getI = 11, getUI = 12, getD = 13, getF = 14, getULL = 15, reset = 16,
};
template <class Fn> Fn method(const NgxvkParameter* p, Slot slot) { return reinterpret_cast<Fn>((*reinterpret_cast<void* const* const*>(p))[slot]); }
template <class T> void set(NgxvkParameter* p, const char* name, T value, Slot slot) {
    if (!p || !name) return;
    ffxvk::ensureThread();
    method<void WINAPI (*)(NgxvkParameter*, const char*, T)>(p, slot)(p, name, value);
}
template <class T> NgxvkResult get(NgxvkParameter* p, const char* name, T* value, Slot slot) {
    if (!p || !name || !value) return kInvalidParameter;
    ffxvk::ensureThread();
    return method<NgxvkResult WINAPI (*)(NgxvkParameter*, const char*, T*)>(p, slot)(p, name, value);
}

std::u16string utf16(const char* s) {
    std::u16string out;
    for (size_t i = 0; s && s[i];) {
        uint32_t c = static_cast<unsigned char>(s[i++]);
        int more = c >= 0xf0 ? 3 : c >= 0xe0 ? 2 : c >= 0xc0 ? 1 : 0;
        if (more) c &= 0x3fu >> more;
        for (; more && s[i]; --more) c = c << 6 | (static_cast<unsigned char>(s[i++]) & 0x3f);
        if (c >= 0x10000) out += char16_t(0xd800 + ((c - 0x10000) >> 10)), out += char16_t(0xdc00 + ((c - 0x10000) & 0x3ff));
        else out += char16_t(c);
    }
    return out;
}

} // namespace

extern "C" {

int ngxvkLoad(const char* path) {
    std::lock_guard<std::mutex> lock(loadMutex);
    if (entries.init) return 0;
    if (!path) return error = "no DLL given", 1;
    std::error_code ec;
    const std::filesystem::path file = std::filesystem::absolute(path, ec);
    if (!std::filesystem::is_regular_file(file, ec)) return error = std::string(path) + " doesn't exist", 1;
    // (the folder AMD's DLLs are looked for in, when they are loaded too, stays theirs: helixsr.dll loads none by name)
    ffxvk::setDllDirectory(ffxvk::dllDirectoryNow().empty() ? file.parent_path().string() : ffxvk::dllDirectoryNow());
    ffxvk::ensureThread();
    void* dll = ffxvk::loadDll(file.string());
    ffxvk::PeImage* img = nullptr;
    for (ffxvk::PeImage* i : ffxvk::loadedImages())
        if (dll && i->base == dll) img = i;
    if (!img) return error = file.string() + " isn't loadable", 2;
    Entries e;
    auto entry = [&](auto& to, const char* name) { to = reinterpret_cast<std::remove_reference_t<decltype(to)>>(img->exportOf(name)); };
    entry(e.init, "NVSDK_NGX_VULKAN_Init_Ext2");
    entry(e.shutdown, "NVSDK_NGX_VULKAN_Shutdown1");
    entry(e.getCapabilityParameters, "NVSDK_NGX_VULKAN_GetCapabilityParameters");
    entry(e.allocateParameters, "NVSDK_NGX_VULKAN_AllocateParameters");
    entry(e.destroyParameters, "NVSDK_NGX_VULKAN_DestroyParameters");
    entry(e.getScratchBufferSize, "NVSDK_NGX_VULKAN_GetScratchBufferSize");
    entry(e.createFeature, "NVSDK_NGX_VULKAN_CreateFeature1");
    entry(e.evaluateFeature, "NVSDK_NGX_VULKAN_EvaluateFeature_C");
    entry(e.releaseFeature, "NVSDK_NGX_VULKAN_ReleaseFeature");
    if (!e.init || !e.shutdown || !e.getCapabilityParameters || !e.allocateParameters || !e.destroyParameters ||
        !e.getScratchBufferSize || !e.createFeature || !e.evaluateFeature || !e.releaseFeature)
        return error = img->path + " doesn't export NGX's Vulkan API", 3;
    entries = e;
    return 0;
}

const char* ngxvkError(void) { return error.c_str(); }

NgxvkResult ngxvkInit(unsigned long long applicationId, const char* dataPath, VkInstance instance, VkPhysicalDevice physicalDevice,
                      VkDevice device, PFN_vkGetInstanceProcAddr getInstanceProcAddr, PFN_vkGetDeviceProcAddr getDeviceProcAddr) {
    if (!entries.init) return kNotInitialized;
    ffxvk::ensureThread();
    const std::u16string path = utf16(dataPath ? dataPath : ".");
    void* gipa = getInstanceProcAddr ? reinterpret_cast<void*>(ffxvk::msGetInstanceProcAddrFor(getInstanceProcAddr)) : nullptr;
    void* gdpa = getDeviceProcAddr ? reinterpret_cast<void*>(ffxvk::msGetDeviceProcAddrFor(getDeviceProcAddr)) : nullptr;
    return entries.init(applicationId, path.c_str(), instance, physicalDevice, device, gipa, gdpa, kApiVersion, nullptr);
}

NgxvkResult ngxvkShutdown(VkDevice device) {
    if (!entries.shutdown) return kNotInitialized;
    ffxvk::ensureThread();
    return entries.shutdown(device);
}

NgxvkResult ngxvkGetCapabilityParameters(NgxvkParameter** out) {
    if (!entries.getCapabilityParameters) return kNotInitialized;
    ffxvk::ensureThread();
    return entries.getCapabilityParameters(out);
}
NgxvkResult ngxvkAllocateParameters(NgxvkParameter** out) {
    if (!entries.allocateParameters) return kNotInitialized;
    ffxvk::ensureThread();
    return entries.allocateParameters(out);
}
NgxvkResult ngxvkDestroyParameters(NgxvkParameter* parameters) {
    if (!entries.destroyParameters) return kNotInitialized;
    ffxvk::ensureThread();
    return entries.destroyParameters(parameters);
}

void ngxvkSetI(NgxvkParameter* p, const char* name, int value) { set(p, name, value, setI); }
void ngxvkSetUI(NgxvkParameter* p, const char* name, unsigned int value) { set(p, name, value, setUI); }
void ngxvkSetF(NgxvkParameter* p, const char* name, float value) { set(p, name, value, setF); }
void ngxvkSetD(NgxvkParameter* p, const char* name, double value) { set(p, name, value, setD); }
void ngxvkSetULL(NgxvkParameter* p, const char* name, unsigned long long value) { set(p, name, value, setULL); }
void ngxvkSetVoidPointer(NgxvkParameter* p, const char* name, void* value) { set(p, name, value, setVoidPointer); }
NgxvkResult ngxvkGetI(NgxvkParameter* p, const char* name, int* value) { return get(p, name, value, getI); }
NgxvkResult ngxvkGetUI(NgxvkParameter* p, const char* name, unsigned int* value) { return get(p, name, value, getUI); }
NgxvkResult ngxvkGetF(NgxvkParameter* p, const char* name, float* value) { return get(p, name, value, getF); }
NgxvkResult ngxvkGetD(NgxvkParameter* p, const char* name, double* value) { return get(p, name, value, getD); }
NgxvkResult ngxvkGetULL(NgxvkParameter* p, const char* name, unsigned long long* value) { return get(p, name, value, getULL); }
NgxvkResult ngxvkGetVoidPointer(NgxvkParameter* p, const char* name, void** value) { return get(p, name, value, getVoidPointer); }
void ngxvkReset(NgxvkParameter* p) {
    if (!p) return;
    ffxvk::ensureThread();
    method<void WINAPI (*)(NgxvkParameter*)>(p, reset)(p);
}

NgxvkResult ngxvkCallParameterCallback(NgxvkParameter* p, const char* name) {
    void* callback = nullptr;
    if (NGXVK_FAILED(ngxvkGetVoidPointer(p, name, &callback)) || !callback) return kOutOfDate;
    return reinterpret_cast<NgxvkResult WINAPI (*)(NgxvkParameter*)>(callback)(p);
}

NgxvkResult ngxvkGetScratchBufferSize(int feature, const NgxvkParameter* p, size_t* size) {
    if (!entries.getScratchBufferSize) return kNotInitialized;
    ffxvk::ensureThread();
    return entries.getScratchBufferSize(feature, p, size);
}

NgxvkResult ngxvkCreateFeature(VkDevice device, VkCommandBuffer commandBuffer, int feature, NgxvkParameter* p, NgxvkHandle** out) {
    if (!entries.createFeature) return kNotInitialized;
    ffxvk::ensureThread();
    return entries.createFeature(device, commandBuffer, feature, p, out);
}

NgxvkResult ngxvkEvaluateFeature(VkCommandBuffer commandBuffer, const NgxvkHandle* feature, const NgxvkParameter* p) {
    if (!entries.evaluateFeature) return kNotInitialized;
    ffxvk::ensureThread();
    return entries.evaluateFeature(commandBuffer, feature, p, nullptr);
}

NgxvkResult ngxvkReleaseFeature(NgxvkHandle* feature) {
    if (!entries.releaseFeature) return kFail;
    ffxvk::ensureThread();
    return entries.releaseFeature(feature);
}

} // extern "C"
