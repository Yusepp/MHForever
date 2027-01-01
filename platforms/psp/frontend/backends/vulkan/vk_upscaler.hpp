#pragma once

// Optional Vulkan upscaler: FSR4, HelixSR's HLX FSR 4 (its Vulkan amd_fidelityfx_upscaler_vk.dll, AMD's FSR 4.1.2
// Lite network), which scripts/helixsr/install-helixsr.{sh,ps1} installs on the player's PC into
// <data>/plugins/helixsr/fsr4/ (it is not shipped). Windows loads the DLL itself; Linux loads it through
// `libffx_vk_linux.so` (MIT bridge, dlopen, in plugins/fsr/), which runs the unmodified Windows DLL.
//
// When DLLs or bridge are absent, or when the GPU/driver declines context creation, every method
// degrades gracefully so MHForever falls back cleanly to its native Vulkan renderer + FXAA.

#include "vk_context.hpp"
#include "vk_resources.hpp"

#include <cstdint>
#include <string>
#include <utility>

namespace mhf::psp::vk {

enum class UpscalerMode : std::uint8_t {
    Off = 0,
    Fsr4 = 2, // HelixSR's HLX FSR 4 (FSR's API); 1 was DLSS
};
inline constexpr int kUpscalerModeCount = 3;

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
    VkImage reactive = VK_NULL_HANDLE; // optional R8 mask: 1 = trust this frame over history (FSR reactive)
    VkFormat reactive_format = VK_FORMAT_R8_UNORM;
    VkImage output = VK_NULL_HANDLE;
    VkFormat output_format = VK_FORMAT_R8G8B8A8_UNORM;

    std::uint32_t render_w = 0;
    std::uint32_t render_h = 0;
    // Allocated extent of color/depth/motion_vectors/reactive images (>= render_w/h under dynamic resolution).
    // When 0, defaults to render_w/h.
    std::uint32_t alloc_render_w = 0;
    std::uint32_t alloc_render_h = 0;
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

    // Probes for HelixSR's FSR 4 DLL (and on Linux the bridge) and creates the motion-vector compute pipeline.
    // Returns true if it is here.
    bool init(const Context &ctx, VkDescriptorSetLayout bindless_layout);
    void shutdown(const Context &ctx);

    [[nodiscard]] bool library_loaded() const noexcept { return lib_loaded_; }
    [[nodiscard]] bool active() const noexcept {
        return lib_loaded_ && mode_ != UpscalerMode::Off && available(mode_) && !create_failed_;
    }
    [[nodiscard]] bool ready() const noexcept { return ffx_ctx_ != nullptr; }
    // whether `m`'s DLLs are here (Off always is); a mode whose context the GPU declines stays listed
    [[nodiscard]] bool available(UpscalerMode m) const noexcept;
    // bit n set: UpscalerMode n available
    [[nodiscard]] std::uint32_t available_mask() const noexcept;
    [[nodiscard]] VkImage mv_image() const noexcept { return mv_image_.image; }
    [[nodiscard]] VkImage reactive_image() const noexcept { return reactive_image_.image; }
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
    bool ensure_context(const Context &ctx, std::uint32_t render_w, std::uint32_t render_h,
                        std::uint32_t display_w, std::uint32_t display_h);

    // Generates un-jittered screen-space motion vectors (VK_FORMAT_R16G16_SFLOAT) from depth + camera delta, and the
    // reactive mask (R8, from the object motion target's .w), leaving `mv_image()` and `reactive_image()` in
    // VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL.
    // `alloc_w`/`alloc_h` specify the ceiling allocation size (0 = use active params.slots[1..2]).
    bool dispatch_motion_vectors(VkCommandBuffer cmd, const Context &ctx, VkDescriptorSet bindless_set,
                                 const MotionVectorParams &params, void *params_cpu_ptr, VkDeviceAddress params_bda,
                                 std::uint32_t alloc_w = 0, std::uint32_t alloc_h = 0);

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
    void destroy_context(); // only while the GPU is idle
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
    Image mv_image_;       // RG16F
    Image reactive_image_; // R8_UNORM, same size, written beside the motion vectors
    VkImageLayout mv_layout_ = VK_IMAGE_LAYOUT_UNDEFINED;

    // Dynamically resolved FFX API entry points (C ABI).
    void *fn_create_ = nullptr;
    void *fn_destroy_ = nullptr;
    void *fn_configure_ = nullptr;
    void *fn_query_ = nullptr;
    void *fn_dispatch_ = nullptr;
    void *fn_linux_error_ = nullptr;
    void *fn_linux_load_upscaler_ = nullptr;
    void *fn_linux_use_upscaler_ = nullptr;

    // Where HelixSR's FSR 4 DLL is (empty: not here); loaded when first chosen.
    std::string hlx_fsr4_dll_;
    bool hlx_fsr4_loaded_ = false;
    bool hlx_fsr4_failed_ = false;

    UpscalerMode mode_ = UpscalerMode::Off;
    UpscalerQuality quality_ = UpscalerQuality::Quality;
    float sharpness_ = 0.2f;

    UpscalerMode ctx_mode_ = UpscalerMode::Off;
    std::uint32_t ctx_max_render_w_ = 0;
    std::uint32_t ctx_max_render_h_ = 0;
    std::uint32_t ctx_max_display_w_ = 0;
    std::uint32_t ctx_max_display_h_ = 0;
    std::string provider_name_;
    std::uint64_t provider_id_ = 0;
    bool create_failed_ = false;
};

} // namespace mhf::psp::vk
