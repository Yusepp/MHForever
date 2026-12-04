#pragma once

// Optional Vulkan upscalers: DLSS, FSR4 Lite, FSR4 Full and FSR3.
//
// - FSR4 Full and FSR3: AMD's unmodified FSR SDK 2.4.0 Vulkan DLLs (FSR 4.1.2, FSR 3.1.6), shipped in plugins/fsr/.
// - DLSS and FSR4 Lite: HelixSR's HLX DLSS (helixsr.dll, NVIDIA's DLSS network on any GPU) and HLX FSR 4
//   (its Vulkan amd_fidelityfx_upscaler_vk.dll), which scripts/helixsr/install-helixsr.sh builds on the player's PC into
//   <data>/plugins/helixsr/ (they are not shipped). Linux only for now.
// Windows loads AMD's DLLs with LoadLibraryW; Linux loads them all through `libffx_vk_linux.so` (MIT bridge, dlopen),
// which runs the unmodified Windows DLLs.
//
// When DLLs or bridge are absent, or when the GPU/driver declines context creation, every method
// degrades gracefully so MHForever falls back cleanly to its native Vulkan renderer + FXAA.

#include "vk_context.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace mhf::psp::vk {

enum class UpscalerMode : std::uint8_t {
    Off = 0,
    Dlss = 1,     // HelixSR's HLX DLSS (NGX's Vulkan API)
    Fsr4Lite = 2, // HelixSR's HLX FSR 4 (FSR's API)
    Fsr4 = 3,     // AMD FSR 4.1.2 (FSR 4 Full)
    Fsr3 = 4,     // AMD FSR 3.1.6
};
inline constexpr int kUpscalerModeCount = 5;

enum class UpscalerQuality : std::uint8_t {
    NativeAA = 0,         // 1.0x
    UltraQuality = 1,     // 1.3x
    Quality = 2,          // 1.5x
    Balanced = 3,         // 1.7x
    Performance = 4,      // 2.0x
    UltraPerformance = 5, // 3.0x
};

struct UpscalerDispatchInput {
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkImage color = VK_NULL_HANDLE;
    VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImage depth = VK_NULL_HANDLE;
    VkFormat depth_format = VK_FORMAT_D32_SFLOAT;
    VkImage motion_vectors = VK_NULL_HANDLE;
    VkFormat motion_format = VK_FORMAT_R16G16_SFLOAT;
    VkImage reactive = VK_NULL_HANDLE; // optional R8 mask: 1 = trust this frame over history (FSR reactive, DLSS bias)
    VkFormat reactive_format = VK_FORMAT_R8_UNORM;
    VkImage output = VK_NULL_HANDLE;
    VkFormat output_format = VK_FORMAT_R8G8B8A8_UNORM;

    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    std::uint32_t display_w = 0;
    std::uint32_t display_h = 0;

    float jitter_x = 0.0f;
    float jitter_y = 0.0f;
    float mv_scale_x = 1.0f;
    float mv_scale_y = 1.0f;
    float frame_time_ms = 8.333f;
    float camera_near = 1.0f;
    float camera_far = 10000.0f;
    float camera_fov_y_rad = 0.785398f; // 45 deg fallback
    float sharpness = 0.2f;
    bool enable_sharpening = true;
    bool reset = false;
};

struct alignas(16) MotionVectorParams {
    float proj_info[4]{};   // x = 1/proj00, y = 1/proj11, z = proj10, w = proj14
    float vz_and_size[4]{}; // x = vz_scale, y = vz_center, z = render_w, w = render_h
    float jitter_proj[4]{}; // x = jitter_ndc_x, y = jitter_ndc_y, z = proj00, w = proj11
    float row0[4]{1.0f, 0.0f, 0.0f, 0.0f};
    float row1[4]{0.0f, 1.0f, 0.0f, 0.0f};
    float row2[4]{0.0f, 0.0f, 1.0f, 0.0f};
    std::uint32_t slots[4]{}; // x = depth_slot, y = render_w, z = render_h, w = valid_motion
    std::uint32_t obj_slots[4]{}; // x = object motion slot (xyz eye-space displacement to the previous frame,
                                  // w reactive; 0 = none)
};
static_assert(sizeof(MotionVectorParams) == 128);

class VkUpscaler {
public:
    VkUpscaler() = default;
    ~VkUpscaler();
    VkUpscaler(const VkUpscaler &) = delete;
    VkUpscaler &operator=(const VkUpscaler &) = delete;

    // Probes for the optional FFX runtime / DLLs and creates the motion-vector compute pipeline.
    // Returns true if the FFX API library was loaded and is ready to create contexts.
    bool init(const Context &ctx, VkDescriptorSetLayout bindless_layout);
    void shutdown(const Context &ctx);

    [[nodiscard]] bool library_loaded() const noexcept { return lib_loaded_; }
    [[nodiscard]] bool active() const noexcept {
        return lib_loaded_ && mode_ != UpscalerMode::Off && available(mode_) && !create_failed_;
    }
    [[nodiscard]] bool ready() const noexcept { return ffx_ctx_ != nullptr || ngx_feature_ != nullptr; }
    // whether `m`'s DLLs are here (Off always is); a mode whose context the GPU declines stays listed
    [[nodiscard]] bool available(UpscalerMode m) const noexcept;
    // bit n set: UpscalerMode n available
    [[nodiscard]] std::uint32_t available_mask() const noexcept;
    [[nodiscard]] VkImage mv_image() const noexcept { return mv_image_; }
    [[nodiscard]] VkImage reactive_image() const noexcept { return reactive_image_; }
    [[nodiscard]] UpscalerMode mode() const noexcept { return mode_; }
    [[nodiscard]] UpscalerQuality quality() const noexcept { return quality_; }
    [[nodiscard]] float sharpness() const noexcept { return sharpness_; }

    void set_mode(UpscalerMode m) noexcept {
        if (mode_ != m) {
            mode_ = m;
            create_failed_ = false;
        }
    }
    void set_quality(UpscalerQuality q) noexcept { quality_ = q; }

    // Computes recommended internal 3D render dimensions for the given display size and quality preset.
    [[nodiscard]] std::pair<std::uint32_t, std::uint32_t> render_resolution(
        std::uint32_t display_w, std::uint32_t display_h) const noexcept;

    // Ensures an upscaler context exists for (render_w x render_h) -> (display_w x display_h) and current mode.
    // `cmd` is recording: DLSS records the feature's setup into it.
    bool ensure_context(const Context &ctx, VkCommandBuffer cmd, std::uint32_t render_w, std::uint32_t render_h,
                        std::uint32_t display_w, std::uint32_t display_h);

    // Generates un-jittered screen-space motion vectors (VK_FORMAT_R16G16_SFLOAT) from depth + camera delta, and the
    // reactive mask (R8, from the object motion target's .w), leaving `mv_image()` and `reactive_image()` in
    // VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL.
    bool dispatch_motion_vectors(VkCommandBuffer cmd, const Context &ctx, VkDescriptorSet bindless_set,
                                 const MotionVectorParams &params, void *params_cpu_ptr, VkDeviceAddress params_bda);

    // Returns the Halton sub-pixel jitter offset in pixels for `jitter_index` and advances internal phase count.
    void jitter_offset(std::uint32_t jitter_index, std::uint32_t render_w, std::uint32_t display_w,
                       float &out_x, float &out_y) const noexcept;

    // Recommended negative texture mip-LOD bias when upscaling from render_w -> display_w.
    [[nodiscard]] static float mip_lod_bias(std::uint32_t render_w, std::uint32_t display_w) noexcept;

    // Records the upscaler's compute dispatches into `in.cmd`.
    // Inputs (color, depth, motion_vectors) must be in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    // output must be in VK_IMAGE_LAYOUT_GENERAL.
    bool dispatch(const UpscalerDispatchInput &in);

private:
    void destroy_context(const Context &ctx);
    bool ensure_ngx(const Context &ctx);
    bool create_dlss(VkCommandBuffer cmd, std::uint32_t render_w, std::uint32_t render_h,
                     std::uint32_t display_w, std::uint32_t display_h);
    bool dispatch_dlss(const UpscalerDispatchInput &in);
    VkImageView transient_view(VkImage image, VkFormat format, VkImageAspectFlags aspect);
    void destroy_views(bool all);
    bool ensure_mv_image(const Context &ctx, std::uint32_t w, std::uint32_t h);
    void destroy_mv_image(const Context &ctx);

    void *lib_handle_ = nullptr;
    bool lib_loaded_ = false;
    void *ffx_ctx_ = nullptr;

    // Motion vector compute pipeline & R16G16_SFLOAT target.
    VkDescriptorSetLayout mv_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout mv_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline mv_pipe_ = VK_NULL_HANDLE;
    VkDescriptorPool mv_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet mv_set_ = VK_NULL_HANDLE;
    VkImage mv_image_ = VK_NULL_HANDLE;
    VmaAllocation mv_alloc_ = VK_NULL_HANDLE;
    VkImageView mv_view_ = VK_NULL_HANDLE;
    VkImage reactive_image_ = VK_NULL_HANDLE; // R8_UNORM, same size, written beside the motion vectors
    VmaAllocation reactive_alloc_ = VK_NULL_HANDLE;
    VkImageView reactive_view_ = VK_NULL_HANDLE;
    std::uint32_t mv_w_ = 0;
    std::uint32_t mv_h_ = 0;
    VkImageLayout mv_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;

    // Dynamically resolved FFX API entry points (C ABI).
    void *fn_create_ = nullptr;
    void *fn_destroy_ = nullptr;
    void *fn_configure_ = nullptr;
    void *fn_query_ = nullptr;
    void *fn_dispatch_ = nullptr;
    void *fn_linux_load_ = nullptr;
    void *fn_linux_error_ = nullptr;
    void *fn_linux_fsr4_model_ = nullptr;
    void *fn_linux_load_upscaler_ = nullptr;
    void *fn_linux_use_upscaler_ = nullptr;

    // Where each kind of DLL is (empty: not here); HelixSR's are loaded when first chosen.
    bool amd_loaded_ = false;
    std::string hlx_fsr4_dll_;
    std::string dlss_dll_;
    bool hlx_fsr4_loaded_ = false;
    bool hlx_fsr4_failed_ = false;

    // DLSS through the bridge's NGX API (ngx_vk_linux.h): entry points, state, the feature and its parameters.
    struct NgxApi {
        void *load = nullptr, *error = nullptr, *init = nullptr, *shutdown = nullptr, *allocate = nullptr,
             *destroy = nullptr, *set_i = nullptr, *set_ui = nullptr, *set_f = nullptr, *set_ptr = nullptr,
             *create = nullptr, *evaluate = nullptr, *release = nullptr;
    } ngx_;
    bool ngx_ready_ = false;
    bool ngx_failed_ = false;
    void *ngx_params_ = nullptr;
    void *ngx_feature_ = nullptr;
    VkDevice ngx_device_ = VK_NULL_HANDLE;
    // Image views DLSS reads its images through, made per dispatch and destroyed once no frame can still use them.
    VkDevice device_ = VK_NULL_HANDLE;
    std::uint64_t dispatch_count_ = 0;
    std::vector<std::pair<std::uint64_t, VkImageView>> views_;

    UpscalerMode mode_ = UpscalerMode::Off;
    UpscalerQuality quality_ = UpscalerQuality::Quality;
    float sharpness_ = 0.2f;

    UpscalerMode ctx_mode_ = UpscalerMode::Off;
    UpscalerQuality ctx_quality_ = UpscalerQuality::Quality; // (DLSS's feature is made for one quality)
    std::uint32_t ctx_max_render_w_ = 0;
    std::uint32_t ctx_max_render_h_ = 0;
    std::uint32_t ctx_max_display_w_ = 0;
    std::uint32_t ctx_max_display_h_ = 0;
    std::string provider_name_;
    std::uint64_t provider_id_ = 0;
    bool create_failed_ = false;
};

} // namespace mhf::psp::vk
