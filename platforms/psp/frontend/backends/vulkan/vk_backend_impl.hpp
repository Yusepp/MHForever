// Internal declaration of the Vulkan backend, shared by vk_backend.cpp and vk_native.cpp.
#pragma once

#include "vk_backend.hpp"
#include "mhf/psp/trace.hpp"
#include "frame_pacer.hpp"
#include "vk_buffers.hpp"
#include "vk_context.hpp"
#include "vk_descriptors.hpp"
#include "vk_interpolate.hpp"
#include "vk_lighting.hpp"
#include "vk_pipelines.hpp"
#include "vk_raytracing.hpp"
#include "vk_shadows.hpp"
#include "vk_swapchain.hpp"
#include "vk_transfer.hpp"
#include "vk_upscaler.hpp"
#include "ge.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <bitset>
#include <cassert>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <future>
#include <mutex>
#include <source_location>
#include <system_error>
#include <thread>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <unordered_map>
#include <vector>

namespace mhf::psp::vkimpl {


using namespace gpu_common;

inline long long render_trace_us(std::chrono::steady_clock::time_point when) {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::microseconds>(when.time_since_epoch()).count());
}

constexpr int kFramesInFlight = 2;
constexpr std::size_t kVertexRingBytes = 16u * 1024u * 1024u;
constexpr std::size_t kParamsRingBytes = 4u * 1024u * 1024u;
constexpr std::size_t kStagingRingBytes = 16u * 1024u * 1024u;
constexpr std::size_t kMaxCachedTextures = 8192u;
constexpr std::size_t kMaxPackCacheEntries = 32768u;
constexpr float kMaxDeformShared = 180.0f;

inline VkBlendFactor psp_blend_factor(std::uint32_t f, bool is_src, std::uint32_t fix, bool &uses_constant) noexcept {
    switch (f) {
    case 0: return is_src ? VK_BLEND_FACTOR_DST_COLOR : VK_BLEND_FACTOR_SRC_COLOR;
    case 1: return is_src ? VK_BLEND_FACTOR_ONE_MINUS_DST_COLOR : VK_BLEND_FACTOR_ONE_MINUS_SRC_COLOR;
    case 2: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 3: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 4: return VK_BLEND_FACTOR_DST_ALPHA;
    case 5: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 6: return VK_BLEND_FACTOR_SRC_ALPHA;
    case 7: return VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    case 8: return VK_BLEND_FACTOR_DST_ALPHA;
    case 9: return VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA;
    case 10:
        if ((fix & 0xFFFFFFu) == 0u) return VK_BLEND_FACTOR_ZERO;
        if ((fix & 0xFFFFFFu) == 0xFFFFFFu) return VK_BLEND_FACTOR_ONE;
        uses_constant = true;
        return VK_BLEND_FACTOR_CONSTANT_COLOR;
    default: return VK_BLEND_FACTOR_ONE;
    }
}

inline bool is_water_overlay_blend(std::uint32_t enabled, std::uint32_t mode, std::uint32_t fixed_b) {
    // GE source alpha, fixed white destination, add.
    return (enabled & 1u) && (mode & 0xFFFu) == 0x0A2u && (fixed_b & 0xFFFFFFu) == 0xFFFFFFu;
}

struct VkImageResource {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    VkFormat format = VK_FORMAT_R8G8B8A8_UNORM;
    VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT;
    VkImageLayout layout = VK_IMAGE_LAYOUT_UNDEFINED;
    std::uint32_t width = 0, height = 0, mip_levels = 1;
    std::uint32_t bindless_slot = 0;

    bool create(const vk::Context &ctx, vk::BindlessDescriptors *desc, std::uint32_t w, std::uint32_t h,
                VkFormat fmt, VkImageUsageFlags usage, VkImageAspectFlags asp, std::uint32_t mips = 1,
                VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT, bool opaque_alpha = false) {
        width = w;
        height = h;
        format = fmt;
        aspect = asp;
        mip_levels = mips;
        layout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkImageCreateInfo ici{};
        ici.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        ici.imageType = VK_IMAGE_TYPE_2D;
        ici.format = fmt;
        ici.extent = {w, h, 1};
        ici.mipLevels = mips;
        ici.arrayLayers = 1;
        ici.samples = samples;
        ici.tiling = VK_IMAGE_TILING_OPTIMAL;
        ici.usage = usage;

        VmaAllocationCreateInfo vaci{};
        vaci.usage = VMA_MEMORY_USAGE_AUTO_PREFER_DEVICE;
        if (vmaCreateImage(ctx.allocator, &ici, &vaci, &image, &alloc, nullptr) != VK_SUCCESS) return false;

        VkImageViewCreateInfo ivci{};
        ivci.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        ivci.image = image;
        ivci.viewType = VK_IMAGE_VIEW_TYPE_2D;
        ivci.format = fmt;
        ivci.subresourceRange = {asp, 0, mips, 0, 1};
        // Sampled as a displayed picture (killcam): the stored alpha holds renderer data, not coverage.
        if (opaque_alpha) ivci.components.a = VK_COMPONENT_SWIZZLE_ONE;
        if (vkCreateImageView(ctx.device, &ivci, nullptr, &view) != VK_SUCCESS) {
            vmaDestroyImage(ctx.allocator, image, alloc);
            image = VK_NULL_HANDLE;
            alloc = VK_NULL_HANDLE;
            return false;
        }
        if (desc && (usage & VK_IMAGE_USAGE_SAMPLED_BIT)) {
            bindless_slot = desc->allocate_texture(ctx, view);
        }
        return true;
    }

    void destroy_immediate(const vk::Context &ctx, vk::BindlessDescriptors *desc) {
        if (desc && bindless_slot != 0) {
            desc->free_texture(bindless_slot, 0);
            bindless_slot = 0;
        }
        if (view != VK_NULL_HANDLE) {
            vkDestroyImageView(ctx.device, view, nullptr);
            view = VK_NULL_HANDLE;
        }
        if (image != VK_NULL_HANDLE) {
            vmaDestroyImage(ctx.allocator, image, alloc);
            image = VK_NULL_HANDLE;
            alloc = VK_NULL_HANDLE;
        }
        layout = VK_IMAGE_LAYOUT_UNDEFINED;
    }
};

struct RetiredImage {
    VkImage image = VK_NULL_HANDLE;
    VmaAllocation alloc = VK_NULL_HANDLE;
    VkImageView view = VK_NULL_HANDLE;
    std::uint64_t retire_value = 0;
};

struct RenderTarget {
    std::uint32_t address = 0;
    std::uint32_t stride = 512;
    std::uint32_t width = 512;
    std::uint32_t height = 272;
    std::uint32_t format = 3;
    std::uint64_t last_draw = 0;
    std::uint64_t content_scene = 0;
    std::uint64_t last_vram_copy = 0;
    VkImageResource color;
    VkImageResource depth;

    [[nodiscard]] std::uint32_t bytes_per_pixel() const noexcept { return format == 3u ? 4u : 2u; }
};

struct CachedTexture {
    VkImageResource image;
    std::uint64_t last_used = 0;
};

struct DrawSetup {
    DrawKey key{};
    std::uint32_t tex_slot = 0;
    vk::PackPbrSlots pbr_slots{};
    float uv_xform[4]{1.0f, 1.0f, 0.0f, 0.0f};
    bool through = false;
    bool linear_override = false;
    bool texture_mips = false;
    float tex_width = 1.0f, tex_height = 1.0f;
    std::uint32_t target = 0;
    bool self_sampled = false;
    bool is_killcam = false;
    std::uint8_t material_id = 0;
    std::uint32_t tex_data_hash = 0;
    std::uint32_t tex_clut_hash = 0;
    bool is_skinned = false;
    bool is_additive_vfx = false;
    bool soft_billboard = false;
};

enum NativeGpuTimestamp : std::uint32_t {
    kGpuFrameBegin, kGpuFrameEnd, kGpuPlacementBegin, kGpuPlacementEnd,
    kGpuShadowBegin, kGpuSceneBegin, kGpuSceneEnd,
    kGpuWaterBegin, kGpuWaterEnd, kGpuSoftDepthBegin, kGpuSoftDepthEnd,
    kGpuPostBegin, kGpuPostEnd, kGpuTimestampCount
};

struct FrameSlice {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkSemaphore image_available = VK_NULL_HANDLE;
    std::uint64_t timeline_value = 0;
    vk::MappedRingBuffer vertices;
    vk::MappedRingBuffer params;
    vk::MappedRingBuffer staging;
    int placement_output = -1;
    bool prepared = false;
    bool recording = false;
    const char *ordered_submit_reason = nullptr;
    bool in_render_pass = false;
    bool pass_msaa = false;
    bool pass_hdr = false;
    std::uint32_t target_addr = UINT32_MAX;

    bool init(const vk::Context &ctx) {
        const VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                               VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, ctx.families.graphics};
        if (vkCreateCommandPool(ctx.device, &pool_info, nullptr, &pool) != VK_SUCCESS) return false;
        const VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                                pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (vkAllocateCommandBuffers(ctx.device, &alloc, &cmd) != VK_SUCCESS) return false;
        const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        if (vkCreateSemaphore(ctx.device, &semaphore, nullptr, &image_available) != VK_SUCCESS) return false;
        return vertices.create(ctx, kVertexRingBytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) &&
               params.create(ctx, kParamsRingBytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) &&
               staging.create(ctx, kStagingRingBytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT);
    }

    VkResult begin(const vk::Context &ctx) {
        const auto result = vkResetCommandPool(ctx.device, pool, 0);
        if (result != VK_SUCCESS) return result;
        vertices.reset();
        params.reset();
        staging.reset();
        placement_output = -1;
        ordered_submit_reason = nullptr;
        in_render_pass = false;
        pass_msaa = false;
        pass_hdr = false;
        target_addr = UINT32_MAX;
        const VkCommandBufferBeginInfo info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                            VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        return vkBeginCommandBuffer(cmd, &info);
    }

    void destroy(const vk::Context &ctx) {
        vertices.destroy(ctx);
        params.destroy(ctx);
        staging.destroy(ctx);
        if (image_available) vkDestroySemaphore(ctx.device, image_available, nullptr);
        if (pool) vkDestroyCommandPool(ctx.device, pool, nullptr);
        *this = {};
    }
};

struct DisplayScratch {
    VkImageResource soft_depth_copy, water_bg_color, water_bg_depth, water_replay_mat;
    VkImageResource msaa_color, msaa_depth, hdr_color, msaa_hdr_color, mat_id, msaa_mat_id;

    auto images() noexcept {
        return std::array{&soft_depth_copy, &water_bg_color, &water_bg_depth, &water_replay_mat,
                          &msaa_color, &msaa_depth, &hdr_color, &msaa_hdr_color, &mat_id, &msaa_mat_id};
    }
};

class VkBackend final : public gpu::Backend {
public:
    VkBackend(SDL_Window *window, int scale, psprecomp::GuestMemory &memory, bool smooth_textures,
              OverlayImage *overlay, int target_fps, LiveSettings *live)
        : window_(window), scale_(std::clamp(scale, 1, 10)), memory_(memory), overlay_(overlay),
          target_fps_(target_fps), live_(live ? live : &own_live_) {
        if (!live) own_live_.smooth_textures = smooth_textures;
    }

    ~VkBackend() override { shutdown(); }

    bool init();

    void triangle(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) override;
    void triangle_unclipped(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) override;
    void triangle_unclipped_skin(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c,
                                 const std::array<const gpu::SkinVertexInput *, 3> &skin) override;
    [[nodiscard]] bool wants_skin_inputs() const override { return native_skin_capture_ && native_camera_capture_; }
    void draw_started(const gpu::DrawInfo &draw) override;
    void sprite(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b) override;
    void block_transfer(std::uint32_t src, std::uint32_t src_stride, std::uint32_t sx, std::uint32_t sy,
                        std::uint32_t dst, std::uint32_t dst_stride, std::uint32_t dx, std::uint32_t dy,
                        std::uint32_t width, std::uint32_t height, std::uint32_t bytes_per_pixel) override;
    void flush() override;
    [[nodiscard]] bool try_yield_vertex_decode() override;
    void begin_list_recording() override;
    void end_list_recording() override;
    void world_list_completed(std::uint64_t source) override { world_list_flip_ = source; }
    void present(std::uint32_t address, std::uint32_t stride, std::uint32_t pixel_format,
                 std::uint64_t guest_flip) override;

    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point> next_wakeup() const override;
    void tick() override;

private:
    void shutdown();
    void retire_image(VkImageResource &res);
    void collect_retired(std::uint64_t completed);
    void trim_game_texture_cache(bool force_test = false);

    void ensure_recording(std::source_location from = std::source_location::current());
    [[nodiscard]] FrameSlice &recording_frame() noexcept {
        return recording_native_ ? native_frames_[native_frame_slot_] : frames_[frame_slot_];
    }
    [[nodiscard]] VkCommandBuffer recording_cmd() const noexcept {
        return recording_native_ ? native_frames_[native_frame_slot_].cmd : frames_[frame_slot_].cmd;
    }
    [[nodiscard]] DisplayScratch &scratch() noexcept {
        return recording_native_ ? native_scratch_ : guest_scratch_;
    }
    [[nodiscard]] const DisplayScratch &scratch() const noexcept {
        return recording_native_ ? native_scratch_ : guest_scratch_;
    }
    [[nodiscard]] vk::LightingPipeline &active_lighting() noexcept {
        return recording_native_ && native_lighting_ ? *native_lighting_ : lighting_;
    }
    [[nodiscard]] const vk::LightingPipeline &active_lighting() const noexcept {
        return recording_native_ && native_lighting_ ? *native_lighting_ : lighting_;
    }
    [[nodiscard]] vk::SunShadowMap &active_sun_shadows() noexcept {
        return recording_native_ && native_shadows_.sun.ready() ? native_shadows_.sun : sun_shadows_;
    }
    [[nodiscard]] vk::RayTracedShadows &active_rt_shadows() noexcept {
        return recording_native_ && native_shadows_.rt.ready() ? native_shadows_.rt : rt_shadows_;
    }
    [[nodiscard]] int active_rt_slot() const noexcept {
        // The isolated native stream uses its command slot, so two native frames never share BVH buffers.
        return recording_native_ && native_shadows_.rt.ready() ? static_cast<int>(native_frame_slot_) : effect_slot_;
    }
    void end_render_pass();
    void begin_target_pass(RenderTarget &rt, bool use_msaa = false, bool use_hdr = false);
    void transition_resource(VkImageResource &res, VkImageLayout new_layout,
                             VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);
    [[nodiscard]] int effective_aa_mode() const noexcept {
        int m = live_->aa_mode.load(std::memory_order_relaxed);
        if (m == LiveSettings::kAaMsaa4x && !ctx_.caps.msaa_4x) m = LiveSettings::kAaFxaa;
        if (preserving_guest_recording_ && m == LiveSettings::kAaTaa) m = LiveSettings::kAaFxaa;
        return std::clamp(m, static_cast<int>(LiveSettings::kAaOff), static_cast<int>(LiveSettings::kAaTaa));
    }
    [[nodiscard]] bool want_enhanced_3d_hdr() const noexcept {
        if (!active_lighting().ready() || !live_->enhanced_lighting.load(std::memory_order_relaxed) ||
            active_lighting().active_is_ice_cave()) return false;
        constexpr std::uint32_t kNonFxaaMask = LiveSettings::kVkEffectComputeMask & ~LiveSettings::kVkEffectFxaa;
        return (live_->vulkan_effects_mask.load(std::memory_order_relaxed) & kNonFxaaMask) != 0u;
    }
    bool ensure_msaa_targets(std::uint32_t pw, std::uint32_t ph, bool need_color = true);
    bool ensure_hdr_targets(std::uint32_t pw, std::uint32_t ph, bool need_msaa);
    static void get_taa_jitter(std::uint64_t idx, float &jx, float &jy) noexcept {
        static constexpr float kHalton23[8][2] = {
            { 0.000000f, -0.166667f},
            {-0.250000f,  0.166667f},
            { 0.250000f, -0.388889f},
            {-0.375000f, -0.055556f},
            { 0.125000f,  0.277778f},
            {-0.125000f, -0.277778f},
            { 0.375000f,  0.055556f},
            {-0.437500f,  0.388889f},
        };
        const std::size_t s = static_cast<std::size_t>(idx & 7u);
        jx = kHalton23[s][0];
        jy = kHalton23[s][1];
    }

    RenderTarget &ensure_target(std::uint32_t address, std::uint32_t stride, std::uint32_t format, std::uint32_t min_h);
    void apply_state(const gpu::Ge &ge);
    void draw_batch();
    void reset_main_raster_state();
    void drain_deferred_displays(std::source_location from = std::source_location::current());
    void trace_stalled_target_use(const char *kind, std::uint32_t source, std::uint32_t destination);
    bool upload_texture_2d(VkImageResource &dst, std::uint32_t w, std::uint32_t h, const void *rgba_pixels);
    void upload_overlay_if_needed();
    void submit_recorded_without_present();
    void maybe_save_vk_snapshot(VkImageResource &src, std::uint32_t vis_w, std::uint32_t vis_h);
    enum class SampleKind : std::uint8_t { Guest, Native, NativeCamera, Interpolated, Repeat, Overlay, Count };
    struct PresentSource {
        SampleKind kind;
        std::uint64_t scene;
        std::uint64_t next_scene = 0;
    };
    static const char *sample_kind_name(SampleKind kind);
    bool show_to_swapchain(std::uint32_t tex_slot, float uv_max_x, float uv_max_y, bool linear_filter,
                           PresentSource source, bool non_blocking, std::optional<float> phase);
    bool submit_swapchain_image(std::uint32_t swap_img_idx, PresentSource source, std::optional<float> phase);
    void present_ready_image(std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool may_queue_native_present_early() const noexcept;
    void present_worker_main(std::stop_token stop);
    void native_render_worker_main(std::stop_token stop);
    [[nodiscard]] bool stage_native_vertices(std::unique_lock<std::mutex> &lock);
    void prepare_native_commands();
    [[nodiscard]] bool native_worker_has_scene() const noexcept;
    [[nodiscard]] bool holds_guest_fallback() const noexcept;
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    display_wakeup(const char **wait_reason = nullptr) const;
    void service_display(bool native_only = false);
    [[nodiscard]] std::pair<int, int> window_size() const noexcept {
        const auto pixels = live_->window_pixels.load(std::memory_order_relaxed);
        return {static_cast<int>(pixels >> 32u), static_cast<int>(pixels & 0xFFFFFFFFu)};
    }
    bool submit_graphics(const VkSubmitInfo2 &info, std::uint64_t signal);
    void fail_graphics(const char *operation, VkResult result);
    void present_ordinary(std::uint32_t slot, float uv_x, float uv_y, bool linear, PresentSource source);
    void apply_live_scale();
    void apply_live_fps();
    struct InterpSnapshot;
    struct PreparedDraw;
    void prepare_interp_draws(const InterpSnapshot &older_scene);
    static void prepare_native_draws(const InterpSnapshot &scene, std::vector<PreparedDraw> &draws,
                                     bool trace = false);
    struct NativeRenderSample {
        interpolation::Matrix camera_delta;
        double visual_time_sec;
        const interpolation::Matrix &inverse_camera;
        const interpolation::Matrix &sampled_view;
        std::uint64_t skin_actor{};
        std::array<float, 3> root_delta{}, eye_root_delta{};
        const RenderActorPose::Bone *skin_pose{};
    };
    bool render_scene_sample(float phase, bool non_blocking, NativeRenderSample *native = nullptr);
    void publish_native_scene(std::uint64_t guest_flip, std::chrono::steady_clock::time_point now);
    bool activate_native_scene();
    void discard_native_scene() noexcept;
    [[nodiscard]] vk::BindlessDescriptors::TextureSlots leased_scene_textures() const noexcept;
    static void trace_native_skin_parity(const InterpSnapshot &scene);
    void trace_native_actor_motion(const NativeRenderSample &sample) const;
    void trace_native_object_motion(const NativeRenderSample &sample) const;
    void render_native_camera(std::chrono::steady_clock::time_point now);
    [[nodiscard]] const char *guest_recording_blocker() const;
    [[nodiscard]] bool captures_scene() const { return pacer_.decoupled() || native_camera_capture_; }
    [[nodiscard]] bool gpu_frame_slot_ready(bool optional = false, int placement_slot = -1) const;
    [[nodiscard]] std::uint64_t guest_slot_signal() const noexcept {
        return std::max(frames_[frame_slot_].timeline_value, shared_effect_slot_until_[effect_slot_]);
    }
    void advance_submission_slots() noexcept {
        if (!preserving_guest_recording_) effect_slot_ = (effect_slot_ + 1) % kFramesInFlight;
        if (!native_split_guest_slot_ || !recording_native_) {
            frame_slot_ = (frame_slot_ + 1) % kFramesInFlight;
            // A mid-frame submit (native worker) moves the guest to the other slot, whose rings reset on reuse.
            main_water_params_addr_ = 0u;
        }
    }
    [[nodiscard]] std::uint64_t native_frame_signal() const noexcept {
        return std::max(native_frames_[0].timeline_value, native_frames_[1].timeline_value);
    }
    [[nodiscard]] bool raw_slot_ready(int slot) const;
    [[nodiscard]] int pick_ready_raw_slot(int exclude_a, int exclude_b) const;
    void apply_post_3d(RenderTarget &rt, const vk::LightingFrameInput &in,
                       const float *taa_prev_from_curr = nullptr, bool taa_valid_reproj = false,
                       bool taa_reset = false, const float *curr_jitter_uv = nullptr,
                       bool use_hdr = false,
                       const vk::ViewPointLight *view_lights = nullptr, std::uint32_t view_light_count = 0,
                       const interpolation::Matrix *view_mat = nullptr, bool force_skip_aa = false,
                       vk::LightingGpuTiming lighting_timing = {});
    bool run_fsr_upscale_pass(RenderTarget &rt, std::uint32_t render_w, std::uint32_t render_h,
                              std::uint32_t disp_w, std::uint32_t disp_h, float scene_phase,
                              float jx, float jy, bool reset_history);
    struct ActorShadowRange {
        std::uint64_t actor;
        std::size_t begin, end;
        std::uint32_t draw;
        std::uint32_t raw_start;
    };
    void render_sun_shadow_pass(const interpolation::Matrix &view_mat, const vk::LightingFrameInput &light_in,
                                const std::vector<vk::ShadowVertex> &verts,
                                const std::vector<vk::ShadowBatch> &batches,
                                std::span<const ActorShadowRange> actor_ranges = {},
                                const NativeRenderSample *native = nullptr,
                                std::span<const std::uint32_t> skin_draw_offsets = {},
                                std::span<const vk::SampledSkinVertex> sampled_skin = {});
    std::uint32_t build_view_lights(const interpolation::Matrix &view_mat,
                                    const std::vector<SemanticPointLight> &vfx_lights,
                                    std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> &out_lights,
                                    const SemanticSceneFrame *scene_lights = nullptr) const;
    void snapshot_soft_depth(RenderTarget &rt);
    bool snapshot_water_bg(RenderTarget &rt, bool use_hdr);
    [[nodiscard]] bool want_vk_effect(std::uint32_t bit) const noexcept {
        return live_->enhanced_lighting.load(std::memory_order_relaxed) &&
               !active_lighting().active_is_ice_cave() &&
               (live_->vulkan_effects_mask.load(std::memory_order_relaxed) & bit) != 0u;
    }
    void apply_draw_fx_bits(vk::DrawParams &dp, bool is_soft_particle, bool is_killcam,
                            std::uint32_t blend_mode) const noexcept {
        if (is_killcam && want_vk_effect(LiveSettings::kVkEffectKillcamDof)) {
            dp.tex_func_bits |= 1024u;
        }
        if (is_soft_particle && scratch().soft_depth_copy.bindless_slot != 0) {
            const bool is_additive_one =
                ((blend_mode & 0xFu) == 10u && ((blend_mode >> 4u) & 0xFu) == 10u && ((blend_mode >> 8u) & 0xFu) == 0u);
            dp.tex_func_bits |= (scratch().soft_depth_copy.bindless_slot << 12u) | (is_additive_one ? 512u : 0u);
            dp.zmax_pad[1] = 0.0014f;
        }
    }
    struct PassStateCache {
        VkPipeline pipe = VK_NULL_HANDLE;
        bool has_scissor = false;
        VkRect2D scissor{};
        bool has_depth = false;
        VkBool32 depth_test = VK_FALSE;
        VkBool32 depth_write = VK_FALSE;
        VkCompareOp depth_op = VK_COMPARE_OP_ALWAYS;
        bool has_blend_const = false;
        float blend_const[4]{};
        bool has_eds3 = false;
        bool eds3_mrt = false;
        VkBool32 blend_en = VK_FALSE;
        VkColorBlendEquationEXT blend_eq{};
        VkColorComponentFlags write_mask = 0;
        VkColorComponentFlags mat_write_mask = 0;
        bool has_native_sun_dir = false;
        std::array<float, 4> native_sun_dir{};
        void reset() noexcept { *this = PassStateCache{}; }
    };
    PassStateCache main_pass_state_{};

    [[nodiscard]] bool bind_ge_draw_state(VkCommandBuffer cmd, const DrawSetup &setup, std::uint32_t rt_w,
                                          std::uint32_t rt_h, bool is_soft_particle, bool msaa_4x, bool hdr_3d,
                                          float jitter_ndc_x, float jitter_ndc_y, float mip_lod_bias,
                                          VkDeviceAddress &out_params_addr, PassStateCache &cache,
                                          VkDeviceAddress water_params_addr = 0, bool reflection_replay = false);
    void reset_interp_state() noexcept {
        interp_active_ = false;
        interp_can_blend_ = false;
        have_newer_snap_ = false;
        pending_present_.reset();
        pacer_.reset();
        cur_snap_.clear();
        blend_older_.clear();
        blend_newer_.clear();
        cur_raw_batch_start_ = 0;
        raw_old_slot_ = -1;
        raw_new_slot_ = -1;
        discard_native_scene();
    }
    void read_back();
    void capture_clean_3d_snapshot(RenderTarget &rt);
    void copy_shown_to_vram(RenderTarget *shown);
    void copy_target_to_ram(RenderTarget &from, std::uint32_t src, std::uint32_t sx, std::uint32_t sy,
                            std::uint32_t dst, std::uint32_t dst_stride, std::uint32_t dx, std::uint32_t dy,
                            std::uint32_t width, std::uint32_t height);
    [[nodiscard]] std::uint32_t match_killcam_hires(std::uint32_t tex_addr, std::uint32_t tex_stride,
                                                    std::uint32_t tex_w, std::uint32_t tex_h, std::uint32_t tex_fmt,
                                                    bool swizzled, const std::uint32_t *rgba_pixels,
                                                    std::uint32_t &out_ox, std::uint32_t &out_oy) noexcept;

    struct RecordedBatch {
        DrawSetup setup{};
        std::uint32_t v_offset = 0;
        std::uint32_t v_count = 0;
        bool use_gpu_raw = false;
    };
    struct DeferredDisplay {
        std::uint32_t target{};
        std::uint64_t frame{};
        std::vector<RecordedBatch> batches;
        std::vector<GpuVertex> vertices;
        interpolation::Matrix view{};
        vk::LightingFrameInput light{};
        std::vector<SemanticPointLight> lights;
        std::vector<vk::ShadowVertex> shadow_verts;
        std::vector<vk::ShadowBatch> shadow_batches;
        std::vector<vk::RtVertex> rt_static_verts, rt_dyn_verts;
        std::vector<vk::RtStaticBatch> rt_static_batches;
        float visual_time{};
        vk::BindlessDescriptors::TextureSlots texture_slots{};
        bool has_view{};
        bool replaces_target{};
        bool native_trial{};
    };
    void replay_deferred_display(DeferredDisplay &display, bool complete);
    bool capture_deferred_batch(const RenderTarget &target, bool clear);
    void present_deferred_display();
    struct InterpSnapshot {
        struct SkinTriangle {
            std::size_t raw_start;
            std::array<gpu::SkinVertexInput, 3> vertices;
        };
        std::uint64_t scene{};
        std::uint32_t shown_addr = 0;
        std::uint32_t width = 512, height = 272;
        bool unblendable = false;
        std::vector<interpolation::DrawSummary> summaries;
        std::vector<std::array<float, 8>> viewports;
        std::vector<std::uint32_t> draw_raw_start;
        std::vector<std::uint32_t> draw_raw_count;
        std::vector<std::uint8_t> draw_rt_flags; // bit0 = rt_caster, bit1 = dynamic (skinned or non-identity world)
        std::vector<vk::RawGpuVertex> raw_verts;
        std::vector<SkinTriangle> skin_triangles;
        std::array<gpu::Matrix43, 256> skin_palette;
        std::bitset<256> skin_palette_nodes;
        std::uint64_t skin_palette_actor{};
        bool skin_palette_conflict{};
        std::vector<GpuVertex> flat_verts;
        std::vector<RecordedBatch> batches;
        vk::BindlessDescriptors::TextureSlots texture_slots{};
        std::vector<vk::ShadowVertex> shadow_verts;
        std::vector<vk::ShadowBatch> shadow_batches;
        std::vector<ActorShadowRange> actor_shadow_ranges;
        std::vector<vk::RtVertex> rt_static_verts;
        std::vector<vk::RtStaticBatch> rt_static_batches;
        std::vector<vk::RtVertex> rt_dyn_verts;
        interpolation::Matrix view_mat{interpolation::identity()};
        bool has_view_mat = false;
        vk::LightingFrameInput light_in{};
        int lighting_zone = -1;
        SemanticSceneFrame scene_lights{};
        std::vector<SemanticPointLight> vfx_lights;
        void clear() noexcept {
            scene = 0;
            shown_addr = 0;
            width = 512;
            height = 272;
            unblendable = false;
            summaries.clear();
            viewports.clear();
            draw_raw_start.clear();
            draw_raw_count.clear();
            draw_rt_flags.clear();
            raw_verts.clear();
            skin_triangles.clear();
            skin_palette_nodes.reset();
            skin_palette_actor = 0;
            skin_palette_conflict = false;
            flat_verts.clear();
            batches.clear();
            texture_slots.reset();
            shadow_verts.clear();
            shadow_batches.clear();
            actor_shadow_ranges.clear();
            rt_static_verts.clear();
            rt_static_batches.clear();
            rt_dyn_verts.clear();
            view_mat = interpolation::identity();
            has_view_mat = false;
            light_in = vk::LightingFrameInput{};
            lighting_zone = -1;
            scene_lights.light_count = 0u;
            vfx_lights.clear();
        }
    };
    struct SnapRawBuf {
        VkBuffer buf = VK_NULL_HANDLE;
        VmaAllocation alloc = VK_NULL_HANDLE;
        VkDeviceAddress addr = 0;
        void *mapped = nullptr;
        std::size_t cap = 0;
        std::uint64_t last_gpu_timeline = 0;
    };
    bool prepare_snap_raw(SnapRawBuf &dst, std::size_t bytes, bool non_blocking);
    bool upload_snap_raw(SnapRawBuf &dst, const std::vector<vk::RawGpuVertex> &verts, bool non_blocking = false);

    SDL_Window *window_ = nullptr;
    int scale_ = 4;
    psprecomp::GuestMemory &memory_;
    OverlayImage *overlay_ = nullptr;
    int target_fps_ = 30;
    FramePacer pacer_{30};
    struct PendingPresent { std::uint32_t slot; float uv_x, uv_y; bool linear; PresentSource source; };
    std::optional<PendingPresent> pending_present_;
    struct NativeFrameTiming {
        std::uint64_t present_id = 0;
        std::int64_t start_ns = 0, predicted_ns = 0, sample_ns = 0;
    };
    struct SubmittedImage {
        std::uint32_t image;
        std::uint64_t timeline, scene, tick;
        std::chrono::steady_clock::time_point submitted_at;
        std::optional<float> phase;
        PresentSource source;
        std::uint64_t sequence;
        std::int64_t gpu_ready_us = 0;
        std::int64_t present_job_us = 0;
        bool early_present = false;
        bool ready = false;
        bool queued_to_worker = false;
        NativeFrameTiming native_timing{};   // render start, predicted display and content time (native frames)
    };
    std::optional<SubmittedImage> submitted_image_;
    struct PresentJob {
        VkSwapchainKHR swapchain;
        VkSemaphore render_finished;
        std::uint32_t image;
        std::uint64_t id;
        vk::Swapchain::Timing timing;
    };
    // A completed VK_EXT_present_timing report: when an earlier present reached the display.
    struct ScanoutReport {
        std::uint64_t id;
        std::uint64_t time_ns;          // in the swapchain's timing domain (CLOCK_MONOTONIC when available)
        VkPresentStageFlagsEXT stage;   // the latest stage reported for it
    };
    struct PresentCompletion {
        VkResult result;
        std::chrono::steady_clock::time_point returned_at;
        std::chrono::microseconds call_time;
        std::chrono::microseconds queue_wait;
        std::array<ScanoutReport, 8> scanouts{};
        std::uint32_t scanout_count = 0;
    };
    PresentCompletion queue_present(const PresentJob &job);
    void read_scanout_reports(const PresentJob &job, PresentCompletion &completion);
    // Display-time sampling (Phase B2): each native frame is sampled for the refresh it is predicted to
    // reach, learned from present-timing reports (real display stages only). Opt-in with
    // MHF_NATIVE_DISPLAY_SAMPLING=1: without paced delivery the target refresh is not predictable yet.
    bool native_display_sampling_ = false;
    NativeFrameTiming native_frame_timing_{};             // the native frame awaiting presentation
    std::array<NativeFrameTiming, 16> native_timing_ring_{}; // presented, awaiting a display report
    unsigned native_timing_next_ = 0;
    std::int64_t native_vblank_ns_ = 0;           // steady-clock time of the latest display report
    std::int64_t native_display_latency_ns_ = 0;  // EMA of render start -> display
    std::int64_t native_refresh_ns_ = 0;          // driver refresh, or the shortest recent scanout interval
    std::int64_t native_refresh_probe_ns_ = 0;    // shortest interval in the current window of reports
    unsigned native_refresh_samples_ = 0;
    std::vector<std::int32_t> pace_predict_err_us_, pace_content_us_;
    static std::int64_t steady_ns(std::chrono::steady_clock::time_point t) noexcept {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    }
    // The first refresh at or after now + the learned latency, or 0 without display feedback.
    [[nodiscard]] std::int64_t predict_native_display(std::chrono::steady_clock::time_point now) const noexcept {
        const auto refresh = native_refresh_ns_;
        if (!native_display_sampling_ || !native_vblank_ns_ || !native_display_latency_ns_ || refresh <= 0) return 0;
        const auto ready = steady_ns(now) + native_display_latency_ns_;
        const auto ahead = ready - native_vblank_ns_;
        const auto refreshes = ahead <= 0 ? 0 : (ahead + refresh - 1) / refresh;
        return native_vblank_ns_ + refreshes * refresh;
    }
    void record_native_display(const ScanoutReport &report, std::int64_t shown_ns) {
        for (auto &frame : native_timing_ring_) {
            if (frame.present_id != report.id) continue;
            const auto latency = shown_ns - frame.start_ns;
            if (latency > 0 && latency < 60'000'000)
                native_display_latency_ns_ = native_display_latency_ns_ ? (native_display_latency_ns_ * 7 + latency) / 8
                                                                        : latency;
            if (pace_trace_) {
                if (frame.predicted_ns)
                    pace_predict_err_us_.push_back(static_cast<std::int32_t>((shown_ns - frame.predicted_ns) / 1000));
                pace_content_us_.push_back(static_cast<std::int32_t>((shown_ns - frame.sample_ns) / 1000));
            }
            frame.present_id = 0;
            return;
        }
    }
    // Scanout intervals feed the pace summary; MHF_PACE_TRACE=2 also logs each report.
    void record_scanouts(const PresentCompletion &completion) {
        for (std::uint32_t i = 0; i < std::min<std::uint32_t>(completion.scanout_count, completion.scanouts.size()); ++i) {
            const auto &report = completion.scanouts[i];
            if (report.time_ns == 0u) continue;
            const auto shown_ns = static_cast<std::int64_t>(report.time_ns) - swapchain_.timing.steady_offset_ns;
            // Only real display stages can drive display-time sampling; REQUEST_DEQUEUED is a hand-off time.
            constexpr VkPresentStageFlagsEXT kDisplayStages = VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_OUT_BIT_EXT |
                                                              VK_PRESENT_STAGE_IMAGE_FIRST_PIXEL_VISIBLE_BIT_EXT;
            if ((report.stage & kDisplayStages) != 0u) {
                if (swapchain_.timing.refresh_ns) {
                    native_refresh_ns_ = static_cast<std::int64_t>(swapchain_.timing.refresh_ns);
                } else if (native_vblank_ns_ && shown_ns > native_vblank_ns_) {
                    const auto interval = shown_ns - native_vblank_ns_;
                    if (interval > 3'000'000 && (!native_refresh_probe_ns_ || interval < native_refresh_probe_ns_))
                        native_refresh_probe_ns_ = interval;
                    if (++native_refresh_samples_ >= 120u) {
                        native_refresh_ns_ = native_refresh_probe_ns_;
                        native_refresh_probe_ns_ = 0;
                        native_refresh_samples_ = 0;
                    }
                }
                native_vblank_ns_ = shown_ns;
                record_native_display(report, shown_ns);
            }
            if (pace_trace_ && pace_last_scanout_ns_ != 0u && report.time_ns > pace_last_scanout_ns_)
                pace_scanout_gaps_us_.push_back(static_cast<std::uint32_t>(
                    std::min<std::uint64_t>((report.time_ns - pace_last_scanout_ns_) / 1000u, UINT32_MAX)));
            pace_last_scanout_ns_ = report.time_ns;
            if (frame_trace_)
                std::fprintf(stderr, "[vk][scanout] present_id=%llu stage=0x%x time_ns=%llu\n",
                             static_cast<unsigned long long>(report.id), report.stage,
                             static_cast<unsigned long long>(report.time_ns));
        }
    }
    mutable std::mutex present_worker_mutex_;
    std::condition_variable_any present_worker_wake_;
    std::optional<PresentJob> present_job_;
    std::optional<PresentCompletion> present_completion_;
    std::jthread present_worker_;
    mutable std::mutex render_access_mutex_;
    std::condition_variable_any native_render_wake_;
    std::condition_variable native_ge_handoff_done_;
    std::optional<std::chrono::steady_clock::time_point> native_ge_yield_due_;
    bool native_ge_handoff_{};
    std::atomic<bool> ge_waiting_for_render_{false};
    std::uint64_t display_work_generation_{};
    bool recording_on_native_worker_{};
    bool native_early_present_ = true;
    bool native_lock_trace_{};
    bool native_ge_decode_yield_ = true;
    bool native_ge_idle_yield_{};
    bool native_split_guest_slot_{};
    bool native_keep_guest_recording_{};
    bool preserving_guest_recording_{};
    std::uint64_t guest_recording_trace_scene_{};
    bool native_stage_ahead_ = true;
    std::array<std::uint64_t, 2> placement_output_until_{};
    bool ge_lock_is_flip_{};
    std::chrono::steady_clock::time_point ge_lock_requested_{};
    std::chrono::steady_clock::time_point ge_lock_acquired_{};
    bool native_pass_timing_{};
    bool native_lighting_timing_{};
    [[nodiscard]] std::uint32_t native_gpu_query_count() const noexcept {
        if (native_lighting_timing_) return kGpuTimestampCount + vk::LightingGpuTiming::query_count;
        return native_pass_timing_ ? kGpuTimestampCount : 2u;
    }
    VkQueryPool native_gpu_queries_ = VK_NULL_HANDLE;
    std::uint64_t native_gpu_mask_{};
    double native_gpu_ns_per_tick_{};
    std::uint64_t native_gpu_sample_seq_{};
    std::jthread native_render_worker_;
    std::chrono::microseconds render_lead_{3000};
    std::array<std::chrono::microseconds, 2> native_queue_delay_{};
    std::uint64_t last_native_queued_scene_{};
    std::chrono::steady_clock::time_point present_retry_{};
    bool graphics_failed_ = false;
    std::uint64_t optional_submission_{};
    std::uint32_t quest_presents_{};
    int test_gpu_stall_ms_{};
    VkSemaphore test_gpu_gate_{VK_NULL_HANDLE};
    std::thread test_gpu_release_;
    std::chrono::steady_clock::time_point stall_trace_until_{};
    std::uint32_t stall_batch_list_{};
    std::uint32_t stall_batch_command_{};
    std::uint32_t stall_trace_target_{UINT32_MAX};
    unsigned stall_trace_uses_{};
    bool defer_busy_display_{};
    bool native_defer_guest_post_{};
    bool replaying_display_{};
    std::uint64_t replaying_scene_{};
    bool main_display_replayed_{};
    std::optional<DeferredDisplay> deferred_display_;
    std::deque<DeferredDisplay> ready_displays_;
    int test_render_stall_ms_ = 0;
    bool pace_trace_ = false;
    bool frame_trace_ = false; // MHF_PACE_TRACE=2 adds per-frame lines
    // Per-second pace summary: present intervals, last native area and native fallback reasons.
    std::vector<std::uint32_t> pace_gaps_us_;
    std::vector<std::uint32_t> pace_scanout_gaps_us_;
    std::uint64_t pace_last_scanout_ns_ = 0;
    unsigned pace_unlit_guest_ = 0;
    mutable unsigned pace_wait_shared_ = 0, pace_wait_native_ = 0, pace_wait_other_ = 0;
    // GPU time of guest command buffers (pace summary): two timestamps per guest frame slot.
    VkQueryPool guest_gpu_queries_ = VK_NULL_HANDLE;
    std::array<bool, 2> guest_query_open_{}, guest_query_done_{};
    double guest_gpu_ms_ = 0.0;
    float guest_gpu_ns_per_tick_ = 1.0f;
    void end_guest_gpu_timing() {
        if (!guest_gpu_queries_ || recording_native_ || !guest_query_open_[frame_slot_ & 1]) return;
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, guest_gpu_queries_,
                             static_cast<std::uint32_t>(frame_slot_ & 1) * 2u + 1u);
        guest_query_open_[frame_slot_ & 1] = false;
        guest_query_done_[frame_slot_ & 1] = true;
    }
    std::chrono::steady_clock::time_point pace_last_present_{};
    unsigned pace_area_ = 0;
    std::array<std::pair<const char *, unsigned>, 8> pace_fallbacks_{};
    void count_pace_fallback(const char *reason) noexcept {
        for (auto &[name, count] : pace_fallbacks_) {
            if (name == reason || !name) {
                name = reason;
                ++count;
                return;
            }
        }
    }
    std::chrono::steady_clock::time_point last_present_wall_{};
    std::chrono::steady_clock::time_point pace_window_start_{};
    std::uint64_t pace_sim_ticks_ = 0;
    std::uint64_t pace_presents_ = 0;
    std::uint64_t pace_stall_skips_ = 0;
    std::uint64_t pace_multi_tick_count_ = 0;
    std::uint64_t pace_tagged_draws_ = 0;
    std::uint64_t submit_sequence_ = 0;
    std::array<unsigned, static_cast<std::size_t>(SampleKind::Count)> pace_samples_{};
    unsigned pace_acquire_retries_{}, pace_present_retries_{}, pace_unblendable_{};
    unsigned pace_interp_rendered_{};
    std::size_t pace_raw_bytes_{}, pace_flat_bytes_{}, pace_deferred_bytes_{};
    std::uint64_t last_shown_scene_{}, last_interp_scene_{};
    struct NativeCameraWindow {
        RenderCameraInput previous, current;
        RenderActorRoot previous_root, current_root;
        interpolation::Matrix inverse_current;
        std::chrono::steady_clock::time_point start, end, expires;
        float last_phase = -1.0f;
        std::size_t root_draws = 0;
        std::array<std::uint8_t, 256> pose_nodes{};
        unsigned pose_node_count = 0;
        bool actor_coverage = false;
        bool shadow_coverage = false;
        bool stationary = false;
        bool endpoint_only = false;
    };
    struct NativeScenePublication {
        NativeCameraWindow window;
        std::chrono::steady_clock::time_point published_at;
        std::uint64_t guest_flip;
        bool used_active_handoff = false;
    };
    void check_native_actor_coverage(NativeCameraWindow &window, const InterpSnapshot &scene, bool trace);
    // Pairs the scene's draws with the active (previous) scene's; returns the paired scene or 0.
    std::uint64_t pair_native_draws(const InterpSnapshot &scene, const NativeCameraWindow &window);
    struct NativePoseEndpoint {
        NativePoseEndpoint(const NativeCameraWindow &window, const InterpSnapshot &scene);
        void sample();
        void apply(NativeCameraWindow &window, const InterpSnapshot &scene, bool trace) const;

        std::shared_ptr<const RenderActorPose> pose;
        std::bitset<256> palette_nodes;
        std::array<std::uint8_t, 256> nodes;
        std::array<RenderActorPose::Bone, 256> matrices;
        unsigned count = 0;
        bool sampled = false;
    };
    // In native mode blend_newer_ is the one pending scene. Frame generation owns
    // that storage in its mode. blend_older_ stays paired with the active camera.
    std::optional<NativeScenePublication> native_scene_pending_;
    std::optional<NativeCameraWindow> native_camera_window_;
    vk::BindlessDescriptors::TextureSlots submitted_native_textures_{};
    std::uint64_t native_texture_timeline_{};
    bool native_admission_trace_{};
    bool native_draw_cpu_trace_{};
    // Last observed readiness for the pending scene and its required signal.
    mutable std::uint64_t admission_trace_scene_{}, admission_trace_signal_{};
    mutable bool admission_trace_ready_{};
    bool native_camera_probe_ = true, native_camera_capture_{}, native_retain_scene_{}, native_root_motion_{};
    bool native_skin_capture_{};
    bool native_actor_motion_trace_{};
    std::chrono::microseconds native_test_period_{};
    std::chrono::steady_clock::time_point native_test_deadline_{};
    std::uint64_t world_list_flip_{};
    float active_visual_time_sec_ = 0.0f;
    std::uint64_t active_render_seq_ = 0;
    bool active_native_sample_ = false;
    LiveSettings own_live_;
    LiveSettings *live_ = nullptr;

    vk::Context ctx_;
    vk::Swapchain swapchain_;
    vk::BindlessDescriptors descriptors_;
    vk::Pipelines pipelines_;
    vk::PackStreamer pack_streamer_;
    vk::LightingPipeline lighting_;
    std::unique_ptr<vk::LightingPipeline> native_lighting_;
    std::uint16_t native_lighting_area_{};
    vk::SunShadowMap sun_shadows_;
    vk::RayTracedShadows rt_shadows_;
    struct {
        vk::SunShadowMap sun;
        vk::RayTracedShadows rt;
        std::uint64_t sun_scene{}, rt_scene{};
        std::uint16_t area{};
    } native_shadows_;
    vk::GpuInterpolator interpolator_;
    vk::VkUpscaler upscaler_;
    VkImageResource fsr_out_color_;
    VkImageResource fsr_out_depth_;
    std::uint32_t fsr_jitter_idx_ = 0;
    float active_jitter_ndc_[2]{0.0f, 0.0f};
    float active_lod_bias_ = 0.0f;
    float fsr_prev_phase_ = 0.0f;
    bool fsr_need_reset_ = true;
    std::vector<vk::ShadowVertex> cur_shadow_verts_;
    std::vector<vk::ShadowBatch> cur_shadow_batches_;
    std::vector<vk::RtVertex> cur_rt_static_verts_;
    std::vector<vk::RtStaticBatch> cur_rt_static_batches_;
    std::vector<vk::RtVertex> cur_rt_dyn_verts_;
    struct DynRtXform {
        std::uint32_t draw_idx = 0u;
        interpolation::Matrix mv_old{interpolation::identity()};
        interpolation::Matrix mv_new{interpolation::identity()};
        bool has_new = false;
    };
    std::vector<vk::RtVertex> interp_rt_dyn_verts_;
    std::vector<vk::SampledSkinVertex> sampled_skin_cpu_;
    std::vector<std::uint32_t> skin_draw_offsets_;
    std::vector<DynRtXform> interp_dyn_xforms_;
    std::uint32_t cur_shadow_batch_start_ = 0u;
    std::uint32_t cur_rt_static_batch_start_ = 0u;
    bool setup_is_shadow_caster_ = false;
    bool setup_is_rt_caster_ = false;
    bool setup_rt_world_identity_ = false;

    VkImageResource blur_a_;
    VkImageResource blur_b_;
    std::uint32_t blur_src_slot_ = 0;

    void build_menu_blur(std::uint32_t src_slot, float uv_max_x, float uv_max_y);

    std::array<FrameSlice, kFramesInFlight> frames_{};
    std::array<std::uint64_t, kFramesInFlight> shared_effect_slot_until_{};
    int frame_slot_ = 0;
    int effect_slot_ = 0;
    std::array<FrameSlice, 2> native_frames_{};
    unsigned native_frame_slot_ = 0;
    bool recording_native_ = false;
    std::uint64_t frame_number_ = 1;
    float active_anim_phase_ = 0.0f;
    bool swapchain_dirty_ = false;

    std::unordered_map<std::uint32_t, RenderTarget> targets_;
    std::unordered_map<std::uint64_t, CachedTexture> textures_;
    std::size_t game_texture_cache_limit_{kMaxCachedTextures};
    bool test_texture_trim_pending_ = false;
    bool test_pack_trim_pending_ = false;
    struct FrameTexBinding {
        std::uint32_t tex_slot = 0;
        vk::PackPbrSlots pbr_slots{};
        bool texture_mips = false;
        bool linear_override = false;
        bool is_killcam = false;
        std::uint8_t material_id = 0;
        std::uint32_t tex_data_hash = 0;
        std::uint32_t tex_clut_hash = 0;
        float uv_xform[4]{1.0f, 1.0f, 0.0f, 0.0f};
    };
    struct PackCacheEntry {
        std::uint32_t slot = 0;
        vk::PackPbrSlots pbr_slots{};
        bool has_mips = false;
        bool linear_override = false;
        bool pending = false;
        std::uint64_t last_try_frame = 0;
    };
    // Per-frame fast texture-parameter cache (eliminates redundant full-texture hashing when many monsters
    // share textures across hundreds of skinned draw calls) + persistent pack-lookup cache keyed by content hash.
    std::unordered_map<std::uint64_t, FrameTexBinding> frame_tex_cache_;
    std::unordered_map<std::uint64_t, PackCacheEntry> pack_cache_;
    std::deque<RetiredImage> retired_images_;

    VkImageResource cpu_display_tex_;
    VkImageResource copy_tex_;
    DisplayScratch guest_scratch_, native_scratch_;
    bool main_has_water_ = false;
    // Forensic water draw-call tracer (gated strictly on MHF_VK_TRACE_WATER=1; 0 overhead when off).
    struct WaterTraceState {
        bool enabled = false;
        bool active_frame = false;
        int last_zone = -2;
        unsigned game_area = 0;
        bool highlight_cave_layer = false;
        int stable_frames = 0;
        int frames_left = 0;
        std::uint32_t batch_idx = 0;
        float wmin[3]{1e20f, 1e20f, 1e20f};
        float wmax[3]{-1e20f, -1e20f, -1e20f};
        float umin = 1e20f, umax = -1e20f, vmin = 1e20f, vmax = -1e20f;
        std::uint32_t amin = 255u, amax = 0u;
        std::uint32_t wcnt = 0u;
        void reset_batch() noexcept {
            wmin[0] = wmin[1] = wmin[2] = 1e20f;
            wmax[0] = wmax[1] = wmax[2] = -1e20f;
            umin = vmin = 1e20f;
            umax = vmax = -1e20f;
            amin = 255u;
            amax = 0u;
            wcnt = 0u;
        }
    } wtrace_{};
    VkImageResource overlay_tex_;
    bool main_depth_snapped_ = false;
    bool main_water_snapped_ = false;
    VkDeviceAddress main_water_params_addr_ = 0;
    bool main_msaa_started_ = false;
    bool main_hdr_started_ = false;
    std::uint32_t main_backdrop_target_ = UINT32_MAX;
    bool main_3d_finished_ = false;
    std::uint64_t taa_sample_idx_ = 0;
    float taa_prev_phase_ = 0.0f;
    bool taa_have_prev_ = false;
    float taa_prev_jitter_uv_[2]{0.0f, 0.0f};
    float main_taa_jitter_uv_[2]{0.0f, 0.0f};
    float main_taa_jitter_ndc_[2]{0.0f, 0.0f};
    bool main_taa_jitter_set_ = false;
    int last_aa_mode_ = -1;
    std::uint64_t overlay_gen_ = 0;
    std::uint64_t overlay_shown_at_ms_ = 0;
    bool overlay_visible_ = false;
    bool overlay_continuous_ = false;
    float overlay_aspect_ = 0.0f;
    std::chrono::steady_clock::time_point last_menu_draw_{};

    // Quest HUD detection + HUD sizing + widescreen 2D aspect preservation (drives Better Sharpness,
    // Gathering Assistance, Hunting Horn Songs, and pixel-aligned Key Quest Markers).
    std::uint32_t cur_layer_ = gpu::DrawInfo::kNoLayer;
    std::uint32_t hud_layer_ = gpu::DrawInfo::kNoLayer;
    bool quest_hud_this_flip_ = false;
    std::array<std::uint32_t, 2> shown_addrs_{UINT32_MAX, UINT32_MAX};
    float frame_stretch_ = 1.0f;

    [[nodiscard]] bool is_shown_target(std::uint32_t addr) const noexcept {
        if (shown_addrs_[0] == UINT32_MAX) return true;
        return addr == shown_addrs_[0] || addr == shown_addrs_[1];
    }

    // Clean HUD-free internal-res killcam capture + async VRAM readback (fixes black quest-end killcam and
    // upgrades it to full internal resolution without HUD baked in, supporting both full-frame and tiled/striped draws).
    static constexpr std::size_t kKillcamSlots = 4;
    struct KillcamSlot {
        VkImageResource image;
        std::vector<std::uint32_t> thumb; // 480x272 RGBA8 reference for full-frame or sub-tile matching
        bool valid = false;
        std::uint64_t frame = 0;
    };
    struct PendingVramReadback {
        bool active = false;
        std::uint64_t timeline_value = 0;
        std::uint32_t address = 0;
        std::uint32_t stride = 512;
        std::uint32_t format = 3;
        std::uint32_t width = 480;
        std::uint32_t height = 272;
        bool has_killcam_hires = false;
    };
    VkImageResource killcam_clean_;
    VkImageResource killcam_staging_;
    std::uint32_t killcam_clean_target_ = UINT32_MAX;
    bool killcam_clean_valid_ = false;
    KillcamSlot killcam_pinned_{};
    std::array<KillcamSlot, kKillcamSlots> killcam_slots_{};
    std::size_t killcam_next_slot_ = 0;
    std::uint32_t killcam_ram_addr_ = 0;
    std::uint32_t killcam_ram_bpp_ = 4;
    std::uint32_t killcam_ram_stride_ = 512;
    std::uint64_t killcam_ram_verified_frame_ = 0;
    bool frame_had_3d_ = false;
    bool captured_clean_3d_ = false;
    bool lit_3d_this_frame_ = false;
    bool guest_unlit_ = false;          // this guest frame skipped lighting because native display replaces it
    std::uint64_t killcam_native_scene_ = 0; // scene of the last native killcam snapshot
    bool killcam_clean_native_ = false;      // killcam_clean_ came from a native frame
    bool native_guest_lighting_ = false; // MHF_NATIVE_GUEST_LIGHTING=1: light guest frames anyway (A/B)
    bool native_last_publish_ok_ = false; // the latest guest scene was admitted for native display
    // Guest frames that native rendering will replace: the previous scene was admitted, this one has no
    // framebuffer feedback (killcam, self-sampling) and no host overlay covers it, so it will not be shown.
    [[nodiscard]] bool native_presents_guest_scenes() const noexcept {
        return !native_guest_lighting_ && native_camera_capture_ && native_last_publish_ok_ &&
               !cur_snap_.unblendable && !(overlay_visible_ && overlay_continuous_) && native_camera_window_.has_value() &&
               std::chrono::steady_clock::now() < native_camera_window_->expires;
    }
    vk::LightingFrameInput cur_light_in_{};
    vk::LightingFrameInput last_light_in_{};
    interpolation::Matrix cur_view_mat_{interpolation::identity()};
    bool has_cur_view_mat_ = false;
    std::vector<SemanticPointLight> cur_vfx_lights_;
    float batch_world_sum_[3]{0.0f, 0.0f, 0.0f};
    float batch_world_min_[3]{1e20f, 1e20f, 1e20f};
    float batch_world_max_[3]{-1e20f, -1e20f, -1e20f};
    float batch_col_sum_[3]{0.0f, 0.0f, 0.0f};
    std::uint32_t batch_world_cnt_ = 0;
    float batch_skin_min_[3]{1e20f, 1e20f, 1e20f};
    float batch_skin_max_[3]{-1e20f, -1e20f, -1e20f};
    std::uint32_t batch_skin_cnt_ = 0;
    VkImageResource vram_rb_img_;
    VkBuffer vram_rb_buf_ = VK_NULL_HANDLE;
    VmaAllocation vram_rb_alloc_ = VK_NULL_HANDLE;
    void *vram_rb_mapped_ = nullptr;
    PendingVramReadback pending_vram_rb_{};

    std::uint32_t last_shown_slot_ = 0;
    float last_shown_uv_[2]{1.0f, 1.0f};
    bool last_shown_linear_ = true;

    bool have_state_ = false;
    std::uint64_t last_state_gen_ = 0;
    std::uint64_t last_cam_gen_ = 0;
    DrawKey state_key_{};
    DrawSetup setup_{};
    std::vector<GpuVertex> batch_;
    std::vector<std::uint32_t> decode_buf_;

    // Phase 5: GPU compute frame interpolation state (60/120/180 FPS).
    InterpSnapshot cur_snap_;
    InterpSnapshot blend_older_;
    InterpSnapshot blend_newer_;
    bool have_newer_snap_ = false;
    std::uint32_t cur_raw_batch_start_ = 0;
    bool cur_draw_eligible_ = false;
    std::uint32_t cur_draw_index_ = 0;

    // 3-slot ring so each 30 Hz frame uploads raw_verts ONCE (older simply reuses the previous frame's slot),
    // and never overwrites a buffer still referenced by an in-flight subframe's place_v2.comp.
    SnapRawBuf raw_ring_[3];
    SnapRawBuf native_raw_;
    SnapRawBuf native_raw_staging_;
    InterpSnapshot native_stage_inputs_;
    std::uint64_t native_raw_scene_{};
    bool native_raw_ready_{};
    // Object blending: the previous scene's raw vertices stay on the GPU while the next scene is drawn, and the
    // worker keeps the draws of the staged and the active raw buffers to pair the next scene with.
    SnapRawBuf native_raw_prev_;
    std::uint64_t native_raw_prev_scene_{};
    InterpSnapshot native_pair_staged_, native_pair_active_;
    interpolation::Matcher native_matcher_;
    std::uint64_t native_pair_scene_{};
    int native_object_blend_ = 1; // MHF_NATIVE_OBJECT_BLEND: 0 off, 1 all but the sampled hunter, 2 the hunter too
    std::unordered_map<std::uint64_t, std::uint32_t> native_key_counts_;
    std::array<unsigned, 3> native_pair_counts_{}; // eligible, paired, vertex-paired draws of the last pairing
    std::vector<vk::RawGpuVertex> native_pair_prior_raw_; // CPU copy of native_raw_prev_ (motion trace only)
    float native_back_ = 0.0f;                     // the last native frame's blend weight toward the previous scene
    unsigned pace_pair_eligible_ = 0, pace_pair_matched_ = 0, pace_pair_vertex_ = 0, pace_pair_late_ = 0;
    std::vector<std::pair<std::uint32_t, PreparedDraw>> native_pair_results_; // draw index, partner fields
    std::chrono::steady_clock::time_point native_pair_launched_{}, native_pair_deferred_{};
    std::future<std::uint64_t> native_pair_job_; // last: waits for the job before the members it reads go
    int raw_old_slot_ = -1;
    int raw_new_slot_ = -1;
    int raw_next_slot_ = 0;

    struct PreparedDraw {
        bool active = false;
        bool has_partner = false;
        bool has_rigid = false;
        bool follow_cam = false;
        bool has_inv_world_old = false;
        bool has_vertex_pair = false;
        bool proj_differs = false;
        std::size_t partner = 0;
        std::uint32_t old_start = 0;
        std::uint32_t new_start = 0;
        std::uint32_t max_deform_bits = 0;
        interpolation::Matrix eye_old{};
        interpolation::Matrix eye_new{};
        interpolation::Matrix inv_world_old{};
        interpolation::Matrix inv_world_new{};
        interpolation::RigidMotion rm{};
        // Native pairs run backwards: eye_old is the current draw, eye_new its previous-scene partner and prev_view
        // the partner's view, both carried into the current camera's eye space.
        interpolation::Matrix prev_view{};
        bool unique_skin = false; // the only skinned instance of its mesh in both scenes
    };
    std::vector<PreparedDraw> prepared_draws_;
    std::vector<PreparedDraw> pending_native_draws_;
    std::unordered_map<std::uint64_t, std::uint32_t> interp_key_counts_;

    RenderTarget interp_rt_;
    bool interp_active_ = false;
    bool interp_can_blend_ = false;
    interpolation::Matching last_matching_{};
    interpolation::RigidMotion last_cam_motion_{};
    interpolation::RigidMotion prev_cam_motion_{};
    bool has_prev_cam_ = false;
    std::chrono::steady_clock::time_point flip_time_{};
    std::chrono::steady_clock::duration flip_period_{std::chrono::microseconds(33333)};

    // Optional per-stage profiler enabled via MHF_VK_PROFILE=1 (zero overhead when off).
    struct ScopedTimer {
        bool enabled;
        std::uint64_t &accum_ns;
        std::chrono::steady_clock::time_point start;
        ScopedTimer(bool on, std::uint64_t &ns)
            : enabled(on), accum_ns(ns),
              start(on ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{}) {}
        ~ScopedTimer() {
            if (enabled) {
                accum_ns += static_cast<std::uint64_t>(
                    std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - start).count());
            }
        }
    };

    struct ProfStats {
        unsigned dropped_vertex_batches = 0;
        unsigned repeated_transform_frames = 0;
        unsigned water_enabled_frames = 0;
        unsigned water_batches = 0;
        unsigned reflection_replay_batches = 0;
        unsigned reflection_replay_skinned = 0;
        bool enabled = false;
        std::uint64_t frames = 0;
        std::uint64_t draws = 0;
        std::uint64_t batches = 0;
        std::uint64_t raw_verts = 0;
        std::uint64_t flat_verts = 0;
        std::uint64_t tex_hits = 0;
        std::uint64_t tex_misses = 0;
        std::uint64_t pack_queries = 0;
        std::uint64_t interp_calls = 0;
        std::uint64_t apply_ns = 0;
        std::uint64_t batch_ns = 0;
        std::uint64_t draw_start_ns = 0;
        std::uint64_t match_ns = 0;
        std::uint64_t up_raw_ns = 0;
        std::uint64_t interp_ns = 0;
        std::uint64_t light_ns = 0;
        std::uint64_t wait_gpu_ns = 0;
        std::uint64_t acq_ns = 0;
        std::uint64_t pres_ns = 0;
        std::chrono::steady_clock::time_point window_start{};
    } prof_{};
};

inline void pack_3x4(const interpolation::Matrix &m, float out[12]) {
    // Column-major 4x4 -> 3 vec4 rows for dot(row, vec4(p, 1.0)).
    out[0] = m[0]; out[1] = m[4]; out[2] = m[8];  out[3] = m[12];
    out[4] = m[1]; out[5] = m[5]; out[6] = m[9];  out[7] = m[13];
    out[8] = m[2]; out[9] = m[6]; out[10] = m[10]; out[11] = m[14];
}

inline void set_placement_viewport(vk::DrawTransform &tr, const std::array<float, 8> &vp) {
    tr.vp_scale[0] = vp[0];
    tr.vp_scale[1] = vp[1];
    tr.vp_scale[2] = vp[2];
    tr.vp_scale[3] = 0.0f;
    tr.vp_center[0] = vp[3] - vp[6];
    tr.vp_center[1] = vp[4] - vp[7];
    tr.vp_center[2] = vp[5];
    tr.vp_center[3] = 1.0f;
}

} // namespace mhf::psp::vkimpl
