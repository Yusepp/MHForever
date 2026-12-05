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
#include <string>
#include <vector>

namespace mhf::psp::vk {

namespace {

#if !defined(_WIN32)
std::filesystem::path executable_dir() {
    char buf[4096]{};
    const ssize_t len = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (len > 0) {
        buf[len] = '\0';
        return std::filesystem::path(buf).parent_path();
    }
    return {};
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

// HelixSR's folder, as scripts/helixsr/install-helixsr.sh makes it: $MHF_DATA_DIR (else the XDG data folder's
// MHForever) / plugins/helixsr, holding fsr4/amd_fidelityfx_upscaler_vk.dll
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

#else
std::filesystem::path executable_dir() {
    std::wstring buf(MAX_PATH, L'\0');
    for (;;) {
        const DWORD len = GetModuleFileNameW(nullptr, buf.data(), static_cast<DWORD>(buf.size()));
        if (len == 0) return {};
        if (len < buf.size()) {
            buf.resize(len);
            return std::filesystem::path(buf).parent_path();
        }
        buf.resize(buf.size() * 2);
    }
}

std::filesystem::path env_path(const wchar_t *name) {
    const DWORD len = GetEnvironmentVariableW(name, nullptr, 0);
    if (len <= 1) return {};
    std::wstring value(len, L'\0');
    value.resize(GetEnvironmentVariableW(name, value.data(), len));
    return value;
}

// The UTF-8 path string VkUpscaler keeps (hlx_fsr4_dll_) and back
std::string utf8(const std::filesystem::path &p) {
    const auto u = p.u8string();
    return {reinterpret_cast<const char *>(u.data()), u.size()};
}
std::filesystem::path from_utf8(const char *s) {
    return std::u8string(reinterpret_cast<const char8_t *>(s));
}

// HelixSR's folder, as scripts/helixsr/install-helixsr.ps1 makes it: %MHF_DATA_DIR% (else %APPDATA%\MHForever, the
// launcher's data folder) \plugins\helixsr, holding fsr4\amd_fidelityfx_upscaler_vk.dll
std::vector<std::filesystem::path> candidate_helixsr_dirs() {
    std::vector<std::filesystem::path> dirs;
    if (auto d = env_path(L"MHF_HELIXSR_DIR"); !d.empty()) dirs.push_back(d);
    if (auto d = env_path(L"MHF_DATA_DIR"); !d.empty()) dirs.push_back(d / "plugins" / "helixsr");
    if (auto d = env_path(L"APPDATA"); !d.empty()) dirs.push_back(d / "MHForever" / "plugins" / "helixsr");
    if (const auto exe = executable_dir(); !exe.empty()) dirs.push_back(exe / "plugins" / "helixsr");
    return dirs;
}

// HelixSR's DLL is a Windows DLL: loaded as it is, with its own folder searched for what it loads, and never unloaded
// (like the Linux bridge's: FSR keeps threads and Vulkan objects until the process ends).
HMODULE load_dll(const std::string &path, std::string &error) {
    const HMODULE m = LoadLibraryExW(from_utf8(path.c_str()).c_str(), nullptr,
                                     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
    if (!m) error = path + " isn't loadable (error " + std::to_string(GetLastError()) + ")";
    return m;
}
void *export_of(HMODULE m, const char *name) { return reinterpret_cast<void *>(GetProcAddress(m, name)); }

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

    // Always probe, so the upscaler can be changed live in-game from the Esc -> Vulkan menu.
#if !defined(_WIN32)
    // Native Linux: dynamically load `libffx_vk_linux.so` (MIT bridge), which loads HelixSR's DLL when first chosen.
    const auto dirs = candidate_fsr_dirs();
    std::vector<std::filesystem::path> so_candidates;
    if (const char *env_so = std::getenv("MHF_FSR_LINUX_LIB"); env_so && env_so[0] != '\0') {
        so_candidates.emplace_back(env_so);
    }
    for (const auto &d : dirs) {
        so_candidates.push_back(d / "libffx_vk_linux.so");
    }
    so_candidates.emplace_back("libffx_vk_linux.so");

    // HelixSR's FSR 4, when installed (loaded when first chosen)
    for (const auto &d : candidate_helixsr_dirs()) {
        std::error_code ec;
        if (hlx_fsr4_dll_.empty() && std::filesystem::is_regular_file(d / "fsr4" / "amd_fidelityfx_upscaler_vk.dll", ec))
            hlx_fsr4_dll_ = (d / "fsr4" / "amd_fidelityfx_upscaler_vk.dll").string();
    }

    for (const auto &so : so_candidates) {
        void *h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) continue;
        fn_linux_error_ = dlsym(h, "ffxvkError");
        fn_linux_load_upscaler_ = dlsym(h, "ffxvkLoadUpscaler");
        fn_linux_use_upscaler_ = dlsym(h, "ffxvkUseUpscaler");
        fn_create_ = dlsym(h, "ffxCreateContext");
        fn_destroy_ = dlsym(h, "ffxDestroyContext");
        fn_configure_ = dlsym(h, "ffxConfigure");
        fn_query_ = dlsym(h, "ffxQuery");
        fn_dispatch_ = dlsym(h, "ffxDispatch");
        // (a bridge without HelixSR's entry points: no upscaler)
        if (!fn_create_ || !fn_destroy_ || !fn_query_ || !fn_dispatch_ || !fn_linux_load_upscaler_ ||
            !fn_linux_use_upscaler_)
            hlx_fsr4_dll_.clear();
        if (!hlx_fsr4_dll_.empty()) {
            lib_handle_ = h;
            lib_loaded_ = true;
            std::fprintf(stderr, "[vk][fsr] loaded %s; HelixSR FSR4 %s\n", so.c_str(), hlx_fsr4_dll_.c_str());
            break;
        }
        dlclose(h);
    }
#else
    // Windows: HelixSR's FSR 4 DLL itself, loaded when first chosen
    for (const auto &d : candidate_helixsr_dirs()) {
        std::error_code ec;
        if (hlx_fsr4_dll_.empty() && std::filesystem::is_regular_file(d / "fsr4" / "amd_fidelityfx_upscaler_vk.dll", ec))
            hlx_fsr4_dll_ = utf8(d / "fsr4" / "amd_fidelityfx_upscaler_vk.dll");
    }
    lib_loaded_ = !hlx_fsr4_dll_.empty();
    if (lib_loaded_) std::fprintf(stderr, "[vk][fsr] HelixSR FSR4 %s\n", hlx_fsr4_dll_.c_str());
#endif

    if (!lib_loaded_) {
        if (mode_ != UpscalerMode::Off) {
            std::fprintf(stderr, "[vk][fsr] upscaling requested but HelixSR (or libffx_vk_linux.so) not found; "
                                 "using native renderer\n");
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
    case UpscalerMode::Fsr4: return lib_loaded_ && !hlx_fsr4_dll_.empty() && !hlx_fsr4_failed_;
    }
    return false;
}

std::uint32_t VkUpscaler::available_mask() const noexcept {
    std::uint32_t mask = 0;
    for (int m = 0; m < kUpscalerModeCount; ++m)
        if (available(static_cast<UpscalerMode>(m))) mask |= 1u << m;
    return mask;
}

void VkUpscaler::destroy_context(const Context &ctx) {
    if (ffx_ctx_ && fn_destroy_) {
        ctx.wait_idle();
        auto pfn_destroy = reinterpret_cast<PfnFfxDestroyContext>(fn_destroy_);
        pfn_destroy(&ffx_ctx_, nullptr);
    }
    ffx_ctx_ = nullptr;
    ctx_max_render_w_ = 0;
    ctx_max_render_h_ = 0;
    ctx_max_display_w_ = 0;
    ctx_max_display_h_ = 0;
    provider_name_.clear();
    provider_id_ = 0;
}

void VkUpscaler::shutdown(const Context &ctx) {
    destroy_context(ctx);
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
    fn_linux_error_ = fn_linux_load_upscaler_ = fn_linux_use_upscaler_ = nullptr;
    hlx_fsr4_loaded_ = false;
}

std::pair<std::uint32_t, std::uint32_t> VkUpscaler::render_resolution(
    std::uint32_t display_w, std::uint32_t display_h) const noexcept {
    if (display_w == 0 || display_h == 0) return {480u, 272u};
    const float ratio = quality_ratio(quality_);
    const auto rw = std::max(64u, (static_cast<std::uint32_t>(std::lround(static_cast<float>(display_w) / ratio)) + 1u) & ~1u);
    const auto rh = std::max(64u, (static_cast<std::uint32_t>(std::lround(static_cast<float>(display_h) / ratio)) + 1u) & ~1u);
    return {std::min(rw, display_w), std::min(rh, display_h)};
}

bool VkUpscaler::ensure_context(const Context &ctx, std::uint32_t render_w, std::uint32_t render_h,
                                std::uint32_t display_w, std::uint32_t display_h) {
    if (!active()) return false;
    if (render_w < 64u || render_h < 64u || display_w < 64u || display_h < 64u) return false;

    if (ready() && ctx_mode_ == mode_ &&
        render_w <= ctx_max_render_w_ && render_h <= ctx_max_render_h_ &&
        display_w == ctx_max_display_w_ && display_h == ctx_max_display_h_) {
        return true;
    }

    destroy_context(ctx);

#if !defined(_WIN32)
    // HelixSR's FSR 4, loaded the first time
    {
        using PfnInt = int (*)(int);
        using PfnStr = int (*)(const char *);
        using PfnErr = const char *(*)();
        auto pfn_err = reinterpret_cast<PfnErr>(fn_linux_error_);
        if (!hlx_fsr4_loaded_) {
            if (reinterpret_cast<PfnStr>(fn_linux_load_upscaler_)(hlx_fsr4_dll_.c_str()) != 0) {
                std::fprintf(stderr, "[vk][fsr] HelixSR FSR 4 (%s) failed to load: %s\n", hlx_fsr4_dll_.c_str(),
                             pfn_err ? pfn_err() : "unknown error");
                hlx_fsr4_failed_ = true;
                create_failed_ = true;
                return false;
            }
            hlx_fsr4_loaded_ = true;
        }
        if (reinterpret_cast<PfnInt>(fn_linux_use_upscaler_)(1) != 0) {
            create_failed_ = true;
            return false;
        }
    }
#else
    // HelixSR's FSR 4, loaded the first time: its DLL exports FSR's API itself
    if (!hlx_fsr4_loaded_) {
        std::string error;
        if (const HMODULE m = load_dll(hlx_fsr4_dll_, error)) {
            fn_create_ = export_of(m, "ffxCreateContext");
            fn_destroy_ = export_of(m, "ffxDestroyContext");
            fn_configure_ = export_of(m, "ffxConfigure");
            fn_query_ = export_of(m, "ffxQuery");
            fn_dispatch_ = export_of(m, "ffxDispatch");
            if (!fn_create_ || !fn_destroy_ || !fn_configure_ || !fn_query_ || !fn_dispatch_)
                error = hlx_fsr4_dll_ + " doesn't export FSR's API";
        }
        if (!error.empty()) {
            std::fprintf(stderr, "[vk][fsr] HelixSR FSR 4 failed to load: %s\n", error.c_str());
            hlx_fsr4_failed_ = true;
            create_failed_ = true;
            return false;
        }
        hlx_fsr4_loaded_ = true;
    }
#endif

    auto pfn_create = reinterpret_cast<PfnFfxCreateContext>(fn_create_);
    auto pfn_query = reinterpret_cast<PfnFfxQuery>(fn_query_);

    VkDeviceContext dev_ctx{};
    dev_ctx.vkDevice = ctx.device;
    dev_ctx.vkPhysicalDevice = ctx.physical_device;
    dev_ctx.vkDeviceProcAddr = vkGetDeviceProcAddr;

    ffxCreateContextDescUpscaleVersion ver_desc{};
    ver_desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION;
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
