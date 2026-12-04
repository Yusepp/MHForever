#include "vk_upscaler.hpp"
#include "vk_shaders_spv.hpp"

#if !defined(_WIN32)
#  if !defined(__declspec)
#    define __declspec(x)
#  endif
#  include <dlfcn.h>
#  include <unistd.h>
#else
#  ifndef NOMINMAX
#    define NOMINMAX
#  endif
#  ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#  endif
#  include <windows.h>
#endif

#include <ffx_api.h>
#include <ffx_upscale.h>
#include <vk/ffx_api_vk.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <vector>

namespace mhf::psp::vk {

namespace {

std::filesystem::path executable_dir() {
#if defined(_WIN32)
    wchar_t buf[MAX_PATH]{};
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len > 0 && len < MAX_PATH) {
        return std::filesystem::path(buf).parent_path();
    }
    return {};
#else
    char buf[4096]{};
    const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        return std::filesystem::path(buf).parent_path();
    }
    return {};
#endif
}

std::vector<std::filesystem::path> candidate_fsr_dirs() {
    std::vector<std::filesystem::path> dirs;
    if (const char *env = std::getenv("MHF_FSR_DIR"); env && env[0] != '\0') {
        dirs.emplace_back(env);
    }
    if (const char *env = std::getenv("FFXVK_DLL_DIR"); env && env[0] != '\0') {
        dirs.emplace_back(env);
    }
    const auto exe = executable_dir();
    if (!exe.empty()) {
        dirs.push_back(exe / "plugins" / "fsr");
        dirs.push_back(exe);
    }
    if (const char *data = std::getenv("MHF_DATA_DIR"); data && data[0] != '\0') {
        dirs.push_back(std::filesystem::path(data) / "plugins" / "fsr");
    }
    return dirs;
}

// NGX's calls through libffx_vk_linux.so (ngx_vk_linux.h): NVSDK_NGX_Result (1 success, 0xBAD0xxxx failures)
using NgxResult = std::uint32_t;
template <class... Args> using NgxResultFn = NgxResult (*)(Args...);

#if !defined(_WIN32)
// HelixSR's folder, as scripts/helixsr/install-helixsr.sh makes it: $MHF_DATA_DIR (else the XDG data folder's
// MHForever) / plugins/helixsr, holding dlss/helixsr.dll and fsr4/amd_fidelityfx_upscaler_vk.dll
std::vector<std::filesystem::path> candidate_helixsr_dirs() {
    std::vector<std::filesystem::path> dirs;
    if (const char *env = std::getenv("MHF_HELIXSR_DIR"); env && env[0] != '\0') dirs.emplace_back(env);
    if (const char *data = std::getenv("MHF_DATA_DIR"); data && data[0] != '\0') {
        dirs.push_back(std::filesystem::path(data) / "plugins" / "helixsr");
    }
    if (const char *xdg = std::getenv("XDG_DATA_HOME"); xdg && xdg[0] == '/') {
        dirs.push_back(std::filesystem::path(xdg) / "MHForever" / "plugins" / "helixsr");
    } else if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
        dirs.push_back(std::filesystem::path(home) / ".local" / "share" / "MHForever" / "plugins" / "helixsr");
    }
    if (const auto exe = executable_dir(); !exe.empty()) dirs.push_back(exe / "plugins" / "helixsr");
    return dirs;
}

// NGX's values (NVIDIA's DLSS SDK, nvsdk_ngx_defs.h), as libffx_vk_linux.so's ngx_vk_linux.h passes them
bool ngx_failed(NgxResult r) noexcept { return (r & 0xFFF00000u) == 0xBAD00000u; }
constexpr int kNgxFeatureSuperSampling = 1;
constexpr int kDlssFlagMvLowRes = 1 << 1, kDlssFlagAutoExposure = 1 << 6;
struct NgxResourceVK { // NVSDK_NGX_Resource_VK
    union {
        struct {
            VkImageView image_view;
            VkImage image;
            VkImageSubresourceRange subresource_range;
            VkFormat format;
            std::uint32_t width;
            std::uint32_t height;
        } image_view;
        struct {
            VkBuffer buffer;
            std::uint32_t size_in_bytes;
        } buffer;
    } resource;
    std::uint32_t type; // 0 an image view
    std::uint8_t read_write;
};
// NVSDK_NGX_PerfQuality_Value for each quality: MaxPerf 0, Balanced 1, MaxQuality 2, UltraPerformance 3,
// UltraQuality 4, DLAA 5
int ngx_perf_quality(UpscalerQuality q) noexcept {
    switch (q) {
    case UpscalerQuality::NativeAA: return 5;
    case UpscalerQuality::UltraQuality: return 4;
    case UpscalerQuality::Quality: return 2;
    case UpscalerQuality::Balanced: return 1;
    case UpscalerQuality::Performance: return 0;
    case UpscalerQuality::UltraPerformance: return 3;
    }
    return 2;
}
#endif

float halton(std::uint32_t index, std::uint32_t base) noexcept {
    float f = 1.0f;
    float r = 0.0f;
    std::uint32_t i = index;
    while (i > 0u) {
        f /= static_cast<float>(base);
        r += f * static_cast<float>(i % base);
        i /= base;
    }
    return r;
}

float quality_ratio(UpscalerQuality q) noexcept {
    switch (q) {
    case UpscalerQuality::NativeAA: return 1.0f;
    case UpscalerQuality::UltraQuality: return 1.3f;
    case UpscalerQuality::Quality: return 1.5f;
    case UpscalerQuality::Balanced: return 1.7f;
    case UpscalerQuality::Performance: return 2.0f;
    case UpscalerQuality::UltraPerformance: return 3.0f;
    }
    return 1.5f;
}

void ffx_log_cb(std::uint32_t type, const wchar_t *msg) {
    if (!msg) return;
    std::fprintf(stderr, "[vk][fsr][%s] %ls\n", type == FFX_API_MESSAGE_TYPE_ERROR ? "err" : "warn", msg);
}

bool str_ieq(const char *a, const char *b) noexcept {
    if (!a || !b) return false;
    while (*a && *b) {
        char ca = *a >= 'A' && *a <= 'Z' ? static_cast<char>(*a - 'A' + 'a') : *a;
        char cb = *b >= 'A' && *b <= 'Z' ? static_cast<char>(*b - 'A' + 'a') : *b;
        if (ca != cb) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

} // namespace

VkUpscaler::~VkUpscaler() {
    if (lib_handle_) {
#if defined(_WIN32)
        FreeLibrary(static_cast<HMODULE>(lib_handle_));
#else
        dlclose(lib_handle_);
#endif
        lib_handle_ = nullptr;
    }
}

bool VkUpscaler::init(const Context &ctx, VkDescriptorSetLayout bindless_layout) {
    // Parse optional environment overrides for PoC testing and benchmarking.
    if (const char *m = std::getenv("MHF_FSR"); m && m[0] != '\0') {
        if (str_ieq(m, "0") || str_ieq(m, "off")) mode_ = UpscalerMode::Off;
        else if (str_ieq(m, "dlss")) mode_ = UpscalerMode::Dlss;
        else if (str_ieq(m, "lite") || str_ieq(m, "fsr4lite")) mode_ = UpscalerMode::Fsr4Lite;
        else if (str_ieq(m, "fsr3") || str_ieq(m, "3")) mode_ = UpscalerMode::Fsr3;
        else mode_ = UpscalerMode::Fsr4;
    }
    if (const char *q = std::getenv("MHF_FSR_QUALITY"); q && q[0] != '\0') {
        if (str_ieq(q, "nativeaa") || str_ieq(q, "native")) quality_ = UpscalerQuality::NativeAA;
        else if (str_ieq(q, "ultraquality") || str_ieq(q, "uq")) quality_ = UpscalerQuality::UltraQuality;
        else if (str_ieq(q, "quality")) quality_ = UpscalerQuality::Quality;
        else if (str_ieq(q, "balanced")) quality_ = UpscalerQuality::Balanced;
        else if (str_ieq(q, "performance") || str_ieq(q, "perf")) quality_ = UpscalerQuality::Performance;
        else if (str_ieq(q, "ultraperf") || str_ieq(q, "ultra") || str_ieq(q, "ultraperformance"))
            quality_ = UpscalerQuality::UltraPerformance;
    }
    if (const char *s = std::getenv("MHF_FSR_SHARPNESS"); s && s[0] != '\0') {
        sharpness_ = std::clamp(std::strtof(s, nullptr), 0.0f, 1.0f);
    }

    // Always probe for optional SDK DLLs so FSR can be toggled live in-game from the Esc -> Vulkan menu.
    const auto dirs = candidate_fsr_dirs();

#if defined(_WIN32)
    for (const auto &d : dirs) {
        for (const wchar_t *dll_name : {L"amd_fidelityfx_loader_vk.dll", L"amd_fidelityfx_upscaler_vk.dll"}) {
            const auto p = d / dll_name;
            if (!std::filesystem::is_regular_file(p)) continue;
            HMODULE mod = LoadLibraryW(p.c_str());
            if (!mod) continue;
            fn_create_ = reinterpret_cast<void *>(GetProcAddress(mod, "ffxCreateContext"));
            fn_destroy_ = reinterpret_cast<void *>(GetProcAddress(mod, "ffxDestroyContext"));
            fn_configure_ = reinterpret_cast<void *>(GetProcAddress(mod, "ffxConfigure"));
            fn_query_ = reinterpret_cast<void *>(GetProcAddress(mod, "ffxQuery"));
            fn_dispatch_ = reinterpret_cast<void *>(GetProcAddress(mod, "ffxDispatch"));
            if (fn_create_ && fn_destroy_ && fn_query_ && fn_dispatch_) {
                lib_handle_ = static_cast<void *>(mod);
                lib_loaded_ = true;
                amd_loaded_ = true;
                std::fprintf(stderr, "[vk][fsr] loaded %ls\n", p.c_str());
                break;
            }
            FreeLibrary(mod);
        }
        if (lib_loaded_) break;
    }
#else
    // Native Linux: dynamically load `libffx_vk_linux.so` (MIT bridge) and point it at the unmodified SDK DLL dir.
    std::vector<std::filesystem::path> so_candidates;
    if (const char *env_so = std::getenv("MHF_FSR_LINUX_LIB"); env_so && env_so[0] != '\0') {
        so_candidates.emplace_back(env_so);
    }
    for (const auto &d : dirs) {
        so_candidates.push_back(d / "libffx_vk_linux.so");
    }
    so_candidates.emplace_back("libffx_vk_linux.so");

    // HelixSR's DLLs, when installed (loaded when first chosen)
    for (const auto &d : candidate_helixsr_dirs()) {
        std::error_code ec;
        if (dlss_dll_.empty() && std::filesystem::is_regular_file(d / "dlss" / "helixsr.dll", ec))
            dlss_dll_ = (d / "dlss" / "helixsr.dll").string();
        if (hlx_fsr4_dll_.empty() && std::filesystem::is_regular_file(d / "fsr4" / "amd_fidelityfx_upscaler_vk.dll", ec))
            hlx_fsr4_dll_ = (d / "fsr4" / "amd_fidelityfx_upscaler_vk.dll").string();
    }

    for (const auto &so : so_candidates) {
        void *h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) continue;
        fn_linux_load_ = dlsym(h, "ffxvkLoad");
        fn_linux_error_ = dlsym(h, "ffxvkError");
        fn_linux_fsr4_model_ = dlsym(h, "ffxvkFsr4Model");
        fn_linux_load_upscaler_ = dlsym(h, "ffxvkLoadUpscaler");
        fn_linux_use_upscaler_ = dlsym(h, "ffxvkUseUpscaler");
        fn_create_ = dlsym(h, "ffxCreateContext");
        fn_destroy_ = dlsym(h, "ffxDestroyContext");
        fn_configure_ = dlsym(h, "ffxConfigure");
        fn_query_ = dlsym(h, "ffxQuery");
        fn_dispatch_ = dlsym(h, "ffxDispatch");
        ngx_ = {dlsym(h, "ngxvkLoad"), dlsym(h, "ngxvkError"), dlsym(h, "ngxvkInit"), dlsym(h, "ngxvkShutdown"),
                dlsym(h, "ngxvkAllocateParameters"), dlsym(h, "ngxvkDestroyParameters"), dlsym(h, "ngxvkSetI"),
                dlsym(h, "ngxvkSetUI"), dlsym(h, "ngxvkSetF"), dlsym(h, "ngxvkSetVoidPointer"),
                dlsym(h, "ngxvkCreateFeature"), dlsym(h, "ngxvkEvaluateFeature"), dlsym(h, "ngxvkReleaseFeature")};
        if (!(fn_linux_load_ && fn_create_ && fn_destroy_ && fn_query_ && fn_dispatch_)) {
            dlclose(h);
            continue;
        }
        using PfnLoad = int (*)(const char *);
        using PfnErr = const char *(*)();
        auto pfn_load = reinterpret_cast<PfnLoad>(fn_linux_load_);
        auto pfn_err = reinterpret_cast<PfnErr>(fn_linux_error_);
        for (const auto &d : dirs) {
            if (!std::filesystem::is_directory(d)) continue;
            if (!std::filesystem::is_regular_file(d / "amd_fidelityfx_loader_vk.dll") &&
                !std::filesystem::is_regular_file(d / "amd_fidelityfx_upscaler_vk.dll")) {
                continue;
            }
            if (pfn_load(d.c_str()) == 0) {
                amd_loaded_ = true;
                std::fprintf(stderr, "[vk][fsr] loaded %s with SDK DLLs from %s\n", so.c_str(), d.c_str());
                break;
            }
            std::fprintf(stderr, "[vk][fsr] ffxvkLoad(%s) failed: %s\n", d.c_str(),
                         pfn_err ? pfn_err() : "unknown error");
        }
        // (an older bridge without HelixSR's entry points: AMD's upscalers only)
        if (!fn_linux_load_upscaler_ || !fn_linux_use_upscaler_) hlx_fsr4_dll_.clear();
        if (!ngx_.load || !ngx_.init || !ngx_.create || !ngx_.evaluate || !ngx_.allocate || !ngx_.set_ptr) dlss_dll_.clear();
        if (amd_loaded_ || !hlx_fsr4_dll_.empty() || !dlss_dll_.empty()) {
            lib_handle_ = h;
            lib_loaded_ = true;
            if (!dlss_dll_.empty() || !hlx_fsr4_dll_.empty())
                std::fprintf(stderr, "[vk][fsr] HelixSR: DLSS %s, FSR4 Lite %s\n",
                             dlss_dll_.empty() ? "not installed" : dlss_dll_.c_str(),
                             hlx_fsr4_dll_.empty() ? "not installed" : hlx_fsr4_dll_.c_str());
            break;
        }
        ngx_ = {};
        dlclose(h);
    }
    device_ = ctx.device;
#endif

    if (!lib_loaded_) {
        if (mode_ != UpscalerMode::Off) {
            std::fprintf(stderr, "[vk][fsr] upscaling requested but SDK DLLs%s not found; using native renderer\n",
#if defined(_WIN32)
                         ""
#else
                         " / libffx_vk_linux.so"
#endif
            );
        }
        mode_ = UpscalerMode::Off;
        return false;
    }

    // Create motion_vectors.comp compute pipeline + descriptor set (set 0 = bindless, set 1 = rg16f motion vectors and
    // r8 reactive storage images).
    const VkDescriptorSetLayoutBinding b[2] = {
        {0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
        {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr}};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, b};
    if (vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &mv_set_layout_) != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }
    VkDescriptorSetLayout sets[2] = {bindless_layout, mv_set_layout_};
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VkDeviceAddress)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, sets, 1, &pcr};
    if (vkCreatePipelineLayout(ctx.device, &plci, nullptr, &mv_pipe_layout_) != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }
    VkShaderModule mod = ctx.create_shader_module(shaders::kMotionVectorsCompSpv);
    if (mod == VK_NULL_HANDLE) {
        shutdown(ctx);
        return false;
    }
    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                  VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cpci.layout = mv_pipe_layout_;
    const VkResult pr = vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &cpci, nullptr, &mv_pipe_);
    vkDestroyShaderModule(ctx.device, mod, nullptr);
    if (pr != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 1, 1, &ps};
    if (vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &mv_pool_) != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, mv_pool_, 1, &mv_set_layout_};
    if (vkAllocateDescriptorSets(ctx.device, &dsai, &mv_set_) != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }
    return true;
}

void VkUpscaler::destroy_mv_image(const Context &ctx) {
    if (mv_view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(ctx.device, mv_view_, nullptr);
        mv_view_ = VK_NULL_HANDLE;
    }
    if (mv_image_ != VK_NULL_HANDLE) {
        vmaDestroyImage(ctx.allocator, mv_image_, mv_alloc_);
        mv_image_ = VK_NULL_HANDLE;
        mv_alloc_ = VK_NULL_HANDLE;
    }
    if (reactive_view_ != VK_NULL_HANDLE) {
        vkDestroyImageView(ctx.device, reactive_view_, nullptr);
        reactive_view_ = VK_NULL_HANDLE;
    }
    if (reactive_image_ != VK_NULL_HANDLE) {
        vmaDestroyImage(ctx.allocator, reactive_image_, reactive_alloc_);
        reactive_image_ = VK_NULL_HANDLE;
        reactive_alloc_ = VK_NULL_HANDLE;
    }
    mv_w_ = mv_h_ = 0;
    mv_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
}

bool VkUpscaler::ensure_mv_image(const Context &ctx, std::uint32_t w, std::uint32_t h) {
    if (mv_image_ != VK_NULL_HANDLE && mv_w_ == w && mv_h_ == h) return true;
    ctx.wait_idle();
    destroy_mv_image(ctx);

    VkImageCreateInfo ici{};
    ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ici.imageType = VK_IMAGE_TYPE_2D;
    ici.format = VK_FORMAT_R16G16_SFLOAT;
    ici.extent = {w, h, 1};
    ici.mipLevels = 1;
    ici.arrayLayers = 1;
    ici.samples = VK_SAMPLE_COUNT_1_BIT;
    ici.tiling = VK_IMAGE_TILING_OPTIMAL;
    ici.usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    VmaAllocationCreateInfo vaci{};
    vaci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
    if (vmaCreateImage(ctx.allocator, &ici, &vaci, &mv_image_, &mv_alloc_, nullptr) != VK_SUCCESS) return false;

    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = mv_image_;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = VK_FORMAT_R16G16_SFLOAT;
    ivci.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    if (vkCreateImageView(ctx.device, &ivci, nullptr, &mv_view_) != VK_SUCCESS) {
        destroy_mv_image(ctx);
        return false;
    }
    ici.format = ivci.format = VK_FORMAT_R8_UNORM;
    if (vmaCreateImage(ctx.allocator, &ici, &vaci, &reactive_image_, &reactive_alloc_, nullptr) != VK_SUCCESS) {
        destroy_mv_image(ctx);
        return false;
    }
    ivci.image = reactive_image_;
    if (vkCreateImageView(ctx.device, &ivci, nullptr, &reactive_view_) != VK_SUCCESS) {
        destroy_mv_image(ctx);
        return false;
    }

    const VkDescriptorImageInfo ii[2] = {{VK_NULL_HANDLE, mv_view_, VK_IMAGE_LAYOUT_GENERAL},
                                         {VK_NULL_HANDLE, reactive_view_, VK_IMAGE_LAYOUT_GENERAL}};
    const VkWriteDescriptorSet wds[2] = {
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_set_, 0, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[0],
         nullptr, nullptr},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_set_, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[1],
         nullptr, nullptr}};
    vkUpdateDescriptorSets(ctx.device, 2, wds, 0, nullptr);
    mv_w_ = w;
    mv_h_ = h;
    mv_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;
    return true;
}

bool VkUpscaler::dispatch_motion_vectors(VkCommandBuffer cmd, const Context &ctx, VkDescriptorSet bindless_set,
                                         const MotionVectorParams &params, void *params_cpu_ptr,
                                         VkDeviceAddress params_bda) {
    if (mv_pipe_ == VK_NULL_HANDLE || !params_cpu_ptr || params_bda == 0) return false;
    const std::uint32_t w = params.slots[1];
    const std::uint32_t h = params.slots[2];
    if (w == 0 || h == 0 || !ensure_mv_image(ctx, w, h)) return false;

    std::memcpy(params_cpu_ptr, &params, sizeof(params));

    for (VkImage image : {mv_image_, reactive_image_}) {
        Context::cmd_transition_image(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                                      mv_layout_, VK_IMAGE_LAYOUT_GENERAL,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    }
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mv_pipe_);
    VkDescriptorSet sets[2] = {bindless_set, mv_set_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mv_pipe_layout_, 0, 2, sets, 0, nullptr);
    vkCmdPushConstants(cmd, mv_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VkDeviceAddress), &params_bda);
    vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1u);
    for (VkImage image : {mv_image_, reactive_image_}) {
        Context::cmd_transition_image(cmd, image, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    mv_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return true;
}

bool VkUpscaler::available(UpscalerMode m) const noexcept {
    switch (m) {
    case UpscalerMode::Off: return true;
    case UpscalerMode::Dlss: return lib_loaded_ && !dlss_dll_.empty() && !ngx_failed_;
    case UpscalerMode::Fsr4Lite: return lib_loaded_ && !hlx_fsr4_dll_.empty() && !hlx_fsr4_failed_;
    case UpscalerMode::Fsr4:
    case UpscalerMode::Fsr3: return lib_loaded_ && amd_loaded_;
    }
    return false;
}

std::uint32_t VkUpscaler::available_mask() const noexcept {
    std::uint32_t mask = 0;
    for (int m = 0; m < kUpscalerModeCount; ++m)
        if (available(static_cast<UpscalerMode>(m))) mask |= 1u << m;
    return mask;
}

void VkUpscaler::destroy_views(bool all) {
    // (16 dispatches: more than the frames that can be in flight)
    std::erase_if(views_, [&](const auto &v) {
        if (!all && v.first + 16u > dispatch_count_) return false;
        vkDestroyImageView(device_, v.second, nullptr);
        return true;
    });
}

VkImageView VkUpscaler::transient_view(VkImage image, VkFormat format, VkImageAspectFlags aspect) {
    VkImageViewCreateInfo ivci{};
    ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    ivci.image = image;
    ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    ivci.format = format;
    ivci.subresourceRange = {aspect, 0, 1, 0, 1};
    VkImageView view = VK_NULL_HANDLE;
    if (vkCreateImageView(device_, &ivci, nullptr, &view) != VK_SUCCESS) return VK_NULL_HANDLE;
    views_.push_back({dispatch_count_, view});
    return view;
}

void VkUpscaler::destroy_context(const Context &ctx) {
    if (ffx_ctx_ && fn_destroy_) {
        ctx.wait_idle();
        auto pfn_destroy = reinterpret_cast<PfnFfxDestroyContext>(fn_destroy_);
        pfn_destroy(&ffx_ctx_, nullptr);
    }
    ffx_ctx_ = nullptr;
    if (ngx_feature_) {
        ctx.wait_idle();
        reinterpret_cast<NgxResultFn<void *>>(ngx_.release)(ngx_feature_);
        ngx_feature_ = nullptr;
    }
    if (!views_.empty()) {
        ctx.wait_idle();
        destroy_views(true);
    }
    ctx_max_render_w_ = 0;
    ctx_max_render_h_ = 0;
    ctx_max_display_w_ = 0;
    ctx_max_display_h_ = 0;
    provider_name_.clear();
    provider_id_ = 0;
}

void VkUpscaler::shutdown(const Context &ctx) {
    destroy_context(ctx);
    if (ngx_params_) {
        reinterpret_cast<NgxResultFn<void *>>(ngx_.destroy)(ngx_params_);
        ngx_params_ = nullptr;
    }
    if (ngx_ready_) {
        reinterpret_cast<NgxResultFn<VkDevice>>(ngx_.shutdown)(ngx_device_);
        ngx_ready_ = false;
    }
    destroy_mv_image(ctx);
    if (mv_pipe_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(ctx.device, mv_pipe_, nullptr);
        mv_pipe_ = VK_NULL_HANDLE;
    }
    if (mv_pipe_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, mv_pipe_layout_, nullptr);
        mv_pipe_layout_ = VK_NULL_HANDLE;
    }
    if (mv_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(ctx.device, mv_pool_, nullptr);
        mv_pool_ = VK_NULL_HANDLE;
        mv_set_ = VK_NULL_HANDLE;
    }
    if (mv_set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(ctx.device, mv_set_layout_, nullptr);
        mv_set_layout_ = VK_NULL_HANDLE;
    }
    if (lib_handle_) {
#if defined(_WIN32)
        FreeLibrary(static_cast<HMODULE>(lib_handle_));
#else
        dlclose(lib_handle_);
#endif
        lib_handle_ = nullptr;
    }
    lib_loaded_ = false;
    fn_create_ = fn_destroy_ = fn_configure_ = fn_query_ = fn_dispatch_ = nullptr;
    fn_linux_load_ = fn_linux_error_ = fn_linux_fsr4_model_ = fn_linux_load_upscaler_ = fn_linux_use_upscaler_ = nullptr;
    ngx_ = {};
    amd_loaded_ = hlx_fsr4_loaded_ = false;
}

std::pair<std::uint32_t, std::uint32_t> VkUpscaler::render_resolution(
    std::uint32_t display_w, std::uint32_t display_h) const noexcept {
    if (display_w == 0 || display_h == 0) return {480u, 272u};
    const float ratio = quality_ratio(quality_);
    const auto rw = std::max(64u, (static_cast<std::uint32_t>(std::lround(static_cast<float>(display_w) / ratio)) + 1u) & ~1u);
    const auto rh = std::max(64u, (static_cast<std::uint32_t>(std::lround(static_cast<float>(display_h) / ratio)) + 1u) & ~1u);
    return {std::min(rw, display_w), std::min(rh, display_h)};
}

bool VkUpscaler::ensure_context(const Context &ctx, VkCommandBuffer cmd, std::uint32_t render_w, std::uint32_t render_h,
                                std::uint32_t display_w, std::uint32_t display_h) {
    if (!active()) return false;
    if (render_w < 64u || render_h < 64u || display_w < 64u || display_h < 64u) return false;

    if (ready() && ctx_mode_ == mode_ && (mode_ != UpscalerMode::Dlss || ctx_quality_ == quality_) &&
        render_w <= ctx_max_render_w_ && render_h <= ctx_max_render_h_ &&
        display_w == ctx_max_display_w_ && display_h == ctx_max_display_h_) {
        return true;
    }

    destroy_context(ctx);

#if !defined(_WIN32)
    if (mode_ == UpscalerMode::Dlss) {
        if (!ensure_ngx(ctx) || !create_dlss(cmd, render_w, render_h, display_w, display_h)) {
            create_failed_ = true;
            return false;
        }
        ctx_mode_ = mode_;
        ctx_quality_ = quality_;
        ctx_max_render_w_ = render_w;
        ctx_max_render_h_ = render_h;
        ctx_max_display_w_ = display_w;
        ctx_max_display_h_ = display_h;
        provider_name_ = "HelixSR DLSS";
        std::fprintf(stderr, "[vk][fsr] active: provider=%s render=%ux%u -> display=%ux%u\n", provider_name_.c_str(),
                     render_w, render_h, display_w, display_h);
        return true;
    }
    // HelixSR's FSR 4 (loaded beside AMD's the first time) or AMD's, each FSR 4 at the GPU's own model
    if (fn_linux_use_upscaler_) {
        using PfnInt = int (*)(int);
        using PfnStr = int (*)(const char *);
        using PfnErr = const char *(*)();
        auto pfn_err = reinterpret_cast<PfnErr>(fn_linux_error_);
        if (mode_ == UpscalerMode::Fsr4Lite && !hlx_fsr4_loaded_) {
            if (reinterpret_cast<PfnStr>(fn_linux_load_upscaler_)(hlx_fsr4_dll_.c_str()) != 0) {
                std::fprintf(stderr, "[vk][fsr] HelixSR FSR 4 (%s) failed to load: %s\n", hlx_fsr4_dll_.c_str(),
                             pfn_err ? pfn_err() : "unknown error");
                hlx_fsr4_failed_ = true;
                create_failed_ = true;
                return false;
            }
            hlx_fsr4_loaded_ = true;
        }
        if (reinterpret_cast<PfnInt>(fn_linux_use_upscaler_)(mode_ == UpscalerMode::Fsr4Lite ? 1 : 0) != 0) {
            create_failed_ = true;
            return false;
        }
    }
    if (fn_linux_fsr4_model_) reinterpret_cast<int (*)(const char *)>(fn_linux_fsr4_model_)(nullptr);
#endif

    auto pfn_create = reinterpret_cast<PfnFfxCreateContext>(fn_create_);
    auto pfn_query = reinterpret_cast<PfnFfxQuery>(fn_query_);

    VkDeviceContext dev_ctx{};
    dev_ctx.vkDevice = ctx.device;
    dev_ctx.vkPhysicalDevice = ctx.physical_device;
    dev_ctx.vkDeviceProcAddr = vkGetDeviceProcAddr;

    // AMD's FSR 4 or FSR 3, by the version AMD's DLLs list for it (HelixSR's DLL lists only its own)
    ffxOverrideVersion ver_override{};
    bool use_override = false;
    const char wanted_major = mode_ == UpscalerMode::Fsr3 ? '3' : '4';
    if ((mode_ == UpscalerMode::Fsr3 || mode_ == UpscalerMode::Fsr4) && pfn_query) {
        std::uint64_t count = 0;
        ffxQueryDescGetVersions qv{};
        qv.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        qv.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
        qv.device = &dev_ctx;
        qv.outputCount = &count;
        if (pfn_query(nullptr, &qv.header) == FFX_API_RETURN_OK && count > 0) {
            std::vector<std::uint64_t> ids(count);
            std::vector<const char *> names(count);
            qv.versionIds = ids.data();
            qv.versionNames = names.data();
            if (pfn_query(nullptr, &qv.header) == FFX_API_RETURN_OK) {
                for (std::uint64_t i = 0; i < count; ++i) {
                    if (names[i] && names[i][0] == wanted_major && names[i][1] == '.') {
                        ver_override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
                        ver_override.versionId = ids[i];
                        use_override = true;
                        break;
                    }
                }
            }
        }
    }

    if (mode_ == UpscalerMode::Fsr4 && !use_override) {
        std::fprintf(stderr, "[vk][fsr] AMD's DLLs offer no FSR 4 on this GPU\n");
        create_failed_ = true;
        return false;
    }

    ffxCreateContextDescUpscaleVersion ver_desc{};
    ver_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
    ver_desc.header.pNext = use_override ? &ver_override.header : nullptr;
    ver_desc.version = FFX_UPSCALER_VERSION;

    ffxCreateBackendVKDesc backend_desc{};
    backend_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK;
    backend_desc.header.pNext = &ver_desc.header;
    backend_desc.deviceContext = dev_ctx;

    ffxCreateContextDescUpscale upscale_desc{};
    upscale_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE;
    upscale_desc.header.pNext = &backend_desc.header;
    upscale_desc.flags = FFX_UPSCALE_ENABLE_AUTO_EXPOSURE | FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION;
    upscale_desc.maxRenderSize = {render_w, render_h};
    upscale_desc.maxUpscaleSize = {display_w, display_h};
    upscale_desc.fpMessage = ffx_log_cb;

    const ffxReturnCode_t rc = pfn_create(&ffx_ctx_, &upscale_desc.header, nullptr);
    if (rc != FFX_API_RETURN_OK || ffx_ctx_ == nullptr) {
        std::fprintf(stderr, "[vk][fsr] ffxCreateContext failed (rc=%u); falling back to native renderer\n", rc);
        ffx_ctx_ = nullptr;
        create_failed_ = true;
        return false;
    }

    ctx_mode_ = mode_;
    ctx_max_render_w_ = render_w;
    ctx_max_render_h_ = render_h;
    ctx_max_display_w_ = display_w;
    ctx_max_display_h_ = display_h;

    if (pfn_query) {
        ffxQueryGetProviderVersion pv{};
        pv.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (pfn_query(&ffx_ctx_, &pv.header) == FFX_API_RETURN_OK) {
            provider_id_ = pv.versionId;
            provider_name_ = pv.versionName ? pv.versionName : "unknown";
        }
    }

    std::fprintf(stderr, "[vk][fsr] active: provider=%s (id=0x%llx) render=%ux%u -> display=%ux%u (fsr4Caps=%s, coopMat=%s)\n",
                 provider_name_.empty() ? "unknown" : provider_name_.c_str(),
                 static_cast<unsigned long long>(provider_id_),
                 render_w, render_h, display_w, display_h,
                 ctx.caps.fsr4_features ? "yes" : "no",
                 ctx.caps.cooperative_matrix ? "yes" : "no");
    return true;
}

#if !defined(_WIN32)
bool VkUpscaler::ensure_ngx(const Context &ctx) {
    if (ngx_ready_) return true;
    if (ngx_failed_ || dlss_dll_.empty()) return false;
    auto pfn_err = reinterpret_cast<const char *(*)()>(ngx_.error);
    if (reinterpret_cast<int (*)(const char *)>(ngx_.load)(dlss_dll_.c_str()) != 0) {
        std::fprintf(stderr, "[vk][fsr] HelixSR DLSS (%s) failed to load: %s\n", dlss_dll_.c_str(),
                     pfn_err ? pfn_err() : "unknown error");
        ngx_failed_ = true;
        return false;
    }
    // (its log and caches beside it: HelixSR's folder is the player's own)
    const std::string data = std::filesystem::path(dlss_dll_).parent_path().string();
    using PfnInit = NgxResult (*)(unsigned long long, const char *, VkInstance, VkPhysicalDevice, VkDevice,
                                  PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr);
    const NgxResult r = reinterpret_cast<PfnInit>(ngx_.init)(0x4D484600ull, data.c_str(), ctx.instance, ctx.physical_device,
                                                            ctx.device, vkGetInstanceProcAddr, vkGetDeviceProcAddr);
    if (ngx_failed(r)) {
        std::fprintf(stderr, "[vk][fsr] HelixSR DLSS failed to start (0x%08x)\n", r);
        ngx_failed_ = true;
        return false;
    }
    if (ngx_failed(reinterpret_cast<NgxResultFn<void **>>(ngx_.allocate)(&ngx_params_))) {
        reinterpret_cast<NgxResultFn<VkDevice>>(ngx_.shutdown)(ctx.device);
        ngx_failed_ = true;
        return false;
    }
    ngx_device_ = ctx.device;
    ngx_ready_ = true;
    return true;
}

bool VkUpscaler::create_dlss(VkCommandBuffer cmd, std::uint32_t render_w, std::uint32_t render_h,
                             std::uint32_t display_w, std::uint32_t display_h) {
    auto set_ui = reinterpret_cast<void (*)(void *, const char *, unsigned)>(ngx_.set_ui);
    auto set_i = reinterpret_cast<void (*)(void *, const char *, int)>(ngx_.set_i);
    set_ui(ngx_params_, "CreationNodeMask", 1);
    set_ui(ngx_params_, "VisibilityNodeMask", 1);
    set_ui(ngx_params_, "Width", render_w);
    set_ui(ngx_params_, "Height", render_h);
    set_ui(ngx_params_, "OutWidth", display_w);
    set_ui(ngx_params_, "OutHeight", display_h);
    set_i(ngx_params_, "PerfQualityValue", ngx_perf_quality(quality_));
    // (motion vectors at the render size, not jittered; depth 0 near; LDR colour: DLSS's own exposure)
    set_i(ngx_params_, "DLSS.Feature.Create.Flags", kDlssFlagMvLowRes | kDlssFlagAutoExposure);
    set_i(ngx_params_, "DLSS.Enable.Output.Subrects", 0);
    using PfnCreate = NgxResult (*)(VkDevice, VkCommandBuffer, int, void *, void **);
    const NgxResult r = reinterpret_cast<PfnCreate>(ngx_.create)(ngx_device_, cmd, kNgxFeatureSuperSampling, ngx_params_,
                                                                &ngx_feature_);
    if (ngx_failed(r) || !ngx_feature_) {
        std::fprintf(stderr, "[vk][fsr] HelixSR DLSS feature failed (0x%08x); falling back to native renderer\n", r);
        ngx_feature_ = nullptr;
        return false;
    }
    return true;
}

bool VkUpscaler::dispatch_dlss(const UpscalerDispatchInput &in) {
    ++dispatch_count_;
    destroy_views(false);
    auto resource = [&](VkImage image, VkFormat format, VkImageAspectFlags aspect, std::uint32_t w, std::uint32_t h,
                        bool read_write) {
        NgxResourceVK r{};
        r.resource.image_view.image_view = transient_view(image, format, aspect);
        r.resource.image_view.image = image;
        r.resource.image_view.subresource_range = {aspect, 0, 1, 0, 1};
        r.resource.image_view.format = format;
        r.resource.image_view.width = w;
        r.resource.image_view.height = h;
        r.type = 0;
        r.read_write = read_write;
        return r;
    };
    NgxResourceVK color = resource(in.color, in.color_format, VK_IMAGE_ASPECT_COLOR_BIT, in.render_w, in.render_h, false);
    NgxResourceVK depth = resource(in.depth, in.depth_format, VK_IMAGE_ASPECT_DEPTH_BIT, in.render_w, in.render_h, false);
    NgxResourceVK motion = resource(in.motion_vectors, in.motion_format, VK_IMAGE_ASPECT_COLOR_BIT, in.render_w, in.render_h,
                                    false);
    NgxResourceVK output = resource(in.output, in.output_format, VK_IMAGE_ASPECT_COLOR_BIT, in.display_w, in.display_h, true);
    NgxResourceVK reactive{};
    if (in.reactive != VK_NULL_HANDLE)
        reactive = resource(in.reactive, in.reactive_format, VK_IMAGE_ASPECT_COLOR_BIT, in.render_w, in.render_h, false);
    if (!color.resource.image_view.image_view || !depth.resource.image_view.image_view ||
        !motion.resource.image_view.image_view || !output.resource.image_view.image_view) {
        return false;
    }
    auto set_ptr = reinterpret_cast<void (*)(void *, const char *, void *)>(ngx_.set_ptr);
    auto set_ui = reinterpret_cast<void (*)(void *, const char *, unsigned)>(ngx_.set_ui);
    auto set_i = reinterpret_cast<void (*)(void *, const char *, int)>(ngx_.set_i);
    auto set_f = reinterpret_cast<void (*)(void *, const char *, float)>(ngx_.set_f);
    set_ptr(ngx_params_, "Color", &color);
    set_ptr(ngx_params_, "Depth", &depth);
    set_ptr(ngx_params_, "MotionVectors", &motion);
    set_ptr(ngx_params_, "Output", &output);
    // NVSDK_NGX_Parameter_DLSS_Input_Bias_Current_Color_Mask: where DLSS should favour this frame's colour.
    set_ptr(ngx_params_, "DLSS.Input.Bias.Current.Color.Mask",
            reactive.resource.image_view.image_view ? &reactive : nullptr);
    set_f(ngx_params_, "Jitter.Offset.X", in.jitter_x);
    set_f(ngx_params_, "Jitter.Offset.Y", in.jitter_y);
    set_f(ngx_params_, "MV.Scale.X", in.mv_scale_x);
    set_f(ngx_params_, "MV.Scale.Y", in.mv_scale_y);
    set_i(ngx_params_, "Reset", in.reset ? 1 : 0);
    set_f(ngx_params_, "Sharpness", 0.0f); // (DLSS 3+ ignores it; MHForever's own pass sharpens)
    set_ui(ngx_params_, "DLSS.Render.Subrect.Dimensions.Width", in.render_w);
    set_ui(ngx_params_, "DLSS.Render.Subrect.Dimensions.Height", in.render_h);
    set_f(ngx_params_, "DLSS.Pre.Exposure", 1.0f);
    set_f(ngx_params_, "DLSS.Exposure.Scale", 1.0f);
    set_f(ngx_params_, "FrameTimeDeltaInMsec", std::max(in.frame_time_ms, 0.1f));
    using PfnEvaluate = NgxResult (*)(VkCommandBuffer, void *, void *);
    const NgxResult r = reinterpret_cast<PfnEvaluate>(ngx_.evaluate)(in.cmd, ngx_feature_, ngx_params_);
    if (ngx_failed(r)) {
        std::fprintf(stderr, "[vk][fsr] HelixSR DLSS evaluate failed (0x%08x)\n", r);
        return false;
    }
    return true;
}
#else
bool VkUpscaler::ensure_ngx(const Context &) { return false; }
bool VkUpscaler::create_dlss(VkCommandBuffer, std::uint32_t, std::uint32_t, std::uint32_t, std::uint32_t) { return false; }
bool VkUpscaler::dispatch_dlss(const UpscalerDispatchInput &) { return false; }
#endif

void VkUpscaler::jitter_offset(std::uint32_t jitter_index, std::uint32_t render_w, std::uint32_t display_w,
                               float &out_x, float &out_y) const noexcept {
    int32_t phase_count = 8;
    auto pfn_query = reinterpret_cast<PfnFfxQuery>(fn_query_);
    if (ffx_ctx_ && pfn_query) {
        ffxQueryDescUpscaleGetJitterPhaseCount qp{};
        qp.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTERPHASECOUNT;
        qp.renderWidth = render_w;
        qp.displayWidth = display_w;
        qp.pOutPhaseCount = &phase_count;
        ffxContext ctx_copy = ffx_ctx_;
        if (pfn_query(&ctx_copy, &qp.header) == FFX_API_RETURN_OK && phase_count > 0) {
            ffxQueryDescUpscaleGetJitterOffset qo{};
            qo.header.type = FFX_API_QUERY_DESC_TYPE_UPSCALE_GETJITTEROFFSET;
            qo.index = static_cast<int32_t>(jitter_index % static_cast<std::uint32_t>(phase_count));
            qo.phaseCount = phase_count;
            qo.pOutX = &out_x;
            qo.pOutY = &out_y;
            if (pfn_query(&ctx_copy, &qo.header) == FFX_API_RETURN_OK) {
                return;
            }
        }
    }
    const float ratio = render_w > 0 ? static_cast<float>(display_w) / static_cast<float>(render_w) : 1.0f;
    const std::uint32_t pc = std::max(8u, static_cast<std::uint32_t>(std::ceil(8.0f * ratio * ratio)));
    const std::uint32_t idx = (jitter_index % pc) + 1u;
    out_x = halton(idx, 2u) - 0.5f;
    out_y = halton(idx, 3u) - 0.5f;
}

float VkUpscaler::mip_lod_bias(std::uint32_t render_w, std::uint32_t display_w) noexcept {
    if (render_w == 0 || display_w == 0 || render_w >= display_w) return 0.0f;
    return std::log2(static_cast<float>(render_w) / static_cast<float>(display_w)) - 1.0f;
}

bool VkUpscaler::dispatch(const UpscalerDispatchInput &in) {
    if (in.cmd == VK_NULL_HANDLE) return false;
    if (in.color == VK_NULL_HANDLE || in.depth == VK_NULL_HANDLE ||
        in.motion_vectors == VK_NULL_HANDLE || in.output == VK_NULL_HANDLE) {
        return false;
    }
    if (ngx_feature_) return dispatch_dlss(in);
    if (!ffx_ctx_ || !fn_dispatch_) return false;

    auto make_img_ci = [](VkFormat fmt, std::uint32_t w, std::uint32_t h, VkImageUsageFlags usage) {
        VkImageCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ci.imageType = VK_IMAGE_TYPE_2D;
        ci.format = fmt;
        ci.extent = {w, h, 1};
        ci.mipLevels = 1;
        ci.arrayLayers = 1;
        ci.samples = VK_SAMPLE_COUNT_1_BIT;
        ci.tiling = VK_IMAGE_TILING_OPTIMAL;
        ci.usage = usage;
        return ci;
    };

    const auto color_ci = make_img_ci(in.color_format, in.render_w, in.render_h,
                                      VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                          VK_IMAGE_USAGE_STORAGE_BIT);
    const auto depth_ci = make_img_ci(in.depth_format, in.render_w, in.render_h,
                                      VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    const auto mv_ci = make_img_ci(in.motion_format, in.render_w, in.render_h,
                                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    const auto out_ci = make_img_ci(in.output_format, in.display_w, in.display_h,
                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                        VK_IMAGE_USAGE_STORAGE_BIT);

    ffxDispatchDescUpscale dd{};
    dd.header.type = FFX_API_DISPATCH_DESC_TYPE_UPSCALE;
    dd.commandList = static_cast<void *>(in.cmd);
    dd.color = ffxApiGetResourceVK(reinterpret_cast<void *>(in.color),
                                   ffxApiGetImageResourceDescriptionVK(in.color, color_ci, 0),
                                   FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dd.depth = ffxApiGetResourceVK(reinterpret_cast<void *>(in.depth),
                                   ffxApiGetImageResourceDescriptionVK(in.depth, depth_ci, 0),
                                   FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dd.motionVectors = ffxApiGetResourceVK(reinterpret_cast<void *>(in.motion_vectors),
                                           ffxApiGetImageResourceDescriptionVK(in.motion_vectors, mv_ci, 0),
                                           FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    dd.output = ffxApiGetResourceVK(reinterpret_cast<void *>(in.output),
                                    ffxApiGetImageResourceDescriptionVK(in.output, out_ci, 0),
                                    FFX_API_RESOURCE_STATE_UNORDERED_ACCESS);
    if (in.reactive != VK_NULL_HANDLE) {
        const auto reactive_ci = make_img_ci(in.reactive_format, in.render_w, in.render_h,
                                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
        dd.reactive = ffxApiGetResourceVK(reinterpret_cast<void *>(in.reactive),
                                          ffxApiGetImageResourceDescriptionVK(in.reactive, reactive_ci, 0),
                                          FFX_API_RESOURCE_STATE_PIXEL_COMPUTE_READ);
    }
    dd.jitterOffset = {in.jitter_x, in.jitter_y};
    dd.motionVectorScale = {in.mv_scale_x, in.mv_scale_y};
    dd.renderSize = {in.render_w, in.render_h};
    dd.upscaleSize = {in.display_w, in.display_h};
    dd.enableSharpening = in.enable_sharpening;
    dd.sharpness = std::clamp(in.sharpness, 0.0f, 1.0f);
    dd.frameTimeDelta = std::max(in.frame_time_ms, 0.1f);
    dd.preExposure = 1.0f;
    dd.reset = in.reset;
    dd.cameraNear = std::max(in.camera_near, 0.01f);
    dd.cameraFar = std::max(in.camera_far, dd.cameraNear + 1.0f);
    dd.cameraFovAngleVertical = std::clamp(in.camera_fov_y_rad, 0.1f, 3.0f);
    dd.viewSpaceToMetersFactor = 0.01f; // MHFU/PSP world scale (~100 units per meter)
    dd.flags = 0;

    auto pfn_dispatch = reinterpret_cast<PfnFfxDispatch>(fn_dispatch_);
    const ffxReturnCode_t rc = pfn_dispatch(&ffx_ctx_, &dd.header);
    if (rc != FFX_API_RETURN_OK) {
        std::fprintf(stderr, "[vk][fsr] ffxDispatch failed (rc=%u)\n", rc);
        return false;
    }
    return true;
}

} // namespace mhf::psp::vk
