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
        else if (str_ieq(m, "lite") || str_ieq(m, "fsr4lite")) mode_ = UpscalerMode::Fsr4Lite;
        else if (str_ieq(m, "fsr3") || str_ieq(m, "3")) mode_ = UpscalerMode::Fsr3;
        else mode_ = UpscalerMode::Auto;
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

    for (const auto &so : so_candidates) {
        void *h = dlopen(so.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!h) continue;
        fn_linux_load_ = dlsym(h, "ffxvkLoad");
        fn_linux_error_ = dlsym(h, "ffxvkError");
        fn_linux_fsr4_model_ = dlsym(h, "ffxvkFsr4Model");
        fn_create_ = dlsym(h, "ffxCreateContext");
        fn_destroy_ = dlsym(h, "ffxDestroyContext");
        fn_configure_ = dlsym(h, "ffxConfigure");
        fn_query_ = dlsym(h, "ffxQuery");
        fn_dispatch_ = dlsym(h, "ffxDispatch");
        if (fn_linux_load_ && fn_create_ && fn_destroy_ && fn_query_ && fn_dispatch_) {
            using PfnLoad = int (*)(const char *);
            using PfnErr = const char *(*)();
            auto pfn_load = reinterpret_cast<PfnLoad>(fn_linux_load_);
            auto pfn_err = reinterpret_cast<PfnErr>(fn_linux_error_);
            bool loaded_dlls = false;
            for (const auto &d : dirs) {
                if (!std::filesystem::is_directory(d)) continue;
                if (!std::filesystem::is_regular_file(d / "amd_fidelityfx_loader_vk.dll") &&
                    !std::filesystem::is_regular_file(d / "amd_fidelityfx_upscaler_vk.dll")) {
                    continue;
                }
                if (pfn_load(d.c_str()) == 0) {
                    loaded_dlls = true;
                    std::fprintf(stderr, "[vk][fsr] loaded %s with SDK DLLs from %s\n", so.c_str(), d.c_str());
                    break;
                }
                std::fprintf(stderr, "[vk][fsr] ffxvkLoad(%s) failed: %s\n", d.c_str(),
                             pfn_err ? pfn_err() : "unknown error");
            }
            if (loaded_dlls) {
                lib_handle_ = h;
                lib_loaded_ = true;
                break;
            }
        }
        dlclose(h);
    }
#endif

    if (!lib_loaded_) {
        if (mode_ != UpscalerMode::Off) {
            std::fprintf(stderr, "[vk][fsr] FSR requested but SDK DLLs%s not found; using native renderer\n",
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

    // Create motion_vectors.comp compute pipeline + descriptor set (set 0 = bindless, set 1 = rg16f storage image).
    VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &b};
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
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1};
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

    VkDescriptorImageInfo ii{VK_NULL_HANDLE, mv_view_, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet wds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mv_set_, 0, 0, 1,
                             VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii, nullptr, nullptr};
    vkUpdateDescriptorSets(ctx.device, 1, &wds, 0, nullptr);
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

    Context::cmd_transition_image(cmd, mv_image_, VK_IMAGE_ASPECT_COLOR_BIT,
                                  mv_layout_, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mv_pipe_);
    VkDescriptorSet sets[2] = {bindless_set, mv_set_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mv_pipe_layout_, 0, 2, sets, 0, nullptr);
    vkCmdPushConstants(cmd, mv_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VkDeviceAddress), &params_bda);
    vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1u);
    Context::cmd_transition_image(cmd, mv_image_, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    mv_layout_ = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    return true;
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
    fn_linux_load_ = fn_linux_error_ = fn_linux_fsr4_model_ = nullptr;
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
    if (!lib_loaded_ || mode_ == UpscalerMode::Off || create_failed_) return false;
    if (render_w < 64u || render_h < 64u || display_w < 64u || display_h < 64u) return false;

    if (ffx_ctx_ != nullptr && ctx_mode_ == mode_ &&
        render_w <= ctx_max_render_w_ && render_h <= ctx_max_render_h_ &&
        display_w == ctx_max_display_w_ && display_h == ctx_max_display_h_) {
        return true;
    }

    destroy_context(ctx);

    // On Linux with ffx-vk-linux, select Lite or default GPU model before creating the context.
    if (fn_linux_fsr4_model_) {
        using PfnModel = int (*)(const char *);
        auto pfn_model = reinterpret_cast<PfnModel>(fn_linux_fsr4_model_);
        pfn_model(mode_ == UpscalerMode::Fsr4Lite ? "lite" : nullptr);
    }

    auto pfn_create = reinterpret_cast<PfnFfxCreateContext>(fn_create_);
    auto pfn_query = reinterpret_cast<PfnFfxQuery>(fn_query_);

    VkDeviceContext dev_ctx{};
    dev_ctx.vkDevice = ctx.device;
    dev_ctx.vkPhysicalDevice = ctx.physical_device;
    dev_ctx.vkDeviceProcAddr = vkGetDeviceProcAddr;

    // Optional provider override when user explicitly asks for FSR 3.1.x.
    ffxOverrideVersion ver_override{};
    bool use_override = false;
    if (mode_ == UpscalerMode::Fsr3 && pfn_query) {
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
                    if (names[i] && names[i][0] == '3') {
                        ver_override.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
                        ver_override.versionId = ids[i];
                        use_override = true;
                        break;
                    }
                }
            }
        }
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
    if (!ffx_ctx_ || !fn_dispatch_ || in.cmd == VK_NULL_HANDLE) return false;
    if (in.color == VK_NULL_HANDLE || in.depth == VK_NULL_HANDLE ||
        in.motion_vectors == VK_NULL_HANDLE || in.output == VK_NULL_HANDLE) {
        return false;
    }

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
