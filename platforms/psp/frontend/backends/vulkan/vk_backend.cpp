// Modern Vulkan 1.3+ drawing backend for the GE (see VULKAN.md).
//
// - Vulkan 1.3 dynamic rendering, Synchronization2, timeline semaphores, VMA, volk via SDL3.
// - Global bindless texture array (16384 UPDATE_AFTER_BIND slots) + 64 immutable samplers.
// - Persistently mapped per-frame ring buffers for GpuVertex, BDA DrawParams, and texture staging.
// - Specialized SPIR-V GE pipelines with Extended Dynamic State 1/2/3 + on-disk VkPipelineCache.
// - Upscaled render target pool, RTT + self-sampling copies, block transfers, overlays, compute
//   lighting/VFX, GPU frame interpolation, and HUD-free internal-res killcam capture.

#include "vk_backend.hpp"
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

namespace mhf::psp {

namespace {

using namespace gpu_common;

static long long render_trace_us(std::chrono::steady_clock::time_point when) {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::microseconds>(when.time_since_epoch()).count());
}

constexpr int kFramesInFlight = 2;
constexpr std::size_t kVertexRingBytes = 16u * 1024u * 1024u;
constexpr std::size_t kParamsRingBytes = 4u * 1024u * 1024u;
constexpr std::size_t kStagingRingBytes = 16u * 1024u * 1024u;
constexpr std::size_t kMaxCachedTextures = 8192u;
constexpr std::size_t kMaxPackCacheEntries = 32768u;

VkBlendFactor psp_blend_factor(std::uint32_t f, bool is_src, std::uint32_t fix, bool &uses_constant) noexcept {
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

bool is_water_overlay_blend(std::uint32_t enabled, std::uint32_t mode, std::uint32_t fixed_b) {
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
                VkSampleCountFlagBits samples = VK_SAMPLE_COUNT_1_BIT) {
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
    VkCommandBuffer shadow_cmd = VK_NULL_HANDLE;
    vk::MappedRingBuffer::Slice shadow_vertices{}, shadow_params{};
    std::uint64_t shadow_scene{};
    VkSemaphore image_available = VK_NULL_HANDLE;
    std::uint64_t timeline_value = 0;
    vk::MappedRingBuffer vertices;
    vk::MappedRingBuffer params;
    vk::MappedRingBuffer staging;
    vk::MappedRingBuffer::Slice placement{};
    std::uint64_t placement_scene = 0;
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
        placement = {};
        placement_scene = 0;
        shadow_vertices = {};
        shadow_params = {};
        shadow_scene = 0u;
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
        // The isolated native stream has one GPU submission in flight.
        return recording_native_ && native_shadows_.rt.ready() ? 0 : effect_slot_;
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
    void prepare_native_shadows();
    void prepare_native_placement();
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
    void render_native_camera(std::chrono::steady_clock::time_point now);
    [[nodiscard]] const char *guest_recording_blocker() const;
    [[nodiscard]] bool captures_scene() const { return pacer_.decoupled() || native_camera_capture_; }
    [[nodiscard]] bool gpu_frame_slot_ready(bool optional = false, int placement_slot = -1) const;
    [[nodiscard]] std::uint64_t guest_slot_signal() const noexcept {
        return std::max(frames_[frame_slot_].timeline_value, shared_effect_slot_until_[effect_slot_]);
    }
    void advance_submission_slots() noexcept {
        if (!preserving_guest_recording_) effect_slot_ = (effect_slot_ + 1) % kFramesInFlight;
        if (!native_split_guest_slot_ || !recording_native_)
            frame_slot_ = (frame_slot_ + 1) % kFramesInFlight;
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
        std::vector<std::array<std::uint32_t, 3>> skin_sources;
        std::vector<std::uint16_t> skin_reuse;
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
            skin_sources.clear();
            skin_reuse.clear();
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
    };
    std::optional<SubmittedImage> submitted_image_;
    struct PresentJob {
        VkSwapchainKHR swapchain;
        VkSemaphore render_finished;
        std::uint32_t image;
        std::uint64_t id;
    };
    struct PresentCompletion {
        VkResult result;
        std::chrono::steady_clock::time_point returned_at;
        std::chrono::microseconds call_time;
        std::chrono::microseconds queue_wait;
    };
    PresentCompletion queue_present(const PresentJob &job);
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
    bool native_early_present_{};
    bool native_lock_trace_{};
    bool native_ge_decode_yield_{};
    bool native_ge_idle_yield_{};
    bool native_split_guest_slot_{};
    bool native_keep_guest_recording_{};
    bool preserving_guest_recording_{};
    std::uint64_t guest_recording_trace_scene_{};
    bool native_stage_ahead_{};
    bool native_placement_ahead_{};
    bool native_placement_output_{};
    std::array<std::uint64_t, 2> placement_output_until_{};
    bool ge_lock_is_flip_{};
    std::chrono::steady_clock::time_point ge_lock_requested_{};
    std::chrono::steady_clock::time_point ge_lock_acquired_{};
    bool native_pass_timing_{};
    bool native_lighting_timing_{};
    [[nodiscard]] std::uint32_t native_gpu_query_count() const noexcept {
        if (native_lighting_timing_) return kGpuTimestampCount + vk::LightingGpuTiming::query_count;
        return native_pass_timing_ ? kGpuTimestampCount : (native_placement_output_ ? 4u : 2u);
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
    static void prepare_native_skin_reuse(InterpSnapshot &scene, bool build_map, bool trace);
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
    bool native_skin_reuse_{};
    bool native_shadow_ahead_{};
    // Last observed readiness for the pending scene and its required signal.
    mutable std::uint64_t admission_trace_scene_{}, admission_trace_signal_{};
    mutable bool admission_trace_ready_{};
    bool native_camera_probe_{}, native_camera_capture_{}, native_retain_scene_{}, native_root_motion_{};
    bool native_skin_capture_{};
    bool native_actor_motion_trace_{};
    bool native_test_endpoint_{};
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

bool VkBackend::init() {
    if (const char *v = std::getenv("MHF_VK_PROFILE"); v != nullptr && v[0] == '1') {
        prof_.enabled = true;
        prof_.window_start = std::chrono::steady_clock::now();
    }
    if (!ctx_.init(window_)) return false;
    live_->msaa_4x_supported.store(ctx_.caps.msaa_4x, std::memory_order_relaxed);
    live_->ray_query_supported.store(ctx_.caps.ray_query, std::memory_order_relaxed);

    auto [pw, ph] = window_size();
    if (pw <= 0 || ph <= 0) {
        pw = 480 * scale_;
        ph = 272 * scale_;
    }
    if (!swapchain_.create(ctx_, pw, ph)) return false;
    if (!descriptors_.init(ctx_)) return false;
    if (!pipelines_.init(ctx_, descriptors_.layout(), swapchain_.format)) return false;
    pack_streamer_.init(ctx_, live_->texture_pack_folder, live_->texture_pack_game,
                        live_->builtin_textures_folder, live_->texture_pack_mipmaps.load());
    lighting_.init(ctx_, descriptors_.layout(), live_);
    sun_shadows_.init(ctx_, descriptors_.layout(), descriptors_);
    rt_shadows_.init(ctx_, descriptors_.layout());
    interpolator_.init(ctx_);
    // Initialize AMD FSR 4.1.2 / Lite / 3.1.6 upscaler from LiveSettings (env vars MHF_FSR / MHF_FSR_QUALITY override).
    upscaler_.set_mode(static_cast<vk::UpscalerMode>(std::clamp(live_->fsr_mode.load(std::memory_order_relaxed), 0, 3)));
    upscaler_.set_quality(
        static_cast<vk::UpscalerQuality>(std::clamp(live_->fsr_quality.load(std::memory_order_relaxed), 0, 5)));
    const bool fsr_loaded = upscaler_.init(ctx_, descriptors_.layout());
    const bool fsr4_ok = fsr_loaded && ctx_.caps.fsr4_features && ctx_.caps.vendor_id == 0x1002u;
    live_->fsr_plugin_loaded.store(fsr_loaded, std::memory_order_relaxed);
    live_->fsr4_supported.store(fsr4_ok, std::memory_order_relaxed);
    if (!fsr_loaded) {
        live_->fsr_mode.store(0, std::memory_order_relaxed);
    } else {
        live_->fsr_mode.store(static_cast<int>(upscaler_.mode()), std::memory_order_relaxed);
        live_->fsr_quality.store(static_cast<int>(upscaler_.quality()), std::memory_order_relaxed);
    }

    for (auto &frame : frames_) {
        if (!frame.init(ctx_)) return false;
    }

    batch_.reserve(65536);
    const int init_fg = live_->frame_gen.exchange(-2, std::memory_order_relaxed);
    if (init_fg != -2) {
        pacer_.set_frame_gen(init_fg);
        pacer_.set_fps_limit(target_fps_);
    } else {
        pacer_.set_target_fps(target_fps_);
    }
    if (const char *stall_env = std::getenv("MHF_TEST_RENDER_STALL_MS")) {
        test_render_stall_ms_ = std::clamp(std::atoi(stall_env), 0, 2000);
    }
    if (const char *stall_env = std::getenv("MHF_TEST_GPU_STALL_MS")) {
        test_gpu_stall_ms_ = std::clamp(std::atoi(stall_env), 0, 2000);
    }
    if (const char *v = std::getenv("MHF_DEFER_BUSY_DISPLAY")) {
        defer_busy_display_ = v[0] == '1';
    }
    if (const char *v = std::getenv("MHF_NATIVE_CAMERA_PROBE")) {
        native_camera_probe_ = v[0] == '1';
    }
    if (native_camera_probe_) {
        if (const char *v = std::getenv("MHF_TEST_NATIVE_ENDPOINT")) {
            native_test_endpoint_ = v[0] == '1';
            if (native_test_endpoint_) std::fprintf(stderr, "[vk][native-camera] endpoint_control=1\n");
        }
        if (const char *v = std::getenv("MHF_TRACE_NATIVE_ACTOR_MOTION")) native_actor_motion_trace_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_TEST_NATIVE_FPS")) {
            const int fps = std::atoi(v);
            if (fps >= 31 && fps <= 240) {
                native_test_period_ = std::chrono::microseconds(1'000'000 / fps);
                std::fprintf(stderr, "[vk][native-deadline] control_fps=%d period_us=%lld\n",
                             fps, static_cast<long long>(native_test_period_.count()));
            }
        }
        if (const char *v = std::getenv("MHF_TEST_PACK_TRIM")) test_pack_trim_pending_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_TEST_TEXTURE_CACHE_LIMIT")) {
            const int limit = std::atoi(v);
            if (limit >= 128 && static_cast<std::size_t>(limit) < kMaxCachedTextures) {
                game_texture_cache_limit_ = static_cast<std::size_t>(limit);
                test_texture_trim_pending_ = true;
                std::fprintf(stderr, "[vk][scene-texture-test] guest_limit=%zu pack_bypassed=1\n",
                             game_texture_cache_limit_);
            }
        }
        if (const char *v = std::getenv("MHF_NATIVE_RETAIN_SCENE")) native_retain_scene_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_ROOT_MOTION")) native_root_motion_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_CHANNEL_PARITY")) native_skin_capture_ = v[0] == '1';
        if (!native_frames_[0].init(ctx_)) {
            native_frames_[0].destroy(ctx_);
            std::fprintf(stderr, "[vk] native display frame allocation failed, using shared frame resources\n");
        } else if (active_lighting().ready()) {
            native_lighting_ = std::make_unique<vk::LightingPipeline>();
            if (!native_lighting_->init(ctx_, descriptors_.layout(), live_, false)) {
                native_lighting_->shutdown(ctx_, descriptors_);
                native_lighting_.reset();
                std::fprintf(stderr, "[vk] native lighting allocation failed, using shared lighting history\n");
            }
        }
        if (native_frames_[0].cmd) {
            if (sun_shadows_.ready() && !native_shadows_.sun.init(ctx_, descriptors_.layout(), descriptors_))
                native_shadows_.sun.shutdown(ctx_, descriptors_);
            if (rt_shadows_.ready() && !native_shadows_.rt.init(ctx_, descriptors_.layout()))
                native_shadows_.rt.shutdown(ctx_, descriptors_);
        }
    }
    if (const char *pt = std::getenv("MHF_PACE_TRACE")) {
        pace_trace_ = (pt[0] == '1');
    }
    if (pace_trace_) {
        const char *driver = SDL_GetCurrentVideoDriver();
        std::fprintf(stderr, "[vk][pace-config] sdl=%s present_mode=%d swapchain=%ux%u images=%zu scanout=unavailable\n",
                     driver ? driver : "unknown", static_cast<int>(swapchain_.present_mode),
                     swapchain_.extent.width, swapchain_.extent.height, swapchain_.images.size());
        if (native_frames_[0].cmd)
            std::fprintf(stderr, "[vk][native-shadow-config] sun_isolated=%d rt_isolated=%d\n",
                         native_shadows_.sun.ready(), native_shadows_.rt.ready());
    }
    if (native_frames_[0].cmd) {
        if (const char *v = std::getenv("MHF_NATIVE_EARLY_PRESENT")) native_early_present_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_LOCK_TRACE")) native_lock_trace_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_ADMISSION_TRACE")) native_admission_trace_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_DRAW_CPU_TRACE")) native_draw_cpu_trace_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_SKIN_REUSE")) native_skin_reuse_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_GE_DECODE_YIELD")) native_ge_decode_yield_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_GE_IDLE_YIELD")) native_ge_idle_yield_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_SPLIT_GUEST_SLOT")) native_split_guest_slot_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_KEEP_GUEST_RECORDING"))
            native_keep_guest_recording_ = native_split_guest_slot_ && v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_STAGE_AHEAD")) native_stage_ahead_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_PLACEMENT_AHEAD")) native_placement_ahead_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_PLACEMENT_OUTPUT")) native_placement_output_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_PASS_TIMING")) native_pass_timing_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_LIGHTING_TIMING")) native_lighting_timing_ = v[0] == '1';
        if (const char *v = std::getenv("MHF_NATIVE_DEFER_GUEST_POST")) native_defer_guest_post_ = v[0] == '1';
        native_pass_timing_ |= native_lighting_timing_;
        if (pace_trace_) {
            std::uint32_t count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical_device, &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical_device, &count, families.data());
            if (ctx_.families.graphics < count) {
                const auto bits = families[ctx_.families.graphics].timestampValidBits;
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(ctx_.physical_device, &props);
                if (bits != 0 && props.limits.timestampComputeAndGraphics) {
                    const VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0,
                                                     VK_QUERY_TYPE_TIMESTAMP, native_gpu_query_count(), 0};
                    if (vkCreateQueryPool(ctx_.device, &info, nullptr, &native_gpu_queries_) == VK_SUCCESS) {
                        native_gpu_mask_ = UINT64_MAX >> (64u - bits);
                        native_gpu_ns_per_tick_ = props.limits.timestampPeriod;
                    } else {
                        native_gpu_queries_ = VK_NULL_HANDLE;
                    }
                }
            }
        }
        try {
            present_worker_ = std::jthread([this](std::stop_token stop) { present_worker_main(stop); });
        } catch (const std::system_error &) {
            std::fprintf(stderr, "[vk] presentation worker failed to start, using inline presentation\n");
        }
        if (const char *v = std::getenv("MHF_NATIVE_RENDER_WORKER"); v && v[0] == '1') {
            if (const char *ahead = std::getenv("MHF_NATIVE_COMMAND_AHEAD"); ahead && ahead[0] == '1') {
                if (!native_frames_[1].init(ctx_)) {
                    native_frames_[1].destroy(ctx_);
                    std::fprintf(stderr, "[vk] second native command slice unavailable, using one slice\n");
                }
            }
            if (const char *shadow = std::getenv("MHF_NATIVE_SHADOW_AHEAD"); shadow && shadow[0] == '1' &&
                native_frames_[1].cmd && !native_placement_ahead_ && native_shadows_.sun.ready()) {
                native_shadow_ahead_ = true;
                for (auto &frame : native_frames_) {
                    const VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                                            frame.pool, VK_COMMAND_BUFFER_LEVEL_SECONDARY, 1};
                    if (vkAllocateCommandBuffers(ctx_.device, &alloc, &frame.shadow_cmd) != VK_SUCCESS) {
                        native_shadow_ahead_ = false;
                        break;
                    }
                }
            }
            if (pace_trace_)
                std::fprintf(stderr, "[vk][native-command-config] slices=%d\n", native_frames_[1].cmd ? 2 : 1);
            try {
                native_render_worker_ = std::jthread([this](std::stop_token stop) { native_render_worker_main(stop); });
            } catch (const std::system_error &) {
                std::fprintf(stderr, "[vk] native render worker failed to start, using GE recording\n");
            }
        }
    }
    pace_window_start_ = std::chrono::steady_clock::now();
    const char *fg_label = pacer_.frame_gen() < 0 ? "Auto" : (pacer_.frame_gen() == 0 ? "Off" : "Fixed");
    if (pacer_.fps_limit() == 0) {
        std::fprintf(stderr, "[vk] ready, internal resolution %dx%d, frame-gen=%s(%d), fps-limit=Uncapped\n",
                     480 * scale_, 272 * scale_, fg_label, pacer_.frame_gen());
    } else {
        std::fprintf(stderr, "[vk] ready, internal resolution %dx%d, frame-gen=%s(%d), fps-limit=%d\n",
                     480 * scale_, 272 * scale_, fg_label, pacer_.frame_gen(), pacer_.fps_limit());
    }
    return true;
}

void VkBackend::shutdown() {
    if (ctx_.device == VK_NULL_HANDLE) return;
    if (native_render_worker_.joinable()) {
        native_render_worker_.request_stop();
        native_render_worker_.join();
    }
    if (test_gpu_release_.joinable()) test_gpu_release_.join();
    if (present_worker_.joinable()) {
        present_worker_.request_stop();
        present_worker_.join();
    }
    ctx_.wait_idle();
    if (test_gpu_gate_) vkDestroySemaphore(ctx_.device, test_gpu_gate_, nullptr);
    if (native_gpu_queries_) vkDestroyQueryPool(ctx_.device, native_gpu_queries_, nullptr);

    for (auto &[addr, rt] : targets_) {
        rt.color.destroy_immediate(ctx_, &descriptors_);
        rt.depth.destroy_immediate(ctx_, &descriptors_);
    }
    targets_.clear();

    for (auto &[hash, tex] : textures_) {
        tex.image.destroy_immediate(ctx_, &descriptors_);
    }
    textures_.clear();

    cpu_display_tex_.destroy_immediate(ctx_, &descriptors_);
    copy_tex_.destroy_immediate(ctx_, &descriptors_);
    for (auto *image : guest_scratch_.images()) image->destroy_immediate(ctx_, &descriptors_);
    for (auto *image : native_scratch_.images()) image->destroy_immediate(ctx_, &descriptors_);
    overlay_tex_.destroy_immediate(ctx_, &descriptors_);
    blur_a_.destroy_immediate(ctx_, &descriptors_);
    blur_b_.destroy_immediate(ctx_, &descriptors_);
    killcam_clean_.destroy_immediate(ctx_, &descriptors_);
    killcam_staging_.destroy_immediate(ctx_, &descriptors_);
    killcam_pinned_.image.destroy_immediate(ctx_, &descriptors_);
    for (auto &ks : killcam_slots_) ks.image.destroy_immediate(ctx_, &descriptors_);
    vram_rb_img_.destroy_immediate(ctx_, nullptr);
    if (vram_rb_buf_ != VK_NULL_HANDLE) {
        vmaDestroyBuffer(ctx_.allocator, vram_rb_buf_, vram_rb_alloc_);
        vram_rb_buf_ = VK_NULL_HANDLE;
        vram_rb_alloc_ = VK_NULL_HANDLE;
        vram_rb_mapped_ = nullptr;
    }
    interp_rt_.color.destroy_immediate(ctx_, &descriptors_);
    interp_rt_.depth.destroy_immediate(ctx_, &descriptors_);
    fsr_out_color_.destroy_immediate(ctx_, &descriptors_);
    fsr_out_depth_.destroy_immediate(ctx_, &descriptors_);
    auto destroy_snap_buf = [&](SnapRawBuf &sb) {
        if (sb.buf != VK_NULL_HANDLE) {
            vmaDestroyBuffer(ctx_.allocator, sb.buf, sb.alloc);
            sb = SnapRawBuf{};
        }
    };
    for (auto &slot : raw_ring_) destroy_snap_buf(slot);
    destroy_snap_buf(native_raw_);
    destroy_snap_buf(native_raw_staging_);

    pack_streamer_.shutdown(ctx_, descriptors_);
    native_shadows_.rt.shutdown(ctx_, descriptors_);
    native_shadows_.sun.shutdown(ctx_, descriptors_);
    rt_shadows_.shutdown(ctx_, descriptors_);
    sun_shadows_.shutdown(ctx_, descriptors_);
    if (native_lighting_) {
        native_lighting_->shutdown(ctx_, descriptors_);
        native_lighting_.reset();
    }
    lighting_.shutdown(ctx_, descriptors_);
    interpolator_.shutdown(ctx_);
    upscaler_.shutdown(ctx_);

    collect_retired(UINT64_MAX);

    for (auto &frame : native_frames_) frame.destroy(ctx_);
    for (auto &frame : frames_) frame.destroy(ctx_);

    pipelines_.shutdown(ctx_);
    descriptors_.shutdown(ctx_);
    swapchain_.destroy(ctx_);
    ctx_.shutdown();
}

void VkBackend::retire_image(VkImageResource &res) {
    if (res.image == VK_NULL_HANDLE && res.view == VK_NULL_HANDLE) return;
    if (res.view != VK_NULL_HANDLE) {
        lighting_.invalidate_scene_view(res.view);
        if (native_lighting_) native_lighting_->invalidate_scene_view(res.view);
    }
    // Frame-gen snapshots (blend_older_ / blend_newer_) hold bindless texture slots across up to
    // Keep retired images alive across in-flight decoupled renders safely.
    const std::uint64_t margin = pacer_.decoupled() ? 24u : 7u;
    if (native_keep_guest_recording_ && !recording_native_ && recording_frame().recording)
        recording_frame().ordered_submit_reason = "image_retirement";
    const std::uint64_t retire_at = ctx_.graphics_timeline_value + margin;
    if (res.bindless_slot != 0) {
        if (res.bindless_slot == last_shown_slot_) last_shown_slot_ = 0;
        if (res.bindless_slot == blur_src_slot_) blur_src_slot_ = 0;
        descriptors_.free_texture(res.bindless_slot, retire_at);
        res.bindless_slot = 0;
    }
    retired_images_.push_back({res.image, res.alloc, res.view, retire_at});
    res.image = VK_NULL_HANDLE;
    res.alloc = VK_NULL_HANDLE;
    res.view = VK_NULL_HANDLE;
    res.layout = VK_IMAGE_LAYOUT_UNDEFINED;
}

void VkBackend::collect_retired(std::uint64_t completed) {
    if (native_texture_timeline_ != 0u && completed >= native_texture_timeline_) {
        submitted_native_textures_.reset();
        native_texture_timeline_ = 0u;
    }
    descriptors_.collect_retired(completed);
    pack_streamer_.collect_staging(ctx_, completed);
    while (!retired_images_.empty() && retired_images_.front().retire_value <= completed) {
        const auto &r = retired_images_.front();
        if (r.view != VK_NULL_HANDLE) vkDestroyImageView(ctx_.device, r.view, nullptr);
        if (r.image != VK_NULL_HANDLE) vmaDestroyImage(ctx_.allocator, r.image, r.alloc);
        retired_images_.pop_front();
    }
}

vk::BindlessDescriptors::TextureSlots VkBackend::leased_scene_textures() const noexcept {
    auto leased = submitted_native_textures_;
    if (!cur_snap_.unblendable) leased |= cur_snap_.texture_slots;
    if (native_scene_pending_) leased |= blend_newer_.texture_slots;
    if (native_camera_window_) leased |= blend_older_.texture_slots;
    if (deferred_display_) leased |= deferred_display_->texture_slots;
    for (const auto &display : ready_displays_) leased |= display.texture_slots;
    return leased;
}

void VkBackend::trim_game_texture_cache(bool force_test) {
    if (!force_test && textures_.size() < game_texture_cache_limit_) return;
    auto leased = leased_scene_textures();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ages;
    ages.reserve(textures_.size());
    for (const auto &[hash, texture] : textures_) {
        if (!leased[texture.image.bindless_slot]) ages.emplace_back(texture.last_used, hash);
    }
    const auto protected_count = textures_.size() - ages.size();
    const bool exhausted = ages.empty();
    if (force_test && (exhausted || protected_count == 0)) return;
    if (exhausted) {
        // The current scene cannot retain every slot and also admit a new texture at this cache limit.
        discard_native_scene();
        cur_snap_.unblendable = true;
        cur_snap_.texture_slots.reset();
        leased = leased_scene_textures();
        for (const auto &[hash, texture] : textures_) {
            if (!leased[texture.image.bindless_slot]) ages.emplace_back(texture.last_used, hash);
        }
    }
    const auto evict_count = std::min<std::size_t>(64u, ages.size());
    if (evict_count < ages.size())
        std::nth_element(ages.begin(), ages.begin() + static_cast<std::ptrdiff_t>(evict_count), ages.end());
    for (std::size_t i = 0; i < evict_count; ++i) {
        const auto texture = textures_.find(ages[i].second);
        assert(!leased[texture->second.image.bindless_slot]);
        retire_image(texture->second.image);
        textures_.erase(texture);
    }
    frame_tex_cache_.clear();
    if (force_test) test_texture_trim_pending_ = false;
    if (pace_trace_ && native_camera_probe_)
        std::fprintf(stderr, "[vk][scene-texture-trim] scene=%llu evicted=%zu leased=%zu exhausted=%d "
                             "test=%d native_signal=%llu\n",
                     static_cast<unsigned long long>(frame_number_), evict_count, protected_count, exhausted,
                     force_test, static_cast<unsigned long long>(native_texture_timeline_));
}

void VkBackend::ensure_recording(std::source_location from) {
    FrameSlice &f = recording_frame();
    if (f.recording) return;
    const auto t0 = (prof_.enabled || pace_trace_) ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
    // Effects still use the shared logical slot even when command and upload resources are separate.
    const auto wait_value = std::max(guest_slot_signal(), f.timeline_value);
    ctx_.wait_timeline(ctx_.graphics_timeline, wait_value);
    if (pace_trace_) {
        const auto after = std::chrono::steady_clock::now();
        const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(after - t0).count();
        if (waited >= 8000) {
            const auto start = std::chrono::duration_cast<std::chrono::microseconds>(t0.time_since_epoch()).count();
            std::fprintf(stderr, "[vk][ge-slot-wait] signal=%llu host_us=%lld wait_us=%lld caller=%s line=%u native=%d\n",
                         static_cast<unsigned long long>(wait_value), static_cast<long long>(start),
                         static_cast<long long>(waited), from.function_name(), static_cast<unsigned>(from.line()),
                         recording_native_);
        }
    }
    if (prof_.enabled) {
        prof_.wait_gpu_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }
    collect_retired(ctx_.query_timeline(ctx_.graphics_timeline));

    if (!std::exchange(f.prepared, false)) {
        f.begin(ctx_);
    } else if (f.shadow_scene != 0u && f.shadow_scene != blend_older_.scene) {
        // The secondary belongs to a superseded scene. Neither buffer was submitted.
        f.begin(ctx_);
    } else if (f.placement_scene != 0 && f.placement_scene != blend_older_.scene) {
        f.params.reset();
        f.placement = {};
        f.placement_scene = 0;
    }
    f.recording = true;
}

void VkBackend::end_render_pass() {
    auto &frame = recording_frame();
    if (!frame.in_render_pass) return;
    vkCmdEndRendering(frame.cmd);
    frame.in_render_pass = false;
    frame.pass_msaa = false;
    frame.pass_hdr = false;
    frame.target_addr = UINT32_MAX;
}

bool VkBackend::ensure_msaa_targets(std::uint32_t pw, std::uint32_t ph, bool need_color) {
    auto &images = scratch();
    if (!ctx_.caps.msaa_4x || pw == 0 || ph == 0) return false;
    if (images.msaa_depth.image == VK_NULL_HANDLE || images.msaa_depth.width != pw || images.msaa_depth.height != ph) {
        retire_image(images.msaa_depth);
        if (!images.msaa_depth.create(ctx_, nullptr, pw, ph, VK_FORMAT_D32_SFLOAT,
                                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT, 1,
                                VK_SAMPLE_COUNT_4_BIT)) {
            return false;
        }
    }
    if (need_color && (images.msaa_color.image == VK_NULL_HANDLE || images.msaa_color.width != pw || images.msaa_color.height != ph)) {
        retire_image(images.msaa_color);
        if (!images.msaa_color.create(ctx_, nullptr, pw, ph, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                                VK_SAMPLE_COUNT_4_BIT)) {
            return false;
        }
    }
    return true;
}

bool VkBackend::ensure_hdr_targets(std::uint32_t pw, std::uint32_t ph, bool need_msaa) {
    auto &images = scratch();
    if (pw == 0 || ph == 0) return false;
    if (images.hdr_color.image == VK_NULL_HANDLE || images.hdr_color.width != pw || images.hdr_color.height != ph) {
        retire_image(images.hdr_color);
        if (!images.hdr_color.create(ctx_, &descriptors_, pw, ph, VK_FORMAT_R16G16B16A16_SFLOAT,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
    }
    if (images.mat_id.image == VK_NULL_HANDLE || images.mat_id.width != pw || images.mat_id.height != ph) {
        retire_image(images.mat_id);
        if (!images.mat_id.create(ctx_, nullptr, pw, ph, VK_FORMAT_R8_UINT,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
    }
    if (need_msaa) {
        if (!ensure_msaa_targets(pw, ph, false)) return false;
        if (images.msaa_hdr_color.image == VK_NULL_HANDLE || images.msaa_hdr_color.width != pw || images.msaa_hdr_color.height != ph) {
            retire_image(images.msaa_hdr_color);
            if (!images.msaa_hdr_color.create(ctx_, nullptr, pw, ph, VK_FORMAT_R16G16B16A16_SFLOAT,
                                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                                        VK_SAMPLE_COUNT_4_BIT)) {
                return false;
            }
        }
        if (images.msaa_mat_id.image == VK_NULL_HANDLE || images.msaa_mat_id.width != pw || images.msaa_mat_id.height != ph) {
            retire_image(images.msaa_mat_id);
            if (!images.msaa_mat_id.create(ctx_, nullptr, pw, ph, VK_FORMAT_R8_UINT,
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1,
                                     VK_SAMPLE_COUNT_4_BIT)) {
                return false;
            }
        }
    }
    return images.hdr_color.bindless_slot != 0 && images.mat_id.view != VK_NULL_HANDLE;
}

void VkBackend::transition_resource(VkImageResource &res, VkImageLayout new_layout,
                                    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    if (res.image == VK_NULL_HANDLE || res.layout == new_layout) return;
    VkPipelineStageFlags2 src_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkAccessFlags2 src_access = VK_ACCESS_2_MEMORY_WRITE_BIT;
    if (res.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        src_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        src_access = 0;
    } else if (res.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        src_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_GENERAL) {
        src_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        src_access = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        src_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        src_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        src_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        src_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        src_access = VK_ACCESS_2_TRANSFER_READ_BIT;
    }
    vk::Context::cmd_transition_image(recording_cmd(), res.image, res.aspect, res.layout, new_layout,
                                      src_stage, src_access, dst_stage, dst_access, 0, res.mip_levels);
    res.layout = new_layout;
}

RenderTarget &VkBackend::ensure_target(std::uint32_t address, std::uint32_t stride, std::uint32_t format,
                                       std::uint32_t min_h) {
    const std::uint32_t w = std::max(stride, 64u);
    const std::uint32_t h = std::max(min_h, 272u);
    auto &rt = targets_[address];
    const std::uint32_t pw = w * static_cast<std::uint32_t>(scale_);
    const std::uint32_t ph = h * static_cast<std::uint32_t>(scale_);
    if (rt.color.image != VK_NULL_HANDLE &&
        (rt.color.width != pw || rt.color.height != ph || rt.format != format)) {
        drain_deferred_displays();
    }
    if (rt.color.image == VK_NULL_HANDLE || rt.color.width != pw || rt.color.height != ph) {
        retire_image(rt.color);
        retire_image(rt.depth);
        rt.address = address;
        rt.stride = w;
        rt.width = w;
        rt.height = h;
        rt.format = format;
        rt.content_scene = 0;
        rt.color.create(ctx_, &descriptors_, pw, ph, VK_FORMAT_R8G8B8A8_UNORM,
                        VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_STORAGE_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT);
        rt.depth.create(ctx_, &descriptors_, pw, ph, VK_FORMAT_D32_SFLOAT,
                        VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                            VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                        VK_IMAGE_ASPECT_DEPTH_BIT);
    } else {
        rt.stride = w;
        rt.format = format;
    }
    return rt;
}

// Separate dynamic rendering instances need an explicit dependency even
// when their attachment layouts stay the same.
static void sync_rendering_attachments(VkCommandBuffer cmd) {
    constexpr auto stages = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr auto writes = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    constexpr auto reads = VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT |
                           VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    const VkMemoryBarrier2 barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                   stages, writes, stages, reads | writes};
    const VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr,
                                      VK_DEPENDENCY_BY_REGION_BIT, 1, &barrier, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dependency);
}

void VkBackend::begin_target_pass(RenderTarget &rt, bool use_msaa, bool use_hdr) {
    auto &images = scratch();
    ensure_recording();
    if (use_msaa && !ensure_msaa_targets(rt.color.width, rt.color.height, !use_hdr)) {
        use_msaa = false;
    }
    if (use_hdr && !ensure_hdr_targets(rt.color.width, rt.color.height, use_msaa)) {
        use_hdr = false;
        if (use_msaa) use_msaa = ensure_msaa_targets(rt.color.width, rt.color.height, true);
    }
    if (recording_frame().in_render_pass && recording_frame().target_addr == rt.address && recording_frame().pass_msaa == use_msaa &&
        recording_frame().pass_hdr == use_hdr) {
        return;
    }
    end_render_pass();

    const bool first_use_color = (rt.color.layout == VK_IMAGE_LAYOUT_UNDEFINED);
    const bool first_use_depth = (rt.depth.layout == VK_IMAGE_LAYOUT_UNDEFINED);
    if (!use_hdr) {
        transition_resource(rt.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    }
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo color_att{};
    color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_att.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};

    VkRenderingAttachmentInfo mat_att{};
    mat_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    mat_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    mat_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    mat_att.clearValue.color.uint32[0] = 0u;

    VkRenderingAttachmentInfo depth_att{};
    depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_att.clearValue.depthStencil = {1.0f, 0u};

    if (use_hdr) {
        transition_resource(images.hdr_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.mat_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        const VkAttachmentLoadOp hdr_load = main_hdr_started_ ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        if (use_msaa) {
            transition_resource(images.msaa_hdr_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            transition_resource(images.msaa_mat_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            transition_resource(images.msaa_depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            color_att.imageView = images.msaa_hdr_color.view;
            color_att.loadOp = hdr_load;
            color_att.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            color_att.resolveImageView = images.hdr_color.view;
            color_att.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            mat_att.imageView = images.msaa_mat_id.view;
            mat_att.loadOp = hdr_load;
            mat_att.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            mat_att.resolveImageView = images.mat_id.view;
            mat_att.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            depth_att.imageView = images.msaa_depth.view;
            depth_att.loadOp = main_msaa_started_ ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
            depth_att.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            depth_att.resolveImageView = rt.depth.view;
            depth_att.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
            main_msaa_started_ = true;
        } else {
            color_att.imageView = images.hdr_color.view;
            color_att.loadOp = hdr_load;
            mat_att.imageView = images.mat_id.view;
            mat_att.loadOp = hdr_load;
            depth_att.imageView = rt.depth.view;
            depth_att.loadOp = first_use_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        }
        main_hdr_started_ = true;
    } else if (use_msaa) {
        transition_resource(images.msaa_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.msaa_depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        color_att.imageView = images.msaa_color.view;
        color_att.loadOp = main_msaa_started_ ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_att.resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        color_att.resolveImageView = rt.color.view;
        color_att.resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        depth_att.imageView = images.msaa_depth.view;
        depth_att.loadOp = main_msaa_started_ ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        depth_att.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        depth_att.resolveImageView = rt.depth.view;
        depth_att.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        main_msaa_started_ = true;
    } else {
        color_att.imageView = rt.color.view;
        color_att.loadOp = first_use_color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth_att.imageView = rt.depth.view;
        depth_att.loadOp = first_use_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    }

    const std::array<VkRenderingAttachmentInfo, 2> color_atts = {color_att, mat_att};
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{0, 0}, {rt.color.width, rt.color.height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = use_hdr ? 2u : 1u;
    ri.pColorAttachments = color_atts.data();
    ri.pDepthAttachment = &depth_att;

    sync_rendering_attachments(recording_cmd());
    vkCmdBeginRendering(recording_cmd(), &ri);
    main_pass_state_.reset();
    VkDescriptorSet set0 = descriptors_.set();
    vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
    VkViewport vp{0.0f, 0.0f, static_cast<float>(rt.color.width), static_cast<float>(rt.color.height), 0.0f, 1.0f};
    vkCmdSetViewport(recording_cmd(), 0, 1, &vp);
    recording_frame().in_render_pass = true;
    recording_frame().pass_msaa = use_msaa;
    recording_frame().pass_hdr = use_hdr;
    recording_frame().target_addr = rt.address;
    rt.last_draw = frame_number_;
}

bool VkBackend::upload_texture_2d(VkImageResource &dst, std::uint32_t w, std::uint32_t h, const void *rgba_pixels) {
    ensure_recording();
    end_render_pass();

    const std::size_t bytes = static_cast<std::size_t>(w) * h * 4u;
    auto slice = recording_frame().staging.allocate(bytes, 16);
    if (!slice.ptr) return false;

    if (dst.image == VK_NULL_HANDLE || dst.width != w || dst.height != h) {
        VkImageResource replacement;
        if (!replacement.create(ctx_, &descriptors_, w, h, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
        if (replacement.bindless_slot == 0) {
            replacement.destroy_immediate(ctx_, &descriptors_);
            return false;
        }
        retire_image(dst);
        dst = replacement;
    }

    std::memcpy(slice.ptr, rgba_pixels, bytes);

    transition_resource(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = slice.offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(recording_cmd(), recording_frame().staging.buffer, dst.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    transition_resource(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return true;
}

void VkBackend::apply_state(const gpu::Ge &ge) {
    if (graphics_failed_) return;
    const std::uint64_t sgen = ge.state_generation();
    const std::uint64_t cgen = ge.camera_generation();
    // Fast path: neither GE register state nor world/view camera matrices changed since last triangle.
    if (have_state_ && sgen == last_state_gen_ && cgen == last_cam_gen_) return;
    // Only evaluate camera-facing billboard orientation on depth-tested, non-depth-writing blended draws.
    const bool soft_regs = (ge.reg(kAlphaBlendEnable) & 1u) != 0 && (ge.reg(kZTestEnable) & 1u) != 0 &&
                           (ge.reg(kZWriteDisable) & 1u) != 0;
    bool soft_billboard = false;
    if (soft_regs && (ge.reg(0x1Du) & 1u) == 0) {
        const auto &wm_cur = ge.world_matrix().m;
        const auto &vm_cur = ge.view_matrix().m;
        const float c2x = vm_cur[0] * wm_cur[6] + vm_cur[3] * wm_cur[7] + vm_cur[6] * wm_cur[8];
        const float c2y = vm_cur[1] * wm_cur[6] + vm_cur[4] * wm_cur[7] + vm_cur[7] * wm_cur[8];
        const float c2z = vm_cur[2] * wm_cur[6] + vm_cur[5] * wm_cur[7] + vm_cur[8] * wm_cur[8];
        const float c2xy2 = c2x * c2x + c2y * c2y;
        const float c2z2 = c2z * c2z;
        soft_billboard = (c2z2 > 1e-6f) && (c2xy2 < 0.01f * (c2xy2 + c2z2));
    }
    last_cam_gen_ = cgen;
    if (have_state_ && sgen == last_state_gen_ && soft_billboard == setup_.soft_billboard) return;

    DrawKey key{};
    for (std::size_t i = 0; i < kStateRegs.size(); ++i) key[i] = ge.reg(kStateRegs[i]);
    key[kStateRegs.size()] = static_cast<std::uint32_t>(ge.clut_generation() & 0xFFFFFFFFu);
    key[kStateRegs.size() + 1] = ge.reg(kMaskAlpha);

    last_state_gen_ = sgen;
    if (have_state_ && key == state_key_ && soft_billboard == setup_.soft_billboard) return;
    draw_batch();
    ScopedTimer prof_scope(prof_.enabled, prof_.apply_ns);

    state_key_ = key;
    have_state_ = true;
    setup_ = DrawSetup{};
    setup_.key = key;
    setup_.through = (ge.reg(kVertexType) & 0x800000u) != 0;
    setup_.is_skinned = !setup_.through && (((ge.reg(kVertexType) >> 9u) & 3u) != 0);

    const std::uint32_t fb_addr = ((ge.reg(kFramebufPtr) & 0xFFFFFFu) | ((ge.reg(kFramebufWidth) & 0xFF0000u) << 8u)) & 0x001FFFFFu;
    const std::uint32_t fb_stride = ge.reg(kFramebufWidth) & 0xFFFFu;
    const std::uint32_t fb_fmt = ge.reg(kFramebufPixFormat) & 3u;
    setup_.target = fb_addr;
    ensure_target(fb_addr, fb_stride, fb_fmt, 272u);

    const bool clear = (ge.reg(kClearMode) & 1u) != 0;
    const bool textured = !clear && (ge.reg(kTextureMapEnable) & 1u) != 0;
    {
        const bool ab = (ge.reg(kAlphaBlendEnable) & 1u) != 0;
        const bool zw_off = (ge.reg(kZWriteDisable) & 1u) != 0;
        const std::uint32_t bm = ge.reg(kBlendMode);
        const std::uint32_t bop = (bm >> 8u) & 0xFu;
        const std::uint32_t bdst = (bm >> 4u) & 0xFu;
        const bool dst_one = (bdst == 10u && (ge.reg(kBlendFixedB) & 0xFFFFFFu) == 0xFFFFFFu);
        setup_.is_additive_vfx = !clear && !setup_.through && ab && zw_off && bop == 0u && dst_one;
    }
    if (!setup_.through) {
        if ((ge.reg(0x18u) & 1u) != 0 && !cur_light_in_.has_light0 && !setup_.is_skinned) {
            auto f24 = [](std::uint32_t r) {
                const std::uint32_t bits = r << 8u;
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                return f;
            };
            cur_light_in_.light0_dir[0] = f24(ge.reg(0x63u));
            cur_light_in_.light0_dir[1] = f24(ge.reg(0x64u));
            cur_light_in_.light0_dir[2] = f24(ge.reg(0x65u));
            cur_light_in_.has_light0 = true;
        }
        if (!clear && (ge.reg(kFogEnable) & 1u) != 0) {
            const bool translucent = (ge.reg(kAlphaBlendEnable) & 1u) != 0;
            auto f24 = [](std::uint32_t v) noexcept -> float {
                std::uint32_t bits = (v & 0xFFFFFFu) << 8u;
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                return f;
            };
            const float fog1 = std::fabs(f24(ge.reg(0xCDu)));
            const float fog2 = std::fabs(f24(ge.reg(0xCEu)));
            // Exact PSP GE formula (ge.cpp): v_fog = clamp((view_z + fog1) * fog2, 0, 1).
            // Evaluate fog opacity at 2600 cm AND pull-in of fog_end so both normal Swamp mist (fog_end ~3500)
            // and surging white Swamp fog (fog_end < 2000) are detected reliably across all areas!
            if (fog1 > 10.0f && fog1 < 30000.0f && fog2 > 1e-6f) {
                const float v_far = std::clamp((-2600.0f + fog1) * fog2, 0.0f, 1.0f);
                const float pull_in = std::clamp((5500.0f - fog1) / 3800.0f, 0.0f, 1.0f);
                const float dens = std::max(1.0f - v_far, pull_in * 0.75f);
                if (translucent) {
                    if ((ge.reg(kZTestEnable) & 1u) != 0 && !setup_.is_additive_vfx) {
                        float rgb[3]{};
                        unpack_rgb(ge.reg(kFogColor), rgb);
                        const float neutral = std::min({rgb[0], rgb[1], rgb[2]});
                        const float signal = std::clamp((neutral - 0.35f) / 0.35f, 0.0f, 1.0f) * dens;
                        cur_light_in_.translucent_fog_signal = std::max(cur_light_in_.translucent_fog_signal, signal);
                    }
                } else if (!cur_light_in_.has_psp_fog || dens > cur_light_in_.psp_fog_intensity) {
                    unpack_rgb(ge.reg(kFogColor), cur_light_in_.psp_fog_rgb);
                    cur_light_in_.psp_fog_intensity = dens;
                    cur_light_in_.has_psp_fog = true;
                }
            } else if (!translucent && !cur_light_in_.has_psp_fog) {
                unpack_rgb(ge.reg(kFogColor), cur_light_in_.psp_fog_rgb);
                cur_light_in_.has_psp_fog = true;
            }
        }
    }

    if (textured) {
        const auto info = ge.texture_info();
        setup_.tex_width = static_cast<float>(std::max(info.width, 1u));
        setup_.tex_height = static_cast<float>(std::max(info.height, 1u));

        // Check if texture lives inside an existing RenderTarget (render-to-texture).
        const std::uint32_t tex_vram = info.address & 0x1FFFFFFFu;
        bool rtt_hit = false;
        if (tex_vram >= 0x04000000u && tex_vram < 0x04800000u) {
            const std::uint32_t off = tex_vram & 0x001FFFFFu;
            for (auto &[rt_addr, rt] : targets_) {
                const std::uint32_t bpp = rt.bytes_per_pixel();
                const std::uint32_t rt_bytes = rt.stride * rt.height * bpp;
                if (off >= rt_addr && off < rt_addr + rt_bytes) {
                    if (native_camera_capture_) cur_snap_.unblendable = true;
                    drain_deferred_displays();
                    trace_stalled_target_use("texture", rt_addr, setup_.target);
                    const std::uint32_t rel_px = (off - rt_addr) / bpp;
                    const std::uint32_t oy = rel_px / rt.stride;
                    const std::uint32_t ox = rel_px % rt.stride;
                    setup_.uv_xform[0] = static_cast<float>(info.width) / static_cast<float>(rt.width);
                    setup_.uv_xform[1] = static_cast<float>(info.height) / static_cast<float>(rt.height);
                    setup_.uv_xform[2] = static_cast<float>(ox) / static_cast<float>(rt.width);
                    setup_.uv_xform[3] = static_cast<float>(oy) / static_cast<float>(rt.height);

                    if (rt_addr == setup_.target) {
                        // Self-sampling: copy active target into copy_tex_ to avoid read/write hazard.
                        ensure_recording();
                        end_render_pass();
                        if (copy_tex_.image == VK_NULL_HANDLE || copy_tex_.width != rt.color.width || copy_tex_.height != rt.color.height) {
                            retire_image(copy_tex_);
                            copy_tex_.create(ctx_, &descriptors_, rt.color.width, rt.color.height, VK_FORMAT_R8G8B8A8_UNORM,
                                             VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                             VK_IMAGE_ASPECT_COLOR_BIT);
                        }
                        transition_resource(rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                        transition_resource(copy_tex_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                        VkImageCopy cp{};
                        cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        cp.extent = {rt.color.width, rt.color.height, 1};
                        vkCmdCopyImage(recording_cmd(), rt.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       copy_tex_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
                        transition_resource(copy_tex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                        setup_.tex_slot = copy_tex_.bindless_slot;
                        setup_.self_sampled = true;
                    } else {
                        ensure_recording();
                        end_render_pass();
                        transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                        setup_.tex_slot = rt.color.bindless_slot;
                    }
                    rtt_hit = true;
                    break;
                }
            }
        }

        if (!rtt_hit && info.width > 0 && info.height > 0) {
            // Fast per-frame parameter cache: avoids re-hashing the same monster/terrain texture bytes
            // hundreds of times per frame across skinned multi-part draw calls!
            const bool indexed = info.format >= 4u && info.format <= 7u;
            std::uint64_t param_key = static_cast<std::uint64_t>(info.address) * 1315423911ull ^
                                      (static_cast<std::uint64_t>(info.format) << 40u) ^
                                      (static_cast<std::uint64_t>(info.width) << 20u) ^
                                      static_cast<std::uint64_t>(info.height) ^
                                      (static_cast<std::uint64_t>(info.stride) << 48u) ^
                                      (info.swizzled ? 0x8000000000000000ull : 0u);
            if (indexed) {
                param_key ^= (static_cast<std::uint64_t>(ge.reg(kClutFormat)) * 0x9E3779B97F4A7C15ull) ^
                             (ge.clut_generation() * 0xBF58476D1CE4E5B9ull);
            }
            if (const auto fit = frame_tex_cache_.find(param_key); fit != frame_tex_cache_.end()) {
                if (prof_.enabled) ++prof_.tex_hits;
                setup_.tex_slot = fit->second.tex_slot;
                setup_.pbr_slots = fit->second.pbr_slots;
                setup_.texture_mips = fit->second.texture_mips;
                setup_.linear_override = fit->second.linear_override;
                setup_.is_killcam = fit->second.is_killcam;
                setup_.material_id = fit->second.material_id;
                setup_.tex_data_hash = fit->second.tex_data_hash;
                setup_.tex_clut_hash = fit->second.tex_clut_hash;
                std::copy_n(fit->second.uv_xform, 4, setup_.uv_xform);
            } else {
                if (prof_.enabled) ++prof_.tex_misses;
                // Compute content hash ONCE per unique texture per frame.
                const std::uint64_t h = ge.texture_hash();
                auto build_facts = [&]() {
                    textures::TextureFacts facts{};
                    facts.address = info.address;
                    facts.buffer_width = info.stride;
                    facts.format = info.format;
                    facts.width = info.width;
                    facts.height = info.height;
                    facts.dimension = static_cast<std::uint16_t>(ge.reg(kTexSize0) & 0xFFFFu);
                    facts.clut_format_word = (kClutFormat << 24u) | (ge.reg(kClutFormat) & 0xFFFFFFu);
                    facts.clut = ge.clut_bytes();
                    facts.clut_last_bytes = ge.clut_last_bytes();
                    facts.clut_max_bytes = ge.clut_max_bytes();
                    return facts;
                };
                if (!setup_.through && live_->enhanced_lighting.load(std::memory_order_relaxed)) {
                    const bool blended = (ge.reg(kAlphaBlendEnable) & 1u) != 0;
                    setup_.material_id = static_cast<std::uint8_t>(lighting_.note_texture(
                        h, build_facts(),
                        [&ge](std::uint32_t addr, std::uint32_t sz) { return ge.guest_bytes(addr, sz); },
                        blended, &setup_.tex_data_hash, &setup_.tex_clut_hash));
                }

                // Phase 3: check texture pack (cached by content hash so XXHash never runs on repeated draws).
                std::uint32_t pack_slot = 0;
                // The cache pressure probe must exercise guest uploads even when a pack is configured.
                const bool want_pack = game_texture_cache_limit_ == kMaxCachedTextures &&
                                       pack_streamer_.active() && live_->texture_pack.load(std::memory_order_relaxed);
                if (want_pack) {
                    auto pit = pack_cache_.find(h);
                    const bool need_query = (pit == pack_cache_.end()) ||
                                            (pit->second.pending && pit->second.last_try_frame != frame_number_);
                    if (need_query) {
                        if (prof_.enabled) ++prof_.pack_queries;
                        const textures::TextureFacts facts = build_facts();
                        textures::Filter pfilter = textures::Filter::Auto;
                        bool has_mips = false;
                        bool pending = false;
                        vk::PackPbrSlots pbr_slots{};
                        const std::uint32_t slot = pack_streamer_.lookup_or_queue(
                            ctx_, descriptors_, facts,
                            [&ge](std::uint32_t addr, std::uint32_t sz) { return ge.guest_bytes(addr, sz); },
                            [this]() -> VkCommandBuffer {
                                ensure_recording();
                                end_render_pass();
                                // Pack staging retires on the next graphics signal.
                                recording_frame().ordered_submit_reason = "pack_upload";
                                return recording_cmd();
                            },
                            ctx_.graphics_timeline_value + 1u,
                            frame_number_, has_mips, pfilter, pending, &pbr_slots);
                        PackCacheEntry entry{};
                        entry.slot = slot;
                        entry.pbr_slots = pbr_slots;
                        entry.has_mips = has_mips;
                        entry.linear_override = (pfilter == textures::Filter::Linear);
                        entry.pending = pending;
                        entry.last_try_frame = frame_number_;
                        if (pack_cache_.size() >= kMaxPackCacheEntries) {
                            pack_cache_.clear();
                        }
                        pit = pack_cache_.insert_or_assign(h, entry).first;
                    }
                    if (pit != pack_cache_.end() && pit->second.slot != 0) {
                        pack_slot = pit->second.slot;
                        if (!need_query) pack_streamer_.touch(pack_slot, frame_number_, &pit->second.pbr_slots);
                        setup_.tex_slot = pack_slot;
                        setup_.pbr_slots = pit->second.pbr_slots;
                        setup_.texture_mips = pit->second.has_mips;
                        setup_.linear_override = pit->second.linear_override;
                    }
                }
                if (pack_slot == 0) {
                    std::uint32_t kc_slot = 0;
                    std::uint32_t kc_ox = 0, kc_oy = 0;
                    const bool kc_candidate = setup_.through && info.format <= 3u &&
                                              ((info.stride >= 480u && info.width >= 32u && info.height >= 16u) ||
                                               (info.width >= 480u && info.height >= 256u));
                    if (kc_candidate) {
                        kc_slot = match_killcam_hires(info.address, info.stride, info.width, info.height, info.format,
                                                      info.swizzled, nullptr, kc_ox, kc_oy);
                    }
                    if (kc_slot != 0) {
                        setup_.tex_slot = kc_slot;
                        setup_.uv_xform[0] = static_cast<float>(info.width) / 480.0f;
                        setup_.uv_xform[1] = static_cast<float>(info.height) / 272.0f;
                        setup_.uv_xform[2] = static_cast<float>(kc_ox) / 480.0f;
                        setup_.uv_xform[3] = static_cast<float>(kc_oy) / 272.0f;
                        setup_.linear_override = true;
                        setup_.is_killcam = true;
                    } else {
                        auto it = textures_.find(h);
                        if (it == textures_.end()) {
                            trim_game_texture_cache();
                            decode_buf_.resize(static_cast<std::size_t>(info.width) * info.height);
                            ge.decode_texture(decode_buf_.data());
                            if (kc_candidate) {
                                kc_slot = match_killcam_hires(info.address, info.stride, info.width, info.height, info.format,
                                                              info.swizzled, decode_buf_.data(), kc_ox, kc_oy);
                            }
                            if (kc_slot != 0) {
                                setup_.tex_slot = kc_slot;
                                setup_.uv_xform[0] = static_cast<float>(info.width) / 480.0f;
                                setup_.uv_xform[1] = static_cast<float>(info.height) / 272.0f;
                                setup_.uv_xform[2] = static_cast<float>(kc_ox) / 480.0f;
                                setup_.uv_xform[3] = static_cast<float>(kc_oy) / 272.0f;
                                setup_.linear_override = true;
                                setup_.is_killcam = true;
                            } else {
                                CachedTexture ct{};
                                ct.last_used = frame_number_;
                                if (upload_texture_2d(ct.image, info.width, info.height, decode_buf_.data())) {
                                    it = textures_.emplace(h, std::move(ct)).first;
                                    setup_.tex_slot = it->second.image.bindless_slot;
                                }
                            }
                        } else {
                            it->second.last_used = frame_number_;
                            setup_.tex_slot = it->second.image.bindless_slot;
                        }
                    }
                }
                FrameTexBinding bind{};
                bind.tex_slot = setup_.tex_slot;
                bind.pbr_slots = setup_.pbr_slots;
                bind.texture_mips = setup_.texture_mips;
                bind.linear_override = setup_.linear_override;
                bind.is_killcam = setup_.is_killcam;
                bind.material_id = setup_.material_id;
                bind.tex_data_hash = setup_.tex_data_hash;
                bind.tex_clut_hash = setup_.tex_clut_hash;
                std::copy_n(setup_.uv_xform, 4, bind.uv_xform);
                if (bind.tex_slot != 0) frame_tex_cache_.emplace(param_key, bind);
            }
        }
    }
    const auto RS = [&](std::uint32_t reg) { return key_reg(setup_.key, reg); };
    setup_.soft_billboard = soft_billboard;
    {
        const auto &wm = ge.world_matrix().m;
        const bool rot_identity =
            std::fabs(wm[0] - 1.0f) < 1e-3f && std::fabs(wm[4] - 1.0f) < 1e-3f && std::fabs(wm[8] - 1.0f) < 1e-3f &&
            std::fabs(wm[1]) < 1e-3f && std::fabs(wm[2]) < 1e-3f && std::fabs(wm[3]) < 1e-3f &&
            std::fabs(wm[5]) < 1e-3f && std::fabs(wm[6]) < 1e-3f && std::fabs(wm[7]) < 1e-3f;
        setup_rt_world_identity_ = rot_identity &&
            std::fabs(wm[9]) < 1e-3f && std::fabs(wm[10]) < 1e-3f && std::fabs(wm[11]) < 1e-3f;
    }
    const bool opaque_3d = !setup_.through && (RS(kClearMode) & 1u) == 0 && (RS(kZTestEnable) & 1u) != 0 &&
                           (RS(kAlphaBlendEnable) & 1u) == 0 && (RS(kZWriteDisable) & 1u) == 0 &&
                           is_shown_target(setup_.target);
    const bool want_rt = rt_shadows_.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing);
    setup_is_rt_caster_ = want_rt && opaque_3d;
    setup_rt_world_identity_ = setup_is_rt_caster_ && setup_rt_world_identity_;
    setup_is_shadow_caster_ = !want_rt && sun_shadows_.ready() && want_vk_effect(LiveSettings::kVkEffectSunShadows) &&
                              !active_lighting().active_is_cave() && opaque_3d;
}

bool VkBackend::bind_ge_draw_state(VkCommandBuffer cmd, const DrawSetup &setup, std::uint32_t rt_w, std::uint32_t rt_h,
                                   bool is_soft_particle, bool msaa_4x, bool hdr_3d, float jitter_ndc_x,
                                   float jitter_ndc_y, float mip_lod_bias, VkDeviceAddress &out_params_addr,
                                   PassStateCache &cache, VkDeviceAddress water_params_addr, bool reflection_replay) {
    FrameSlice &f = recording_frame();
    auto pslice = f.params.allocate(sizeof(vk::DrawParams), 16);
    if (!pslice.ptr) return false;
    out_params_addr = pslice.address;

    const auto R = [&](std::uint32_t reg) { return key_reg(setup.key, reg); };
    const bool clear = (R(kClearMode) & 1u) != 0;
    const bool textured = !clear && (R(kTextureMapEnable) & 1u) != 0;
    const bool fog = !clear && !setup.through && (R(kFogEnable) & 1u) != 0;
    const bool alpha_test = !clear && (R(kAlphaTestEnable) & 1u) != 0;
    const std::uint32_t minz = R(kMinZ) & 0xFFFFu, maxz = R(kMaxZ) & 0xFFFFu;
    const bool zrange = !clear && !setup.through && maxz != 0 && (minz != 0 || maxz != 0xFFFFu);

    const bool linear = ((R(kTexFilter) & 0x100u) != 0) ||
                        (live_->smooth_textures.load(std::memory_order_relaxed) && !setup.through) ||
                        setup.linear_override;
    const bool clamp_s = setup.is_killcam || ((R(kTexWrap) & 1u) != 0);
    const bool clamp_t = setup.is_killcam || ((R(kTexWrap) & 0x100u) != 0);
    const int aniso = std::clamp(live_->texture_pack_anisotropy.load(std::memory_order_relaxed), 1, 16);

    vk::DrawParams dp{};
    std::copy_n(setup.uv_xform, 4, dp.uv_xform);
    unpack_rgb(R(kTexEnvColor), dp.env_and_flags);
    dp.env_and_flags[3] = (active_native_sample_ || pacer_.decoupled())
                              ? std::fmod(active_visual_time_sec_, 1000.0f)
                              : (static_cast<float>(frame_number_ % 30000u) + active_anim_phase_) * (1.0f / 30.0f);
    unpack_rgb(R(kFogColor), dp.fog_and_zmin);
    dp.fog_and_zmin[3] = static_cast<float>(minz);
    dp.target_size[0] = static_cast<float>(rt_w);
    dp.target_size[1] = static_cast<float>(rt_h);
    dp.zmax_pad[0] = static_cast<float>(maxz);
    dp.tex_idx = textured ? setup.tex_slot : 0u;
    dp.sampler_idx = vk::BindlessDescriptors::sampler_index(linear, setup.texture_mips, clamp_s, clamp_t, aniso);

    const std::uint32_t func = R(kTexFunc);
    dp.tex_func_bits = (func & 7u) | ((func & 0x100u) ? 8u : 0u) | ((func & 0x10000u) ? 16u : 0u) |
                       (clear ? 32u : 0u) | (textured ? 64u : 0u) | (fog ? 128u : 0u) | (zrange ? 256u : 0u) |
                       (setup.is_skinned ? 2048u : 0u);
    apply_draw_fx_bits(dp, is_soft_particle, setup.is_killcam, R(kBlendMode));
    dp.alpha_bits = alpha_test ? (R(kAlphaTest) & 0xFFFFFFu) : 1u;
    dp.jitter_and_lod[0] = jitter_ndc_x;
    dp.jitter_and_lod[1] = jitter_ndc_y;
    dp.jitter_and_lod[2] = mip_lod_bias;
    dp.jitter_and_lod[3] = (fog && want_vk_effect(LiveSettings::kVkEffectFroxelFog) &&
                            want_vk_effect(LiveSettings::kVkEffectVolumetricFog))
                               ? 1.0f
                               : 0.0f;
    const bool use_forward_water = (water_params_addr != 0u) && !clear && !setup.through;
    // Forward procedural materials (Glacial Ice parallax, Fire, Lava) stay active even when deferred IceCave is bypassed.
    const bool want_pbr_mat = live_->enhanced_lighting.load(std::memory_order_relaxed) &&
                              (live_->vulkan_effects_mask.load(std::memory_order_relaxed) &
                               LiveSettings::kVkEffectPbrMaterials) != 0u;
    dp.pbr_slots[3] = (!clear && !setup.through)
                          ? (static_cast<std::uint32_t>(setup.material_id) | (want_pbr_mat ? 0x400u : 0u))
                          : 0u;
    if (!reflection_replay && !clear && !setup.through && textured &&
        setup.material_id == static_cast<std::uint8_t>(MaterialClass::SplashAtlas) &&
        (R(kAlphaBlendEnable) & 1u) != 0 && (R(kBlendMode) & 0xFFFu) == 0x32u &&
        (R(kZTestEnable) & 1u) != 0 && (R(kZWriteDisable) & 1u) != 0 &&
        want_vk_effect(LiveSettings::kVkEffectWaterReflections)) {
        dp.pbr_slots[3] |= 0x200u;
    }
    if (use_forward_water) {
        dp.pbr_slots[0] = static_cast<std::uint32_t>(water_params_addr & 0xFFFFFFFFull);
        dp.pbr_slots[1] = static_cast<std::uint32_t>(water_params_addr >> 32u);
        const auto mcls = static_cast<MaterialClass>(setup.material_id);
        dp.pbr_slots[2] = ((mcls == MaterialClass::ShallowWater || mcls == MaterialClass::CutoutPuddle) ? 1u : 0u) |
                          ((mcls == MaterialClass::CutoutPuddle) ? 2u : 0u);
    } else if (textured && !clear && !setup.through && want_vk_effect(LiveSettings::kVkEffectPbrMaterials) &&
        (setup.pbr_slots.normal_slot != 0u || setup.pbr_slots.rough_metal_slot != 0u ||
         setup.pbr_slots.emissive_slot != 0u)) {
        dp.pbr_slots[0] = setup.pbr_slots.normal_slot;
        dp.pbr_slots[1] = setup.pbr_slots.rough_metal_slot;
        dp.pbr_slots[2] = setup.pbr_slots.emissive_slot;
        if (active_native_sample_ && cache.has_native_sun_dir) {
            std::copy(cache.native_sun_dir.begin(), cache.native_sun_dir.end(), dp.sun_dir_view);
        } else {
            float sw[3]{0.34f, 0.78f, 0.52f};
            const vk::LightingFrameInput &lin = has_cur_view_mat_ ? cur_light_in_ : last_light_in_;
            active_lighting().resolve_sun_dir_world(lin, sw);
            if (lin.has_view_rot) {
                const float *r = lin.view_rot;
                dp.sun_dir_view[0] = r[0] * sw[0] + r[1] * sw[1] + r[2] * sw[2];
                dp.sun_dir_view[1] = r[3] * sw[0] + r[4] * sw[1] + r[5] * sw[2];
                dp.sun_dir_view[2] = r[6] * sw[0] + r[7] * sw[1] + r[8] * sw[2];
            } else {
                dp.sun_dir_view[0] = sw[0];
                dp.sun_dir_view[1] = sw[1];
                dp.sun_dir_view[2] = sw[2];
            }
            dp.sun_dir_view[3] = active_lighting().active_is_cave() ? 0.0f : 1.0f;
            if (active_native_sample_) {
                std::copy_n(dp.sun_dir_view, 4, cache.native_sun_dir.begin());
                cache.has_native_sun_dir = true;
            }
        }
    }
    std::memcpy(pslice.ptr, &dp, sizeof(dp));

    vk::GePipelineKey pkey{};
    pkey.spec_clear = clear ? 1u : 0u;
    pkey.spec_textured = textured ? 1u : 0u;
    const auto mat_cls_draw = static_cast<MaterialClass>(setup.material_id);
    const bool is_water_mat = (mat_cls_draw == MaterialClass::Water || mat_cls_draw == MaterialClass::ShallowWater);
    pkey.spec_alpha_test = (alpha_test || is_water_mat) ? 1u : 0u;
    pkey.spec_zrange = zrange ? 1u : 0u;
    pkey.msaa_4x = msaa_4x ? 1u : 0u;
    pkey.hdr_3d = hdr_3d ? 1u : 0u;

    VkBool32 blend_en = VK_FALSE;
    VkColorBlendEquationEXT blend_eq{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
    float blend_const[4]{1.0f, 1.0f, 1.0f, 1.0f};
    VkColorComponentFlags write_mask = 0xFu;

    if (clear) {
        const std::uint32_t cm = R(kClearMode);
        const bool rgb = (cm & 0x100u) != 0, alpha = (cm & 0x200u) != 0;
        write_mask = (rgb ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT) : 0u) |
                     (alpha ? VK_COLOR_COMPONENT_A_BIT : 0u);
    } else {
        if ((R(kAlphaBlendEnable) & 1u) != 0) {
            blend_en = VK_TRUE;
            const std::uint32_t mode = R(kBlendMode);
            bool const_a = false, const_b = false;
            const std::uint32_t fix_a = R(kBlendFixedA), fix_b = R(kBlendFixedB);
            VkBlendFactor src = psp_blend_factor(mode & 0xFu, true, fix_a, const_a);
            VkBlendFactor dst = psp_blend_factor((mode >> 4u) & 0xFu, false, fix_b, const_b);
            std::uint32_t constant = const_a ? fix_a : fix_b;
            if (const_a && const_b && (fix_a & 0xFFFFFFu) != (fix_b & 0xFFFFFFu)) {
                dst = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
                constant = fix_a;
            }
            if (const_a || const_b) unpack_rgb(constant, blend_const);
            static constexpr VkBlendOp kOps[6] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                                                  VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_MAX};
            blend_eq.srcColorBlendFactor = src;
            blend_eq.dstColorBlendFactor = dst;
            blend_eq.colorBlendOp = kOps[std::min<std::uint32_t>((mode >> 8u) & 0xFu, 5u)];
        }
        const std::uint32_t mask = R(kMaskRgb);
        const bool keep_alpha = (R(kStencilTestEnable) & 1u) != 0 || (R(kMaskAlpha) & 0xFFu) == 0xFFu;
        write_mask = ((mask & 0xFFu) != 0xFFu ? VK_COLOR_COMPONENT_R_BIT : 0u) |
                     (((mask >> 8u) & 0xFFu) != 0xFFu ? VK_COLOR_COMPONENT_G_BIT : 0u) |
                     (((mask >> 16u) & 0xFFu) != 0xFFu ? VK_COLOR_COMPONENT_B_BIT : 0u) |
                     (!keep_alpha ? VK_COLOR_COMPONENT_A_BIT : 0u);
    }

    const auto mat_cls = static_cast<MaterialClass>(setup.material_id);
    const bool is_non_surface_mat = (mat_cls == MaterialClass::Fire || mat_cls == MaterialClass::WeatherSheet ||
                                     mat_cls == MaterialClass::HazeIgnore || mat_cls == MaterialClass::WaterSparkle);
    const bool z_write = (R(kZWriteDisable) & 1u) == 0;
    // Every depth-writing 3D surface (terrain, sand, cliffs, trees, boats, characters — even when PSP has
    // alpha-blend enabled!) MUST write its own MaterialClass (0 for untagged terrain) so it cleanly overwrites
    // any water plane extending underneath it. Only non-depth-writing overlays/particles skip writing mat_id.
    const bool write_mat = !reflection_replay && hdr_3d && !clear && !setup.through && !is_soft_particle && !is_non_surface_mat &&
                           (z_write || mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater);
    const VkColorComponentFlags mat_write_mask = write_mat ? VK_COLOR_COMPONENT_R_BIT : 0u;
    if (write_mat && (mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater ||
                      mat_cls == MaterialClass::CutoutPuddle)) {
        main_has_water_ = true;
    }

    pkey.mat_write = write_mat ? 1u : 0u;
    pkey.is_water = use_forward_water ? 1u : 0u;
    pkey.spec_proc_mat = (!use_forward_water && !clear && !setup.through && textured && want_pbr_mat &&
                          (mat_cls == MaterialClass::Ice ||
                           (mat_cls == MaterialClass::Fire && setup.is_additive_vfx) ||
                           mat_cls == MaterialClass::Lava))
                             ? 1u
                             : 0u;
    pkey.blend_enable = blend_en ? 1u : 0u;
    pkey.color_op = static_cast<std::uint8_t>(blend_eq.colorBlendOp);
    pkey.src_factor = static_cast<std::uint8_t>(blend_eq.srcColorBlendFactor);
    pkey.dst_factor = static_cast<std::uint8_t>(blend_eq.dstColorBlendFactor);
    pkey.color_mask = static_cast<std::uint8_t>(write_mask);

    VkPipeline pipe = pipelines_.get_ge_pipeline(ctx_, pkey);
    if (!pipe) return false;
    if (use_forward_water && prof_.enabled) ++prof_.water_batches;
    if (pipe != cache.pipe) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        cache.pipe = pipe;
    }

    const std::uint32_t sx1 = R(kScissor1) & 0x3FFu, sy1 = (R(kScissor1) >> 10u) & 0x3FFu;
    const std::uint32_t sx2 = std::min(R(kScissor2) & 0x3FFu, rt_w - 1u);
    const std::uint32_t sy2 = std::min((R(kScissor2) >> 10u) & 0x3FFu, rt_h - 1u);
    VkRect2D scissor{{0, 0}, {0, 0}};
    if (sx1 <= sx2 && sy1 <= sy2) {
        if (reflection_replay) {
            scissor.offset = {static_cast<std::int32_t>(sx1) * scale_ / 2, static_cast<std::int32_t>(sy1) * scale_ / 2};
            scissor.extent = {std::max(1u, (sx2 - sx1 + 1u) * static_cast<std::uint32_t>(scale_) / 2u),
                              std::max(1u, (sy2 - sy1 + 1u) * static_cast<std::uint32_t>(scale_) / 2u)};
        } else {
            scissor.offset = {static_cast<std::int32_t>(sx1) * scale_, static_cast<std::int32_t>(sy1) * scale_};
            scissor.extent = {(sx2 - sx1 + 1u) * static_cast<std::uint32_t>(scale_),
                              (sy2 - sy1 + 1u) * static_cast<std::uint32_t>(scale_)};
        }
    }
    if (!cache.has_scissor || scissor.offset.x != cache.scissor.offset.x || scissor.offset.y != cache.scissor.offset.y ||
        scissor.extent.width != cache.scissor.extent.width || scissor.extent.height != cache.scissor.extent.height) {
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        cache.scissor = scissor;
        cache.has_scissor = true;
    }

    VkBool32 depth_test = VK_FALSE;
    VkBool32 depth_write = VK_FALSE;
    VkCompareOp depth_op = VK_COMPARE_OP_ALWAYS;
    if (clear) {
        depth_test = VK_TRUE;
        depth_op = VK_COMPARE_OP_ALWAYS;
        depth_write = (R(kClearMode) & 0x400u) != 0 ? VK_TRUE : VK_FALSE;
    } else if ((R(kZTestEnable) & 1u) != 0) {
        static constexpr VkCompareOp kOps[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL,
                                                VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL,
                                                VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL};
        depth_test = VK_TRUE;
        depth_op = kOps[R(kZTest) & 7u];
        depth_write = (R(kZWriteDisable) & 1u) == 0 ? VK_TRUE : VK_FALSE;
    }
    if (!cache.has_depth || depth_test != cache.depth_test) {
        vkCmdSetDepthTestEnable(cmd, depth_test);
        cache.depth_test = depth_test;
    }
    if (!cache.has_depth || depth_op != cache.depth_op) {
        vkCmdSetDepthCompareOp(cmd, depth_op);
        cache.depth_op = depth_op;
    }
    if (!cache.has_depth || depth_write != cache.depth_write) {
        vkCmdSetDepthWriteEnable(cmd, depth_write);
        cache.depth_write = depth_write;
    }
    cache.has_depth = true;

    if (!cache.has_blend_const || std::memcmp(blend_const, cache.blend_const, sizeof(blend_const)) != 0) {
        vkCmdSetBlendConstants(cmd, blend_const);
        std::memcpy(cache.blend_const, blend_const, sizeof(blend_const));
        cache.has_blend_const = true;
    }
    if (ctx_.caps.extended_dynamic_state3) {
        const std::uint32_t att_n = hdr_3d ? 2u : 1u;
        const bool mrt_changed = !cache.has_eds3 || (hdr_3d != cache.eds3_mrt);
        if (mrt_changed || blend_en != cache.blend_en) {
            const VkBool32 bens[2] = {blend_en, VK_FALSE};
            vkCmdSetColorBlendEnableEXT(cmd, 0, att_n, bens);
            cache.blend_en = blend_en;
        }
        if (mrt_changed || std::memcmp(&blend_eq, &cache.blend_eq, sizeof(blend_eq)) != 0) {
            const VkColorBlendEquationEXT id_eq{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
            const VkColorBlendEquationEXT eqs[2] = {blend_eq, id_eq};
            vkCmdSetColorBlendEquationEXT(cmd, 0, att_n, eqs);
            cache.blend_eq = blend_eq;
        }
        if (mrt_changed || write_mask != cache.write_mask || (hdr_3d && mat_write_mask != cache.mat_write_mask)) {
            const VkColorComponentFlags masks[2] = {write_mask, mat_write_mask};
            vkCmdSetColorWriteMaskEXT(cmd, 0, att_n, masks);
            cache.write_mask = write_mask;
            cache.mat_write_mask = mat_write_mask;
        }
        cache.eds3_mrt = hdr_3d;
        cache.has_eds3 = true;
    }
    return true;
}

void VkBackend::draw_batch() {
    if (graphics_failed_) {
        batch_.clear();
        return;
    }
    if (batch_.empty()) return;
    if (prof_.enabled) ++prof_.batches;
    ScopedTimer prof_scope(prof_.enabled, prof_.batch_ns);
    auto rt_it = targets_.find(setup_.target);
    if (rt_it == targets_.end()) {
        batch_.clear();
        return;
    }
    RenderTarget &rt = rt_it->second;
    const auto R = [&](std::uint32_t reg) { return key_reg(setup_.key, reg); };
    const bool clear = (R(kClearMode) & 1u) != 0;

    const bool deferred = !replaying_display_ && (defer_busy_display_ || native_defer_guest_post_) &&
                          capture_deferred_batch(rt, clear);
    const bool main_rt_skipped = deferred ||
        (!replaying_display_ && !main_display_replayed_ && pacer_.decoupled() && interp_can_blend_);
    const int aa = effective_aa_mode();

    if (!clear && is_shown_target(setup_.target)) {
        if (!setup_.through) {
            frame_had_3d_ = true;
            if (!main_rt_skipped && aa == LiveSettings::kAaTaa && !main_taa_jitter_set_) {
                float jx = 0.0f, jy = 0.0f;
                get_taa_jitter(taa_sample_idx_++, jx, jy);
                const std::uint32_t sw = std::min(480u, rt.width) * static_cast<std::uint32_t>(scale_);
                const std::uint32_t sh = std::min(272u, rt.height) * static_cast<std::uint32_t>(scale_);
                main_taa_jitter_ndc_[0] = jx * 2.0f / static_cast<float>(rt.color.width);
                main_taa_jitter_ndc_[1] = jy * 2.0f / static_cast<float>(rt.color.height);
                main_taa_jitter_uv_[0] = jx / static_cast<float>(std::max(sw, 1u));
                main_taa_jitter_uv_[1] = jy / static_cast<float>(std::max(sh, 1u));
                main_taa_jitter_set_ = true;
            }
        } else if (frame_had_3d_ && !setup_.self_sampled) {
            // Skip redundant 5th post-3D pass on main_rt when frame-gen is actively presenting interp_rt_!
            if (!lit_3d_this_frame_ && !main_rt_skipped) {
                const bool had_hdr = main_hdr_started_;
                end_render_pass();
                std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> vlights{};
                if (has_cur_view_mat_ && !pacer_.decoupled()) {
                    if (rt_shadows_.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing)) {
                        ensure_recording();
                        end_render_pass();
                        // Guest BVH scratch can retire on the next graphics signal.
                        recording_frame().ordered_submit_reason = "bvh_scratch";
                        rt_shadows_.update_bvh(recording_cmd(), ctx_, effect_slot_, cur_rt_static_verts_,
                                               cur_rt_static_batches_, cur_rt_dyn_verts_, cur_view_mat_.data());
                        sun_shadows_.invalidate();
                    } else {
                        rt_shadows_.invalidate();
                        render_sun_shadow_pass(cur_view_mat_, cur_light_in_, cur_shadow_verts_, cur_shadow_batches_);
                    }
                }
                const std::uint32_t vl_count = has_cur_view_mat_
                                                   ? build_view_lights(cur_view_mat_, cur_vfx_lights_, vlights)
                                                   : 0u;
                apply_post_3d(rt, cur_light_in_, nullptr, false, false, main_taa_jitter_uv_, had_hdr,
                              vlights.data(), vl_count, has_cur_view_mat_ ? &cur_view_mat_ : nullptr);
                lit_3d_this_frame_ = true;
            }
            main_3d_finished_ = true;
            if (!main_rt_skipped && !captured_clean_3d_) {
                capture_clean_3d_snapshot(rt);
            }
        }
    }

    const auto mat_cls = static_cast<MaterialClass>(setup_.material_id);
    const bool is_untex_rain_streak = !clear && active_lighting().active_weather_is_rain() &&
                                      !(R(kTextureMapEnable) & 1u) && (R(kAlphaBlendEnable) & 1u) &&
                                      (((R(kBlendMode) >> 8u) & 0xFu) == 0u) &&
                                      (R(kZWriteDisable) & 1u) && is_shown_target(setup_.target) &&
                                      setup_.through && batch_.size() >= 24u;
    if (!replaying_display_ && !clear && (mat_cls == MaterialClass::WeatherSheet || is_untex_rain_streak) &&
        want_vk_effect(LiveSettings::kVkEffectWeather)) {
        batch_.clear();
        cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
        cur_shadow_batch_start_ = static_cast<std::uint32_t>(cur_shadow_verts_.size());
        cur_rt_static_batch_start_ = static_cast<std::uint32_t>(cur_rt_static_verts_.size());
        return;
    }
    const std::uint32_t bm_raw = R(kBlendMode);
    const bool is_add_blend = is_water_overlay_blend(R(kAlphaBlendEnable), bm_raw, R(kBlendFixedB));
    const bool want_modern_water = want_vk_effect(LiveSettings::kVkEffectWaterReflections) &&
                                   !active_lighting().active_is_snowy_peak();
    const bool is_water_surf = !clear && !setup_.through && is_shown_target(setup_.target) &&
                               (mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater ||
                                mat_cls == MaterialClass::CutoutPuddle);
    const bool is_water_sparkle = !clear && !setup_.through && is_shown_target(setup_.target) &&
                                  mat_cls == MaterialClass::WaterSparkle && is_add_blend;
    // Only apply Soft Particles to unculled camera-facing billboards (MV col 2 aligned to view +-Z),
    // never to world-space terrain/floor/cave transition layers!
    const bool is_soft_particle = !clear && !setup_.through && is_shown_target(setup_.target) &&
                                  !is_water_surf && !is_water_sparkle && setup_.soft_billboard &&
                                  want_vk_effect(LiveSettings::kVkEffectSoftParticles);
    if (!main_rt_skipped && is_soft_particle && !main_depth_snapped_) {
        snapshot_soft_depth(rt);
        main_depth_snapped_ = true;
    }

    if (!clear && setup_.through && is_shown_target(setup_.target) && !frame_had_3d_) {
        // A menu (e.g. Character Select) can draw its 2D backdrop to the SDR framebuffer before a 3D model.
        // Starting a separate HDR/MSAA color attachment for the model would discard that backdrop.
        main_backdrop_target_ = setup_.target;
        main_hdr_started_ = false;
        main_msaa_started_ = false;
    }

    const bool separate_3d_color = !main_rt_skipped && is_shown_target(setup_.target) &&
                                   setup_.target != main_backdrop_target_ &&
                                   !main_3d_finished_ && (!setup_.through || clear);
    const bool use_main_msaa = separate_3d_color && (aa == LiveSettings::kAaMsaa4x);
    const bool use_main_hdr = separate_3d_color && want_enhanced_3d_hdr();
    VkDeviceAddress water_params_addr = 0u;
    if (is_water_surf && want_modern_water && !main_rt_skipped && !main_3d_finished_) {
        if (!main_water_snapped_) {
            main_water_snapped_ = snapshot_water_bg(rt, use_main_hdr);
        }
        if (main_water_snapped_) {
            if (main_water_params_addr_ == 0u) {
                auto wslice = recording_frame().params.allocate(sizeof(vk::WaterFrameParams), 16);
                if (wslice.ptr) {
                    vk::WaterFrameParams wp{};
                    const float vp_w = static_cast<float>(std::min(480u, rt.width) * static_cast<std::uint32_t>(scale_));
                    const float vp_h = static_cast<float>(std::min(272u, rt.height) * static_cast<std::uint32_t>(scale_));
                    const float elapsed_sec = pacer_.decoupled() ? active_visual_time_sec_
                                                     : (static_cast<float>(frame_number_) * (1.0f / 30.0f));
                    const vk::LightingFrameInput &lin = has_cur_view_mat_ ? cur_light_in_ : last_light_in_;
                    active_lighting().fill_water_frame_params(wp, lin, has_cur_view_mat_ ? cur_view_mat_.data() : nullptr,
                                                      vp_w, vp_h, elapsed_sec,
                                                      scratch().water_bg_color.bindless_slot, scratch().water_bg_depth.bindless_slot);
                    std::memcpy(wslice.ptr, &wp, sizeof(wp));
                    main_water_params_addr_ = wslice.address;
                }
            }
            water_params_addr = main_water_params_addr_;
        }
    }
    // When 120+ Hz frame-gen is actively presenting interp_rt_, skip rasterizing the discarded 5th pass
    // (clear, 3D, AND HUD) into main_rt so the CPU display list overlaps 100% in parallel with the GPU!
    // Also skip flat 2D crossed PSP flame quads when replaced by true 3D volumetric raymarched fire.
    const bool replace_2d_fire = !clear && !setup_.through && is_shown_target(setup_.target) &&
                                 mat_cls == MaterialClass::Fire && setup_.is_additive_vfx &&
                                 want_vk_effect(LiveSettings::kVkEffectPbrMaterials);
    const bool skip_main_3d_draw =
        (main_rt_skipped && is_shown_target(setup_.target) && !setup_.self_sampled) || replace_2d_fire;
    if (!skip_main_3d_draw) {
        if (stall_trace_until_.time_since_epoch().count() != 0 && stall_trace_target_ == UINT32_MAX &&
            !recording_frame().recording && std::chrono::steady_clock::now() < stall_trace_until_ && !gpu_frame_slot_ready()) {
            stall_trace_target_ = setup_.target;
            std::fprintf(stderr,
                         "[vk][stall-draw] signal=%llu frame=%llu list_segment=%08x command=%08x "
                         "target=%06x size=%ux%u shown=%d through=%d clear=%d self_sampled=%d "
                         "interp_ready=%d skip_shown=%d vertices=%zu\n",
                         static_cast<unsigned long long>(guest_slot_signal()),
                         static_cast<unsigned long long>(frame_number_), stall_batch_list_, stall_batch_command_,
                         setup_.target, rt.width, rt.height, is_shown_target(setup_.target), setup_.through,
                         clear, setup_.self_sampled, interp_can_blend_, main_rt_skipped, batch_.size());
        }
        begin_target_pass(rt, use_main_msaa, use_main_hdr);
    } else {
        rt.last_draw = frame_number_;
    }

    // Quest HUD detection, HUD scaling, and widescreen 2D aspect preservation (single tight pass).
    float hud_scale = 1.0f, hud_ax = 0.0f, hud_ay = 0.0f;
    float wide_scale = 1.0f, wide_ax = 240.0f;
    if (!replaying_display_ && setup_.through && !clear && !setup_.self_sampled && is_shown_target(setup_.target)) {
        float x1 = 1e9f, y1 = 1e9f, x2 = -1e9f, y2 = -1e9f;
        for (const GpuVertex &v : batch_) {
            x1 = std::min(x1, v.x);
            y1 = std::min(y1, v.y);
            x2 = std::max(x2, v.x);
            y2 = std::max(y2, v.y);
        }
        const bool whole_screen = setup_.is_killcam || (x2 - x1 >= 448.0f && y2 - y1 >= 16.0f) || (y2 - y1 >= 256.0f);
        if (!whole_screen) {
            constexpr float kHudClock[4] = {8.0f, 8.0f, 60.0f, 56.0f};
            const bool is_clock = std::fabs(x1 - kHudClock[0]) < 1.5f && std::fabs(y1 - kHudClock[1]) < 1.5f &&
                                  x2 >= kHudClock[2] - 1.5f && y2 >= kHudClock[3] - 1.5f && y2 <= 160.0f;
            if (hud_layer_ == gpu::DrawInfo::kNoLayer && is_clock) {
                hud_layer_ = cur_layer_;
                quest_hud_this_flip_ = true;
            }
            const int hud_pct = std::clamp(live_->hud_size.load(std::memory_order_relaxed), 50, 100);
            if (hud_layer_ != gpu::DrawInfo::kNoLayer) {
                if (cur_layer_ == hud_layer_) {
                    hud_scale = static_cast<float>(hud_pct) / 100.0f;
                    hud_ax = 0.0f;
                    hud_ay = 0.0f;
                    if (frame_stretch_ > 1.0f) { wide_scale = 1.0f / frame_stretch_; wide_ax = 0.0f; }
                } else if (cur_layer_ == hud_layer_ + 1u && x1 >= 240.0f) {
                    hud_scale = static_cast<float>(hud_pct) / 100.0f;
                    hud_ax = 480.0f;
                    hud_ay = y1 < 180.0f ? 0.0f : 272.0f;
                    if (frame_stretch_ > 1.0f) { wide_scale = 1.0f / frame_stretch_; wide_ax = 480.0f; }
                } else if (frame_stretch_ > 1.0f) {
                    wide_scale = 1.0f / frame_stretch_;
                    wide_ax = 240.0f;
                }
            } else if (frame_stretch_ > 1.0f) {
                wide_scale = 1.0f / frame_stretch_;
                wide_ax = 240.0f;
            }
            if (hud_scale != 1.0f || wide_scale != 1.0f) {
                for (GpuVertex &v : batch_) {
                    const float hx = hud_ax + (v.x - hud_ax) * hud_scale;
                    const float hy = hud_ay + (v.y - hud_ay) * hud_scale;
                    v.x = wide_ax + (hx - wide_ax) * wide_scale;
                    v.y = hy;
                }
            }
        }
    }

    if (deferred && !replace_2d_fire) {
        auto &display = *deferred_display_;
        display.batches.push_back({setup_, static_cast<std::uint32_t>(display.vertices.size()),
                                   static_cast<std::uint32_t>(batch_.size()), false});
        display.vertices.insert(display.vertices.end(), batch_.begin(), batch_.end());
        if (display.native_trial) {
            const std::array slots{setup_.tex_slot, setup_.pbr_slots.normal_slot,
                                   setup_.pbr_slots.rough_metal_slot, setup_.pbr_slots.emissive_slot};
            for (const auto slot : slots)
                if (slot != 0u) display.texture_slots.set(slot);
        }
        if (pace_trace_) pace_deferred_bytes_ += batch_.size() * sizeof(GpuVertex);
    }

    if (!skip_main_3d_draw) {
        FrameSlice &f = recording_frame();
        const std::size_t vbytes = batch_.size() * sizeof(GpuVertex);
        auto vslice = f.vertices.allocate(vbytes, 16);
        if (!vslice.ptr) {
            if (prof_.enabled) ++prof_.dropped_vertex_batches;
            batch_.clear();
            return;
        }
        std::memcpy(vslice.ptr, batch_.data(), vbytes);

        VkCommandBuffer cmd = recording_cmd();
        VkDeviceAddress params_addr = 0;
        const bool apply_main_taa_jitter = main_taa_jitter_set_ && !clear && !setup_.through && is_shown_target(setup_.target);
        if (!bind_ge_draw_state(cmd, setup_, rt.width, rt.height, is_soft_particle, recording_frame().pass_msaa, recording_frame().pass_hdr,
                                apply_main_taa_jitter ? main_taa_jitter_ndc_[0] : 0.0f,
                                apply_main_taa_jitter ? main_taa_jitter_ndc_[1] : 0.0f,
                                apply_main_taa_jitter ? -0.5f : 0.0f,
                                params_addr, main_pass_state_, water_params_addr)) {
            batch_.clear();
            return;
        }

        const VkDeviceSize voff = vslice.offset;
        vkCmdBindVertexBuffers(cmd, 0, 1, &f.vertices.buffer, &voff);

        vk::DrawPush push{params_addr, 0u};
        vkCmdPushConstants(cmd, pipelines_.ge_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(push), &push);
        vkCmdDraw(cmd, static_cast<std::uint32_t>(batch_.size()), 1, 0, 0);
        rt.content_scene = replaying_display_ ? replaying_scene_ : frame_number_ + 1u;
    }

    if (replaying_display_) {
        batch_.clear();
        return;
    }

    if (captures_scene()) {
        if (setup_.self_sampled || (native_camera_capture_ && setup_.is_killcam)) cur_snap_.unblendable = true;
        RecordedBatch rb{};
        rb.setup = setup_;
        const std::uint32_t raw_cnt = static_cast<std::uint32_t>(cur_snap_.raw_verts.size()) - cur_raw_batch_start_;
        if (cur_draw_eligible_ && !clear && !setup_.through && raw_cnt > 0) {
            rb.use_gpu_raw = true;
            rb.v_offset = cur_raw_batch_start_;
            rb.v_count = raw_cnt;
        } else {
            rb.use_gpu_raw = false;
            rb.v_offset = static_cast<std::uint32_t>(cur_snap_.flat_verts.size());
            rb.v_count = static_cast<std::uint32_t>(batch_.size());
            cur_snap_.flat_verts.insert(cur_snap_.flat_verts.end(), batch_.begin(), batch_.end());
        }
        cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
        cur_snap_.batches.push_back(rb);
        if (native_camera_capture_ && !cur_snap_.unblendable) {
            const std::array slots{setup_.tex_slot, setup_.pbr_slots.normal_slot,
                                   setup_.pbr_slots.rough_metal_slot, setup_.pbr_slots.emissive_slot};
            for (const auto slot : slots)
                if (slot != 0u) cur_snap_.texture_slots.set(slot);
        }
    }

    if (cur_shadow_verts_.size() > cur_shadow_batch_start_) {
        vk::ShadowBatch sb{};
        sb.v_offset = cur_shadow_batch_start_;
        sb.v_count = static_cast<std::uint32_t>(cur_shadow_verts_.size()) - cur_shadow_batch_start_;
        const bool textured = (R(kTextureMapEnable) & 1u) != 0;
        const bool alpha_test = (R(kAlphaTestEnable) & 1u) != 0;
        const bool clamp_s = (R(kTexWrap) & 1u) != 0;
        const bool clamp_t = (R(kTexWrap) & 0x100u) != 0;
        sb.tex_slot = textured ? setup_.tex_slot : 0u;
        sb.sampler_idx = vk::BindlessDescriptors::sampler_index(false, false, clamp_s, clamp_t, 1);
        sb.alpha_bits = alpha_test ? (R(kAlphaTest) & 0xFFFFFFu) : 1u;
        sb.textured = textured ? 1u : 0u;
        std::copy_n(setup_.uv_xform, 4, sb.uv_xform);
        cur_shadow_batches_.push_back(sb);
        cur_shadow_batch_start_ = static_cast<std::uint32_t>(cur_shadow_verts_.size());
    }

    if (cur_rt_static_verts_.size() > cur_rt_static_batch_start_) {
        const std::uint32_t v_off = cur_rt_static_batch_start_;
        const std::uint32_t v_cnt = static_cast<std::uint32_t>(cur_rt_static_verts_.size()) - v_off;
        bool is_moving_prop = false;
        if (!setup_rt_world_identity_ && v_cnt >= 3u) {
            float minx = cur_rt_static_verts_[v_off].x, maxx = minx;
            float miny = cur_rt_static_verts_[v_off].y, maxy = miny;
            float minz = cur_rt_static_verts_[v_off].z, maxz = minz;
            for (std::uint32_t i = v_off + 1u; i < v_off + v_cnt; ++i) {
                const auto &p = cur_rt_static_verts_[i];
                if (p.x < minx) minx = p.x; else if (p.x > maxx) maxx = p.x;
                if (p.y < miny) miny = p.y; else if (p.y > maxy) maxy = p.y;
                if (p.z < minz) minz = p.z; else if (p.z > maxz) maxz = p.z;
            }
            const float ext = std::max({maxx - minx, maxy - miny, maxz - minz});
            if (ext < 220.0f) {
                // Small non-identity rigid mesh (weapon, shield, prop): route to dynamic BLAS so it never ghosts in zone cache.
                is_moving_prop = true;
                if (cur_rt_dyn_verts_.size() + v_cnt <= 150000u) {
                    cur_rt_dyn_verts_.insert(cur_rt_dyn_verts_.end(),
                                             cur_rt_static_verts_.begin() + v_off,
                                             cur_rt_static_verts_.end());
                }
                cur_rt_static_verts_.resize(v_off);
            }
        }
        if (!is_moving_prop && v_cnt >= 3u) {
            cur_rt_static_batches_.push_back({v_off, v_cnt});
        }
        cur_rt_static_batch_start_ = static_cast<std::uint32_t>(cur_rt_static_verts_.size());
    }

    if (setup_.is_additive_vfx && batch_world_cnt_ >= 12u && is_shown_target(setup_.target) &&
        cur_vfx_lights_.size() < 32u) {
        const float inv_n = 1.0f / static_cast<float>(batch_world_cnt_);
        const float cx = batch_world_sum_[0] * inv_n;
        const float cy = batch_world_sum_[1] * inv_n;
        const float cz = batch_world_sum_[2] * inv_n;
        float cr = std::clamp(batch_col_sum_[0] * inv_n / 255.0f, 0.0f, 1.0f);
        float cg = std::clamp(batch_col_sum_[1] * inv_n / 255.0f, 0.0f, 1.0f);
        float cb = std::clamp(batch_col_sum_[2] * inv_n / 255.0f, 0.0f, 1.0f);
        const float cmax = std::max({cr, cg, cb});
        const float cmin = std::min({cr, cg, cb});
        const float sat = cmax > 1e-4f ? (cmax - cmin) / cmax : 0.0f;
        // Require vivid chromatic VFX (fire, flames, lightning, elemental bursts) so neutral-white
        // water splashes and running dust puffs NEVER spawn strobing point lights at the hunter's feet!
        if (cmax > 0.34f && sat > 0.18f) {
            // Exclude hunter-attached status/charge auras (Poison bubbles, Hammer charge, Demon Mode) from
            // spawning dynamic point lights so they never flood the ground or air with a giant neon halo!
            bool near_hunter = false;
            if (cur_light_in_.fog_camera.has_hunter_feet) {
                const float hx = cx - cur_light_in_.fog_camera.hunter_feet[0];
                const float hz = cz - cur_light_in_.fog_camera.hunter_feet[2];
                near_hunter = (hx * hx + hz * hz) < (145.0f * 145.0f);
            }
            if (!near_hunter) {
                const float intensity = std::clamp(0.16f + cmax * 0.10f + sat * 0.06f, 0.16f, 0.32f);
                const float radius = 95.0f + std::min<float>(static_cast<float>(batch_world_cnt_) * 0.45f, 60.0f);
                const float max_merged = 0.40f;
                bool merged = false;
                for (auto &ex : cur_vfx_lights_) {
                    const float dx = ex.world_pos[0] - cx;
                    const float dy = ex.world_pos[1] - cy;
                    const float dz = ex.world_pos[2] - cz;
                    if (dx * dx + dy * dy + dz * dz < 140.0f * 140.0f) {
                        ex.world_pos[0] = 0.5f * (ex.world_pos[0] + cx);
                        ex.world_pos[1] = 0.5f * (ex.world_pos[1] + cy);
                        ex.world_pos[2] = 0.5f * (ex.world_pos[2] + cz);
                        ex.color[0] = std::max(ex.color[0], cr);
                        ex.color[1] = std::max(ex.color[1], cg);
                        ex.color[2] = std::max(ex.color[2], cb);
                        ex.intensity = std::min(max_merged, std::max(ex.intensity, intensity) + 0.03f);
                        ex.radius = std::max(ex.radius, radius);
                        merged = true;
                        break;
                    }
                }
                if (!merged) {
                    SemanticPointLight pl{};
                    pl.world_pos[0] = cx;
                    pl.world_pos[1] = cy;
                    pl.world_pos[2] = cz;
                    pl.radius = radius;
                    pl.color[0] = cr;
                    pl.color[1] = cg;
                    pl.color[2] = cb;
                    pl.intensity = intensity;
                    cur_vfx_lights_.push_back(pl);
                }
            }
        }
    }
    if (mat_cls == MaterialClass::Fire && setup_.is_additive_vfx && batch_world_cnt_ >= 6u &&
        is_shown_target(setup_.target) && want_vk_effect(LiveSettings::kVkEffectPbrMaterials)) {
        const float fx = 0.5f * (batch_world_min_[0] + batch_world_max_[0]);
        const float fby = batch_world_min_[1];
        const float fz = 0.5f * (batch_world_min_[2] + batch_world_max_[2]);
        const float frad = std::clamp(0.5f * std::max(batch_world_max_[0] - batch_world_min_[0],
                                                      batch_world_max_[2] - batch_world_min_[2]),
                                      3.0f, 110.0f);
        const float fhgt = std::clamp(batch_world_max_[1] - batch_world_min_[1], 6.0f, 200.0f);
        bool merged = false;
        for (std::uint32_t fi = 0u; fi < cur_light_in_.fire_volume_count; ++fi) {
            auto &ex = cur_light_in_.fire_volumes[fi];
            const float dx = ex.x - fx;
            const float dz = ex.z - fz;
            // Scale merge radius to the flame's own size so nearby tiny candles stay separate!
            const float merge_r = std::min(30.0f, std::max(frad, ex.radius) * 0.85f);
            const float merge_y = std::min(55.0f, std::max(fhgt, ex.height) * 0.90f);
            if (dx * dx + dz * dz < merge_r * merge_r && std::fabs(ex.base_y - fby) < merge_y) {
                ex.x = 0.5f * (ex.x + fx);
                ex.z = 0.5f * (ex.z + fz);
                ex.base_y = std::min(ex.base_y, fby);
                ex.radius = std::max(ex.radius, frad);
                ex.height = std::max(ex.height, fhgt);
                merged = true;
                break;
            }
        }
        if (!merged && cur_light_in_.fire_volume_count < vk::LightingFrameInput::kMaxFireVolumes) {
            cur_light_in_.fire_volumes[cur_light_in_.fire_volume_count++] = {fx, fby, fz, frad, fhgt};
        }
    }
    batch_world_sum_[0] = batch_world_sum_[1] = batch_world_sum_[2] = 0.0f;
    batch_world_min_[0] = batch_world_min_[1] = batch_world_min_[2] = 1e20f;
    batch_world_max_[0] = batch_world_max_[1] = batch_world_max_[2] = -1e20f;
    batch_col_sum_[0] = batch_col_sum_[1] = batch_col_sum_[2] = 0.0f;
    batch_world_cnt_ = 0u;
    if (setup_.is_skinned && batch_skin_cnt_ >= 6u && is_shown_target(setup_.target)) {
        const float acx = 0.5f * (batch_skin_min_[0] + batch_skin_max_[0]);
        const float afy = batch_skin_min_[1];
        const float acz = 0.5f * (batch_skin_min_[2] + batch_skin_max_[2]);
        const float arad = std::clamp(0.5f * std::max(batch_skin_max_[0] - batch_skin_min_[0],
                                                      batch_skin_max_[2] - batch_skin_min_[2]) + 35.0f,
                                      68.0f, 240.0f);
        bool merged = false;
        for (std::uint32_t ai = 0u; ai < cur_light_in_.fog_actor_count; ++ai) {
            auto &ex = cur_light_in_.fog_actors[ai];
            const float dx = ex.x - acx;
            const float dz = ex.z - acz;
            if (dx * dx + dz * dz < 115.0f * 115.0f) {
                ex.x = 0.5f * (ex.x + acx);
                ex.z = 0.5f * (ex.z + acz);
                ex.foot_y = std::min(ex.foot_y, afy);
                ex.radius = std::max(ex.radius, arad);
                merged = true;
                break;
            }
        }
        if (!merged && cur_light_in_.fog_actor_count < vk::FroxelFog::kMaxActors) {
            cur_light_in_.fog_actors[cur_light_in_.fog_actor_count++] = {acx, afy, acz, arad};
        }
    }
    batch_skin_min_[0] = batch_skin_min_[1] = batch_skin_min_[2] = 1e20f;
    batch_skin_max_[0] = batch_skin_max_[1] = batch_skin_max_[2] = -1e20f;
    batch_skin_cnt_ = 0u;
    if (wtrace_.active_frame && !clear && !setup_.through && is_shown_target(setup_.target) && !batch_.empty()) {
        const bool bl = (R(kAlphaBlendEnable) & 1u) != 0;
        const bool zt = (R(kZTestEnable) & 1u) != 0;
        const bool zw = (R(kZWriteDisable) & 1u) == 0;
        const bool at = (R(kAlphaTestEnable) & 1u) != 0;
        const std::uint32_t bm = R(kBlendMode);
        const std::uint32_t tf = R(kTexFunc);
        const float dy = wtrace_.wcnt > 0u ? (wtrace_.wmax[1] - wtrace_.wmin[1]) : -1.0f;
        const float dxz = wtrace_.wcnt > 0u
                              ? std::max(wtrace_.wmax[0] - wtrace_.wmin[0], wtrace_.wmax[2] - wtrace_.wmin[2])
                              : 0.0f;
        const bool is_flat = (wtrace_.wcnt >= 6u && dy >= 0.0f && dy < 45.0f && dxz > 240.0f);
        const bool is_water_mat = (setup_.material_id == static_cast<std::uint8_t>(MaterialClass::Water) ||
                                   setup_.material_id == static_cast<std::uint8_t>(MaterialClass::ShallowWater));
        if (bl || is_water_mat || is_flat) {
            std::fprintf(stderr,
                         "[vk][wtrace] f=%llu area=%u z=%d(%s) b=%u v=%zu data=0x%08x clut=0x%08x %.0fx%.0f mat=%u "
                         "bl=%u(s=%u,d=%u,op=%u) zt=%u zw=%u at=%u tf=%u.%u soft=%u "
                         "wy=[%.0f..%.0f](dy=%.1f) xz=%.0f va=[%u..%u] uv=[%.3f..%.3f,%.3f..%.3f]\n",
                         static_cast<unsigned long long>(frame_number_), wtrace_.game_area, lighting_.active_zone(),
                         lighting_.active_zone_name(), wtrace_.batch_idx, batch_.size(),
                         setup_.tex_data_hash, setup_.tex_clut_hash, setup_.tex_width, setup_.tex_height,
                         static_cast<unsigned>(setup_.material_id), bl ? 1u : 0u,
                         bm & 0xFu, (bm >> 4u) & 0xFu, (bm >> 8u) & 0xFu,
                         zt ? 1u : 0u, zw ? 1u : 0u, at ? 1u : 0u, tf & 7u, (tf >> 8u) & 1u,
                         is_soft_particle ? 1u : 0u,
                         wtrace_.wcnt ? wtrace_.wmin[1] : 0.0f, wtrace_.wcnt ? wtrace_.wmax[1] : 0.0f, dy, dxz,
                         wtrace_.amin, wtrace_.amax,
                         wtrace_.wcnt ? wtrace_.umin : 0.0f, wtrace_.wcnt ? wtrace_.umax : 0.0f,
                         wtrace_.wcnt ? wtrace_.vmin : 0.0f, wtrace_.wcnt ? wtrace_.vmax : 0.0f);
        }
        ++wtrace_.batch_idx;
    }
    wtrace_.reset_batch();
    batch_.clear();
}

void VkBackend::draw_started(const gpu::DrawInfo &draw) {
    if (graphics_failed_) return;
    if (pace_trace_ && draw.actor_tag != 0u) ++pace_tagged_draws_;
    if (prof_.enabled) ++prof_.draws;
    ScopedTimer prof_scope(prof_.enabled, prof_.draw_start_ns);
    cur_layer_ = draw.layer;
    const auto sum = (!draw.through && !draw.clear) || captures_scene() ? interpolation::summarize(draw)
                                                                          : interpolation::DrawSummary{};
    if (!draw.through && !draw.clear && sum.perspective &&
        std::fabs(draw.viewport[0]) >= 100.0f && std::fabs(draw.viewport[1]) >= 50.0f) {
        // The first 3D perspective draw of a frame is often the skybox (translation == 0,0,0).
        // Always upgrade cur_view_mat_ once the first real world-space draw (with non-zero camera translation) arrives!
        const float cur_vtx = has_cur_view_mat_
            ? (std::fabs(cur_view_mat_[12]) + std::fabs(cur_view_mat_[13]) + std::fabs(cur_view_mat_[14]))
            : 0.0f;
        const float new_vtx = std::fabs(sum.view[12]) + std::fabs(sum.view[13]) + std::fabs(sum.view[14]);
        const bool need_proj = (cur_light_in_.proj[0] == 0.0f);
        const bool upgrade_from_sky = has_cur_view_mat_ && (cur_vtx < 1.0f) && (new_vtx >= 1.0f);
        if (need_proj || upgrade_from_sky) {
            {
                std::lock_guard<std::mutex> lock(live_->semantic_mutex);
                cur_light_in_.fog_camera = live_->scene_camera;
            }
            std::copy_n(sum.projection.data(), 16, cur_light_in_.proj);
            cur_light_in_.vz_scale = draw.viewport[2];
            cur_light_in_.vz_center = draw.viewport[5];
            cur_view_mat_ = sum.view;
            has_cur_view_mat_ = true;
            // Capture orthonormalized 3x3 world -> view rotation from the real camera draw so sun direction,
            // contact shadows, and sky/ground hemisphere bounce stay 100% world-locked as the camera rotates.
            const auto eye = interpolation::multiply(sum.view, sum.world);
            float c0[3]{eye[0], eye[1], eye[2]};
            float c1[3]{eye[4], eye[5], eye[6]};
            float c2[3]{eye[8], eye[9], eye[10]};
            auto norm3 = [](float v[3]) {
                const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                if (l > 1e-4f) { v[0] /= l; v[1] /= l; v[2] /= l; return true; }
                return false;
            };
            if (norm3(c0) && norm3(c1) && norm3(c2)) {
                cur_light_in_.view_rot[0] = c0[0]; cur_light_in_.view_rot[1] = c1[0]; cur_light_in_.view_rot[2] = c2[0];
                cur_light_in_.view_rot[3] = c0[1]; cur_light_in_.view_rot[4] = c1[1]; cur_light_in_.view_rot[5] = c2[1];
                cur_light_in_.view_rot[6] = c0[2]; cur_light_in_.view_rot[7] = c1[2]; cur_light_in_.view_rot[8] = c2[2];
                cur_light_in_.has_view_rot = true;
            }
        }
    }
    if (!captures_scene()) return;

    const bool next_eligible = !draw.through && !draw.clear && sum.perspective;
    // Only flush batch_ on eligibility transitions (keeps full draw-call batching across identical-state draws!),
    // and discard any orphaned raw_verts from fully frustum-clipped draws when batch_ is empty.
    if (next_eligible != cur_draw_eligible_) {
        draw_batch();
        cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
    } else if (batch_.empty()) {
        cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
    }
    cur_draw_index_ = static_cast<std::uint32_t>(cur_snap_.summaries.size());
    cur_snap_.summaries.push_back(sum);
    cur_snap_.viewports.push_back(draw.viewport);
    cur_snap_.draw_raw_start.push_back(static_cast<std::uint32_t>(cur_snap_.raw_verts.size()));
    cur_snap_.draw_raw_count.push_back(0u);
    cur_snap_.draw_rt_flags.push_back(0u);
    cur_draw_eligible_ = next_eligible;
}

void VkBackend::triangle_unclipped(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) {
    if (!captures_scene() || !cur_draw_eligible_ || cur_snap_.summaries.empty()) return;
    apply_state(ge);
    if (setup_is_rt_caster_ && !cur_snap_.draw_rt_flags.empty()) {
        cur_snap_.draw_rt_flags.back() |=
            static_cast<std::uint8_t>(1u | ((setup_.is_skinned || !setup_rt_world_identity_) ? 2u : 0u));
    }
    auto &sum = cur_snap_.summaries.back();
    auto push_raw = [&](const gpu::Vertex &v) {
        if (v.has_world) {
            sum.world_sum[0] += v.world[0];
            sum.world_sum[1] += v.world[1];
            sum.world_sum[2] += v.world[2];
            ++sum.world_points;
        }
        vk::RawGpuVertex rv{};
        rv.world_pos[0] = v.world[0];
        rv.world_pos[1] = v.world[1];
        rv.world_pos[2] = v.world[2];
        rv.draw_idx = cur_draw_index_;
        rv.uv[0] = v.u;
        rv.uv[1] = v.v;
        const std::uint32_t r = static_cast<std::uint32_t>(std::clamp(v.r, 0.0f, 255.0f));
        const std::uint32_t g = static_cast<std::uint32_t>(std::clamp(v.g, 0.0f, 255.0f));
        const std::uint32_t bl = static_cast<std::uint32_t>(std::clamp(v.b, 0.0f, 255.0f));
        const std::uint32_t al = static_cast<std::uint32_t>(std::clamp(v.a, 0.0f, 255.0f));
        rv.color_rgba = r | (g << 8u) | (bl << 16u) | (al << 24u);
        const std::uint32_t sr = static_cast<std::uint32_t>(std::clamp(v.sr, 0.0f, 255.0f));
        const std::uint32_t sg = static_cast<std::uint32_t>(std::clamp(v.sg, 0.0f, 255.0f));
        const std::uint32_t sb = static_cast<std::uint32_t>(std::clamp(v.sb, 0.0f, 255.0f));
        rv.spec_rgba = sr | (sg << 8u) | (sb << 16u) | (255u << 24u);
        rv.fog = v.fog;
        if (v.has_normal) {
            rv.world_normal[0] = v.normal[0];
            rv.world_normal[1] = v.normal[1];
            rv.world_normal[2] = v.normal[2];
        }
        cur_snap_.raw_verts.push_back(rv);
    };
    push_raw(a);
    push_raw(b);
    push_raw(c);
    cur_snap_.draw_raw_count.back() += 3u;
}

void VkBackend::triangle_unclipped_skin(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b,
                                        const gpu::Vertex &c,
                                        const std::array<const gpu::SkinVertexInput *, 3> &skin) {
    const auto start = cur_snap_.raw_verts.size();
    triangle_unclipped(ge, a, b, c);
    constexpr std::size_t kMaxSkinTriangles = 16'000u;
    if (cur_snap_.raw_verts.size() != start + 3u || cur_snap_.skin_triangles.size() >= kMaxSkinTriangles) return;
    cur_snap_.skin_triangles.push_back({start, {*skin[0], *skin[1], *skin[2]}});
    if (native_skin_reuse_ || native_draw_cpu_trace_)
        cur_snap_.skin_sources.push_back({a.source, b.source, c.source});
    if (start != cur_snap_.draw_raw_start.back()) return;
    const auto &draw = cur_snap_.summaries.back();
    if (cur_snap_.skin_palette_actor && cur_snap_.skin_palette_actor != draw.skin_actor)
        cur_snap_.skin_palette_conflict = true;
    cur_snap_.skin_palette_actor = draw.skin_actor;
    for (unsigned slot = 0; slot < draw.skin_nodes.size(); ++slot) {
        if ((draw.skin_slots & (1u << slot)) == 0u) continue;
        const auto node = draw.skin_nodes[slot];
        auto &matrix = cur_snap_.skin_palette[node];
        const auto &value = ge.bone_matrix(slot);
        if (cur_snap_.skin_palette_nodes.test(node) && matrix.m != value.m)
            cur_snap_.skin_palette_conflict = true;
        matrix = value;
        cur_snap_.skin_palette_nodes.set(node);
    }
}

void VkBackend::triangle(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) {
    apply_state(ge);
    const auto shadow_begin = cur_shadow_verts_.size();
    if (stall_trace_until_.time_since_epoch().count() != 0 && batch_.empty()) {
        stall_batch_list_ = ge.list_segment_address();
        stall_batch_command_ = ge.command_address();
    }
    auto push_v = [&](const gpu::Vertex &v) {
        GpuVertex g{};
        g.x = v.x;
        g.y = v.y;
        g.z = v.z;
        g.inv_w = setup_.through ? 1.0f : v.w;
        g.u = setup_.through ? v.u / setup_.tex_width : v.u;
        g.v = setup_.through ? v.v / setup_.tex_height : v.v;
        g.color[0] = static_cast<std::uint8_t>(std::clamp(v.r, 0.0f, 255.0f));
        g.color[1] = static_cast<std::uint8_t>(std::clamp(v.g, 0.0f, 255.0f));
        g.color[2] = static_cast<std::uint8_t>(std::clamp(v.b, 0.0f, 255.0f));
        g.color[3] = static_cast<std::uint8_t>(std::clamp(v.a, 0.0f, 255.0f));
        g.spec[0] = static_cast<std::uint8_t>(std::clamp(v.sr, 0.0f, 255.0f));
        g.spec[1] = static_cast<std::uint8_t>(std::clamp(v.sg, 0.0f, 255.0f));
        g.spec[2] = static_cast<std::uint8_t>(std::clamp(v.sb, 0.0f, 255.0f));
        g.spec[3] = 255u;
        g.fog = v.fog;
        g.normal_oct = 0u;
        if (!setup_.through && v.has_normal) {
            const auto &vm = ge.view_matrix().m;
            const float vnx = vm[0] * v.normal[0] + vm[3] * v.normal[1] + vm[6] * v.normal[2];
            const float vny = vm[1] * v.normal[0] + vm[4] * v.normal[1] + vm[7] * v.normal[2];
            const float vnz = vm[2] * v.normal[0] + vm[5] * v.normal[1] + vm[8] * v.normal[2];
            g.normal_oct = pack_oct_normal(vnx, vny, vnz);
        }
        if (setup_.is_additive_vfx && v.has_world) {
            batch_world_sum_[0] += v.world[0];
            batch_world_sum_[1] += v.world[1];
            batch_world_sum_[2] += v.world[2];
            // Convert GE world -> PSP eye -> true scene world space (matches fog_view / inv_view).
            // Use cur_light_in_.fog_camera (safely snapshotted under semantic_mutex in draw_started()).
            float wx = v.world[0], wy = v.world[1], wz = v.world[2];
            if (cur_light_in_.fog_camera.valid) {
                const auto &vm = ge.view_matrix().m;
                const float ex = vm[0] * wx + vm[3] * wy + vm[6] * wz + vm[9];
                const float ey = vm[1] * wx + vm[4] * wy + vm[7] * wz + vm[10];
                const float ez = vm[2] * wx + vm[5] * wy + vm[8] * wz + vm[11];
                const auto &m = cur_light_in_.fog_camera.world_to_eye;
                const float dx = ex - m[12];
                const float dy = ey - m[13];
                const float dz = ez - m[14];
                wx = m[0] * dx + m[1] * dy + m[2] * dz;
                wy = m[4] * dx + m[5] * dy + m[6] * dz;
                wz = m[8] * dx + m[9] * dy + m[10] * dz;
            }
            batch_world_min_[0] = std::min(batch_world_min_[0], wx);
            batch_world_min_[1] = std::min(batch_world_min_[1], wy);
            batch_world_min_[2] = std::min(batch_world_min_[2], wz);
            batch_world_max_[0] = std::max(batch_world_max_[0], wx);
            batch_world_max_[1] = std::max(batch_world_max_[1], wy);
            batch_world_max_[2] = std::max(batch_world_max_[2], wz);
            batch_col_sum_[0] += std::clamp(v.r, 0.0f, 255.0f);
            batch_col_sum_[1] += std::clamp(v.g, 0.0f, 255.0f);
            batch_col_sum_[2] += std::clamp(v.b, 0.0f, 255.0f);
            ++batch_world_cnt_;
        }
        if (setup_.is_skinned && v.has_world) {
            if (v.world[0] < batch_skin_min_[0]) batch_skin_min_[0] = v.world[0];
            if (v.world[1] < batch_skin_min_[1]) batch_skin_min_[1] = v.world[1];
            if (v.world[2] < batch_skin_min_[2]) batch_skin_min_[2] = v.world[2];
            if (v.world[0] > batch_skin_max_[0]) batch_skin_max_[0] = v.world[0];
            if (v.world[1] > batch_skin_max_[1]) batch_skin_max_[1] = v.world[1];
            if (v.world[2] > batch_skin_max_[2]) batch_skin_max_[2] = v.world[2];
            ++batch_skin_cnt_;
        }
        if (setup_is_shadow_caster_ && v.has_world && cur_shadow_verts_.size() < 180000u) {
            cur_shadow_verts_.push_back({v.world[0], v.world[1], v.world[2], v.u, v.v});
        }
        if (setup_is_rt_caster_ && v.has_world) {
            auto &dst = setup_.is_skinned ? cur_rt_dyn_verts_ : cur_rt_static_verts_;
            if (dst.size() < 150000u) dst.push_back({v.world[0], v.world[1], v.world[2]});
        }
        if (wtrace_.active_frame && !setup_.through && is_shown_target(setup_.target)) {
            if (v.has_world) {
                if (v.world[0] < wtrace_.wmin[0]) wtrace_.wmin[0] = v.world[0];
                if (v.world[1] < wtrace_.wmin[1]) wtrace_.wmin[1] = v.world[1];
                if (v.world[2] < wtrace_.wmin[2]) wtrace_.wmin[2] = v.world[2];
                if (v.world[0] > wtrace_.wmax[0]) wtrace_.wmax[0] = v.world[0];
                if (v.world[1] > wtrace_.wmax[1]) wtrace_.wmax[1] = v.world[1];
                if (v.world[2] > wtrace_.wmax[2]) wtrace_.wmax[2] = v.world[2];
                if (g.u < wtrace_.umin) wtrace_.umin = g.u;
                if (g.u > wtrace_.umax) wtrace_.umax = g.u;
                if (g.v < wtrace_.vmin) wtrace_.vmin = g.v;
                if (g.v > wtrace_.vmax) wtrace_.vmax = g.v;
                ++wtrace_.wcnt;
            }
            if (g.color[3] < wtrace_.amin) wtrace_.amin = g.color[3];
            if (g.color[3] > wtrace_.amax) wtrace_.amax = g.color[3];
        }
        batch_.push_back(g);
    };
    push_v(a);
    push_v(b);
    push_v(c);
    const auto shadow_end = cur_shadow_verts_.size();
    if (shadow_end == shadow_begin || (!native_root_motion_ && !native_skin_capture_) ||
        !native_camera_capture_ || replaying_display_ ||
        cur_draw_index_ >= cur_snap_.summaries.size()) return;
    const auto actor = cur_snap_.summaries[cur_draw_index_].skin_actor;
    if (!actor) return;
    std::uint32_t raw_start = UINT32_MAX;
    if (native_skin_capture_ && shadow_end - shadow_begin == 3u && cur_snap_.draw_raw_count[cur_draw_index_] >= 3u) {
        const auto start = cur_snap_.raw_verts.size() - 3u;
        // The guest can clip a triangle before casting it. Only accept an exact
        // correspondence to the raw triangle captured immediately before rasterization.
        bool matches = true;
        for (std::size_t i = 0; i < 3u; ++i) {
            const auto &shadow = cur_shadow_verts_[shadow_begin + i];
            const auto &raw = cur_snap_.raw_verts[start + i];
            matches &= raw.draw_idx == cur_draw_index_ && shadow.x == raw.world_pos[0] &&
                       shadow.y == raw.world_pos[1] && shadow.z == raw.world_pos[2];
        }
        if (matches) raw_start = static_cast<std::uint32_t>(start);
    }
    auto &ranges = cur_snap_.actor_shadow_ranges;
    if (!ranges.empty()) {
        auto &last = ranges.back();
        const bool adjacent_raw = last.raw_start == UINT32_MAX ? raw_start == UINT32_MAX
                                    : last.raw_start + (last.end - last.begin) == raw_start;
        if (last.actor == actor && last.draw == cur_draw_index_ && last.end == shadow_begin && adjacent_raw) {
            last.end = shadow_end;
            return;
        }
    }
    ranges.push_back({actor, shadow_begin, shadow_end, cur_draw_index_, raw_start});
}

void VkBackend::sprite(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b) {
    gpu::Vertex v0 = a, v1 = b, v2 = b, v3 = b;
    v0.z = b.z; v0.w = b.w; v0.r = b.r; v0.g = b.g; v0.b = b.b; v0.a = b.a;
    v0.sr = b.sr; v0.sg = b.sg; v0.sb = b.sb; v0.fog = b.fog;
    v1.x = b.x; v1.y = a.y; v1.u = b.u; v1.v = a.v;
    v2.x = a.x; v2.y = b.y; v2.u = a.u; v2.v = b.v;
    triangle(ge, v0, v1, v3);
    triangle(ge, v0, v3, v2);
}

void VkBackend::block_transfer(std::uint32_t src, std::uint32_t /*src_stride*/, std::uint32_t sx, std::uint32_t sy,
                               std::uint32_t dst, std::uint32_t dst_stride, std::uint32_t dx, std::uint32_t dy,
                               std::uint32_t width, std::uint32_t height, std::uint32_t bytes_per_pixel) {
    if (graphics_failed_) return;
    draw_batch();
    drain_deferred_displays();
    frame_tex_cache_.clear();
    have_state_ = false;
    last_state_gen_ = 0;
    if (captures_scene()) cur_snap_.unblendable = true;
    const std::uint32_t src_vram = src & 0x1FFFFFFFu;
    const std::uint32_t dst_vram = dst & 0x1FFFFFFFu;
    const bool src_in_vram = src_vram >= 0x04000000u && src_vram < 0x04800000u;
    const bool dst_in_vram = dst_vram >= 0x04000000u && dst_vram < 0x04800000u;
    if (!src_in_vram) return;

    const std::uint32_t src_off = src_vram & 0x001FFFFFu;
    auto sit = targets_.find(src_off);
    if (sit == targets_.end()) {
        // Also check if `src_off` lies inside an existing render target (sub-rect transfer).
        for (auto it = targets_.begin(); it != targets_.end(); ++it) {
            const std::uint32_t span = it->second.stride * it->second.height * it->second.bytes_per_pixel();
            if (src_off >= it->first && src_off < it->first + span) {
                sit = it;
                break;
            }
        }
    }
    if (sit == targets_.end()) return;
    trace_stalled_target_use(dst_in_vram ? "vram-copy" : "guest-readback", sit->first, dst_vram);

    if (!dst_in_vram) {
        // VRAM -> RAM readback (used by quest-end killcam capture when the game copies out of VRAM).
        // Games often transfer a 16-bit framebuffer using 32-bit GE block_transfer (bpp=4, half width/stride),
        // so normalize coordinates into the render target's native pixel units.
        const std::uint32_t rt_bpp = sit->second.bytes_per_pixel();
        if (rt_bpp == bytes_per_pixel) {
            copy_target_to_ram(sit->second, src, sx, sy, dst, dst_stride, dx, dy, width, height);
        } else if (rt_bpp != 0u) {
            const std::uint32_t px_sx = (sx * bytes_per_pixel) / rt_bpp;
            const std::uint32_t px_w = (width * bytes_per_pixel) / rt_bpp;
            const std::uint32_t px_dx = (dx * bytes_per_pixel) / rt_bpp;
            const std::uint32_t px_dst_stride = (dst_stride * bytes_per_pixel) / rt_bpp;
            copy_target_to_ram(sit->second, src, px_sx, sy, dst, px_dst_stride, px_dx, dy, px_w, height);
        }
        return;
    }

    const std::uint32_t dst_off = dst_vram & 0x001FFFFFu;
    const std::uint32_t fmt = bytes_per_pixel == 4u ? 3u : sit->second.format;
    RenderTarget &dst_rt = ensure_target(dst_off, dst_stride > 0 ? dst_stride : sit->second.stride, fmt, dy + height);
    RenderTarget &src_rt = sit->second;

    ensure_recording();
    end_render_pass();
    transition_resource(src_rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(dst_rt.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageBlit region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffsets[0] = {static_cast<std::int32_t>(sx) * scale_, static_cast<std::int32_t>(sy) * scale_, 0};
    region.srcOffsets[1] = {static_cast<std::int32_t>(sx + width) * scale_, static_cast<std::int32_t>(sy + height) * scale_, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffsets[0] = {static_cast<std::int32_t>(dx) * scale_, static_cast<std::int32_t>(dy) * scale_, 0};
    region.dstOffsets[1] = {static_cast<std::int32_t>(dx + width) * scale_, static_cast<std::int32_t>(dy + height) * scale_, 1};
    vkCmdBlitImage(recording_cmd(), src_rt.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   dst_rt.color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region, VK_FILTER_NEAREST);
    dst_rt.last_draw = frame_number_;
    dst_rt.content_scene = frame_number_ + 1u;
}

void VkBackend::trace_stalled_target_use(const char *kind, std::uint32_t source, std::uint32_t destination) {
    if (source != stall_trace_target_ || stall_trace_uses_ >= 24 ||
        std::chrono::steady_clock::now() >= stall_trace_until_) return;
    ++stall_trace_uses_;
    std::fprintf(stderr, "[vk][stall-target-use] frame=%llu kind=%s source=%06x destination=%08x\n",
                 static_cast<unsigned long long>(frame_number_), kind, source, destination);
}

void VkBackend::capture_clean_3d_snapshot(RenderTarget &rt) {
    if (rt.color.image == VK_NULL_HANDLE || rt.width < 480u || rt.height < 272u) return;
    const std::uint32_t cw = 480u * static_cast<std::uint32_t>(scale_);
    const std::uint32_t ch = 272u * static_cast<std::uint32_t>(scale_);
    if (cw == 0 || ch == 0 || cw > rt.color.width || ch > rt.color.height) return;

    ensure_recording();
    end_render_pass();

    if (killcam_clean_.image == VK_NULL_HANDLE || killcam_clean_.width != cw || killcam_clean_.height != ch) {
        retire_image(killcam_clean_);
        killcam_clean_valid_ = false;
        killcam_clean_target_ = UINT32_MAX;
        killcam_clean_.create(ctx_, &descriptors_, cw, ch, VK_FORMAT_R8G8B8A8_UNORM,
                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (killcam_clean_.image == VK_NULL_HANDLE) return;

    transition_resource(rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(killcam_clean_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageCopy cp{};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {cw, ch, 1};
    vkCmdCopyImage(recording_cmd(), rt.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   killcam_clean_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    killcam_clean_target_ = rt.address;
    killcam_clean_valid_ = true;
    captured_clean_3d_ = true;
}

void VkBackend::copy_shown_to_vram(RenderTarget *shown) {
    constexpr std::uint32_t kW = 480u, kH = 272u;

    // 1. Harvest previous async readback if the GPU has finished (zero stalls).
    if (pending_vram_rb_.active && ctx_.query_timeline(ctx_.graphics_timeline) >= pending_vram_rb_.timeline_value) {
        const PendingVramReadback p = pending_vram_rb_;
        pending_vram_rb_.active = false;
        if (vram_rb_mapped_ != nullptr) {
            vmaInvalidateAllocation(ctx_.allocator, vram_rb_alloc_, 0, VK_WHOLE_SIZE);
            const auto *rgba = static_cast<const std::uint8_t *>(vram_rb_mapped_);
            const std::uint32_t bpp = p.format == 3u ? 4u : 2u;
            for (std::uint32_t y = 0; y < p.height; ++y) {
                std::uint8_t *row = memory_.raw_pointer(0x04000000u + p.address + y * p.stride * bpp, p.width * bpp);
                if (!row) continue;
                const std::uint8_t *line = rgba + static_cast<std::size_t>(y) * kW * 4u;
                if (p.format == 3u) {
                    std::memcpy(row, line, p.width * 4u);
                } else {
                    for (std::uint32_t x = 0; x < p.width; ++x) pack_pixel(line + x * 4u, p.format, row + x * bpp);
                }
            }
            if (p.has_killcam_hires && killcam_staging_.image != VK_NULL_HANDLE) {
                // Only promote bright frames into the rolling ring; dark fade-to-black / loading frames
                // leave all 12 bright 3D snapshots completely intact!
                std::uint64_t luma_sum = 0;
                for (std::uint32_t sy = 16; sy < kH; sy += 32) {
                    for (std::uint32_t sx = 16; sx < kW; sx += 32) {
                        const std::uint8_t *px = rgba + (static_cast<std::size_t>(sy) * kW + sx) * 4u;
                        luma_sum += static_cast<std::uint64_t>(px[0]) + px[1] + px[2];
                    }
                }
                const std::uint64_t avg_ch = luma_sum / (8u * 15u * 3u);
                if (avg_ch >= 18u) {
                    auto &ks = killcam_slots_[killcam_next_slot_];
                    killcam_next_slot_ = (killcam_next_slot_ + 1u) % kKillcamSlots;
                    std::swap(ks.image, killcam_staging_);
                    ks.thumb.resize(static_cast<std::size_t>(kW) * kH);
                    std::memcpy(ks.thumb.data(), rgba, static_cast<std::size_t>(kW) * kH * 4u);
                    ks.valid = true;
                    ks.frame = frame_number_;
                }
            }
        }
    }

    // 2. Schedule a new async 480x272 readback at most every 4th flip per render target.
    if (pending_vram_rb_.active || !shown || shown->color.image == VK_NULL_HANDLE) return;
    if (shown->last_vram_copy != 0 && frame_number_ - shown->last_vram_copy < 4u) return;
    shown->last_vram_copy = frame_number_;

    if (vram_rb_img_.image == VK_NULL_HANDLE) {
        vram_rb_img_.create(ctx_, nullptr, kW, kH, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (vram_rb_buf_ == VK_NULL_HANDLE) {
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
                               static_cast<VkDeviceSize>(kW) * kH * 4u,
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VmaAllocationCreateInfo vaci{};
        vaci.usage = VMA_MEMORY_USAGE_AUTO;
        vaci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VmaAllocationInfo info{};
        if (vmaCreateBuffer(ctx_.allocator, &bci, &vaci, &vram_rb_buf_, &vram_rb_alloc_, &info) == VK_SUCCESS) {
            vram_rb_mapped_ = info.pMappedData;
        }
    }
    if (vram_rb_img_.image == VK_NULL_HANDLE || vram_rb_buf_ == VK_NULL_HANDLE) return;

    // Prefer the HUD-free clean 3D snapshot when available so the killcam never bakes in the HUD!
    const bool use_clean = captured_clean_3d_ && killcam_clean_.image != VK_NULL_HANDLE;
    VkImageResource &src_img = use_clean ? killcam_clean_ : shown->color;
    const std::uint32_t src_w = use_clean ? killcam_clean_.width : std::min(kW, shown->width) * static_cast<std::uint32_t>(scale_);
    const std::uint32_t src_h = use_clean ? killcam_clean_.height : std::min(kH, shown->height) * static_cast<std::uint32_t>(scale_);

    ensure_recording();
    end_render_pass();

    bool saved_hires = false;
    if (use_clean) {
        if (killcam_staging_.image == VK_NULL_HANDLE || killcam_staging_.width != src_w || killcam_staging_.height != src_h) {
            retire_image(killcam_staging_);
            killcam_staging_.create(ctx_, &descriptors_, src_w, src_h, VK_FORMAT_R8G8B8A8_UNORM,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT);
        }
        if (killcam_staging_.image != VK_NULL_HANDLE) {
            transition_resource(killcam_clean_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            transition_resource(killcam_staging_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy cp{};
            cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.extent = {src_w, src_h, 1};
            vkCmdCopyImage(recording_cmd(), killcam_clean_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           killcam_staging_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
            transition_resource(killcam_staging_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            saved_hires = true;
        }
    }

    transition_resource(src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(vram_rb_img_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {0, 0, 0};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(src_w), static_cast<std::int32_t>(src_h), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {0, 0, 0};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(kW), static_cast<std::int32_t>(kH), 1};
    vkCmdBlitImage(recording_cmd(), src_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   vram_rb_img_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

    transition_resource(vram_rb_img_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kW, kH, 1};
    vkCmdCopyImageToBuffer(recording_cmd(), vram_rb_img_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vram_rb_buf_, 1, &region);

    // Restore shown->color back to shader-read layout if we transitioned it.
    if (!use_clean) {
        transition_resource(shown->color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    pending_vram_rb_.active = true;
    pending_vram_rb_.timeline_value = ctx_.graphics_timeline_value + 1u;
    pending_vram_rb_.address = shown->address;
    pending_vram_rb_.stride = shown->stride;
    pending_vram_rb_.format = shown->format;
    pending_vram_rb_.width = std::min(kW, shown->width);
    pending_vram_rb_.height = std::min(kH, shown->height);
    pending_vram_rb_.has_killcam_hires = saved_hires;
}

void VkBackend::copy_target_to_ram(RenderTarget &from, std::uint32_t src, std::uint32_t sx, std::uint32_t sy,
                                   std::uint32_t dst, std::uint32_t dst_stride, std::uint32_t dx, std::uint32_t dy,
                                   std::uint32_t width, std::uint32_t height) {
    const std::uint32_t bpp = from.bytes_per_pixel();
    const std::uint32_t src_offset = ((src & 0x001FFFFFu) - from.address) / bpp;
    const std::uint32_t fx = src_offset % from.stride + sx, fy = src_offset / from.stride + sy;
    if (fx >= from.width || fy >= from.height) return;
    width = std::min(width, from.width - fx);
    height = std::min(height, from.height - fy);
    if (width == 0 || height == 0) return;

    const bool have_clean = killcam_clean_valid_ && killcam_clean_.image != VK_NULL_HANDLE &&
                            (captured_clean_3d_ || killcam_clean_target_ == from.address);
    const bool use_clean = is_shown_target(from.address) && have_clean && fx < 480u && fy < 272u;
    if (use_clean) {
        width = std::min(width, 480u - fx);
        height = std::min(height, 272u - fy);
    }
    VkImageResource &src_img = use_clean ? killcam_clean_ : from.color;

    VkImageResource tmp_img;
    tmp_img.create(ctx_, nullptr, width, height, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    VkBuffer rb_buf = VK_NULL_HANDLE;
    VmaAllocation rb_alloc = VK_NULL_HANDLE;
    VmaAllocationInfo rb_info{};
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0,
                           static_cast<VkDeviceSize>(width) * height * 4u,
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VmaAllocationCreateInfo vaci{};
    vaci.usage = VMA_MEMORY_USAGE_AUTO;
    vaci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (tmp_img.image == VK_NULL_HANDLE || vmaCreateBuffer(ctx_.allocator, &bci, &vaci, &rb_buf, &rb_alloc, &rb_info) != VK_SUCCESS) {
        tmp_img.destroy_immediate(ctx_, nullptr);
        return;
    }

    ensure_recording();
    end_render_pass();

    // If this is a full-screen or top-left strip killcam readback, pin the full internal-res viewport snapshot
    // in a dedicated slot that the rolling VRAM readback ring can never evict during long post-quest countdowns.
    bool pinned_killcam = false;
    const std::uint32_t pin_w = use_clean ? killcam_clean_.width : (480u * static_cast<std::uint32_t>(scale_));
    const std::uint32_t pin_h = use_clean ? killcam_clean_.height : (272u * static_cast<std::uint32_t>(scale_));
    if (is_shown_target(from.address) && fx == 0u && fy == 0u && (width >= 480u || height >= 256u) &&
        pin_w <= src_img.width && pin_h <= src_img.height) {
        auto &ks = killcam_pinned_;
        if (ks.image.image == VK_NULL_HANDLE || ks.image.width != pin_w || ks.image.height != pin_h) {
            retire_image(ks.image);
            ks.image.create(ctx_, &descriptors_, pin_w, pin_h, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        }
        if (ks.image.image != VK_NULL_HANDLE) {
            transition_resource(src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            transition_resource(ks.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy cp{};
            cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.extent = {pin_w, pin_h, 1};
            vkCmdCopyImage(recording_cmd(), src_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           ks.image.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
            transition_resource(ks.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            killcam_ram_stride_ = dst_stride >= 480u ? dst_stride : 512u;
            killcam_ram_addr_ = (dst + (dy * killcam_ram_stride_ + dx) * bpp) & 0x1FFFFFFFu;
            killcam_ram_bpp_ = bpp;
            ks.valid = true;
            ks.frame = frame_number_;
            pinned_killcam = true;
        }
    }

    transition_resource(src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(tmp_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {static_cast<std::int32_t>(fx) * scale_, static_cast<std::int32_t>(fy) * scale_, 0};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(fx + width) * scale_, static_cast<std::int32_t>(fy + height) * scale_, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {0, 0, 0};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(width), static_cast<std::int32_t>(height), 1};
    vkCmdBlitImage(recording_cmd(), src_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   tmp_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    transition_resource(tmp_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(recording_cmd(), tmp_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           rb_buf, 1, &region);

    vkEndCommandBuffer(recording_cmd());
    recording_frame().recording = false;
    const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
    VkSemaphoreSubmitInfo ssi{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
                              VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbsi, 1, &ssi};
    {
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        if (!submit_graphics(si, sig)) {
            vmaDestroyBuffer(ctx_.allocator, rb_buf, rb_alloc);
            tmp_img.destroy_immediate(ctx_, nullptr);
            return;
        }
    }
    ctx_.wait_timeline(ctx_.graphics_timeline, sig);

    vmaInvalidateAllocation(ctx_.allocator, rb_alloc, 0, VK_WHOLE_SIZE);
    const auto *rgba = static_cast<const std::uint8_t *>(rb_info.pMappedData);
    for (std::uint32_t y = 0; y < height; ++y) {
        std::uint8_t *row = memory_.raw_pointer(dst + ((dy + y) * dst_stride + dx) * bpp, width * bpp);
        if (!row) continue;
        const std::uint8_t *line = rgba + static_cast<std::size_t>(y) * width * 4u;
        if (from.format == 3u) {
            std::memcpy(row, line, width * 4u);
        } else {
            for (std::uint32_t x = 0; x < width; ++x) pack_pixel(line + x * 4u, from.format, row + x * bpp);
        }
    }
    if (pinned_killcam) {
        auto &ks = killcam_pinned_;
        ks.thumb.assign(480u * 272u, 0xFF000000u);
        const std::uint32_t copy_w = std::min(width, 480u);
        const std::uint32_t copy_h = std::min(height, 272u);
        for (std::uint32_t y = 0; y < copy_h; ++y) {
            std::memcpy(ks.thumb.data() + static_cast<std::size_t>(y) * 480u,
                        rgba + static_cast<std::size_t>(y) * width * 4u, copy_w * 4u);
        }
    } else if (is_shown_target(from.address) && killcam_pinned_.valid && killcam_pinned_.thumb.size() >= 480u * 272u &&
               frame_number_ <= killcam_pinned_.frame + 2u && fx < 480u && fy < 272u) {
        const std::uint32_t copy_w = std::min(width, 480u - fx);
        const std::uint32_t copy_h = std::min(height, 272u - fy);
        for (std::uint32_t y = 0; y < copy_h; ++y) {
            std::memcpy(killcam_pinned_.thumb.data() + static_cast<std::size_t>(fy + y) * 480u + fx,
                        rgba + static_cast<std::size_t>(y) * width * 4u, copy_w * 4u);
        }
    }
    vmaDestroyBuffer(ctx_.allocator, rb_buf, rb_alloc);
    tmp_img.destroy_immediate(ctx_, nullptr);
    ensure_recording();
}

std::uint32_t VkBackend::match_killcam_hires(std::uint32_t tex_addr, std::uint32_t tex_stride,
                                             std::uint32_t tex_w, std::uint32_t tex_h, std::uint32_t tex_fmt,
                                             bool swizzled, const std::uint32_t *rgba_pixels,
                                             std::uint32_t &out_ox, std::uint32_t &out_oy) noexcept {
    out_ox = 0;
    out_oy = 0;
    if (tex_fmt > 3u) return 0u;
    const std::uint32_t addr = tex_addr & 0x1FFFFFFFu;
    const std::uint32_t bpp = (tex_fmt == 3u) ? 4u : 2u;

    // 1. Direct base/strip address match against the pinned killcam slot, verified with an O(1) 8-pixel
    //    content check so reused RAM buffers can never falsely hijack an unrelated texture.
    if (killcam_ram_addr_ != 0 && bpp == killcam_ram_bpp_ && killcam_pinned_.valid &&
        killcam_pinned_.image.bindless_slot != 0) {
        const std::uint32_t row_stride = killcam_ram_stride_ >= 480u ? killcam_ram_stride_ : 512u;
        const std::uint32_t span = row_stride * 272u * killcam_ram_bpp_;
        if (addr >= killcam_ram_addr_ && addr < killcam_ram_addr_ + span &&
            (tex_stride == row_stride || addr == killcam_ram_addr_)) {
            const std::uint32_t px_off = (addr - killcam_ram_addr_) / killcam_ram_bpp_;
            const std::uint32_t ox = px_off % row_stride;
            const std::uint32_t oy = px_off / row_stride;
            if (ox < 480u && oy < 272u) {
                bool verified = (killcam_ram_verified_frame_ == frame_number_);
                if (!verified) {
                    if (swizzled && !rgba_pixels) {
                        // Defer swizzled verification until decoded pixels are available on the second call.
                        return 0u;
                    }
                    if (killcam_pinned_.thumb.size() >= 480u * 272u) {
                        const std::uint32_t cw = std::min(tex_w, 480u - ox);
                        const std::uint32_t ch = std::min(tex_h, 272u - oy);
                        const std::uint32_t eff_stride = tex_stride >= cw ? tex_stride : row_stride;
                        std::uint32_t err = 0u;
                        std::uint32_t samples = 0u;
                        for (std::uint32_t gy = 0; gy < 2u; ++gy) {
                            const std::uint32_t sy = (ch * (gy * 2u + 1u)) / 4u;
                            for (std::uint32_t gx = 0; gx < 4u; ++gx) {
                                const std::uint32_t sx = (cw * (gx * 2u + 1u)) / 8u;
                                std::uint32_t a = 0u;
                                if (rgba_pixels) {
                                    a = rgba_pixels[static_cast<std::size_t>(sy) * tex_w + sx];
                                } else {
                                    const std::uint32_t paddr = addr + (sy * eff_stride + sx) * bpp;
                                    const std::uint8_t *raw = memory_.raw_pointer(paddr, bpp);
                                    if (!raw) continue;
                                    a = framebuffer_pixel(raw, tex_fmt);
                                }
                                const std::uint32_t b = killcam_pinned_.thumb[static_cast<std::size_t>(oy + sy) * 480u + (ox + sx)];
                                const int ar = static_cast<int>(a & 0xFFu), ag = static_cast<int>((a >> 8u) & 0xFFu),
                                          ab = static_cast<int>((a >> 16u) & 0xFFu);
                                const int br = static_cast<int>(b & 0xFFu), bg = static_cast<int>((b >> 8u) & 0xFFu),
                                          bb = static_cast<int>((b >> 16u) & 0xFFu);
                                err += static_cast<std::uint32_t>(std::abs(ar - br) + std::abs(ag - bg) + std::abs(ab - bb));
                                ++samples;
                            }
                        }
                        verified = (samples > 0u) && (err <= 24u * 3u * samples);
                    } else {
                        verified = true;
                    }
                }
                if (verified) {
                    killcam_ram_verified_frame_ = frame_number_;
                    out_ox = ox;
                    out_oy = oy;
                    return killcam_pinned_.image.bindless_slot;
                }
                if (addr == killcam_ram_addr_) {
                    killcam_ram_addr_ = 0;
                }
            }
        }
    }
    if (!rgba_pixels || tex_w < 32u || tex_h < 64u) return 0u;

    // 2. Perceptual 16-sample match against saved 480x272 HUD-free captures (checks pinned slot first, then
    //    rolling ring slots for games that snapshot VRAM via CPU memcpy instead of block_transfer).
    const std::uint32_t cmp_w = std::min(tex_w, 480u);
    const std::uint32_t cmp_h = std::min(tex_h, 272u);
    auto score_slot = [&](const KillcamSlot &ks, std::uint32_t &out_err) -> bool {
        if (!ks.valid || ks.image.bindless_slot == 0 || ks.thumb.size() < 480u * 272u) return false;
        std::uint32_t err = 0u;
        std::uint32_t non_black = 0u;
        for (std::uint32_t gy = 0; gy < 4u; ++gy) {
            const std::uint32_t sy = (cmp_h * (gy * 2u + 1u)) / 8u;
            for (std::uint32_t gx = 0; gx < 4u; ++gx) {
                const std::uint32_t sx = (cmp_w * (gx * 2u + 1u)) / 8u;
                const std::uint32_t a = rgba_pixels[static_cast<std::size_t>(sy) * tex_w + sx];
                const std::uint32_t b = ks.thumb[static_cast<std::size_t>(sy) * 480u + sx];
                const int ar = static_cast<int>(a & 0xFFu), ag = static_cast<int>((a >> 8u) & 0xFFu),
                          ab = static_cast<int>((a >> 16u) & 0xFFu);
                const int br = static_cast<int>(b & 0xFFu), bg = static_cast<int>((b >> 8u) & 0xFFu),
                          bb = static_cast<int>((b >> 16u) & 0xFFu);
                if (ar > 10 || ag > 10 || ab > 10) ++non_black;
                err += static_cast<std::uint32_t>(std::abs(ar - br) + std::abs(ag - bg) + std::abs(ab - bb));
            }
        }
        if (non_black < 6u) return false;
        out_err = err;
        return true;
    };

    std::size_t best_idx = kKillcamSlots + 1u; // kKillcamSlots == pinned slot, < kKillcamSlots == rolling slot
    std::uint32_t best_err = 18u * 3u * 16u;
    std::uint64_t best_frame = 0u;
    std::uint32_t pin_err = 0u;
    if (score_slot(killcam_pinned_, pin_err) && pin_err < best_err) {
        best_err = pin_err;
        best_frame = killcam_pinned_.frame;
        best_idx = kKillcamSlots;
    }
    for (std::size_t idx = 0; idx < kKillcamSlots; ++idx) {
        std::uint32_t err = 0u;
        if (score_slot(killcam_slots_[idx], err) &&
            (err < best_err || (err == best_err && killcam_slots_[idx].frame > best_frame))) {
            best_err = err;
            best_frame = killcam_slots_[idx].frame;
            best_idx = idx;
        }
    }
    if (best_idx <= kKillcamSlots) {
        if (best_idx < kKillcamSlots) {
            std::swap(killcam_pinned_, killcam_slots_[best_idx]);
            killcam_slots_[best_idx].valid = false;
        }
        // Lock this RAM base address so all remaining strips/tiles of the killcam hit in O(1)!
        killcam_ram_addr_ = addr;
        killcam_ram_bpp_ = bpp;
        killcam_ram_stride_ = tex_stride >= 480u ? tex_stride : 512u;
        killcam_ram_verified_frame_ = frame_number_;
        return killcam_pinned_.image.bindless_slot;
    }
    return 0u;
}

void VkBackend::flush() {
    draw_batch();
    frame_tex_cache_.clear();
    static const bool readback = [] {
        const char *v = std::getenv("MHF_VK_READBACK");
        return v != nullptr && v[0] == '1';
    }();
    if (readback) {
        drain_deferred_displays();
        read_back();
    }
}

void VkBackend::read_back() {
    if (!recording_frame().recording) return;
    end_render_pass();
    // Synchronous diagnostic readback when MHF_VK_READBACK=1 (matches MHF_GL_READBACK=1 for pixel tests).
    for (auto &[addr, rt] : targets_) {
        if (rt.last_draw != frame_number_) continue;
        const std::size_t bytes = static_cast<std::size_t>(rt.color.width) * rt.color.height * 4u;
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes,
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VmaAllocationCreateInfo vaci{};
        vaci.usage = VMA_MEMORY_USAGE_AUTO;
        vaci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        VkBuffer rb_buf = VK_NULL_HANDLE;
        VmaAllocation rb_alloc = VK_NULL_HANDLE;
        VmaAllocationInfo rb_info{};
        if (vmaCreateBuffer(ctx_.allocator, &bci, &vaci, &rb_buf, &rb_alloc, &rb_info) != VK_SUCCESS) continue;

        transition_resource(rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {rt.color.width, rt.color.height, 1};
        vkCmdCopyImageToBuffer(recording_cmd(), rt.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               rb_buf, 1, &region);

        vkEndCommandBuffer(recording_cmd());
        recording_frame().recording = false;

        const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;
        VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
        VkSemaphoreSubmitInfo ssi{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
                                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbsi, 1, &ssi};
        {
            std::lock_guard lock(ctx_.graphics_queue_mutex);
            if (!submit_graphics(si, sig)) {
                vmaDestroyBuffer(ctx_.allocator, rb_buf, rb_alloc);
                return;
            }
        }
        ctx_.wait_timeline(ctx_.graphics_timeline, sig);

        vmaInvalidateAllocation(ctx_.allocator, rb_alloc, 0, VK_WHOLE_SIZE);
    const auto *rgba = static_cast<const std::uint8_t *>(rb_info.pMappedData);
        const std::uint32_t bpp = rt.bytes_per_pixel();
        for (std::uint32_t y = 0; y < rt.height; ++y) {
            std::uint8_t *row = memory_.raw_pointer(0x04000000u + rt.address + y * rt.stride * bpp, rt.width * bpp);
            if (!row) continue;
            for (std::uint32_t x = 0; x < rt.width; ++x) {
                const std::uint8_t *p = rgba + (static_cast<std::size_t>(y) * scale_ * rt.color.width +
                                                static_cast<std::size_t>(x) * scale_) * 4u;
                pack_pixel(p, rt.format, row + x * bpp);
            }
        }
        vmaDestroyBuffer(ctx_.allocator, rb_buf, rb_alloc);
        ensure_recording();
    }
    have_state_ = false;
    last_state_gen_ = 0;
}

void VkBackend::upload_overlay_if_needed() {
    if (!overlay_) return;
    std::vector<std::uint32_t> pixels;
    int w = 0, h = 0;
    std::uint64_t generation = 0;
    bool upload = false;
    {
        std::lock_guard lock(overlay_->mutex);
        const bool now_visible = overlay_->visible && overlay_->width > 0 && overlay_->height > 0;
        if (now_visible && !overlay_visible_) overlay_shown_at_ms_ = SDL_GetTicks();
        overlay_visible_ = now_visible;
        overlay_continuous_ = overlay_->continuous;
        overlay_aspect_ = overlay_->aspect;
        if (now_visible && overlay_->generation != overlay_gen_) {
            w = overlay_->width;
            h = overlay_->height;
            pixels = overlay_->pixels;
            generation = overlay_->generation;
            upload = true;
        }
    }
    if (upload && !pixels.empty() &&
        upload_texture_2d(overlay_tex_, static_cast<std::uint32_t>(w), static_cast<std::uint32_t>(h), pixels.data())) {
        overlay_gen_ = generation;
    }
}

void VkBackend::build_menu_blur(std::uint32_t src_slot, float uv_max_x, float uv_max_y) {
    constexpr std::uint32_t kBw = 480u, kBh = 272u;
    if (blur_a_.image == VK_NULL_HANDLE) {
        blur_a_.create(ctx_, &descriptors_, kBw, kBh, VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
        blur_b_.create(ctx_, &descriptors_, kBw, kBh, VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (blur_a_.image == VK_NULL_HANDLE || blur_b_.image == VK_NULL_HANDLE) return;

    auto run_pass = [&](VkImageResource &dst, std::uint32_t in_slot, float u_scale, float v_scale,
                        float dx, float dy, float dim) {
        transition_resource(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo att{};
        att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        att.imageView = dst.view;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {kBw, kBh}}, 1, 0, 1, &att, nullptr, nullptr};
        VkCommandBuffer cmd = recording_cmd();
        vkCmdBeginRendering(cmd, &ri);
        VkViewport vp{0.0f, 0.0f, static_cast<float>(kBw), static_cast<float>(kBh), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {kBw, kBh}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        VkDescriptorSet set0 = descriptors_.set();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.blur_pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.blur_layout, 0, 1, &set0, 0, nullptr);
        vk::BlurPush bp{{0.0f, 0.0f}, {u_scale, v_scale}, {dx, dy}, dim, in_slot,
                        vk::BindlessDescriptors::sampler_index(true, false, true, true, 1)};
        vkCmdPushConstants(cmd, pipelines_.blur_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(bp), &bp);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        transition_resource(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };

    run_pass(blur_a_, src_slot, uv_max_x, uv_max_y, uv_max_x / static_cast<float>(kBw), 0.0f, 1.0f);
    run_pass(blur_b_, blur_a_.bindless_slot, 1.0f, 1.0f, 0.0f, 1.0f / static_cast<float>(kBh), 0.55f);
    blur_src_slot_ = blur_b_.bindless_slot;
}

void VkBackend::fail_graphics(const char *operation, VkResult result) {
    if (graphics_failed_) return;
    std::fprintf(stderr, "[vk] %s failed (%d); stopping renderer\n", operation, static_cast<int>(result));
    graphics_failed_ = true;
    pending_present_.reset();
    live_->gpu_failed.store(true, std::memory_order_release);
}

bool VkBackend::submit_graphics(const VkSubmitInfo2 &info, std::uint64_t signal) {
    const auto result = vkQueueSubmit2(ctx_.graphics_queue, 1, &info, VK_NULL_HANDLE);
    if (result != VK_SUCCESS) {
        fail_graphics("graphics submit", result);
        return false;
    }
    ctx_.graphics_timeline_value = signal;
    if (recording_native_ || active_native_sample_) {
        submitted_native_textures_ = blend_older_.texture_slots;
        native_texture_timeline_ = signal;
    }
    auto &frame = recording_frame();
    frame.timeline_value = signal;
    const int placement_output = std::exchange(frame.placement_output, -1);
    if (placement_output >= 0) placement_output_until_[placement_output] = signal;
    // Keep the conservative dependency for effects that use the logical slot.
    // Only the owner of the recorded command buffer updates its retirement.
    if (native_split_guest_slot_) {
        if (!preserving_guest_recording_) shared_effect_slot_until_[effect_slot_] = signal;
    } else {
        frames_[frame_slot_].timeline_value = signal;
    }
    return true;
}

void VkBackend::submit_recorded_without_present() {
    if (graphics_failed_ || !recording_frame().recording) return;
    end_render_pass();
    vkEndCommandBuffer(recording_cmd());
    recording_frame().recording = false;

    const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;

    VkCommandBufferSubmitInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
    VkSemaphoreSubmitInfo sig_info{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cmd_info, 1, &sig_info};
    {
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        if (!submit_graphics(si, sig)) return;
    }
    if (native_lock_trace_) {
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[vk][offscreen-submit] scene=%llu signal=%llu host_us=%lld native_cmd=%d\n",
                     static_cast<unsigned long long>(frame_number_), static_cast<unsigned long long>(sig),
                     static_cast<long long>(host_us), recording_native_);
    }
    advance_submission_slots();
}

void VkBackend::maybe_save_vk_snapshot(VkImageResource &src, std::uint32_t vis_w, std::uint32_t vis_h) {
    if (!live_) return;
    const std::uint64_t req = live_->snap_request_frame.exchange(0u, std::memory_order_relaxed);
    if (req == 0u || src.image == VK_NULL_HANDLE) return;

    const std::uint32_t w = std::min(vis_w, src.width);
    const std::uint32_t h = std::min(vis_h, src.height);
    if (w == 0u || h == 0u) return;

    const char *dir_env = std::getenv("MHF_SNAP_DIR");
    const std::filesystem::path dir = (dir_env && dir_env[0] != '\0') ? std::filesystem::path(dir_env)
                                                                      : std::filesystem::path("snaps");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    const VkDeviceSize bytes = static_cast<VkDeviceSize>(w) * h * 4u;
    VkBuffer stage_buf = VK_NULL_HANDLE;
    VmaAllocation stage_alloc = VK_NULL_HANDLE;
    VmaAllocationInfo stage_info{};
    VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, bytes,
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT, VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
    VmaAllocationCreateInfo aci{};
    aci.usage = VMA_MEMORY_USAGE_AUTO;
    aci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_RANDOM_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
    if (vmaCreateBuffer(ctx_.allocator, &bci, &aci, &stage_buf, &stage_alloc, &stage_info) != VK_SUCCESS ||
        !stage_info.pMappedData) {
        return;
    }

    ensure_recording();
    end_render_pass();
    transition_resource(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy reg{};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(recording_cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           stage_buf, 1, &reg);
    transition_resource(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    submit_recorded_without_present();
    ctx_.wait_idle();

    // Minimal zero-dependency stored-PNG encoder (RGB8).
    auto crc32 = [](const std::uint8_t *data, std::size_t size) -> std::uint32_t {
        static const auto tbl = [] {
            std::array<std::uint32_t, 256> t{};
            for (std::uint32_t i = 0; i < 256; ++i) {
                std::uint32_t c = i;
                for (int k = 0; k < 8; ++k) c = (c & 1u) ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
                t[i] = c;
            }
            return t;
        }();
        std::uint32_t c = ~0u;
        for (std::size_t i = 0; i < size; ++i) c = tbl[(c ^ data[i]) & 0xFFu] ^ (c >> 8u);
        return ~c;
    };
    auto put32be = [](std::vector<std::uint8_t> &o, std::uint32_t v) {
        o.push_back(static_cast<std::uint8_t>(v >> 24u));
        o.push_back(static_cast<std::uint8_t>(v >> 16u));
        o.push_back(static_cast<std::uint8_t>(v >> 8u));
        o.push_back(static_cast<std::uint8_t>(v));
    };
    auto push_chunk = [&](std::vector<std::uint8_t> &png, const char *type, const std::vector<std::uint8_t> &data) {
        put32be(png, static_cast<std::uint32_t>(data.size()));
        std::vector<std::uint8_t> body(type, type + 4);
        body.insert(body.end(), data.begin(), data.end());
        png.insert(png.end(), body.begin(), body.end());
        put32be(png, crc32(body.data(), body.size()));
    };

    vmaInvalidateAllocation(ctx_.allocator, stage_alloc, 0, VK_WHOLE_SIZE);
    const auto *rgba = static_cast<const std::uint8_t *>(stage_info.pMappedData);
    std::vector<std::uint8_t> raw;
    raw.reserve(static_cast<std::size_t>(h) * (static_cast<std::size_t>(w) * 3u + 1u));
    for (std::uint32_t y = 0; y < h; ++y) {
        raw.push_back(0);
        const std::uint8_t *row = rgba + static_cast<std::size_t>(y) * w * 4u;
        for (std::uint32_t x = 0; x < w; ++x) {
            raw.push_back(row[x * 4u + 0u]);
            raw.push_back(row[x * 4u + 1u]);
            raw.push_back(row[x * 4u + 2u]);
        }
    }
    vmaDestroyBuffer(ctx_.allocator, stage_buf, stage_alloc);

    std::vector<std::uint8_t> z{0x78, 0x01};
    std::uint32_t a = 1, b = 0;
    for (std::uint8_t byte : raw) {
        a = (a + byte) % 65521u;
        b = (b + a) % 65521u;
    }
    for (std::size_t pos = 0; pos < raw.size(); pos += 65535u) {
        const auto n = static_cast<std::uint16_t>(std::min<std::size_t>(65535u, raw.size() - pos));
        z.push_back(pos + n >= raw.size() ? 1 : 0);
        z.push_back(static_cast<std::uint8_t>(n));
        z.push_back(static_cast<std::uint8_t>(n >> 8u));
        z.push_back(static_cast<std::uint8_t>(~n));
        z.push_back(static_cast<std::uint8_t>(~n >> 8u));
        z.insert(z.end(), raw.begin() + static_cast<std::ptrdiff_t>(pos),
                 raw.begin() + static_cast<std::ptrdiff_t>(pos + n));
    }
    put32be(z, (b << 16u) | a);

    std::vector<std::uint8_t> png{0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    std::vector<std::uint8_t> ihdr;
    put32be(ihdr, w);
    put32be(ihdr, h);
    ihdr.insert(ihdr.end(), {8, 2, 0, 0, 0});
    push_chunk(png, "IHDR", ihdr);
    push_chunk(png, "IDAT", z);
    push_chunk(png, "IEND", {});

    char fname[64];
    std::snprintf(fname, sizeof(fname), "snap_%06llu.png", static_cast<unsigned long long>(req));
    const std::filesystem::path out_path = dir / fname;
    if (std::FILE *fp = std::fopen(out_path.string().c_str(), "wb")) {
        std::fwrite(png.data(), 1, png.size(), fp);
        std::fclose(fp);
        std::fprintf(stderr, "[vk][snap] saved %s (%ux%u)\n", out_path.string().c_str(), w, h);
    }
}

const char *VkBackend::sample_kind_name(SampleKind kind) {
    constexpr const char *names[] = {"guest", "native", "native_camera", "interp", "repeat", "overlay"};
    static_assert(std::size(names) == static_cast<std::size_t>(SampleKind::Count));
    return names[static_cast<std::size_t>(kind)];
}

bool VkBackend::show_to_swapchain(std::uint32_t tex_slot, float uv_max_x, float uv_max_y, bool linear_filter,
                                  PresentSource source, bool non_blocking, std::optional<float> phase) {
    const auto now = std::chrono::steady_clock::now();
    if (graphics_failed_ || now < present_retry_ || submitted_image_ ||
        (non_blocking && !gpu_frame_slot_ready())) {
        submit_recorded_without_present();
        return false;
    }
    ensure_recording();
    end_render_pass();

    const auto [pw, ph] = window_size();
    if (pw <= 0 || ph <= 0) {
        submit_recorded_without_present();
        return false;
    }

#ifdef VK_KHR_PRESENT_WAIT_EXTENSION_NAME
    // Check backpressure before submitting and leave the GE worker free on timeout.
    if (!swapchain_dirty_ && swapchain_.handle != VK_NULL_HANDLE && ctx_.caps.present_wait &&
        vkWaitForPresentKHR && swapchain_.next_present_id > 2u) {
        const auto wait = vkWaitForPresentKHR(ctx_.device, swapchain_.handle, swapchain_.next_present_id - 2u, 0u);
        if (wait == VK_TIMEOUT) {
            if (pace_trace_) ++pace_present_retries_;
            present_retry_ = now + std::chrono::milliseconds(1);
            submit_recorded_without_present();
            return false;
        }
        if (wait == VK_ERROR_OUT_OF_DATE_KHR) swapchain_dirty_ = true;
        else if (wait != VK_SUCCESS && wait != VK_SUBOPTIMAL_KHR) {
            fail_graphics("present readiness", wait);
            return false;
        }
    }
#endif

    if (swapchain_.handle == VK_NULL_HANDLE || swapchain_dirty_ ||
        static_cast<std::uint32_t>(pw) != swapchain_.extent.width ||
        static_cast<std::uint32_t>(ph) != swapchain_.extent.height) {
        if (preserving_guest_recording_) {
            submit_recorded_without_present();
            swapchain_dirty_ = true;
            return false;
        }
        // Submit already-recorded 3D work & layout transitions before recreating the swapchain
        // so tracked VkImageResource::layout values stay 100% synchronized with GPU state!
        submit_recorded_without_present();
        if (swapchain_.recreate(ctx_, pw, ph)) {
            pipelines_.rebuild_swapchain_pipelines(ctx_, swapchain_.format);
            swapchain_dirty_ = false;
        } else {
            swapchain_dirty_ = true;
            return false;
        }
        ensure_recording();
    }

    // Overlay GPU work is confined to this presentation command buffer, including uploads.
    upload_overlay_if_needed();
    if (overlay_visible_ && overlay_continuous_) {
        if (preserving_guest_recording_) {
            submit_recorded_without_present();
            return false;
        }
        build_menu_blur(tex_slot, uv_max_x, uv_max_y);
        if (blur_src_slot_ != 0) {
            tex_slot = blur_src_slot_;
            uv_max_x = 1.0f;
            uv_max_y = 1.0f;
            linear_filter = true;
        }
    }

    std::uint32_t img_idx = 0;
    const auto acq_t0 = prof_.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const std::uint64_t acq_timeout = non_blocking ? 0u : UINT64_MAX;
    VkResult acq = vkAcquireNextImageKHR(ctx_.device, swapchain_.handle, acq_timeout,
                                         recording_frame().image_available, VK_NULL_HANDLE, &img_idx);
    if (prof_.enabled) {
        prof_.acq_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - acq_t0).count());
    }
    if (acq == VK_TIMEOUT || acq == VK_NOT_READY) {
        if (pace_trace_) ++pace_acquire_retries_;
        present_retry_ = now + std::chrono::milliseconds(1);
        submit_recorded_without_present();
        return false;
    }
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
        submit_recorded_without_present();
        if (preserving_guest_recording_) {
            swapchain_dirty_ = true;
            return false;
        }
        if (swapchain_.recreate(ctx_, pw, ph)) {
            pipelines_.rebuild_swapchain_pipelines(ctx_, swapchain_.format);
            swapchain_dirty_ = false;
        } else {
            swapchain_dirty_ = true;
        }
        return false;
    }
    if (acq == VK_SUBOPTIMAL_KHR) {
        swapchain_dirty_ = true;
    } else if (acq != VK_SUCCESS) {
        fail_graphics("swapchain acquire", acq);
        return false;
    }

    VkCommandBuffer cmd = recording_cmd();
    VkImage swap_img = swapchain_.images[img_idx];
    vk::Context::cmd_transition_image(cmd, swap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo att{};
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = swapchain_.views[img_idx];
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{0, 0}, swapchain_.extent};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;

    vkCmdBeginRendering(cmd, &ri);

    // Letterboxed viewport (or widescreen when active).
    const float win_w = static_cast<float>(swapchain_.extent.width);
    const float win_h = static_cast<float>(swapchain_.extent.height);
    const float wide = live_->wide_aspect.load(std::memory_order_relaxed);
    const float target_aspect = wide > 0.0f ? wide : (480.0f / 272.0f);
    float draw_w = win_w, draw_h = win_h;
    if (win_w / win_h > target_aspect) draw_w = win_h * target_aspect;
    else draw_h = win_w / target_aspect;
    const float vx = (win_w - draw_w) * 0.5f;
    const float vy = (win_h - draw_h) * 0.5f;

    VkViewport vp{vx, vy, draw_w, draw_h, 0.0f, 1.0f};
    VkRect2D sc{{static_cast<std::int32_t>(vx), static_cast<std::int32_t>(vy)},
                {static_cast<std::uint32_t>(draw_w), static_cast<std::uint32_t>(draw_h)}};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);

    VkDescriptorSet set0 = descriptors_.set();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.present_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.present_layout, 0, 1, &set0, 0, nullptr);

    vk::PresentPush pp{{uv_max_x, uv_max_y}, tex_slot,
                       vk::BindlessDescriptors::sampler_index(linear_filter, false, true, true, 1), 1.0f};
    vkCmdPushConstants(cmd, pipelines_.present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(pp), &pp);
    vkCmdDraw(cmd, 3, 1, 0, 0);

    // Draw overlay (system dialogs, in-game menu, HUD overlays).
    if (overlay_visible_ && overlay_tex_.bindless_slot != 0) {
        const float ov_aspect = overlay_aspect_ > 0.0f ? overlay_aspect_ : (480.0f / 272.0f);
        float ow = win_w, oh = win_h;
        if (win_w / win_h > ov_aspect) ow = win_h * ov_aspect;
        else oh = win_w / ov_aspect;
        const float ox = (win_w - ow) * 0.5f;
        const float oy = (win_h - oh) * 0.5f;
        VkViewport ovp{ox, oy, ow, oh, 0.0f, 1.0f};
        VkRect2D osc{{static_cast<std::int32_t>(ox), static_cast<std::int32_t>(oy)},
                     {static_cast<std::uint32_t>(ow), static_cast<std::uint32_t>(oh)}};
        vkCmdSetViewport(cmd, 0, 1, &ovp);
        vkCmdSetScissor(cmd, 0, 1, &osc);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.overlay_pipe);
        const float ft = std::clamp(static_cast<float>(SDL_GetTicks() - overlay_shown_at_ms_) / 150.0f, 0.0f, 1.0f);
        const float alpha = ft * (2.0f - ft); // smooth ease-out fade-in
        vk::PresentPush op{{1.0f, 1.0f}, overlay_tex_.bindless_slot,
                           vk::BindlessDescriptors::sampler_index(true, false, true, true, 1), alpha};
        vkCmdPushConstants(cmd, pipelines_.present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(op), &op);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    vkCmdEndRendering(cmd);

    vk::Context::cmd_transition_image(cmd, swap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                      VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0);

    return submit_swapchain_image(img_idx, source, phase);
}

bool VkBackend::submit_swapchain_image(std::uint32_t swap_img_idx, PresentSource source, std::optional<float> phase) {
    FrameSlice &f = recording_frame();
    vkEndCommandBuffer(recording_cmd());
    recording_frame().recording = false;

    const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;

    std::array<VkSemaphoreSubmitInfo, 2> waits{{{
        VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, f.image_available, 0,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0}}};
    std::uint32_t wait_count = 1u;
    if (test_gpu_stall_ms_ > 0 && !test_gpu_gate_ && quest_presents_ >= 90u) {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr,
                                       VK_SEMAPHORE_TYPE_TIMELINE, 0};
        VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type, 0};
        const auto result = vkCreateSemaphore(ctx_.device, &create, nullptr, &test_gpu_gate_);
        if (result == VK_SUCCESS) {
            waits[wait_count++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, test_gpu_gate_, 1,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
            const auto delay = std::chrono::milliseconds(test_gpu_stall_ms_);
            stall_trace_until_ = std::chrono::steady_clock::now() + delay + std::chrono::seconds(2);
            const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            std::fprintf(stderr, "[vk][gpu-stall] scheduled_ms=%d signal=%llu host_us=%lld\n", test_gpu_stall_ms_,
                         static_cast<unsigned long long>(sig), static_cast<long long>(host_us));
            test_gpu_release_ = std::thread([device = ctx_.device, gate = test_gpu_gate_, delay] {
                std::this_thread::sleep_for(delay);
                const VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, gate, 1};
                const auto released = vkSignalSemaphore(device, &signal);
                const auto released_at = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                std::fprintf(stderr, "[vk][gpu-stall] release=%d host_us=%lld\n",
                             static_cast<int>(released), static_cast<long long>(released_at));
            });
        } else {
            std::fprintf(stderr, "[vk][gpu-stall] create failed (%d)\n", static_cast<int>(result));
        }
        test_gpu_stall_ms_ = 0;
    }
    VkCommandBufferSubmitInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
    std::array<VkSemaphoreSubmitInfo, 2> signals = {{
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, swapchain_.render_finished[swap_img_idx], 0,
         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
    }};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, wait_count, waits.data(), 1, &cmd_info,
                     static_cast<std::uint32_t>(signals.size()), signals.data()};

    std::chrono::microseconds queue_wait{};
    {
        const auto requested = native_lock_trace_ ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        if (native_lock_trace_)
            queue_wait = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - requested);
        if (!submit_graphics(si, sig)) return false;
    }
    if (source.kind == SampleKind::NativeCamera) {
        if (test_texture_trim_pending_) trim_game_texture_cache(true);
        if (test_pack_trim_pending_ && frame_number_ % 30u == 0u &&
            pack_streamer_.trim_vram(ctx_, descriptors_, sig + 7u, frame_number_, leased_scene_textures(), true)) {
            pack_cache_.clear();
            frame_tex_cache_.clear();
            test_pack_trim_pending_ = false;
        }
    }
    if (preserving_guest_recording_ && pace_trace_)
        std::fprintf(stderr, "[vk][native-guest-open] seq=%llu slot=%d signal=%llu\n",
                     static_cast<unsigned long long>(submit_sequence_ + 1u), frame_slot_,
                     static_cast<unsigned long long>(sig));
    if (native_split_guest_slot_ && recording_native_ && pace_trace_)
        std::fprintf(stderr, "[vk][native-guest-slot] slot=%d effect_slot=%d guest_signal=%llu shared_signal=%llu\n",
                     frame_slot_, effect_slot_, static_cast<unsigned long long>(frames_[frame_slot_].timeline_value),
                     static_cast<unsigned long long>(shared_effect_slot_until_[effect_slot_]));
    advance_submission_slots();
    submitted_image_ = SubmittedImage{swap_img_idx, sig, frame_number_, pacer_.sim_tick_id(),
                                      std::chrono::steady_clock::now(), phase, source, ++submit_sequence_};
    if (pace_trace_) {
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            submitted_image_->submitted_at.time_since_epoch()).count();
        std::fprintf(stderr,
                     "[vk][queue-submit] seq=%llu signal=%llu tick=%llu source=%llu next_source=%llu "
                     "kind=%s phase=%.5f host_us=%lld native_cmd=%d render_worker=%d queue_wait_us=%lld native_slot=%d\n",
                     static_cast<unsigned long long>(submitted_image_->sequence), static_cast<unsigned long long>(sig),
                     static_cast<unsigned long long>(submitted_image_->tick), static_cast<unsigned long long>(source.scene),
                     static_cast<unsigned long long>(source.next_scene), sample_kind_name(source.kind),
                     static_cast<double>(phase.value_or(-1.0f)), static_cast<long long>(host_us), recording_native_,
                     recording_on_native_worker_, static_cast<long long>(queue_wait.count()),
                     recording_native_ ? static_cast<int>(native_frame_slot_) : -1);
    }
    return true;
}

VkBackend::PresentCompletion VkBackend::queue_present(const PresentJob &job) {
    VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr,
                          1, &job.render_finished, 1, &job.swapchain, &job.image, nullptr};
#ifdef VK_KHR_PRESENT_ID_EXTENSION_NAME
    VkPresentIdKHR present_id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &job.id};
    if (job.id != 0u) info.pNext = &present_id;
#endif
    const auto requested = native_lock_trace_ ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    std::lock_guard lock(ctx_.graphics_queue_mutex);
    const auto started = std::chrono::steady_clock::now();
    const auto result = vkQueuePresentKHR(ctx_.graphics_queue, &info);
    const auto returned = std::chrono::steady_clock::now();
    return {result, returned, std::chrono::duration_cast<std::chrono::microseconds>(returned - started),
            native_lock_trace_ ? std::chrono::duration_cast<std::chrono::microseconds>(started - requested)
                               : std::chrono::microseconds::zero()};
}

void VkBackend::present_worker_main(std::stop_token stop) {
    std::unique_lock lock(present_worker_mutex_);
    while (present_worker_wake_.wait(lock, stop, [this] { return present_job_.has_value(); })) {
        const auto job = *present_job_;
        present_job_.reset();
        lock.unlock();
        const auto completion = queue_present(job);
        lock.lock();
        present_completion_ = completion;
    }
}

bool VkBackend::may_queue_native_present_early() const noexcept {
    return native_early_present_ && present_worker_.joinable() && pacer_.fps_limit() == 0 &&
           submitted_image_ && submitted_image_->source.kind == SampleKind::NativeCamera;
}

void VkBackend::present_ready_image(std::chrono::steady_clock::time_point now) {
    if (graphics_failed_ || !submitted_image_) return;
    auto &pending = *submitted_image_;
    std::uint64_t present_id = 0u;
#ifdef VK_KHR_PRESENT_ID_EXTENSION_NAME
    if (ctx_.caps.present_id) present_id = swapchain_.next_present_id;
#endif

    if (!pending.ready) {
        std::uint64_t complete = 0u;
        const auto result = vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &complete);
        if (result != VK_SUCCESS) {
            fail_graphics("pending present timeline", result);
            return;
        }
        if (complete >= pending.timeline) {
            pending.ready = true;
            if (pace_trace_) {
                pending.gpu_ready_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    now.time_since_epoch()).count();
            }
            const auto delay = std::chrono::duration_cast<std::chrono::microseconds>(now - pending.submitted_at);
            if (delay <= std::chrono::milliseconds(30))
                render_lead_ = std::clamp((render_lead_ * 7 + delay) / 8, std::chrono::microseconds(500),
                                          std::chrono::microseconds(16000));
        }
    }

    PresentCompletion completion{};
    if (pending.queued_to_worker) {
        std::lock_guard lock(present_worker_mutex_);
        if (!present_completion_) return;
        completion = *present_completion_;
        present_completion_.reset();
    } else {
        if (!pending.ready && !may_queue_native_present_early()) return;
        if (now < pacer_.present_deadline(now)) return;

        // The per-image binary semaphore waits for the already-submitted render on the GPU.
        pending.early_present = !pending.ready;
        if (pace_trace_) {
            pending.present_job_us = std::chrono::duration_cast<std::chrono::microseconds>(
                now - pending.submitted_at).count();
        }
        const PresentJob job{swapchain_.handle, swapchain_.render_finished[pending.image], pending.image, present_id};
        if (present_worker_.joinable()) {
            // Keep the submitted image pending so acquisition and recreation cannot overtake the worker.
            pending.queued_to_worker = true;
            {
                std::lock_guard lock(present_worker_mutex_);
                assert(!present_job_ && !present_completion_);
                present_job_ = job;
            }
            present_worker_wake_.notify_one();
            return;
        }
        completion = queue_present(job);
    }

    const auto image = pending;
    submitted_image_.reset();
    const auto pres = completion.result;
    if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) swapchain_dirty_ = true;
    if (pres == VK_ERROR_OUT_OF_DATE_KHR) return;
    if (pres != VK_SUCCESS && pres != VK_SUBOPTIMAL_KHR) {
        fail_graphics("swapchain present", pres);
        return;
    }
#ifdef VK_KHR_PRESENT_ID_EXTENSION_NAME
    if (ctx_.caps.present_id) ++swapchain_.next_present_id;
#endif
    last_present_wall_ = completion.returned_at;
    if (image.source.kind == SampleKind::NativeCamera) {
        const bool first = image.source.scene != last_native_queued_scene_;
        last_native_queued_scene_ = image.source.scene;
        const auto visual_ready = image.early_present ? std::max(last_present_wall_, now) : last_present_wall_;
        const auto delay = std::chrono::duration_cast<std::chrono::microseconds>(visual_ready - image.submitted_at);
        if ((!image.early_present || image.ready) &&
            delay > std::chrono::microseconds::zero() && delay <= std::chrono::milliseconds(30)) {
            auto &estimate = native_queue_delay_[first];
            estimate = estimate.count() == 0 ? delay : (estimate * 7 + delay) / 8;
        }
    }
    if (image.phase && image.tick == pacer_.sim_tick_id())
        pacer_.on_present(last_present_wall_, *image.phase);
    else
        pacer_.on_overlay_present(last_present_wall_);
    if (pace_trace_) {
        ++pace_samples_[static_cast<std::size_t>(image.source.kind)];
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            last_present_wall_.time_since_epoch()).count();
        std::fprintf(stderr,
                     "[vk][queue-present] scene=%llu signal=%llu host_us=%lld seq=%llu tick=%llu source=%llu "
                     "kind=%s ready_observed_us=%lld present_id=%llu present_worker=%d present_call_us=%lld "
                     "early_present=%d submit_to_job_us=%lld queue_wait_us=%lld\n",
                     static_cast<unsigned long long>(image.scene), static_cast<unsigned long long>(image.timeline),
                     static_cast<long long>(host_us), static_cast<unsigned long long>(image.sequence),
                     static_cast<unsigned long long>(image.tick), static_cast<unsigned long long>(image.source.scene),
                     sample_kind_name(image.source.kind), static_cast<long long>(image.gpu_ready_us),
                     static_cast<unsigned long long>(present_id), image.queued_to_worker,
                     static_cast<long long>(completion.call_time.count()), image.early_present,
                     static_cast<long long>(image.present_job_us),
                     static_cast<long long>(completion.queue_wait.count()));
    }
    quest_presents_ += live_->quest_hud.load(std::memory_order_relaxed);
    ++pace_presents_;
}

void VkBackend::present_ordinary(std::uint32_t slot, float uv_x, float uv_y, bool linear, PresentSource source) {
    if (show_to_swapchain(slot, uv_x, uv_y, linear, source, true, 1.0f)) {
        pending_present_.reset();
    } else if (!graphics_failed_ && slot != 0) {
        pending_present_ = PendingPresent{slot, uv_x, uv_y, linear, source};
    }
}

bool VkBackend::capture_deferred_batch(const RenderTarget &target, bool clear) {
    // Reserve enough of a fresh vertex slice to replay the captured frame in one submission.
    constexpr std::size_t kMaxDeferredVertices = kVertexRingBytes / (2 * sizeof(GpuVertex));
    const bool same_display = deferred_display_ && deferred_display_->target == target.address;
    if (same_display && !setup_.is_killcam &&
        batch_.size() + deferred_display_->vertices.size() <= kMaxDeferredVertices) {
        return true;
    }
    constexpr std::size_t kMaxDeferredFrames = 4;
    if (!deferred_display_ && (pacer_.decoupled() || (native_retain_scene_ && native_camera_capture_)) &&
        live_->quest_hud.load(std::memory_order_relaxed) &&
        cur_snap_.batches.empty() && !cur_snap_.unblendable && !main_display_replayed_ &&
        clear && setup_.through && shown_addrs_[0] != UINT32_MAX && is_shown_target(target.address) &&
        batch_.size() <= kMaxDeferredVertices && !recording_frame().recording) {
        const auto &key = setup_.key;
        const auto scissor = key_reg(key, kScissor2);
        // Only a complete color/depth clear can supersede earlier writes.
        const auto same_corner = [&](std::size_t a, std::size_t b) {
            return batch_[a].x == batch_[b].x && batch_[a].y == batch_[b].y;
        };
        const bool replaces_target = batch_.size() == 6 && (key_reg(key, kClearMode) & 0x700u) == 0x700u &&
            (key_reg(key, kScissor1) & 0xFFFFFu) == 0 &&
            (scissor & 0x3FFu) + 1 >= target.width && ((scissor >> 10u) & 0x3FFu) + 1 >= target.height &&
            same_corner(0, 3) && same_corner(2, 4) &&
            batch_[1].x == batch_[2].x && batch_[1].y == batch_[0].y &&
            batch_[5].x == batch_[0].x && batch_[5].y == batch_[2].y &&
            batch_[0].x <= 0 && batch_[0].y <= 0 &&
            batch_[2].x >= static_cast<float>(target.width) && batch_[2].y >= static_cast<float>(target.height);
        if (native_defer_guest_post_ && replaces_target) {
            std::erase_if(ready_displays_, [&](const DeferredDisplay &old) {
                if (!old.native_trial || old.target != target.address) return false;
                if (pace_trace_)
                    std::fprintf(stderr, "[vk][native-guest-post] event=overwrite frame=%llu target=%06x\n",
                                 static_cast<unsigned long long>(old.frame), old.target);
                return true;
            });
        }
        const bool readback_due = target.last_vram_copy == 0u || frame_number_ + 1u - target.last_vram_copy >= 4u;
        const bool native_trial = native_defer_guest_post_ && native_lighting_ && !pacer_.decoupled() &&
                                  (native_camera_window_ || native_scene_pending_) && !readback_due;
        const bool busy = defer_busy_display_ && (!ready_displays_.empty() || !gpu_frame_slot_ready());
        if (ready_displays_.size() < kMaxDeferredFrames && (native_trial || busy)) {
            auto &display = deferred_display_.emplace();
            display.target = target.address;
            display.frame = frame_number_;
            display.replaces_target = replaces_target;
            display.native_trial = native_trial;
            if (pace_trace_) {
                std::fprintf(stderr, "[vk][deferred-display] capture frame=%llu target=%06x overwrite=%d native_trial=%d\n",
                             static_cast<unsigned long long>(frame_number_), target.address, replaces_target, native_trial);
            }
            return true;
        }
    }
    drain_deferred_displays();
    return false;
}

void VkBackend::reset_main_raster_state() {
    frame_had_3d_ = false;
    captured_clean_3d_ = false;
    lit_3d_this_frame_ = false;
    main_depth_snapped_ = false;
    main_water_snapped_ = false;
    main_water_params_addr_ = 0u;
    main_msaa_started_ = false;
    main_hdr_started_ = false;
    main_backdrop_target_ = UINT32_MAX;
    main_3d_finished_ = false;
    main_taa_jitter_set_ = false;
}

void VkBackend::replay_deferred_display(DeferredDisplay &display, bool complete) {
    if (display.native_trial && pace_trace_)
        std::fprintf(stderr, "[vk][native-guest-post] event=replay frame=%llu target=%06x complete=%d\n",
                     static_cast<unsigned long long>(display.frame), display.target, complete);
    const auto target = targets_.find(display.target);
    if (target == targets_.end()) return;

    const auto swap_inputs = [&] {
        std::swap(display.light, cur_light_in_);
        std::swap(display.lights, cur_vfx_lights_);
        std::swap(display.view, cur_view_mat_);
        std::swap(display.has_view, has_cur_view_mat_);
        std::swap(display.visual_time, active_visual_time_sec_);
        if (display.native_trial) {
            std::swap(display.shadow_verts, cur_shadow_verts_);
            std::swap(display.shadow_batches, cur_shadow_batches_);
            std::swap(display.rt_static_verts, cur_rt_static_verts_);
            std::swap(display.rt_static_batches, cur_rt_static_batches_);
            std::swap(display.rt_dyn_verts, cur_rt_dyn_verts_);
        }
    };
    if (complete) swap_inputs();
    const auto setup = setup_;
    auto saved_batch = std::move(batch_);
    reset_main_raster_state();
    replaying_display_ = true;
    replaying_scene_ = display.frame + 1u;
    for (const auto &draw : display.batches) {
        setup_ = draw.setup;
        const auto first = display.vertices.begin() + draw.v_offset;
        batch_.assign(first, first + draw.v_count);
        draw_batch();
    }
    batch_ = std::move(saved_batch);
    setup_ = setup;

    if (!complete) {
        replaying_display_ = false;
        main_display_replayed_ = true;
        return;
    }

    auto &rt = target->second;
    if (frame_had_3d_ && !lit_3d_this_frame_) {
        end_render_pass();
        std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> lights{};
        const auto count = has_cur_view_mat_ ? build_view_lights(cur_view_mat_, cur_vfx_lights_, lights) : 0u;
        apply_post_3d(rt, cur_light_in_, nullptr, false, false, main_taa_jitter_uv_, main_hdr_started_,
                      lights.data(), count);
    }
    replaying_display_ = false;
    if (frame_had_3d_ && !captured_clean_3d_) capture_clean_3d_snapshot(rt);
    end_render_pass();
    copy_shown_to_vram(&rt);
    if (rt.color.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        ensure_recording();
        transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }
    swap_inputs();
    reset_main_raster_state();
}

void VkBackend::drain_deferred_displays(std::source_location from) {
    if (ready_displays_.empty() && !deferred_display_) return;
    if (pace_trace_) {
        std::fprintf(stderr, "[vk][deferred-display] ordered frame=%llu complete=%zu partial=%d caller=%s line=%u\n",
                     static_cast<unsigned long long>(frame_number_), ready_displays_.size(),
                     deferred_display_.has_value(), from.function_name(), static_cast<unsigned>(from.line()));
    }
    for (auto &display : ready_displays_) {
        replay_deferred_display(display, true);
        submit_recorded_without_present();
    }
    ready_displays_.clear();
    if (deferred_display_) {
        replay_deferred_display(*deferred_display_, false);
        deferred_display_.reset();
    }
}

void VkBackend::present_deferred_display() {
    auto &display = ready_displays_.front();
    const auto addr = display.target;
    const auto frame = display.frame;
    replay_deferred_display(display, true);
    ready_displays_.pop_front();
    // Submit framebuffer updates in order. Only the newest complete frame is presented.
    if (ready_displays_.empty()) {
        if (const auto it = targets_.find(addr); it != targets_.end()) {
            const auto &rt = it->second;
            last_shown_slot_ = rt.color.bindless_slot;
            last_shown_scene_ = rt.content_scene;
            last_shown_uv_[0] = std::min(1.0f, 480.0f / static_cast<float>(rt.width));
            last_shown_uv_[1] = std::min(1.0f, 272.0f / static_cast<float>(rt.height));
            last_shown_linear_ = true;
            if (pace_trace_) {
                std::fprintf(stderr, "[vk][deferred-display] present frame=%llu target=%06x\n",
                             static_cast<unsigned long long>(frame), addr);
            }
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                             {SampleKind::Guest, last_shown_scene_});
        }
    }
    submit_recorded_without_present();
}

void VkBackend::apply_live_scale() {
    const int req = live_->scale.exchange(0, std::memory_order_relaxed);
    if (req >= 1 && req <= 10 && req != scale_) {
        drain_deferred_displays();
        submit_recorded_without_present();
        if (pace_trace_) std::fprintf(stderr, "[vk][render-scale] previous=%d current=%d\n", scale_, req);
        scale_ = req;
        reset_interp_state();
        for (auto &[addr, rt] : targets_) {
            retire_image(rt.color);
            retire_image(rt.depth);
        }
        targets_.clear();
        retire_image(interp_rt_.color);
        retire_image(interp_rt_.depth);
        retire_image(copy_tex_);
        for (auto *image : guest_scratch_.images()) retire_image(*image);
        for (auto *image : native_scratch_.images()) retire_image(*image);
        retire_image(killcam_clean_);
        retire_image(killcam_staging_);
        retire_image(killcam_pinned_.image);
        killcam_pinned_.valid = false;
        killcam_pinned_.thumb.clear();
        for (auto &ks : killcam_slots_) {
            retire_image(ks.image);
            ks.valid = false;
            ks.thumb.clear();
        }
        lighting_.reset_taa_history();
        lighting_.reset_exposure();
        if (native_lighting_) native_lighting_->reset_display_history();
        taa_have_prev_ = false;
        killcam_clean_valid_ = false;
        killcam_clean_target_ = UINT32_MAX;
    }
}

void VkBackend::apply_live_fps() {
    bool changed = false;
    const int fg_req = live_->frame_gen.exchange(-2, std::memory_order_relaxed);
    if (fg_req != -2) {
        if (fg_req == 0) {
            drain_deferred_displays();
            submit_recorded_without_present();
        }
        pacer_.set_frame_gen(fg_req);
        changed = true;
    }
    const int fps_req = live_->fps.exchange(-1, std::memory_order_relaxed);
    if (fps_req == 0 || (fps_req >= 30 && fps_req <= 360)) {
        target_fps_ = fps_req;
        pacer_.set_fps_limit(fps_req);
        changed = true;
    }
    if (changed) {
        discard_native_scene();
        if (!pacer_.decoupled()) {
            reset_interp_state();
        }
        lighting_.reset_taa_history();
        if (native_lighting_) native_lighting_->reset_display_history();
        taa_have_prev_ = false;
    }
}

bool VkBackend::gpu_frame_slot_ready(bool optional, int placement_slot) const {
    auto needed = guest_slot_signal();
    if (optional || recording_native_) needed = std::max(needed, native_frame_signal());
    if (optional) needed = std::max(needed, optional_submission_);
    if (placement_slot >= 0) needed = std::max(needed, placement_output_until_[placement_slot]);
    if (needed == 0u || ctx_.graphics_timeline == VK_NULL_HANDLE) return true;
    std::uint64_t completed = 0u;
    if (vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &completed) != VK_SUCCESS) return false;
    const bool ready = completed >= needed;
    const auto scene = native_scene_pending_ ? blend_newer_.scene : (native_camera_window_ ? blend_older_.scene : 0u);
    if (native_admission_trace_ && optional && scene &&
        (admission_trace_scene_ != scene || admission_trace_signal_ != needed ||
         admission_trace_ready_ != ready)) {
        admission_trace_scene_ = scene;
        admission_trace_signal_ = needed;
        admission_trace_ready_ = ready;
        std::fprintf(stderr, "[vk][native-admission] event=gpu_observe scene=%llu host_us=%lld required=%llu "
                             "completed=%llu guest_signal=%llu native_signal=%llu ready=%d pending=%d seq=%llu\n",
                     static_cast<unsigned long long>(admission_trace_scene_),
                     render_trace_us(std::chrono::steady_clock::now()), static_cast<unsigned long long>(needed),
                     static_cast<unsigned long long>(completed), static_cast<unsigned long long>(guest_slot_signal()),
                     static_cast<unsigned long long>(native_frame_signal()), ready, native_scene_pending_.has_value(),
                     static_cast<unsigned long long>(submit_sequence_));
    }
    return ready;
}

bool VkBackend::raw_slot_ready(int slot) const {
    if (slot < 0 || slot >= 3) return false;
    const SnapRawBuf &b = raw_ring_[slot];
    if (b.last_gpu_timeline == 0u || ctx_.graphics_timeline == VK_NULL_HANDLE) return true;
    std::uint64_t completed = 0u;
    if (vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &completed) != VK_SUCCESS) return false;
    return completed >= b.last_gpu_timeline;
}

int VkBackend::pick_ready_raw_slot(int exclude_a, int exclude_b) const {
    for (int offset = 0; offset < 3; ++offset) {
        const int s = (raw_next_slot_ + offset) % 3;
        if (s == exclude_a || s == exclude_b) continue;
        if (raw_slot_ready(s)) return s;
    }
    return -1;
}

bool VkBackend::prepare_snap_raw(SnapRawBuf &dst, std::size_t rbytes, bool non_blocking) {
    if (rbytes == 0) return false;
    if (dst.last_gpu_timeline != 0) {
        if (non_blocking) {
            std::uint64_t completed = 0u;
            if (vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &completed) != VK_SUCCESS ||
                completed < dst.last_gpu_timeline) {
                return false;
            }
        } else {
            ctx_.wait_timeline(ctx_.graphics_timeline, dst.last_gpu_timeline);
        }
    }
    if (dst.cap < rbytes || dst.buf == VK_NULL_HANDLE) {
        // The slot's last GPU use has completed, including when replacing its buffer.
        if (dst.buf != VK_NULL_HANDLE) {
            vmaDestroyBuffer(ctx_.allocator, dst.buf, dst.alloc);
            dst = SnapRawBuf{};
        }
        dst.cap = std::max(rbytes, std::size_t{4u << 20});
        VkBufferCreateInfo bci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, nullptr, 0, dst.cap,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                               VK_SHARING_MODE_EXCLUSIVE, 0, nullptr};
        VmaAllocationCreateInfo vaci{};
        vaci.usage = VMA_MEMORY_USAGE_AUTO;
        vaci.flags = VMA_ALLOCATION_CREATE_HOST_ACCESS_SEQUENTIAL_WRITE_BIT | VMA_ALLOCATION_CREATE_MAPPED_BIT;
        vaci.requiredFlags = VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VmaAllocationInfo rinfo{};
        if (vmaCreateBuffer(ctx_.allocator, &bci, &vaci, &dst.buf, &dst.alloc, &rinfo) != VK_SUCCESS) {
            dst = SnapRawBuf{};
            return false;
        }
        VkBufferDeviceAddressInfo bdai{VK_STRUCTURE_TYPE_BUFFER_DEVICE_ADDRESS_INFO, nullptr, dst.buf};
        dst.addr = vkGetBufferDeviceAddress(ctx_.device, &bdai);
        dst.mapped = rinfo.pMappedData;
    }
    return dst.mapped && dst.addr != 0;
}

bool VkBackend::upload_snap_raw(SnapRawBuf &dst, const std::vector<vk::RawGpuVertex> &verts, bool non_blocking) {
    const std::size_t rbytes = verts.size() * sizeof(vk::RawGpuVertex);
    if (!prepare_snap_raw(dst, rbytes, non_blocking)) return false;
    std::memcpy(dst.mapped, verts.data(), rbytes);
    if (pace_trace_) pace_raw_bytes_ += rbytes;
    return true;
}

void VkBackend::snapshot_soft_depth(RenderTarget &rt) {
    auto &images = scratch();
    if (rt.depth.image == VK_NULL_HANDLE) return;
    ensure_recording();
    end_render_pass();
    if (images.soft_depth_copy.image == VK_NULL_HANDLE ||
        images.soft_depth_copy.width != rt.depth.width || images.soft_depth_copy.height != rt.depth.height) {
        retire_image(images.soft_depth_copy);
        if (!images.soft_depth_copy.create(ctx_, &descriptors_, rt.depth.width, rt.depth.height, VK_FORMAT_D32_SFLOAT,
                                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                     VK_IMAGE_ASPECT_DEPTH_BIT)) {
            return;
        }
    }
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(images.soft_depth_copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy cp{};
    cp.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    cp.extent = {rt.depth.width, rt.depth.height, 1};
    vkCmdCopyImage(recording_cmd(), rt.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   images.soft_depth_copy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    transition_resource(images.soft_depth_copy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
}

bool VkBackend::snapshot_water_bg(RenderTarget &rt, bool use_hdr) {
    auto &images = scratch();
    if (rt.depth.image == VK_NULL_HANDLE) return false;
    VkImageResource &src_col = (use_hdr && images.hdr_color.image != VK_NULL_HANDLE) ? images.hdr_color : rt.color;
    if (src_col.image == VK_NULL_HANDLE) return false;
    ensure_recording();
    end_render_pass();

    const VkFormat col_fmt = (use_hdr && images.hdr_color.image != VK_NULL_HANDLE) ? VK_FORMAT_R16G16B16A16_SFLOAT
                                                                              : VK_FORMAT_R8G8B8A8_UNORM;
    // Half-res reflection snapshot & replay (4x lower fillrate/bandwidth, visually identical under water waves!).
    const std::uint32_t rw = std::max(1u, src_col.width / 2u);
    const std::uint32_t rh = std::max(1u, src_col.height / 2u);
    if (images.water_bg_color.image == VK_NULL_HANDLE || images.water_bg_color.width != rw ||
        images.water_bg_color.height != rh || images.water_bg_color.format != col_fmt) {
        retire_image(images.water_bg_color);
        if (!images.water_bg_color.create(ctx_, &descriptors_, rw, rh, col_fmt,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
    }
    if (images.water_bg_depth.image == VK_NULL_HANDLE || images.water_bg_depth.width != rw ||
        images.water_bg_depth.height != rh) {
        retire_image(images.water_bg_depth);
        if (!images.water_bg_depth.create(ctx_, &descriptors_, rw, rh, VK_FORMAT_D32_SFLOAT,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                    VK_IMAGE_ASPECT_DEPTH_BIT)) {
            return false;
        }
    }

    transition_resource(src_col, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(images.water_bg_color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(images.water_bg_depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageBlit bl_c{};
    bl_c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl_c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl_c.srcOffsets[1] = {static_cast<std::int32_t>(src_col.width), static_cast<std::int32_t>(src_col.height), 1};
    bl_c.dstOffsets[1] = {static_cast<std::int32_t>(rw), static_cast<std::int32_t>(rh), 1};
    vkCmdBlitImage(recording_cmd(), src_col.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   images.water_bg_color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl_c, VK_FILTER_LINEAR);

    VkImageBlit bl_d{};
    bl_d.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    bl_d.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    bl_d.srcOffsets[1] = {static_cast<std::int32_t>(rt.depth.width), static_cast<std::int32_t>(rt.depth.height), 1};
    bl_d.dstOffsets[1] = {static_cast<std::int32_t>(rw), static_cast<std::int32_t>(rh), 1};
    vkCmdBlitImage(recording_cmd(), rt.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   images.water_bg_depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl_d, VK_FILTER_NEAREST);

    transition_resource(images.water_bg_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_resource(images.water_bg_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_resource(src_col, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                        VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    return images.water_bg_color.bindless_slot != 0u && images.water_bg_depth.bindless_slot != 0u;
}

std::uint32_t VkBackend::build_view_lights(
    const interpolation::Matrix &view_mat, const std::vector<SemanticPointLight> &vfx_lights,
    std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> &out_lights,
    const SemanticSceneFrame *scene_lights) const {
    if (!want_vk_effect(LiveSettings::kVkEffectDynamicLights)) return 0u;
    std::uint32_t count = 0u;
    auto push_world_light = [&](const SemanticPointLight &src) {
        if (count >= vk::LightingFrameInput::kMaxViewLights || src.intensity <= 0.01f || src.radius <= 1.0f) return;
        const float wx = src.world_pos[0], wy = src.world_pos[1], wz = src.world_pos[2];
        const float vx = view_mat[0] * wx + view_mat[4] * wy + view_mat[8] * wz + view_mat[12];
        const float vy = view_mat[1] * wx + view_mat[5] * wy + view_mat[9] * wz + view_mat[13];
        const float vz = view_mat[2] * wx + view_mat[6] * wy + view_mat[10] * wz + view_mat[14];
        // Cull lights well behind the camera or far beyond visible range.
        if (vz > src.radius || vz < -2500.0f) return;
        vk::ViewPointLight &dst = out_lights[count++];
        // Negate Y to match lighting_composite.comp's +Y-down screen-aligned view space.
        dst.pos_radius[0] = vx;
        dst.pos_radius[1] = -vy;
        dst.pos_radius[2] = vz;
        dst.pos_radius[3] = src.radius;
        dst.color_intensity[0] = std::pow(std::clamp(src.color[0], 0.0f, 1.0f), 2.2f);
        dst.color_intensity[1] = std::pow(std::clamp(src.color[1], 0.0f, 1.0f), 2.2f);
        dst.color_intensity[2] = std::pow(std::clamp(src.color[2], 0.0f, 1.0f), 2.2f);
        dst.color_intensity[3] = src.intensity;
    };
    for (const auto &l : vfx_lights) push_world_light(l);
    SemanticSceneFrame current_lights{};
    if (!scene_lights) {
        std::lock_guard<std::mutex> lock(live_->semantic_mutex);
        current_lights = live_->semantic_frame;
        scene_lights = &current_lights;
    }
    const auto count_lights = std::min<std::size_t>(scene_lights->light_count, scene_lights->lights.size());
    for (std::size_t i = 0; i < count_lights; ++i) push_world_light(scene_lights->lights[i]);
    return count;
}

void VkBackend::render_sun_shadow_pass(const interpolation::Matrix &view_mat, const vk::LightingFrameInput &light_in,
                                       const std::vector<vk::ShadowVertex> &verts,
                                       const std::vector<vk::ShadowBatch> &batches,
                                       std::span<const ActorShadowRange> actor_ranges,
                                       const NativeRenderSample *native,
                                       std::span<const std::uint32_t> skin_draw_offsets,
                                       std::span<const vk::SampledSkinVertex> sampled_skin) {
    auto &sun_shadows = active_sun_shadows();
    if (!sun_shadows.ready() || !want_vk_effect(LiveSettings::kVkEffectSunShadows) || active_lighting().active_is_cave() ||
        verts.empty() || batches.empty()) {
        sun_shadows.invalidate();
        return;
    }
    const auto trace_start = native && native_admission_trace_ ? std::chrono::steady_clock::now()
                                                               : std::chrono::steady_clock::time_point{};
    ensure_recording();
    end_render_pass();
    FrameSlice &f = recording_frame();
    const std::size_t vbytes = verts.size() * sizeof(vk::ShadowVertex);
    const bool prepared = native && recording_native_ && f.shadow_scene == blend_older_.scene && f.shadow_scene != 0u;
    auto vsl = prepared ? f.shadow_vertices : f.vertices.allocate(vbytes, 16);
    if (!vsl.ptr) {
        sun_shadows.invalidate();
        return;
    }
    if (!prepared) std::memcpy(vsl.ptr, verts.data(), vbytes);
    if (native && native->skin_actor) {
        auto *vertices = reinterpret_cast<vk::ShadowVertex *>(vsl.ptr);
        for (const auto &range : actor_ranges) {
            if (range.actor != native->skin_actor || range.end > verts.size() ||
                range.draw >= blend_older_.summaries.size()) continue;
            const auto &draw = blend_older_.summaries[range.draw];
            const auto world = interpolation::multiply(native->inverse_camera, draw.view);
            const auto place = [&](vk::ShadowVertex &vertex, float x, float y, float z) {
                vertex.x = world[0] * x + world[4] * y + world[8] * z + world[12] + native->root_delta[0];
                vertex.y = world[1] * x + world[5] * y + world[9] * z + world[13] + native->root_delta[1];
                vertex.z = world[2] * x + world[6] * y + world[10] * z + world[14] + native->root_delta[2];
            };
            if (!sampled_skin.empty()) {
                if (range.draw >= skin_draw_offsets.size() || range.raw_start == UINT32_MAX) continue;
                const auto base = static_cast<std::size_t>(skin_draw_offsets[range.draw]);
                if (base == 0u) continue;
                const auto first = base - 1u + range.raw_start - blend_older_.draw_raw_start[range.draw];
                if (first + range.end - range.begin > sampled_skin.size()) continue;
                for (std::size_t i = range.begin; i < range.end; ++i) {
                    const auto &position = sampled_skin[first + i - range.begin].position;
                    place(vertices[i], position[0], position[1], position[2]);
                }
                continue;
            }
            for (auto i = range.begin; i < range.end; ++i) {
                place(vertices[i], verts[i].x, verts[i].y, verts[i].z);
            }
        }
    }
    const std::size_t nb = std::min<std::size_t>(batches.size(), 512u);
    auto psl = prepared ? f.shadow_params : f.params.allocate(nb * sizeof(vk::ShadowDrawParams), 16);
    if (!psl.ptr) {
        sun_shadows.invalidate();
        return;
    }
    float sun_dir[3]{};
    active_lighting().resolve_sun_dir_world(light_in, sun_dir);
    sun_shadows.render(recording_cmd(), descriptors_.set(), view_mat.data(), sun_dir, verts, batches,
                       f.vertices.buffer, vsl.offset, psl.ptr, psl.address, nb,
                       prepared ? f.shadow_cmd : VK_NULL_HANDLE);
    if (native && native_admission_trace_)
        std::fprintf(stderr, "[vk][native-shadow-record] scene=%llu prepared=%d batches=%zu bytes=%zu record_us=%lld\n",
                     static_cast<unsigned long long>(blend_older_.scene), prepared, nb, vbytes,
                     render_trace_us(std::chrono::steady_clock::now()) - render_trace_us(trace_start));
}

void VkBackend::apply_post_3d(RenderTarget &rt, const vk::LightingFrameInput &in,
                              const float *taa_prev_from_curr, bool taa_valid_reproj,
                              bool taa_reset, const float *curr_jitter_uv, bool use_hdr,
                              const vk::ViewPointLight *view_lights, std::uint32_t view_light_count,
                              const interpolation::Matrix *view_mat, bool force_skip_aa,
                              vk::LightingGpuTiming lighting_timing) {
    auto &sun_shadows = active_sun_shadows();
    auto &rt_shadows = active_rt_shadows();
    auto &images = scratch();
    if (!active_lighting().ready()) return;
    if (rt.color.image == VK_NULL_HANDLE || rt.depth.image == VK_NULL_HANDLE ||
        rt.color.bindless_slot == 0 || rt.depth.bindless_slot == 0) return;

    if (prof_.enabled && want_vk_effect(LiveSettings::kVkEffectFroxelFog) && frame_number_ % 60u == 0u) {
        std::fprintf(stderr,
                     "[vk][fog-view] frame=%llu target=%s depth=%u reset=%d view=%d "
                     "translation=(%.3f,%.3f,%.3f) proj=(%.5f,%.5f,%.5f,%.5f) vz=(%.2f,%.2f)\n",
                     static_cast<unsigned long long>(frame_number_), &rt == &interp_rt_ ? "generated" : "native",
                     rt.depth.bindless_slot, static_cast<int>(taa_reset), static_cast<int>(view_mat != nullptr),
                     view_mat ? (*view_mat)[12] : 0.0f, view_mat ? (*view_mat)[13] : 0.0f,
                     view_mat ? (*view_mat)[14] : 0.0f, in.proj[0], in.proj[5], in.proj[10], in.proj[14],
                     in.vz_scale, in.vz_center);
    }

    const int aa = effective_aa_mode();
    if (!preserving_guest_recording_ && aa != last_aa_mode_) {
        active_lighting().reset_taa_history();
        taa_have_prev_ = false;
        last_aa_mode_ = aa;
    }

    const std::uint32_t mask = live_->vulkan_effects_mask.load(std::memory_order_relaxed);
    constexpr std::uint32_t kNonFxaaLightingMask = LiveSettings::kVkEffectComputeMask & ~LiveSettings::kVkEffectFxaa;
    const bool want_lighting = live_->enhanced_lighting.load(std::memory_order_relaxed) &&
                               !active_lighting().active_is_ice_cave() &&
                               ((mask & kNonFxaaLightingMask) != 0u);
    const bool want_fxaa = !force_skip_aa && (aa == LiveSettings::kAaFxaa);
    const bool want_taa = !force_skip_aa && (aa == LiveSettings::kAaTaa);
    if (!want_lighting && !want_fxaa && !want_taa) return;

    ScopedTimer prof_scope(prof_.enabled, prof_.light_ns);

    const std::uint32_t w = (rt.width > 480u && rt.color.width == rt.width * static_cast<std::uint32_t>(scale_))
                                ? (480u * static_cast<std::uint32_t>(scale_))
                                : rt.color.width;
    const std::uint32_t h = (rt.height > 272u && rt.color.height == rt.height * static_cast<std::uint32_t>(scale_))
                                ? (272u * static_cast<std::uint32_t>(scale_))
                                : rt.color.height;
    if (w < 64u || h < 64u) return;

    ensure_recording();
    end_render_pass();

    FrameSlice &f = recording_frame();
    if (want_lighting) {
        auto pslice = f.params.allocate(sizeof(vk::LightingComputeParams) * vk::LightingPipeline::kParamSlotsPerDispatch, 16);
        if (!pslice.ptr) return;

        std::uint32_t hdr_slot = 0u;
        VkImageView mat_view = VK_NULL_HANDLE;
        if (use_hdr && images.hdr_color.image != VK_NULL_HANDLE && images.hdr_color.bindless_slot != 0) {
            transition_resource(images.hdr_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            hdr_slot = images.hdr_color.bindless_slot;
            if (images.mat_id.image != VK_NULL_HANDLE && images.mat_id.view != VK_NULL_HANDLE) {
                transition_resource(images.mat_id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                mat_view = images.mat_id.view;
            }
        } else {
            transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        transition_resource(rt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

        VkDeviceAddress lights_bda = 0;
        std::uint32_t light_cnt = 0;
        if (view_lights && view_light_count > 0u) {
            const std::uint32_t clamped = std::min<std::uint32_t>(
                view_light_count, static_cast<std::uint32_t>(vk::LightingFrameInput::kMaxViewLights));
            auto lslice = f.params.allocate(clamped * sizeof(vk::ViewPointLight), 16);
            if (lslice.ptr) {
                std::memcpy(lslice.ptr, view_lights, clamped * sizeof(vk::ViewPointLight));
                lights_bda = lslice.address;
                light_cnt = clamped;
            }
        }

        vk::LightingFrameInput fin = in;
        // Stateful lighting advances for the captured guest update during ordered replay.
        fin.frame_index = replaying_display_ ? replaying_scene_ - 1u
                          : recording_native_ && native_lighting_ ? blend_older_.scene
                                                                 : frame_number_;
        fin.render_seq = active_render_seq_;
        float shadow_from_view[16]{};
        std::uint32_t shadow_slot = 0u;
        std::uint32_t rt_slot = 0u;
        if (view_mat != nullptr) {
            if (rt_shadows.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing)) {
                auto rtslice = f.params.allocate(sizeof(vk::RtShadowParams), 16);
                if (rtslice.ptr) {
                    float sun_dir[3]{};
                    active_lighting().resolve_sun_dir_world(fin, sun_dir);
                    if (rt_shadows.trace(recording_cmd(), ctx_, descriptors_, descriptors_.set(), active_rt_slot(), w, h,
                                          rt.depth.bindless_slot, view_mat->data(), fin, sun_dir,
                                          active_lighting().active_is_cave(), want_vk_effect(LiveSettings::kVkEffectFroxelFog),
                                          lights_bda, light_cnt, rtslice.ptr, rtslice.address)) {
                        rt_slot = rt_shadows.shadow_slot();
                    }
                }
            }
            if (rt_slot == 0u && !active_lighting().active_is_cave() && sun_shadows.valid()) {
                sun_shadows.compute_shadow_from_view(view_mat->data(), shadow_from_view);
                shadow_slot = sun_shadows.map_slot();
            }
        }
        if (recording_native_ && pace_trace_ && blend_older_.scene % 30u == 0u) {
            std::fprintf(stderr, "[vk][native-shadow] scene=%llu rt=%d sun=%d rt_isolated=%d sun_isolated=%d\n",
                         static_cast<unsigned long long>(blend_older_.scene), rt_slot != 0u, shadow_slot != 0u,
                         &rt_shadows == &native_shadows_.rt, &sun_shadows == &native_shadows_.sun);
        }
        if (native_lighting_timing_) {
            float sun_dir[3]{};
            active_lighting().resolve_sun_dir_world(fin, sun_dir);
            std::fprintf(stderr,
                         "[vk][lighting-sun-source] scene=%llu native=%d zone=%d light0=%d "
                         "direction=(%.4f,%.4f,%.4f) sun=%d rt=%d\n",
                         static_cast<unsigned long long>(fin.frame_index), recording_native_,
                         active_lighting().active_zone(), fin.has_light0, sun_dir[0], sun_dir[1], sun_dir[2],
                         shadow_slot != 0u, rt_slot != 0u);
        }
        const float elapsed_sec = (active_native_sample_ || pacer_.decoupled()) ? active_visual_time_sec_
                                                     : (static_cast<float>(frame_number_) * (1.0f / 30.0f));
        const bool had_water = main_has_water_;
        main_has_water_ = false;
        const std::uint32_t soft_dslot = (images.soft_depth_copy.image != VK_NULL_HANDLE && images.soft_depth_copy.bindless_slot != 0)
                                             ? images.soft_depth_copy.bindless_slot
                                             : 0u;
        if (active_lighting().dispatch(recording_cmd(), ctx_, descriptors_, rt.color.image, rt.color.view, rt.color.bindless_slot,
                               rt.depth.bindless_slot, w, h, fin, pslice.ptr, pslice.address, want_fxaa,
                               hdr_slot, 0u, lights_bda, light_cnt, shadow_slot,
                               shadow_slot != 0u ? shadow_from_view : nullptr, rt_slot,
                               view_mat != nullptr ? view_mat->data() : nullptr, elapsed_sec,
                               mat_view, soft_dslot, had_water, lighting_timing)) {
            rt.color.layout = VK_IMAGE_LAYOUT_GENERAL;
            if (native_defer_guest_post_ && !recording_native_ && !active_native_sample_ && pace_trace_)
                std::fprintf(stderr, "[vk][native-guest-post] event=lighting frame=%llu replay=%d\n",
                             static_cast<unsigned long long>(frame_number_), replaying_display_);
        }
    } else if (want_fxaa) {
        auto pslice = f.params.allocate(sizeof(vk::LightingComputeParams), 16);
        if (!pslice.ptr) return;

        transition_resource(rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        if (active_lighting().dispatch_fxaa_only(recording_cmd(), ctx_, descriptors_, rt.color.image, rt.color.view, w, h,
                                         pslice.ptr, pslice.address)) {
            rt.color.layout = VK_IMAGE_LAYOUT_GENERAL;
        }
    }

    if (want_taa) {
        auto tslice = f.params.allocate(sizeof(vk::TaaComputeParams), 16);
        if (!tslice.ptr) return;

        transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        transition_resource(rt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

        if (active_lighting().dispatch_taa(recording_cmd(), ctx_, descriptors_, rt.color.image, rt.color.bindless_slot,
                                   rt.depth.bindless_slot, w, h, in, taa_prev_from_curr, taa_valid_reproj,
                                   taa_reset, curr_jitter_uv, taa_prev_jitter_uv_, tslice.ptr, tslice.address)) {
            rt.color.layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
            if (curr_jitter_uv) {
                taa_prev_jitter_uv_[0] = curr_jitter_uv[0];
                taa_prev_jitter_uv_[1] = curr_jitter_uv[1];
            }
        }
    }
}

    bool VkBackend::run_fsr_upscale_pass(RenderTarget &rt, std::uint32_t render_w, std::uint32_t render_h,
                                         std::uint32_t disp_w, std::uint32_t disp_h, float scene_phase,
                                         float jx, float jy, bool reset_history) {
        if (!upscaler_.ensure_context(ctx_, render_w, render_h, disp_w, disp_h)) return false;

        if (fsr_out_color_.image == VK_NULL_HANDLE || fsr_out_color_.width != disp_w || fsr_out_color_.height != disp_h) {
            retire_image(fsr_out_color_);
            retire_image(fsr_out_depth_);
            if (!fsr_out_color_.create(ctx_, &descriptors_, disp_w, disp_h, VK_FORMAT_R8G8B8A8_UNORM,
                                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                           VK_IMAGE_USAGE_STORAGE_BIT,
                                       VK_IMAGE_ASPECT_COLOR_BIT) ||
                !fsr_out_depth_.create(ctx_, nullptr, disp_w, disp_h, VK_FORMAT_D32_SFLOAT,
                                       VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT)) {
                return false;
            }
        }

        FrameSlice &f = recording_frame();
        transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        transition_resource(rt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

        auto mv_slice = f.params.allocate(sizeof(vk::MotionVectorParams), 16);
        if (!mv_slice.ptr) return false;

        const auto &pr = last_light_in_.proj;
        const float p00 = std::fabs(pr[0]) > 1e-5f ? pr[0] : 1.35f;
        const float p11 = std::fabs(pr[5]) > 1e-5f ? pr[5] : 2.40f;
        vk::MotionVectorParams mvp{};
        mvp.proj_info[0] = 1.0f / p00;
        mvp.proj_info[1] = 1.0f / p11;
        mvp.proj_info[2] = pr[10];
        mvp.proj_info[3] = pr[14];
        mvp.vz_and_size[0] = last_light_in_.vz_scale;
        mvp.vz_and_size[1] = last_light_in_.vz_center;
        mvp.vz_and_size[2] = static_cast<float>(render_w);
        mvp.vz_and_size[3] = static_cast<float>(render_h);
        mvp.jitter_proj[0] = jx * 2.0f / static_cast<float>(render_w);
        mvp.jitter_proj[1] = jy * 2.0f / static_cast<float>(render_h);
        mvp.jitter_proj[2] = p00;
        mvp.jitter_proj[3] = p11;
        mvp.slots[0] = rt.depth.bindless_slot;
        mvp.slots[1] = render_w;
        mvp.slots[2] = render_h;

        bool valid_mv = false;
        if (!reset_history) {
            const float dt_phase = (scene_phase > 0.0f)
                                       ? (fsr_prev_phase_ - scene_phase)
                                       : -(1.0f - fsr_prev_phase_);
            const interpolation::RigidMotion &cm =
                (scene_phase <= 0.0f && has_prev_cam_ && prev_cam_motion_.valid) ? prev_cam_motion_ : last_cam_motion_;
            if (cm.valid) {
                const interpolation::Matrix prev_from_curr = interpolation::rigid_at(cm, dt_phase);
                mvp.row0[0] = prev_from_curr[0]; mvp.row0[1] = prev_from_curr[4]; mvp.row0[2] = prev_from_curr[8];  mvp.row0[3] = prev_from_curr[12];
                mvp.row1[0] = prev_from_curr[1]; mvp.row1[1] = prev_from_curr[5]; mvp.row1[2] = prev_from_curr[9];  mvp.row1[3] = prev_from_curr[13];
                mvp.row2[0] = prev_from_curr[2]; mvp.row2[1] = prev_from_curr[6]; mvp.row2[2] = prev_from_curr[10]; mvp.row2[3] = prev_from_curr[14];
                valid_mv = true;
            }
        }
        mvp.slots[3] = valid_mv ? 1u : 0u;

        if (!upscaler_.dispatch_motion_vectors(recording_cmd(), ctx_, descriptors_.set(), mvp, mv_slice.ptr, mv_slice.address)) {
            return false;
        }

        transition_resource(fsr_out_color_, VK_IMAGE_LAYOUT_GENERAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

        const float fov_y = 2.0f * std::atan(1.0f / std::max(std::fabs(p11), 0.1f));
        const float a_p = pr[10];
        const float b_p = pr[14];
        float z_near = 1.0f, z_far = 10000.0f;
        if (std::fabs(a_p - 1.0f) > 1e-4f && std::fabs(a_p + 1.0f) > 1e-4f && std::fabs(b_p) > 1e-4f) {
            const float n_cand = std::fabs(b_p / (a_p - 1.0f));
            const float f_cand = std::fabs(b_p / (a_p + 1.0f));
            if (n_cand > 0.01f && f_cand > n_cand + 1.0f && f_cand < 1e7f) {
                z_near = n_cand;
                z_far = f_cand;
            }
        }
        const float sub_ms = (pacer_.fps_limit() > 0) ? (1000.0f / static_cast<float>(pacer_.fps_limit())) : 8.333f;

        vk::UpscalerDispatchInput uin{};
        uin.cmd = recording_cmd();
        uin.color = rt.color.image;
        uin.color_format = VK_FORMAT_R8G8B8A8_UNORM;
        uin.depth = rt.depth.image;
        uin.depth_format = VK_FORMAT_D32_SFLOAT;
        uin.motion_vectors = upscaler_.mv_image();
        uin.motion_format = VK_FORMAT_R16G16_SFLOAT;
        uin.output = fsr_out_color_.image;
        uin.output_format = VK_FORMAT_R8G8B8A8_UNORM;
        uin.render_w = render_w;
        uin.render_h = render_h;
        uin.display_w = disp_w;
        uin.display_h = disp_h;
        uin.jitter_x = jx;
        uin.jitter_y = jy;
        uin.mv_scale_x = static_cast<float>(render_w);
        uin.mv_scale_y = static_cast<float>(render_h);
        uin.frame_time_ms = sub_ms;
        uin.camera_near = z_near;
        uin.camera_far = z_far;
        uin.camera_fov_y_rad = fov_y;
        uin.sharpness = upscaler_.sharpness();
        uin.enable_sharpening = upscaler_.sharpness() > 0.01f;
        uin.reset = reset_history;

        if (!upscaler_.dispatch(uin)) return false;
        fsr_out_color_.layout = VK_IMAGE_LAYOUT_GENERAL;
        return true;
    }

static constexpr float kMaxDeformShared = 180.0f;

void VkBackend::prepare_interp_draws(const InterpSnapshot &older_scene) {
    const std::size_t ndraws = older_scene.summaries.size();
    prepared_draws_.resize(ndraws);
    const bool new_buf_ok = raw_new_slot_ >= 0 && raw_ring_[raw_new_slot_].buf != VK_NULL_HANDLE &&
                            raw_ring_[raw_new_slot_].cap >= blend_newer_.raw_verts.size() * sizeof(vk::RawGpuVertex);

    // Count skinned draw occurrences per key_hash (low 16 bits = older frame, high 16 bits = newer frame)
    // so unique skinned entities (boss monsters, hunter, weapons) get a generous deformation limit for
    // fast animations while instanced herds keep a tighter guard against cross-instance stretching.
    interp_key_counts_.clear();
    if (new_buf_ok) {
        for (const auto &s : older_scene.summaries) {
            if (s.skinned) interp_key_counts_[s.key_hash] += 1u;
        }
        for (const auto &s : blend_newer_.summaries) {
            if (s.skinned) interp_key_counts_[s.key_hash] += 0x10000u;
        }
    }
    constexpr float kMaxDeformUnique = 600.0f;
    std::uint32_t unique_deform_bits = 0;
    std::uint32_t shared_deform_bits = 0;
    std::memcpy(&unique_deform_bits, &kMaxDeformUnique, sizeof(float));
    std::memcpy(&shared_deform_bits, &kMaxDeformShared, sizeof(float));

    for (std::size_t i = 0; i < ndraws; ++i) {
        PreparedDraw &pd = prepared_draws_[i];
        const std::uint32_t old_cnt = (i < older_scene.draw_raw_count.size()) ? older_scene.draw_raw_count[i] : 0u;
        if (old_cnt == 0u) {
            pd.active = false;
            continue;
        }
        pd.active = true;
        const auto &older = older_scene.summaries[i];
        pd.eye_old = interpolation::multiply(older.view, older.world);
        pd.has_inv_world_old = interpolation::affine_inverse(older.world, pd.inv_world_old);
        pd.old_start = (i < older_scene.draw_raw_start.size()) ? older_scene.draw_raw_start[i] : 0u;
        pd.new_start = 0u;
        pd.max_deform_bits = shared_deform_bits;
        pd.has_rigid = false;
        pd.follow_cam = false;
        pd.has_vertex_pair = false;
        pd.proj_differs = false;

        const std::int32_t partner = (i < last_matching_.newer_of.size())
            ? last_matching_.newer_of[i] : interpolation::Matching::kNoPartner;
        pd.has_partner = (partner >= 0 && static_cast<std::size_t>(partner) < blend_newer_.summaries.size());
        if (pd.has_partner) {
            const std::size_t pi = static_cast<std::size_t>(partner);
            pd.partner = pi;
            const auto &newer = blend_newer_.summaries[pi];
            pd.eye_new = interpolation::multiply(newer.view, newer.world);
            pd.has_rigid = interpolation::rigid_between(pd.eye_old, pd.eye_new, pd.rm);
            pd.proj_differs = (older.projection != newer.projection);
            if (older.skinned && new_buf_ok) {
                const std::uint32_t new_cnt = (pi < blend_newer_.draw_raw_count.size()) ? blend_newer_.draw_raw_count[pi] : 0u;
                const std::uint32_t cand_new_start = (pi < blend_newer_.draw_raw_start.size()) ? blend_newer_.draw_raw_start[pi] : 0u;
                if (old_cnt == new_cnt &&
                    static_cast<std::size_t>(cand_new_start) + new_cnt <= blend_newer_.raw_verts.size() &&
                    interpolation::affine_inverse(newer.world, pd.inv_world_new)) {
                    pd.new_start = cand_new_start;
                    pd.has_vertex_pair = true;
                    const auto kc = interp_key_counts_.find(older.key_hash);
                    pd.max_deform_bits = (kc != interp_key_counts_.end() && kc->second == 0x00010001u)
                                             ? unique_deform_bits
                                             : shared_deform_bits;
                }
            }
        } else if (older.eligible && last_cam_motion_.valid) {
            pd.follow_cam = true;
        }
    }
}

void VkBackend::prepare_native_draws(const InterpSnapshot &scene, std::vector<PreparedDraw> &draws, bool trace) {
    const auto &summaries = scene.summaries;
    const auto &starts = scene.draw_raw_start;
    const auto &counts = scene.draw_raw_count;
    draws.resize(summaries.size());
    std::uint32_t shared_deform_bits;
    std::size_t active = 0, camera_eligible = 0;
    std::memcpy(&shared_deform_bits, &kMaxDeformShared, sizeof(float));
    for (std::size_t i = 0; i < summaries.size(); ++i) {
        auto &draw = draws[i];
        draw.active = i < counts.size() && counts[i] != 0u;
        if (!draw.active) continue;
        if (trace) {
            ++active;
            camera_eligible += summaries[i].eligible;
        }
        draw.old_start = i < starts.size() ? starts[i] : 0u;
        draw.new_start = 0u;
        draw.max_deform_bits = shared_deform_bits;
        draw.has_partner = draw.has_rigid = draw.follow_cam = draw.has_vertex_pair = draw.proj_differs = false;
        // Native samples already have a camera transform and never match a second draw.
        draw.has_inv_world_old = interpolation::affine_inverse(summaries[i].world, draw.inv_world_old);
    }
    if (trace)
        std::fprintf(stderr,
                     "[vk][native-transform-scan] scene=%llu summaries=%zu inactive=%zu "
                     "camera_eligible=%zu other_active=%zu\n",
                     static_cast<unsigned long long>(scene.scene), summaries.size(), summaries.size() - active,
                     camera_eligible, active - camera_eligible);
}

// A view evaluation from immutable eye, target and up inputs. Validate its
// endpoints against the game camera before applying it to a GE scene.
static std::optional<interpolation::Matrix> evaluate_render_camera(
    const RenderCameraInput &older, const RenderCameraInput &newer, float phase) {
    using Vec3 = std::array<float, 3>;
    const auto sample = [phase](const Vec3 &a, const Vec3 &b) {
        return Vec3{std::lerp(a[0], b[0], phase), std::lerp(a[1], b[1], phase), std::lerp(a[2], b[2], phase)};
    };
    const auto cross = [](const Vec3 &a, const Vec3 &b) {
        return Vec3{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    };
    const auto normalize = [](Vec3 &v) {
        const float length = std::hypot(v[0], v[1], v[2]);
        if (!std::isfinite(length) || length < 1e-5f) return false;
        for (float &component : v) component /= length;
        return true;
    };
    const auto eye = sample(older.eye, newer.eye);
    const auto target = sample(older.target, newer.target);
    Vec3 back{eye[0] - target[0], eye[1] - target[1], eye[2] - target[2]};
    if (!normalize(back)) return std::nullopt;
    auto right = cross(sample(older.up, newer.up), back);
    if (!normalize(right)) return std::nullopt;
    const std::array basis{right, cross(back, right), back};
    auto view = interpolation::identity();
    for (std::size_t row = 0; row < basis.size(); ++row) {
        for (std::size_t column = 0; column < eye.size(); ++column) {
            view[column * 4u + row] = basis[row][column];
            view[12u + row] -= eye[column] * basis[row][column];
        }
    }
    return view;
}

void VkBackend::discard_native_scene() noexcept {
    if (native_scene_pending_) blend_newer_.clear();
    native_scene_pending_.reset();
    native_camera_window_.reset();
    native_test_deadline_ = {};
}

void VkBackend::publish_native_scene(std::uint64_t guest_flip, std::chrono::steady_clock::time_point now) {
    const auto previous_window = native_scene_pending_ ? std::optional{native_scene_pending_->window}
                                                       : native_camera_window_;
    const auto replaced = native_scene_pending_ ? blend_newer_.scene : 0u;
    const auto reject = [&](const char *reason) {
        discard_native_scene();
        if (reason && native_camera_probe_ && pace_trace_ && guest_flip % 30u == 0u) {
            std::fprintf(stderr, "[vk][native-camera-check] flip=%llu world_list=%llu skipped=%s\n",
                         static_cast<unsigned long long>(guest_flip),
                         static_cast<unsigned long long>(world_list_flip_), reason);
        }
    };
    if (!native_camera_capture_ || !guest_flip || !interpolator_.ready()) return reject("mode");
    if (cur_snap_.unblendable) return reject("feedback");
    if (cur_snap_.raw_verts.empty() || cur_snap_.raw_verts.size() > interpolator_.max_in_vertices())
        return reject("geometry");
    if (effective_aa_mode() == LiveSettings::kAaTaa || live_->fsr_mode.load(std::memory_order_relaxed) != 0)
        return reject("post_settings");
    if (overlay_) {
        std::lock_guard lock(overlay_->mutex);
        if (overlay_->visible && overlay_->continuous) return reject("overlay");
    }
    NativeCameraWindow window{};
    const auto source = world_list_flip_;
    if (source == 0 || source + 1u != guest_flip) {
        reject("list_source");
        return;
    }
    {
        std::lock_guard lock(live_->semantic_mutex);
        const auto &cameras = live_->render_cameras;
        window.current = cameras[source % cameras.size()];
        window.previous = cameras[(source - 1u) % cameras.size()];
        const auto &roots = live_->render_actor_roots;
        window.current_root = roots[source % roots.size()];
        window.previous_root = roots[(source - 1u) % roots.size()];
        cur_snap_.scene_lights = live_->semantic_frame;
    }
    const auto &current = window.current;
    const auto &previous = window.previous;
    if (current.flip != source) return reject("camera_source");

    const auto view_matches = [](const RenderCameraInput &sample) {
        const auto view = evaluate_render_camera(sample, sample, 0.0f);
        if (!view) return false;
        for (std::size_t i = 0; i < view->size(); ++i) {
            const float tolerance = i >= 12u ? 0.1f : 0.002f;
            if (!(std::fabs((*view)[i] - sample.view[i]) <= tolerance)) return false;
        }
        return true;
    };
    const auto projection_matches = [&](const interpolation::DrawSummary &draw) {
        return draw.eligible && draw.actor_tag != 0 && std::equal(draw.projection.begin(), draw.projection.end(),
            current.projection.begin(), [](float a, float b) {
                return std::fabs(a - b) <= 0.0001f * std::max(1.0f, std::fabs(b));
            });
    };
    const bool endpoint_ok = !current.has_look_at || view_matches(current);
    const bool scene_ok = std::any_of(cur_snap_.summaries.begin(), cur_snap_.summaries.end(), projection_matches);
    const bool continuous = current.has_look_at && previous.has_look_at && previous.flip + 1u == source &&
                            current.area == previous.area && current.camera == previous.camera &&
                            current.projection == previous.projection && view_matches(previous);
    if (pace_trace_ && guest_flip % 30u == 0u) {
        std::fprintf(stderr, "[vk][native-camera-check] flip=%llu area=%u endpoint=%d projection=%d look_at=%d continuous=%d\n",
                     static_cast<unsigned long long>(guest_flip), static_cast<unsigned>(current.area),
                     endpoint_ok, scene_ok, current.has_look_at, continuous);
    }
    if (!endpoint_ok || !scene_ok || !interpolation::affine_inverse(current.view, window.inverse_current))
        return reject(nullptr);
    const auto &root = window.current_root;
    if (root.flip == source && root.area == current.area && root.actor) {
        window.root_draws = std::count_if(cur_snap_.summaries.begin(), cur_snap_.summaries.end(), [&](const auto &draw) {
            return draw.eligible && draw.skin_actor == root.actor;
        });
    }

    window.endpoint_only = !continuous;
    if (continuous) {
        interpolation::RigidMotion motion{};
        if (!interpolation::rigid_between(previous.view, current.view, motion)) return reject("camera_motion");
        const auto angle = interpolation::rotation_angle_degrees(previous.view, current.view);
        const auto distance = std::hypot(motion.translation[0], motion.translation[1], motion.translation[2]);
        const interpolation::CutThresholds cut{};
        if (angle > cut.max_camera_angle_degrees || distance > cut.max_camera_distance) return reject("cut");
        window.stationary = angle < 0.005f && distance < 0.05f;
    }

    const auto period = std::chrono::microseconds(pacer_.tick_period_us());
    window.start = now;
    if (previous_window && previous_window->current.flip + 1u == current.flip &&
        previous_window->current.area == current.area && previous_window->current.camera == current.camera) {
        // Keep the camera clock continuous across normal publication jitter. Reset on
        // large delays so recovery does not keep sampling an outdated timeline.
        const auto offset = std::chrono::duration_cast<std::chrono::microseconds>(now - previous_window->end);
        if (offset > -period / 2 && offset < period / 2) {
            window.start = previous_window->end + std::clamp(offset, std::chrono::microseconds(-500),
                                                            std::chrono::microseconds(500));
        }
    }
    window.end = window.start + period;
    // Camera phase can reach its endpoint while the retained scene remains drawable.
    window.expires = native_retain_scene_ ? std::chrono::steady_clock::time_point::max()
                                         : std::max(window.end, now + period) + period / 2;
    cur_snap_.lighting_zone = lighting_.active_zone();
    if (native_camera_window_) {
        auto &active = *native_camera_window_;
        if (native_retain_scene_ && active.current.flip + 1u == current.flip &&
            active.current.area == current.area && active.current.camera == current.camera &&
            active.current.projection == current.projection &&
            blend_older_.width == cur_snap_.width && blend_older_.height == cur_snap_.height &&
            blend_older_.lighting_zone == cur_snap_.lighting_zone) {
            // Hold at most through the adjacent window. Superseding that pending
            // scene cannot extend the lifetime of the active capture.
            active.expires = std::min(active.expires, window.end);
        } else {
            native_camera_window_.reset();
        }
    }
    if (native_scene_pending_) blend_newer_.clear();
    std::swap(blend_newer_, cur_snap_);
    native_scene_pending_ = NativeScenePublication{std::move(window), now, guest_flip};
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-admission] event=publish scene=%llu host_us=%lld area=%u\n",
                     static_cast<unsigned long long>(blend_newer_.scene), render_trace_us(std::chrono::steady_clock::now()),
                     static_cast<unsigned>(native_scene_pending_->window.current.area));
    if (pace_trace_ && (guest_flip % 30u == 0u || replaced))
        std::fprintf(stderr, "[vk][native-scene-publish] scene=%llu flip=%llu replaced=%llu textures=%zu active=%llu\n",
                     static_cast<unsigned long long>(blend_newer_.scene), static_cast<unsigned long long>(guest_flip),
                     static_cast<unsigned long long>(replaced), blend_newer_.texture_slots.count(),
                     static_cast<unsigned long long>(native_camera_window_ ? blend_older_.scene : 0u));
}

VkBackend::NativePoseEndpoint::NativePoseEndpoint(const NativeCameraWindow &window, const InterpSnapshot &scene) {
    const auto &root = window.current_root;
    if (root.pose && scene.skin_palette_actor == root.actor && !scene.skin_palette_conflict &&
        !scene.skin_triangles.empty()) {
        pose = root.pose;
        palette_nodes = scene.skin_palette_nodes;
    }
}

void VkBackend::NativePoseEndpoint::sample() {
    if (!pose) return;
    for (unsigned node = 0; node < nodes.size(); ++node) {
        if (palette_nodes.test(node)) nodes[count++] = static_cast<std::uint8_t>(node);
    }
    sampled = pose->sample(1.0f, std::span(nodes).first(count), std::span(matrices).first(count));
}

void VkBackend::NativePoseEndpoint::apply(NativeCameraWindow &window, const InterpSnapshot &scene, bool trace) const {
    if (!pose) return;
    bool matches = sampled;
    for (unsigned i = 0; matches && i < count; ++i)
        matches = matrices[i] == scene.skin_palette[nodes[i]].m;
    if (matches) {
        std::copy_n(nodes.data(), count, window.pose_nodes.data());
        window.pose_node_count = count;
    }
    if (trace)
        std::fprintf(stderr, "[vk][native-pose-source] scene=%llu nodes=%u endpoint_ok=%d\n",
                     static_cast<unsigned long long>(scene.scene), count, matches);
}

void VkBackend::check_native_actor_coverage(NativeCameraWindow &window, const InterpSnapshot &scene, bool trace) {
    const auto &root = window.current_root;
    if (!root.actor || !root.draw_tag) return;
    std::size_t covered = 0, unbound_skin = 0, unbound_rigid = 0;
    auto triangle = scene.skin_triangles.begin();
    for (std::size_t i = 0; i < scene.summaries.size(); ++i) {
        const auto &draw = scene.summaries[i];
        if (!draw.eligible || (draw.actor_tag != root.draw_tag && draw.skin_actor != root.actor)) continue;
        const auto count = scene.draw_raw_count[i];
        if (count == 0u && draw.primitive >= 3u && draw.primitive <= 5u) continue;
        const auto start = scene.draw_raw_start[i];
        while (triangle != scene.skin_triangles.end() && triangle->raw_start < start) ++triangle;
        const auto first = triangle;
        while (triangle != scene.skin_triangles.end() && triangle->raw_start < start + count) ++triangle;
        const bool full = first != triangle && static_cast<std::size_t>(triangle - first) * 3u == count &&
                          first->raw_start == start && (triangle - 1)->raw_start == start + count - 3u;
        bool has_palette = draw.skin_slots != 0u;
        for (unsigned slot = 0; has_palette && slot < draw.skin_nodes.size(); ++slot) {
            if ((draw.skin_slots & (1u << slot)) != 0u)
                has_palette = scene.skin_palette_nodes.test(draw.skin_nodes[slot]);
        }
        if (draw.skinned && draw.skin_actor == root.actor && draw.actor_tag == root.draw_tag && full && has_palette) {
            ++covered;
        } else if (draw.skinned) {
            ++unbound_skin;
        } else {
            ++unbound_rigid;
        }
    }
    window.actor_coverage = covered != 0u && unbound_skin == 0u && unbound_rigid == 0u;
    window.shadow_coverage = std::ranges::none_of(scene.actor_shadow_ranges, [&](const auto &range) {
        if (range.actor != root.actor) return false;
        if (range.raw_start == UINT32_MAX || range.draw >= scene.summaries.size() ||
            !scene.summaries[range.draw].eligible) return true;
        const auto start = scene.draw_raw_start[range.draw];
        const auto count = scene.draw_raw_count[range.draw];
        return range.raw_start < start || range.raw_start - start + range.end - range.begin > count;
    });
    if (trace)
        std::fprintf(stderr, "[vk][native-actor-scope] scene=%llu covered=%zu unbound_skin=%zu unbound_rigid=%zu "
                             "complete=%d shadow_complete=%d\n",
                     static_cast<unsigned long long>(scene.scene), covered, unbound_skin, unbound_rigid,
                     window.actor_coverage, window.shadow_coverage);
}

void VkBackend::prepare_native_skin_reuse(InterpSnapshot &scene, bool build_map, bool trace) {
    scene.skin_reuse.clear();
    const auto vertex_count = scene.skin_triangles.size() * 3u;
    if (scene.skin_sources.empty() || scene.skin_sources.size() != scene.skin_triangles.size() ||
        vertex_count > UINT16_MAX) return;

    const auto begin = trace ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (build_map) scene.skin_reuse.resize(vertex_count);
    struct Corner {
        std::uint32_t source;
        std::uint16_t index;
    };
    std::vector<Corner> corners;
    std::size_t draws = 0, repeated_draws = 0, total = 0, reusable = 0, conflicts = 0;
    const auto input = [&](const Corner &c) -> const gpu::SkinVertexInput & {
        return scene.skin_triangles[c.index / 3u].vertices[c.index % 3u];
    };
    const auto same_input = [](const gpu::SkinVertexInput &a, const gpu::SkinVertexInput &b) {
        return a.has_normal == b.has_normal &&
               std::memcmp(a.position.data(), b.position.data(), sizeof(a.position)) == 0 &&
               std::memcmp(a.normal.data(), b.normal.data(), sizeof(a.normal)) == 0 &&
               std::memcmp(a.weights.data(), b.weights.data(), sizeof(a.weights)) == 0;
    };
    for (std::size_t first = 0; first < scene.skin_triangles.size();) {
        const auto draw = scene.raw_verts[scene.skin_triangles[first].raw_start].draw_idx;
        std::size_t end = first + 1u;
        while (end < scene.skin_triangles.size() &&
               scene.raw_verts[scene.skin_triangles[end].raw_start].draw_idx == draw) ++end;
        const auto count = (end - first) * 3u;
        if (count == scene.draw_raw_count[draw] &&
            scene.skin_triangles[first].raw_start == scene.draw_raw_start[draw] &&
            scene.skin_triangles[end - 1u].raw_start == scene.draw_raw_start[draw] + count - 3u) {
            corners.clear();
            for (std::size_t i = first; i < end; ++i) {
                for (std::size_t corner = 0; corner < 3u; ++corner)
                    corners.push_back({scene.skin_sources[i][corner], static_cast<std::uint16_t>(i * 3u + corner)});
            }
            std::ranges::sort(corners, {}, &Corner::source);
            const auto reused_before = reusable;
            for (std::size_t group = 0; group < corners.size();) {
                std::size_t alias = group + 1u;
                bool compatible = true;
                auto earliest = corners[group].index;
                for (; alias < corners.size() && corners[alias].source == corners[group].source; ++alias) {
                    compatible &= same_input(input(corners[group]), input(corners[alias]));
                    earliest = std::min(earliest, corners[alias].index);
                }
                if (compatible) {
                    reusable += alias - group - 1u;
                    if (build_map && alias > group + 1u) {
                        // Distance to an already evaluated corner in the same complete draw.
                        for (auto k = group; k < alias; ++k)
                            scene.skin_reuse[corners[k].index] = corners[k].index - earliest;
                    }
                } else {
                    ++conflicts;
                }
                group = alias;
            }
            total += count;
            ++draws;
            repeated_draws += reusable != reused_before;
        }
        first = end;
    }

    if (reusable == 0) scene.skin_reuse.clear();
    if (!trace) return;
    using Us = std::chrono::duration<double, std::micro>;
    std::fprintf(stderr,
                 "[vk][native-skin-reuse] scene=%llu draws=%zu repeated_draws=%zu corners=%zu "
                 "unique_evals=%zu reusable=%zu conflicts=%zu map_bytes=%zu inspect_us=%.2f\n",
                 static_cast<unsigned long long>(scene.scene), draws, repeated_draws, total,
                 total - reusable, reusable, conflicts, scene.skin_reuse.size() * sizeof(std::uint16_t),
                 Us(std::chrono::steady_clock::now() - begin).count());
}

bool VkBackend::activate_native_scene() {
    const int slot = recording_on_native_worker_ ? -1
                                                : pick_ready_raw_slot(native_camera_window_ ? raw_old_slot_ : -1, -1);
    if (recording_on_native_worker_ ? native_raw_scene_ != blend_newer_.scene : slot < 0) return false;
    const auto publication = std::exchange(native_scene_pending_, std::nullopt);
    const bool ready = recording_on_native_worker_ ? native_raw_ready_
                                                   : upload_snap_raw(raw_ring_[slot], blend_newer_.raw_verts, true);
    if (!ready) {
        blend_newer_.clear();
        native_camera_window_.reset();
        if (ready_displays_.empty() && last_shown_slot_ != 0)
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                             {SampleKind::Guest, last_shown_scene_});
        return false;
    }
    raw_old_slot_ = slot;
    raw_new_slot_ = -1;
    if (slot >= 0) raw_next_slot_ = (slot + 1) % 3;
    if (recording_on_native_worker_ && (native_retain_scene_ || native_stage_ahead_))
        std::swap(native_raw_, native_raw_staging_);
    std::swap(blend_older_, blend_newer_);
    blend_newer_.clear();
    native_camera_window_ = publication->window;
    auto &retained = *native_camera_window_;
    const auto guest_flip = publication->guest_flip;
    const auto &scene = blend_older_;
    if (recording_on_native_worker_) {
        prepared_draws_.swap(pending_native_draws_);
    } else {
        prepare_native_draws(scene, prepared_draws_);
        NativePoseEndpoint endpoint(retained, scene);
        endpoint.sample();
        endpoint.apply(retained, scene, pace_trace_ && guest_flip % 30u == 0u);
        if (native_skin_capture_) check_native_actor_coverage(retained, scene, pace_trace_ && guest_flip % 30u == 0u);
    }
    if (native_shadows_.area != retained.current.area) {
        native_shadows_.area = retained.current.area;
        native_shadows_.rt.reset_zone_cache();
        native_shadows_.rt.invalidate();
        native_shadows_.sun.invalidate();
        native_shadows_.rt_scene = native_shadows_.sun_scene = 0u;
    }
    if (native_lighting_) {
        if (native_lighting_area_ != retained.current.area) {
            native_lighting_->reset_display_history();
            native_lighting_area_ = retained.current.area;
        }
        native_lighting_->set_scene_environment(scene.lighting_zone, scene.light_in);
    }
    if (!recording_on_native_worker_ && pace_trace_ && native_skin_capture_ && guest_flip % 30u == 0u)
        trace_native_skin_parity(scene);
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-admission] event=activate scene=%llu host_us=%lld\n",
                     static_cast<unsigned long long>(scene.scene), render_trace_us(std::chrono::steady_clock::now()));
    if (pace_trace_ && guest_flip % 30u == 0u) {
        const auto age = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - publication->published_at);
        std::fprintf(stderr, "[vk][native-scene-activate] scene=%llu flip=%llu publication_age_us=%lld "
                             "lighting_isolated=%d zone=%d\n",
                     static_cast<unsigned long long>(scene.scene), static_cast<unsigned long long>(guest_flip),
                     static_cast<long long>(age.count()), native_lighting_ != nullptr, scene.lighting_zone);
    }
    return true;
}

void VkBackend::trace_native_skin_parity(const InterpSnapshot &scene) {
    unsigned matched = 0, mismatches = 0, missing = 0;
    float max_position_error = 0.0f;
    float max_normal_error = 0.0f;
    std::uint32_t last_draw = UINT32_MAX;
    gpu::Matrix43 world;
    std::array<const gpu::Matrix43 *, 8> bones{};
    bool bound = false;
    for (const auto &triangle : scene.skin_triangles) {
        const auto draw_index = scene.raw_verts[triangle.raw_start].draw_idx;
        if (draw_index != last_draw) {
            last_draw = draw_index;
            const auto &draw = scene.summaries[draw_index];
            bound = draw.skin_actor == scene.skin_palette_actor && !scene.skin_palette_conflict;
            for (unsigned column = 0; column < 4u; ++column) {
                std::copy_n(draw.world.begin() + column * 4u, 3u, world.m.begin() + column * 3u);
            }
            for (unsigned slot = 0; slot < bones.size(); ++slot) {
                const auto node = draw.skin_nodes[slot];
                bones[slot] = nullptr;
                if ((draw.skin_slots & (1u << slot)) == 0u) continue;
                if (scene.skin_palette_nodes.test(node)) bones[slot] = &scene.skin_palette[node];
                else bound = false;
            }
        }
        if (!bound) {
            missing += 3u;
            continue;
        }
        for (unsigned vertex = 0; vertex < 3u; ++vertex) {
            const auto &native = scene.raw_verts[triangle.raw_start + vertex];
            const auto pose = gpu::skin_world_vertex(triangle.vertices[vertex], world, bones);
            bool same = true;
            for (unsigned axis = 0; axis < 3u; ++axis) {
                const float position_error = std::abs(native.world_pos[axis] - pose.position[axis]);
                const float normal_error = std::abs(native.world_normal[axis] - pose.normal[axis]);
                same &= position_error <= 0.01f && normal_error <= 0.002f;
                max_position_error = std::max(max_position_error, position_error);
                max_normal_error = std::max(max_normal_error, normal_error);
            }
            if (same) ++matched;
            else ++mismatches;
        }
    }
    std::fprintf(stderr, "[vk][native-skin] scene=%llu bones=%zu matched=%u mismatches=%u missing=%u "
                         "position_error=%.6f normal_error=%.6f conflict=%d\n",
                 static_cast<unsigned long long>(scene.scene), scene.skin_palette_nodes.count(),
                 matched, mismatches, missing, static_cast<double>(max_position_error),
                 static_cast<double>(max_normal_error), scene.skin_palette_conflict);
}

const char *VkBackend::guest_recording_blocker() const {
    // A published scene holds immutable texture leases and rejects RTT/killcam inputs.
    // The guest may still own the next signal for staging, readback or retired resources.
    if (!native_keep_guest_recording_ || !native_camera_capture_ || pacer_.decoupled()) return "mode";
    if (const char *reason = frames_[frame_slot_].ordered_submit_reason) return reason;
    if (pending_vram_rb_.active && pending_vram_rb_.timeline_value > ctx_.graphics_timeline_value) return "readback";
    if (cur_snap_.unblendable || deferred_display_ || !ready_displays_.empty() || pending_present_) return "guest_fallback";
    if (swapchain_dirty_ || test_texture_trim_pending_ || test_pack_trim_pending_) return "maintenance";
    if ((lighting_.ready() && !native_lighting_) ||
        (sun_shadows_.ready() && !native_shadows_.sun.ready()) ||
        (rt_shadows_.ready() && !native_shadows_.rt.ready())) return "shared_effects";
    if (effective_aa_mode() == LiveSettings::kAaTaa ||
        live_->fsr_mode.load(std::memory_order_relaxed) != 0 ||
        live_->snap_request_frame.load(std::memory_order_relaxed) != 0) return "post_settings";
    if (overlay_) {
        std::lock_guard lock(overlay_->mutex);
        if (overlay_->visible && overlay_->continuous) return "menu_blur";
    }
    return nullptr;
}

void VkBackend::render_native_camera(std::chrono::steady_clock::time_point now) {
    if (!native_camera_window_ || now >= native_camera_window_->expires || now < present_retry_ ||
        !gpu_frame_slot_ready(true)) return;
    const auto cpu_start = pace_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (recording_on_native_worker_ && native_gpu_sample_seq_ != 0u) {
        struct Timestamp { std::uint64_t ticks, available; };
        std::array<Timestamp, kGpuTimestampCount + vk::LightingGpuTiming::query_count> times{};
        const auto result = vkGetQueryPoolResults(ctx_.device, native_gpu_queries_, 0, native_gpu_query_count(),
                                                  sizeof(times), times.data(), sizeof(Timestamp),
                                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if ((result == VK_SUCCESS || result == VK_NOT_READY) &&
            times[kGpuFrameBegin].available && times[kGpuFrameEnd].available) {
            const auto elapsed_us = [&](std::uint32_t begin, std::uint32_t end) -> double {
                if (!times[begin].available || !times[end].available) return -1.0;
                const auto ticks = (times[end].ticks - times[begin].ticks) & native_gpu_mask_;
                return ticks * native_gpu_ns_per_tick_ / 1000.0;
            };
            const auto seq = static_cast<unsigned long long>(native_gpu_sample_seq_);
            std::fprintf(stderr, "[vk][native-gpu] seq=%llu draw_us=%.2f placement_us=%.2f\n",
                         seq, elapsed_us(kGpuFrameBegin, kGpuFrameEnd), elapsed_us(kGpuPlacementBegin, kGpuPlacementEnd));
            if (native_pass_timing_) {
                const auto post_end = elapsed_us(kGpuFrameBegin, kGpuPostEnd);
                const auto scene_end = elapsed_us(kGpuFrameBegin, kGpuSceneEnd);
                const bool post_in_scene = post_end >= 0.0 && scene_end >= post_end;
                std::fprintf(stderr, "[vk][native-gpu-passes] seq=%llu shadow_us=%.2f scene_span_us=%.2f "
                                     "water_us=%.2f soft_depth_us=%.2f post_us=%.2f post_in_scene=%d scene_tail_us=%.2f\n",
                             seq, elapsed_us(kGpuShadowBegin, kGpuSceneBegin), elapsed_us(kGpuSceneBegin, kGpuSceneEnd),
                             elapsed_us(kGpuWaterBegin, kGpuWaterEnd), elapsed_us(kGpuSoftDepthBegin, kGpuSoftDepthEnd),
                             elapsed_us(kGpuPostBegin, kGpuPostEnd), post_in_scene,
                             post_in_scene ? scene_end - post_end : -1.0);
            }
            if (native_lighting_timing_) {
                using Timing = vk::LightingGpuTiming;
                const Timing timing{native_gpu_queries_, kGpuTimestampCount};
                const auto pass_us = [&](Timing::Pass pass) {
                    return elapsed_us(timing.index(pass, false), timing.index(pass, true));
                };
                std::fprintf(stderr, "[vk][native-gpu-lighting] seq=%llu froxel_us=%.2f gather_us=%.2f exposure_us=%.2f "
                                     "denoise_us=%.2f composite_us=%.2f weather_vfx_us=%.2f fire_us=%.2f "
                                     "weather_particles_us=%.2f fxaa_us=%.2f\n",
                             seq, pass_us(Timing::Froxel), pass_us(Timing::Gather), pass_us(Timing::Exposure),
                             pass_us(Timing::Denoise), pass_us(Timing::Composite), pass_us(Timing::Weather),
                             pass_us(Timing::Fire), pass_us(Timing::WeatherParticles), pass_us(Timing::Fxaa));
                std::fprintf(stderr, "[vk][native-gpu-gather] seq=%llu gtao_us=%.2f vol2d_us=%.2f "
                                     "bloom_extract_us=%.2f ssgi_us=%.2f\n",
                             seq, pass_us(Timing::Gtao), pass_us(Timing::Volumetric2d),
                             pass_us(Timing::BloomExtract), pass_us(Timing::Ssgi));
            }
        }
        native_gpu_sample_seq_ = 0;
    }
    auto &window = *native_camera_window_;
    // A fresh scene and its follow-up samples have different queue delays. Align
    // their visual time to the slower path without sampling ahead of the scene.
    const bool first = blend_older_.scene != last_native_queued_scene_;
    const auto slower = std::max(native_queue_delay_[0], native_queue_delay_[1]);
    const auto delay = native_queue_delay_[0].count() && native_queue_delay_[1].count()
                           ? std::min(slower - native_queue_delay_[first], std::chrono::microseconds(8000))
                           : std::chrono::microseconds::zero();
    const auto sample_time = std::clamp(now - delay, window.start, window.end);
    const float phase = native_test_endpoint_ ? 1.0f :
                        std::chrono::duration<float>(sample_time - window.start).count() /
                        std::chrono::duration<float>(window.end - window.start).count();
    const bool at_endpoint = window.endpoint_only || window.stationary || phase >= 1.0f;
    const auto view = at_endpoint ? std::optional{window.current.view}
                                  : evaluate_render_camera(window.previous, window.current, phase);
    if (!view) {
        window.expires = now;
        return;
    }
    NativeRenderSample sample{
        at_endpoint ? interpolation::identity() : interpolation::multiply(*view, window.inverse_current),
        (static_cast<double>(blend_older_.scene - 1u) + phase) / FramePacer::kNativeFps,
        window.inverse_current,
        *view,
    };
    const auto &root = window.current_root;
    const auto &prior_root = window.previous_root;
    const bool root_matches = root.flip == window.current.flip && root.area == window.current.area;
    const bool root_pair = !window.endpoint_only && root_matches && prior_root.flip == window.previous.flip &&
                           prior_root.area == root.area && prior_root.actor == root.actor;
    const float root_dx = prior_root.position[0] - root.position[0];
    const float root_dy = prior_root.position[1] - root.position[1];
    const float root_dz = prior_root.position[2] - root.position[2];
    const float root_distance = std::hypot(root_dx, root_dz);
    // Verified contact at both endpoints allows smooth travel along a slope.
    // Stationary height changes and steps steeper than 1:1 keep the old guard.
    const bool ground_follow = root_pair && native_root_motion_ && root.on_collision_ground &&
                               prior_root.on_collision_ground && root_distance > 0.0f &&
                               std::abs(root_dy) <= root_distance;
    const bool root_sample = root_pair && root_distance <= 120.0f &&
                             (ground_follow || std::abs(root_dy) <= 5.0f);
    const float root_offset = root_sample ? root_distance * (1.0f - phase) : 0.0f;
    std::array<RenderActorPose::Bone, 256> skin_pose;
    const char *pose_status;
    if (!native_skin_capture_) {
        pose_status = "disabled";
    } else if (window.endpoint_only || phase >= 1.0f) {
        pose_status = "endpoint";
    } else if (!root_pair) {
        pose_status = "root_pair";
    } else if (!root_sample) {
        pose_status = "root_discontinuity";
    } else if (!root.pose) {
        pose_status = "pose_input";
    } else if (!window.pose_node_count) {
        pose_status = "palette";
    } else if (!window.actor_coverage) {
        pose_status = "draw_coverage";
    } else if (!window.shadow_coverage) {
        pose_status = "shadow_coverage";
    } else {
        pose_status = "evaluator";
        const auto nodes = std::span(window.pose_nodes).first(window.pose_node_count);
        std::array<RenderActorPose::Bone, 256> matrices;
        if (root.pose->sample(phase, nodes, std::span(matrices).first(nodes.size()))) {
            for (unsigned i = 0; i < nodes.size(); ++i) skin_pose[nodes[i]] = matrices[i];
            sample.skin_pose = skin_pose.data();
            sample.skin_actor = root.actor;
            pose_status = "sampled";
        }
    }
    // A held skeleton can still travel with the verified root as one actor.
    // Keep the entire actor held if any draw or shadow falls outside that scope.
    const bool root_coverage = !native_skin_capture_ || (window.actor_coverage && window.shadow_coverage);
    if (native_root_motion_ && window.root_draws && root_offset > 0.0f && root_coverage) {
        sample.skin_actor = root.actor;
        sample.root_delta = {root_dx * (1.0f - phase), ground_follow ? root_dy * (1.0f - phase) : 0.0f,
                             root_dz * (1.0f - phase)};
        // A draw's GE view may also carry an actor-local rotation. Transform
        // the world-space root step with the sampled camera alone.
        for (unsigned row = 0; row < 3u; ++row)
            sample.eye_root_delta[row] = (*view)[row] * sample.root_delta[0] +
                                         (*view)[4u + row] * sample.root_delta[1] +
                                         (*view)[8u + row] * sample.root_delta[2];
    }
    auto &native_frame = native_frames_[native_frame_slot_];
    const auto previous_use = native_frame.timeline_value;
    if (native_frame.cmd != VK_NULL_HANDLE) {
        // Phase zero may write the shared killcam capture. Leave it on the ordered path.
        const bool guest_open = frames_[frame_slot_].recording;
        preserving_guest_recording_ = guest_open && recording_on_native_worker_ && phase > 0.0f &&
                                      native_raw_.buf != VK_NULL_HANDLE && !blend_older_.raw_verts.empty() &&
                                      !blend_older_.unblendable && !guest_recording_blocker();
        if (!preserving_guest_recording_) {
            submit_recorded_without_present();
            if (graphics_failed_) return;
        }
        recording_native_ = true;
    }
    const bool guest_had_water = main_has_water_;
    const std::array guest_jitter{active_jitter_ndc_[0], active_jitter_ndc_[1]};
    const float guest_lod_bias = active_lod_bias_;
    if (preserving_guest_recording_) main_has_water_ = false;
    const bool had_pose = sample.skin_pose != nullptr;
    const bool rendered = render_scene_sample(phase, true, &sample);
    if (preserving_guest_recording_) {
        main_has_water_ = guest_had_water;
        active_jitter_ndc_[0] = guest_jitter[0];
        active_jitter_ndc_[1] = guest_jitter[1];
        active_lod_bias_ = guest_lod_bias;
    }
    if (had_pose && !sample.skin_pose) pose_status = "upload_space";
    if (recording_native_) {
        submit_recorded_without_present();
        recording_native_ = false;
        preserving_guest_recording_ = false;
        if (native_frames_[1].cmd && native_frame.timeline_value != previous_use) native_frame_slot_ ^= 1u;
    }
    if (rendered) {
        if (native_actor_motion_trace_) trace_native_actor_motion(sample);
        if (native_test_period_.count()) {
            const auto deadline = native_test_deadline_ == std::chrono::steady_clock::time_point{}
                                      ? now : native_test_deadline_;
            const auto late = now - deadline;
            const bool rebase = late > native_test_period_ / 4;
            // Advance on the absolute grid. A late frame restarts the grid
            // instead of trying to catch up with a short interval.
            native_test_deadline_ = (rebase ? now : deadline) + native_test_period_;
            if (pace_trace_) {
                std::fprintf(stderr, "[vk][native-deadline] seq=%llu late_us=%lld rebase=%d\n",
                             static_cast<unsigned long long>(submit_sequence_),
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(late).count()),
                             rebase);
            }
        }
        if (native_scene_pending_) native_scene_pending_->used_active_handoff = true;
        if (recording_on_native_worker_ && native_gpu_queries_) native_gpu_sample_seq_ = submit_sequence_;
        const bool held = window.stationary || phase == window.last_phase;
        window.last_phase = phase;
        if (pace_trace_) {
            std::fprintf(stderr, "[vk][native-camera] seq=%llu scene=%llu source_flip=%llu phase=%.5f held=%d "
                                 "retained=%d past_window=%d visual_sec=%.6f sample_age_us=%lld visual_delay_us=%lld "
                                 "root_match=%d root_sample=%d root_offset=%.3f root_draws=%zu root_applied=%d skin_triangles=%zu pose_sample=%d "
                                 "view_z=(%.6f,%.6f,%.6f) view_t=(%.3f,%.3f,%.3f) cpu_record_us=%lld pending_scene=%llu "
                                 "pose_status=%s request_us=%lld root_xz=(%.3f,%.3f) root_dy=%.3f ground_follow=%d root_y_offset=%.3f\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene),
                         static_cast<unsigned long long>(window.current.flip), static_cast<double>(phase), held,
                         native_retain_scene_, now >= window.end, sample.visual_time_sec,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             now - window.start).count()),
                         static_cast<long long>(delay.count()),
                         root_matches, root_sample, static_cast<double>(root_offset), window.root_draws,
                         sample.root_delta[0] != 0.0f || sample.root_delta[2] != 0.0f,
                         blend_older_.skin_triangles.size(), sample.skin_pose != nullptr,
                         (*view)[2], (*view)[6], (*view)[10], (*view)[12], (*view)[13], (*view)[14],
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - cpu_start).count()),
                         static_cast<unsigned long long>(native_scene_pending_ ? blend_newer_.scene : 0u),
                         pose_status,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             now.time_since_epoch()).count()),
                         root.position[0] + sample.root_delta[0], root.position[2] + sample.root_delta[2],
                         static_cast<double>(root_dy), ground_follow, static_cast<double>(sample.root_delta[1]));
        }
    }
}

void VkBackend::trace_native_actor_motion(const NativeRenderSample &sample) const {
    const auto &scene = blend_older_;
    const auto &triangles = scene.skin_triangles;
    if (triangles.empty()) return;
    interpolation::Matrix inverse_delta;
    if (!interpolation::affine_inverse(sample.camera_delta, inverse_delta)) return;
    const auto inverse_view = interpolation::multiply(sample.inverse_camera, inverse_delta);

    // Sample a spread of the actual placement inputs, including guest vertices
    // on held frames. Identity includes the mesh and the bind-space vertex.
    constexpr std::size_t kPoints = 16;
    const auto count = std::min(kPoints, triangles.size());
    for (std::size_t i = 0; i < count; ++i) {
        const auto &triangle = triangles[i * triangles.size() / count];
        const auto &raw = scene.raw_verts[triangle.raw_start];
        const auto &draw = scene.summaries[raw.draw_idx];
        if (!draw.eligible || draw.skin_actor != scene.skin_palette_actor) continue;

        auto id = draw.key_hash;
        const auto hash = [&id](float value) {
            id = (id ^ std::bit_cast<std::uint32_t>(value)) * 1099511628211ull;
        };
        for (auto v : triangle.vertices[0].position) hash(v);
        for (auto v : triangle.vertices[0].weights) hash(v);

        std::array<float, 3> pos{raw.world_pos[0], raw.world_pos[1], raw.world_pos[2]};
        if (sample.skin_pose && skin_draw_offsets_[raw.draw_idx]) {
            const auto idx = skin_draw_offsets_[raw.draw_idx] - 1u +
                             triangle.raw_start - scene.draw_raw_start[raw.draw_idx];
            pos = sampled_skin_cpu_[idx].position;
        }
        // Some equipment draws fold placement into the GE view matrix. Undo
        // the scene camera after applying that view to compare in world space.
        const auto world = interpolation::multiply(sample.inverse_camera, draw.view);
        const auto transform = [&world](const float *p) {
            std::array<float, 3> out;
            for (std::size_t axis = 0; axis < out.size(); ++axis)
                out[axis] = world[axis] * p[0] + world[4u + axis] * p[1] +
                            world[8u + axis] * p[2] + world[12u + axis];
            return out;
        };
        pos = transform(pos.data());
        if (draw.skin_actor == sample.skin_actor) {
            for (std::size_t axis = 0; axis < pos.size(); ++axis)
                pos[axis] += inverse_view[axis] * sample.eye_root_delta[0] +
                             inverse_view[4u + axis] * sample.eye_root_delta[1] +
                             inverse_view[8u + axis] * sample.eye_root_delta[2];
        }
        const auto guest = transform(raw.world_pos);
        std::fprintf(stderr, "[vk][native-actor-motion] seq=%llu actor=%llx point=%llx "
                             "world=(%.4f,%.4f,%.4f) guest=(%.4f,%.4f,%.4f)\n",
                     static_cast<unsigned long long>(submit_sequence_),
                     static_cast<unsigned long long>(draw.skin_actor), static_cast<unsigned long long>(id),
                     pos[0], pos[1], pos[2], guest[0], guest[1], guest[2]);
    }
}

static void pack_3x4(const interpolation::Matrix &m, float out[12]) {
    // Column-major 4x4 -> 3 vec4 rows for dot(row, vec4(p, 1.0)).
    out[0] = m[0]; out[1] = m[4]; out[2] = m[8];  out[3] = m[12];
    out[4] = m[1]; out[5] = m[5]; out[6] = m[9];  out[7] = m[13];
    out[8] = m[2]; out[9] = m[6]; out[10] = m[10]; out[11] = m[14];
}

static void set_placement_viewport(vk::DrawTransform &tr, const std::array<float, 8> &vp) {
    tr.vp_scale[0] = vp[0];
    tr.vp_scale[1] = vp[1];
    tr.vp_scale[2] = vp[2];
    tr.vp_scale[3] = 0.0f;
    tr.vp_center[0] = vp[3] - vp[6];
    tr.vp_center[1] = vp[4] - vp[7];
    tr.vp_center[2] = vp[5];
    tr.vp_center[3] = 1.0f;
}

bool VkBackend::render_scene_sample(float phase, bool non_blocking, NativeRenderSample *native) {
    auto &sun_shadows = active_sun_shadows();
    auto &rt_shadows = active_rt_shadows();
    const bool isolated_sun = &sun_shadows == &native_shadows_.sun;
    const bool isolated_rt = &rt_shadows == &native_shadows_.rt;
    auto &images = scratch();
    const auto now = std::chrono::steady_clock::now();
    const auto *camera_delta = native ? &native->camera_delta : nullptr;
    const bool own_placement_output = native_placement_output_ && native && recording_native_ && native_frames_[1].cmd;
    const int placement_slot = own_placement_output ? static_cast<int>(native_frame_slot_) : effect_slot_ & 1;
    if (test_render_stall_ms_ > 0 && last_present_wall_.time_since_epoch().count() != 0 &&
        (now - last_present_wall_) < std::chrono::milliseconds(test_render_stall_ms_)) {
        ++pace_stall_skips_;
        return false;
    }
    if (graphics_failed_ || now < present_retry_ || submitted_image_ ||
        (non_blocking && !gpu_frame_slot_ready(true, placement_slot))) {
        return false;
    }
    struct OptionalSubmission {
        std::uint64_t &last;
        const std::uint64_t &current;
        ~OptionalSubmission() { last = current; }
    } submission{optional_submission_, ctx_.graphics_timeline_value};
    if (prof_.enabled) ++prof_.interp_calls;
    ScopedTimer prof_scope(prof_.enabled, prof_.interp_ns);
    auto *old_raw = camera_delta && recording_on_native_worker_ ? &native_raw_
                  : raw_old_slot_ >= 0 ? &raw_ring_[raw_old_slot_] : nullptr;
    if ((!interp_can_blend_ && !camera_delta) || blend_older_.raw_verts.empty() ||
        !old_raw || old_raw->buf == VK_NULL_HANDLE) {
        // Cut / 2D / movie screen: present latest rendered frame at target cadence so pacing stays smooth.
        if (!preserving_guest_recording_ && last_shown_slot_ != 0) {
            const bool presented = show_to_swapchain(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1],
                                                     last_shown_linear_, {SampleKind::Repeat, last_shown_scene_},
                                                     non_blocking, 1.0f);
            return presented;
        }
        return false;
    }
    SnapRawBuf &cur_old_buf = *old_raw;
    SnapRawBuf *cur_new_buf_ptr = (raw_new_slot_ >= 0) ? &raw_ring_[raw_new_slot_] : nullptr;
    const FrameClocks clocks = pacer_.clocks_at(now, false, phase);
    struct AnimPhaseScope {
        float &dst_phase;
        float &dst_vtime;
        std::uint64_t &dst_rseq;
        bool &dst_native;
        float previous_phase, previous_time;
        std::uint64_t previous_sequence;
        bool previous_native;
        AnimPhaseScope(float &dp, float &dt, std::uint64_t &dr, bool &dn, const FrameClocks &clock,
                       const NativeRenderSample *native)
            : dst_phase(dp), dst_vtime(dt), dst_rseq(dr), dst_native(dn),
              previous_phase(dp), previous_time(dt), previous_sequence(dr), previous_native(dn) {
            dst_phase = clock.phase;
            dst_vtime = static_cast<float>(native ? native->visual_time_sec : clock.visual_time_sec);
            dst_rseq = clock.render_seq_id;
            dst_native = native != nullptr;
        }
        ~AnimPhaseScope() {
            dst_phase = previous_phase;
            dst_vtime = previous_time;
            dst_rseq = previous_sequence;
            dst_native = previous_native;
        }
    } anim_phase_scope(active_anim_phase_, active_visual_time_sec_, active_render_seq_, active_native_sample_,
                       clocks, native);

    ensure_recording();
    end_render_pass();

    const bool time_gpu = camera_delta && recording_on_native_worker_ && native_gpu_queries_;
    const bool time_passes = time_gpu && native_pass_timing_;
    const auto mark_pass = [&](NativeGpuTimestamp mark) {
        if (time_passes)
            vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, native_gpu_queries_, mark);
    };
    if (time_gpu) {
        vkCmdResetQueryPool(recording_cmd(), native_gpu_queries_, 0, native_gpu_query_count());
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, native_gpu_queries_, kGpuFrameBegin);
    }

    // Shared upscaler state stays on the ordered path during a live settings change.
    if (!preserving_guest_recording_ && upscaler_.library_loaded()) {
        const auto want_mode =
            static_cast<vk::UpscalerMode>(std::clamp(live_->fsr_mode.load(std::memory_order_relaxed), 0, 3));
        const auto want_qual =
            static_cast<vk::UpscalerQuality>(std::clamp(live_->fsr_quality.load(std::memory_order_relaxed), 0, 5));
        if (want_mode != upscaler_.mode() || want_qual != upscaler_.quality()) {
            upscaler_.set_mode(want_mode);
            upscaler_.set_quality(want_qual);
            fsr_need_reset_ = true;
        }
    }

    const bool use_fsr = !preserving_guest_recording_ && upscaler_.active() &&
                         swapchain_.extent.width >= 480u && swapchain_.extent.height >= 272u;
    std::uint32_t disp_w = 0, disp_h = 0;
    std::uint32_t fsr_render_w = 0, fsr_render_h = 0;
    std::uint32_t pw = blend_older_.width * static_cast<std::uint32_t>(scale_);
    std::uint32_t ph = blend_older_.height * static_cast<std::uint32_t>(scale_);
    if (use_fsr) {
        const float sw = static_cast<float>(swapchain_.extent.width);
        const float sh = static_cast<float>(swapchain_.extent.height);
        const float psp_aspect = 480.0f / 272.0f;
        if (sw / sh > psp_aspect) {
            disp_h = swapchain_.extent.height;
            disp_w = std::min(swapchain_.extent.width,
                              (static_cast<std::uint32_t>(std::lround(sh * psp_aspect)) + 1u) & ~1u);
        } else {
            disp_w = swapchain_.extent.width;
            disp_h = std::min(swapchain_.extent.height,
                              (static_cast<std::uint32_t>(std::lround(sw / psp_aspect)) + 1u) & ~1u);
        }
        auto [rw, rh] = upscaler_.render_resolution(disp_w, disp_h);
        fsr_render_w = rw;
        fsr_render_h = rh;
        pw = fsr_render_w;
        ph = fsr_render_h;
    }

    if (interp_rt_.color.image == VK_NULL_HANDLE || interp_rt_.color.width != pw || interp_rt_.color.height != ph) {
        retire_image(interp_rt_.color);
        retire_image(interp_rt_.depth);
        interp_rt_.width = blend_older_.width;
        interp_rt_.height = blend_older_.height;
        interp_rt_.stride = blend_older_.width;
        interp_rt_.color.create(ctx_, &descriptors_, pw, ph, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT);
        interp_rt_.depth.create(ctx_, &descriptors_, pw, ph, VK_FORMAT_D32_SFLOAT,
                                VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                    VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                VK_IMAGE_ASPECT_DEPTH_BIT);
    }
    interp_rt_.address = blend_older_.shown_addr;

    float fsr_jx = 0.0f, fsr_jy = 0.0f;
    if (use_fsr) {
        upscaler_.jitter_offset(fsr_jitter_idx_++, fsr_render_w, disp_w, fsr_jx, fsr_jy);
        const float vp_w = static_cast<float>(fsr_render_w) * static_cast<float>(blend_older_.width) / 480.0f;
        const float vp_h = static_cast<float>(fsr_render_h) * static_cast<float>(blend_older_.height) / 272.0f;
        active_jitter_ndc_[0] = fsr_jx * 2.0f / vp_w;
        active_jitter_ndc_[1] = fsr_jy * 2.0f / vp_h;
        active_lod_bias_ = vk::VkUpscaler::mip_lod_bias(fsr_render_w, disp_w);
    } else {
        active_jitter_ndc_[0] = 0.0f;
        active_jitter_ndc_[1] = 0.0f;
        active_lod_bias_ = 0.0f;
    }

    // Velocity-matched cubic Hermite phase smoothing (zero extra frame latency):
    // Applied uniformly to the entire scene (characters + terrain) so skinned models never desync from the ground.
    float scene_phase = camera_delta ? 0.0f : phase;
    if (!camera_delta && has_prev_cam_ && last_cam_motion_.valid && prev_cam_motion_.valid && phase > 0.0f && phase < 1.0f) {
        const float a_curr = last_cam_motion_.angle;
        const float a_prev = prev_cam_motion_.angle;
        if (a_curr > 0.01f && a_prev > 0.01f) {
            const float ratio = std::clamp(a_prev / a_curr, 0.7f, 1.3f);
            const float m0 = 0.5f * (ratio + 1.0f);
            const float t = phase;
            const float t2 = t * t;
            const float t3 = t2 * t;
            scene_phase = std::clamp((t3 - 2.0f * t2 + t) * m0 + (-2.0f * t3 + 3.0f * t2) + (t3 - t2), 0.0f, 1.0f);
        }
    }

    // 1. Build per-draw interpolated DrawTransform array from precomputed per-frame invariants.
    FrameSlice &f = recording_frame();
    const std::size_t ndraws = blend_older_.summaries.size();
    const bool time_draw_cpu = native_draw_cpu_trace_ && native && recording_on_native_worker_;
    const bool time_placement = time_draw_cpu || (native && pace_trace_);
    const auto placement_start = time_placement ? std::chrono::steady_clock::now()
                                                : std::chrono::steady_clock::time_point{};
    std::uint64_t skin_ns = 0, skin_eval_ns = 0, skin_upload_ns = 0;
    const bool placement_ahead = native && f.placement_scene == blend_older_.scene && f.placement.ptr;
    const auto tslice = placement_ahead ? std::exchange(f.placement, vk::MappedRingBuffer::Slice{})
                                       : f.params.allocate(ndraws * sizeof(vk::DrawTransform), 16);
    if (!tslice.ptr) {
        if (prof_.enabled) ++prof_.repeated_transform_frames;
        if (camera_delta) {
            submit_recorded_without_present();
            return false;
        }
        const bool presented = show_to_swapchain(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1],
                                                 last_shown_linear_, {SampleKind::Repeat, last_shown_scene_},
                                                 non_blocking, 1.0f);
        return presented;
    }
    auto *transforms = reinterpret_cast<vk::DrawTransform *>(tslice.ptr);
    const bool zero_phase = (scene_phase <= 0.0f);
    const bool has_cam_rt = camera_delta || (!zero_phase && last_cam_motion_.valid);
    const interpolation::Matrix cam_rt =
        camera_delta ? *camera_delta
                     : (has_cam_rt ? interpolation::rigid_at(last_cam_motion_, scene_phase) : interpolation::identity());
    bool has_cached_cam_view = false;
    interpolation::Matrix cached_cam_view{};
    interpolation::Matrix cached_cam_product{};
    float cached_cam_mv[12]{};
    const auto cache_camera_view = [&](const interpolation::Matrix &view) {
        if (has_cached_cam_view && std::memcmp(cached_cam_view.data(), view.data(), sizeof(cached_cam_view)) == 0)
            return;
        cached_cam_view = view;
        cached_cam_product = interpolation::multiply(cam_rt, view);
        pack_3x4(cached_cam_product, cached_cam_mv);
        has_cached_cam_view = true;
    };
    const auto copy_camera_view = [&](vk::DrawTransform &tr) {
        std::copy_n(cached_cam_mv, 12, tr.mv_old);
        std::copy_n(cached_cam_mv, 12, tr.mv_new);
    };

    // Capture the EXACT interpolated world->view matrix & projection that `place_v2.comp` actually uses
    // to rasterize the terrain into `interp_rt_.depth` (eliminates any phase=0 vs phase>0 camera desync!).
    bool has_exact_terrain_view = false;
    interpolation::Matrix exact_terrain_view{interpolation::identity()};
    float exact_terrain_proj[16]{};
    float exact_terrain_vz_scale = 32767.5f;
    float exact_terrain_vz_center = 32767.5f;
    std::uint32_t exact_terrain_vcount = 0u;
    std::size_t exact_terrain_draw = 0u;
    const bool collect_rt_dyn = rt_shadows.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing);
    interp_dyn_xforms_.clear();
    const auto &rt_flags = blend_older_.draw_rt_flags;
    const auto &skin_triangles = blend_older_.skin_triangles;
    const auto &skin_reuse = blend_older_.skin_reuse;
    const bool check_skin_reuse = native_admission_trace_ && !skin_reuse.empty() && blend_older_.scene % 30u == 1u;
    unsigned checked_reuse = 0, mismatched_reuse = 0;
    vk::MappedRingBuffer::Slice skin_slice{};
    std::span<std::uint32_t> skin_draw_offsets;
    vk::SampledSkinVertex *sampled_skin = nullptr;
    if (native && native->skin_pose) {
        ScopedTimer timer(time_draw_cpu, skin_ns);
        const auto vertex_count = skin_triangles.size() * 3u;
        skin_slice = f.params.allocate(vertex_count * sizeof(vk::SampledSkinVertex), 16);
        if (!skin_slice.ptr) {
            native->skin_pose = nullptr;
            native->skin_actor = 0;
            native->root_delta = {};
        } else {
            // Both shadow paths read these vertices on the CPU. Keep the
            // working copy cached and use the mapped arena only for the upload.
            sampled_skin_cpu_.resize(vertex_count);
            skin_draw_offsets_.assign(ndraws, 0u);
            sampled_skin = sampled_skin_cpu_.data();
            skin_draw_offsets = skin_draw_offsets_;
        }
    }
    std::size_t skin_cursor = 0;
    unsigned skin_vertices = 0;

    const bool trace_fog_draws = prof_.enabled && frame_number_ % 60u == 0u &&
                                 want_vk_effect(LiveSettings::kVkEffectFroxelFog);
    std::size_t largest_scene_draw = 0u;
    std::uint32_t largest_scene_count = 0u;

    for (std::size_t i = 0; i < ndraws; ++i) {
        const PreparedDraw &pd = prepared_draws_[i];
        if (!pd.active) continue; // zero vertices in raw_verts -> never read by place_v2.comp!

        const auto &older = blend_older_.summaries[i];
        vk::DrawTransform &tr = transforms[i];
        interpolation::Matrix used_world_to_eye = older.view;
        interpolation::Matrix used_world_to_eye_new = older.view;
        bool used_has_new = false;
        if (zero_phase) {
            const bool use_camera = camera_delta && older.eligible;
            const bool use_root = native && native->skin_actor && older.skin_actor == native->skin_actor;
            if (use_camera) {
                cache_camera_view(older.view);
                used_world_to_eye = cached_cam_product;
            }
            if (use_root) {
                for (unsigned row = 0; row < 3u; ++row) {
                    used_world_to_eye[12u + row] += native->eye_root_delta[row];
                }
            }
            if (use_camera && !use_root) {
                copy_camera_view(tr);
            } else if (!placement_ahead || use_root) {
                pack_3x4(used_world_to_eye, tr.mv_old);
                pack_3x4(used_world_to_eye, tr.mv_new);
            }
            if (!placement_ahead) {
                std::copy_n(older.projection.data(), 16, tr.proj);
                tr.pair_info[0] = pd.old_start;
                tr.pair_info[1] = pd.new_start;
                tr.pair_info[2] = 0u;
                tr.pair_info[3] = pd.max_deform_bits;
            }
        } else {
            if (pd.has_partner && pd.has_rigid) {
                // Algebraically: (R(t) * view * world) * inv(world) == R(t) * view (avoids a 4x4 multiply).
                const interpolation::Matrix r_t = interpolation::rigid_at(pd.rm, scene_phase);
                used_world_to_eye =
                    pd.has_inv_world_old ? interpolation::multiply(r_t, older.view) : older.view;
                pack_3x4(used_world_to_eye, tr.mv_old);
                if (pd.has_vertex_pair) {
                    const interpolation::Matrix eye_blend = interpolation::multiply(r_t, pd.eye_old);
                    used_world_to_eye_new = interpolation::multiply(eye_blend, pd.inv_world_new);
                    used_has_new = true;
                    pack_3x4(used_world_to_eye_new, tr.mv_new);
                } else {
                    pack_3x4(used_world_to_eye, tr.mv_new);
                }
            } else if (!pd.has_partner && pd.follow_cam && has_cam_rt && pd.has_inv_world_old) {
                cache_camera_view(older.view);
                used_world_to_eye = cached_cam_product;
                copy_camera_view(tr);
            } else {
                interpolation::Matrix eye_blend = pd.eye_old;
                if (pd.has_partner) {
                    if (last_cam_motion_.valid) {
                        eye_blend = interpolation::blend_eye(pd.eye_old, pd.eye_new, last_cam_motion_, scene_phase);
                    } else {
                        eye_blend = interpolation::blend_affine(pd.eye_old, pd.eye_new, scene_phase);
                    }
                } else if (pd.follow_cam) {
                    eye_blend = interpolation::multiply(cam_rt, pd.eye_old);
                }

                used_world_to_eye =
                    pd.has_inv_world_old ? interpolation::multiply(eye_blend, pd.inv_world_old) : older.view;
                pack_3x4(used_world_to_eye, tr.mv_old);

                if (pd.has_vertex_pair) {
                    used_world_to_eye_new = interpolation::multiply(eye_blend, pd.inv_world_new);
                    used_has_new = true;
                    pack_3x4(used_world_to_eye_new, tr.mv_new);
                } else {
                    pack_3x4(used_world_to_eye, tr.mv_new);
                }
            }

            if (pd.proj_differs) {
                const auto proj_blend = interpolation::blend_linear(older.projection, blend_newer_.summaries[pd.partner].projection, scene_phase);
                std::copy_n(proj_blend.data(), 16, tr.proj);
            } else {
                std::copy_n(older.projection.data(), 16, tr.proj);
            }
            tr.pair_info[0] = pd.old_start;
            tr.pair_info[1] = pd.new_start;
            tr.pair_info[2] = pd.has_vertex_pair ? 1u : 0u;
            tr.pair_info[3] = pd.max_deform_bits;
        }

        // Cache dynamic RT draw transforms in CPU RAM (NEVER read back from write-combined GPU `transforms`!).
        if (collect_rt_dyn && i < rt_flags.size() && (rt_flags[i] & 3u) == 3u) {
            interp_dyn_xforms_.push_back({static_cast<std::uint32_t>(i), used_world_to_eye, used_world_to_eye_new, used_has_new});
        }

        const auto &vp = blend_older_.viewports[i];
        if (!placement_ahead) set_placement_viewport(tr, vp);
        if (sampled_skin && older.skin_actor == blend_older_.skin_palette_actor) {
            ScopedTimer timer(time_draw_cpu, skin_ns);
            const auto start = pd.old_start;
            const auto count = blend_older_.draw_raw_count[i];
            while (skin_cursor < skin_triangles.size() && skin_triangles[skin_cursor].raw_start < start)
                ++skin_cursor;
            const auto first = skin_cursor;
            while (skin_cursor < skin_triangles.size() && skin_triangles[skin_cursor].raw_start < start + count)
                ++skin_cursor;
            const auto triangles = std::span(skin_triangles).subspan(first, skin_cursor - first);
            if (!triangles.empty() && triangles.size() * 3u == count && triangles.front().raw_start == start &&
                triangles.back().raw_start == start + count - 3u) {
                gpu::Matrix43 world;
                for (unsigned col = 0; col < 4u; ++col)
                    std::copy_n(older.world.begin() + col * 4u, 3u, world.m.begin() + col * 3u);
                std::array<gpu::Matrix43, 8> matrices;
                std::array<const gpu::Matrix43 *, 8> bones{};
                bool bound = true;
                for (unsigned slot = 0; slot < bones.size(); ++slot) {
                    if ((older.skin_slots & (1u << slot)) == 0u) continue;
                    const auto node = older.skin_nodes[slot];
                    if (!blend_older_.skin_palette_nodes.test(node)) {
                        bound = false;
                        break;
                    }
                    matrices[slot].m = native->skin_pose[node];
                    bones[slot] = &matrices[slot];
                }
                if (bound) {
                    skin_draw_offsets[i] = skin_vertices + 1u;
                    tr.vp_scale[3] = static_cast<float>(skin_draw_offsets[i]);
                    ScopedTimer eval_timer(time_draw_cpu, skin_eval_ns);
                    const auto *reuse = skin_reuse.empty() ? nullptr : skin_reuse.data() + first * 3u;
                    for (const auto &triangle : triangles) {
                        for (const auto &v : triangle.vertices) {
                            const auto back = reuse ? *reuse++ : 0u;
                            if (back) {
                                sampled_skin[skin_vertices] = sampled_skin[skin_vertices - back];
                                if (check_skin_reuse) {
                                    const auto pose = gpu::skin_world_vertex(v, world, bones);
                                    const vk::SampledSkinVertex expected{pose.position, pose.normal};
                                    ++checked_reuse;
                                    if (std::memcmp(&sampled_skin[skin_vertices], &expected, sizeof(expected)) != 0) {
                                        ++mismatched_reuse;
                                        sampled_skin[skin_vertices] = expected;
                                    }
                                }
                                ++skin_vertices;
                                continue;
                            }
                            const auto pose = gpu::skin_world_vertex(v, world, bones);
                            sampled_skin[skin_vertices++] = {pose.position, pose.normal};
                        }
                    }
                }
            }
        }

        // Pick the largest static perspective terrain draw's exact world->eye matrix (skips skybox / small props!).
        if (!older.skinned && older.perspective && pd.has_inv_world_old &&
            std::fabs(vp[0]) >= 100.0f && std::fabs(vp[1]) >= 50.0f) {
            const std::uint32_t vc = blend_older_.draw_raw_count[i];
            if (trace_fog_draws && vc > largest_scene_count) {
                largest_scene_draw = i;
                largest_scene_count = vc;
            }
            // A native camera delta can add translation to a skybox or an
            // already camera-relative draw. Test its original view instead.
            const auto &camera_basis = native ? older.view : used_world_to_eye;
            const float tx = camera_basis[12];
            const float ty = camera_basis[13];
            const float tz = camera_basis[14];
            const bool has_cam_pos = (tx * tx + ty * ty + tz * tz) > 1.0f;
            if (has_cam_pos && (!has_exact_terrain_view || vc > exact_terrain_vcount)) {
                has_exact_terrain_view = true;
                exact_terrain_view = used_world_to_eye;
                std::copy_n(zero_phase ? older.projection.data() : tr.proj, 16, exact_terrain_proj);
                exact_terrain_vz_scale = vp[2];
                exact_terrain_vz_center = vp[5];
                exact_terrain_vcount = vc;
                exact_terrain_draw = i;
            }
        }
    }

    if (skin_vertices != 0u) {
        ScopedTimer timer(time_draw_cpu, skin_upload_ns);
        std::memcpy(skin_slice.ptr, sampled_skin, skin_vertices * sizeof(vk::SampledSkinVertex));
    }

    const auto placement_elapsed = time_placement ? std::chrono::steady_clock::now() - placement_start
                                                 : std::chrono::steady_clock::duration{};
    if (native && pace_trace_) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(placement_elapsed);
        std::fprintf(stderr, "[vk][native-placement] scene=%llu slot=%u prepared=%d finalize_us=%lld\n",
                     static_cast<unsigned long long>(blend_older_.scene), native_frame_slot_, placement_ahead,
                     static_cast<long long>(us.count()));
    }

    // 2. GPU Compute: dual-stream per-vertex interpolation + Sutherland-Hodgman near-plane clipping!
    const std::uint32_t raw_count = static_cast<std::uint32_t>(blend_older_.raw_verts.size());
    const VkDeviceAddress new_addr = cur_new_buf_ptr ? cur_new_buf_ptr->addr : 0;
    if (time_gpu && (native_placement_output_ || time_passes))
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, native_gpu_queries_, kGpuPlacementBegin);
    interpolator_.dispatch_place_v2(recording_cmd(), placement_slot, cur_old_buf.addr, new_addr, tslice.address, raw_count,
                                    scene_phase, skin_vertices ? skin_slice.address : 0u);
    if (time_gpu && (native_placement_output_ || time_passes))
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, native_gpu_queries_, kGpuPlacementEnd);
    f.placement_output = placement_slot;
    if (own_placement_output && pace_trace_) {
        std::fprintf(stderr, "[vk][native-placement-output] scene=%llu slot=%d last_use=%llu other_use=%llu\n",
                     static_cast<unsigned long long>(blend_older_.scene), placement_slot,
                     static_cast<unsigned long long>(placement_output_until_[placement_slot]),
                     static_cast<unsigned long long>(placement_output_until_[placement_slot ^ 1]));
    }
    if (native && native->skin_pose && pace_trace_ && frame_number_ % 60u == 0u)
        std::fprintf(stderr, "[vk][native-pose-draw] scene=%llu posed_vertices=%u retained_vertices=%zu\n",
                     static_cast<unsigned long long>(blend_older_.scene), skin_vertices, skin_triangles.size() * 3u);
    cur_old_buf.last_gpu_timeline = ctx_.graphics_timeline_value + 1u;
    if (cur_new_buf_ptr) cur_new_buf_ptr->last_gpu_timeline = ctx_.graphics_timeline_value + 1u;

    // 3. Render interpolated 3D + 2D batches into interp_rt_ via Dynamic Rendering.
    const int aa = effective_aa_mode();
    const bool want_hdr = want_enhanced_3d_hdr();
    bool pass_msaa = (aa == LiveSettings::kAaMsaa4x) && ensure_msaa_targets(pw, ph, !want_hdr);
    bool pass_hdr = want_hdr && ensure_hdr_targets(pw, ph, pass_msaa);
    if (want_hdr && !pass_hdr && pass_msaa) pass_msaa = ensure_msaa_targets(pw, ph, true);
    const bool use_taa = (aa == LiveSettings::kAaTaa);

    float taa_jitter_ndc[2]{0.0f, 0.0f};
    float taa_jitter_uv[2]{0.0f, 0.0f};
    float taa_prev_from_curr[12]{1.0f, 0.0f, 0.0f, 0.0f,
                                 0.0f, 1.0f, 0.0f, 0.0f,
                                 0.0f, 0.0f, 1.0f, 0.0f};
    bool taa_valid_reproj = false;
    if (use_taa) {
        float jx = 0.0f, jy = 0.0f;
        get_taa_jitter(taa_sample_idx_++, jx, jy);
        const std::uint32_t sw = std::min(480u, blend_older_.width) * static_cast<std::uint32_t>(scale_);
        const std::uint32_t sh = std::min(272u, blend_older_.height) * static_cast<std::uint32_t>(scale_);
        taa_jitter_ndc[0] = jx * 2.0f / static_cast<float>(pw);
        taa_jitter_ndc[1] = jy * 2.0f / static_cast<float>(ph);
        taa_jitter_uv[0] = jx / static_cast<float>(std::max(sw, 1u));
        taa_jitter_uv[1] = jy / static_cast<float>(std::max(sh, 1u));
        if (taa_have_prev_) {
            if (phase > 0.0f && last_cam_motion_.valid) {
                const float dt = scene_phase - taa_prev_phase_;
                const interpolation::Matrix pfc = interpolation::rigid_at(last_cam_motion_, -dt);
                pack_3x4(pfc, taa_prev_from_curr);
                taa_valid_reproj = true;
            } else if (phase <= 0.0f && has_prev_cam_ && prev_cam_motion_.valid) {
                const float dt = 1.0f - taa_prev_phase_;
                const interpolation::Matrix pfc = interpolation::rigid_at(prev_cam_motion_, -dt);
                pack_3x4(pfc, taa_prev_from_curr);
                taa_valid_reproj = true;
            }
        }
        taa_prev_phase_ = scene_phase;
        taa_have_prev_ = true;
    }

    // Update Partitioned RT BVH (static BLAS cached once per zone; dynamic character BLAS smoothly interpolated
    // every subframe at 120/180 Hz so hunter/monster shadows glide with zero 30 Hz vibration!), OR render the
    // 2048x2048 Sun Shadow Map once per 30 Hz game frame (phase <= 0).
    // IMPORTANT: Use the EXACT interpolated terrain `world->eye` matrix & projection captured from the
    // `place_v2.comp` transform loop above so RT world-position reconstruction matches `interp_rt_.depth`
    // identically on every single subframe (0.00 / 0.25 / 0.50 / 0.75) — zero 30 Hz shadow oscillation!
    const bool have_interp_view = has_exact_terrain_view || native || blend_older_.has_view_mat;
    const interpolation::Matrix interp_view =
        has_exact_terrain_view
            ? exact_terrain_view
            : native ? native->sampled_view
            : ((blend_older_.has_view_mat && has_cam_rt) ? interpolation::multiply(cam_rt, blend_older_.view_mat)
                                                         : blend_older_.view_mat);
    if (prof_.enabled && want_vk_effect(LiveSettings::kVkEffectFroxelFog) && frame_number_ % 60u == 0u) {
        std::fprintf(stderr,
                     "[vk][fog-view-source] frame=%llu phase=%.3f source=%s terrain_draw=%zu vertices=%u cam_motion=%d\n",
                     static_cast<unsigned long long>(frame_number_), static_cast<double>(phase),
                     has_exact_terrain_view ? "terrain" : native ? "sampled_camera" :
                     (have_interp_view ? "snapshot" : "missing"),
                     exact_terrain_draw, exact_terrain_vcount, static_cast<int>(has_cam_rt));
    }
    if (trace_fog_draws && largest_scene_count != 0u) {
        const auto log_draw = [&](std::size_t index, const char *role) {
            const auto &draw = blend_older_.summaries[index];
            std::fprintf(stderr,
                         "[vk][fog-draw] frame=%llu phase=%.3f role=%s draw=%zu vertex=%08x "
                         "world_t=(%.3f,%.3f,%.3f) view_t=(%.3f,%.3f,%.3f) world_y=(%.3f,%.3f,%.3f)\n",
                         static_cast<unsigned long long>(frame_number_), static_cast<double>(phase), role,
                         index, draw.vertex_address, draw.world[12], draw.world[13], draw.world[14],
                         draw.view[12], draw.view[13], draw.view[14], draw.world[4], draw.world[5], draw.world[6]);
        };
        log_draw(largest_scene_draw, "largest");
        if (has_exact_terrain_view && exact_terrain_draw != largest_scene_draw) {
            log_draw(exact_terrain_draw, "selected");
        }
    }
    vk::LightingFrameInput interp_light_in = blend_older_.light_in;
    if (interp_light_in.fog_camera.valid && has_cam_rt) {
        interp_light_in.fog_camera.world_to_eye =
            interpolation::multiply(cam_rt, interp_light_in.fog_camera.world_to_eye);
    }
    if (has_exact_terrain_view) {
        std::copy_n(exact_terrain_proj, 16, interp_light_in.proj);
        interp_light_in.vz_scale = exact_terrain_vz_scale;
        interp_light_in.vz_center = exact_terrain_vz_center;
    }
    if (have_interp_view) {
        const float *m = interp_view.data();
        interp_light_in.view_rot[0] = m[0]; interp_light_in.view_rot[1] = m[4]; interp_light_in.view_rot[2] = m[8];
        interp_light_in.view_rot[3] = m[1]; interp_light_in.view_rot[4] = m[5]; interp_light_in.view_rot[5] = m[9];
        interp_light_in.view_rot[6] = m[2]; interp_light_in.view_rot[7] = m[6]; interp_light_in.view_rot[8] = m[10];
        interp_light_in.has_view_rot = true;
    }
    mark_pass(kGpuShadowBegin);
    if (have_interp_view) {
        const bool update_native_sun = native &&
            (native_root_motion_ || native_skin_capture_ || (isolated_sun && native_shadows_.sun_scene != blend_older_.scene));
        if (rt_shadows.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing)) {
            // Build per-draw interpolated Dynamic BLAS from CPU-cached `interp_dyn_xforms_` (ZERO WC GPU reads!)
            // in exact lockstep with `place_v2.comp` — includes both skinned characters AND small rigid weapons/props
            // whether moving or standing still (no shadow pop when stopping!).
            interp_rt_dyn_verts_.clear();
            interpolation::Matrix inv_interp_view{interpolation::identity()};
            const bool have_inv_view = interpolation::affine_inverse(interp_view, inv_interp_view);
            auto xform_pt = [](const interpolation::Matrix &m, const float p[3]) noexcept -> vk::RtVertex {
                return {
                    m[0] * p[0] + m[4] * p[1] + m[8]  * p[2] + m[12],
                    m[1] * p[0] + m[5] * p[1] + m[9]  * p[2] + m[13],
                    m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14],
                };
            };
            const auto &raw_old = blend_older_.raw_verts;
            const auto &raw_new = blend_newer_.raw_verts;
            const float inv_p = 1.0f - scene_phase;
            for (const DynRtXform &dx : interp_dyn_xforms_) {
                const std::size_t i = dx.draw_idx;
                const PreparedDraw &pd = prepared_draws_[i];
                const auto &older = blend_older_.summaries[i];
                const std::uint32_t vcnt = (blend_older_.draw_raw_count[i] / 3u) * 3u;
                if (vcnt < 3u || static_cast<std::size_t>(pd.old_start) + vcnt > raw_old.size()) continue;
                // For non-skinned non-identity meshes, keep small rigid props/weapons (< 220 cm extent) ALWAYS
                // in dyn_blas_ (even when standing still!) and skip large static houses/trees already in zone cache.
                if (!older.skinned) {
                    float minx = raw_old[pd.old_start].world_pos[0], maxx = minx;
                    float miny = raw_old[pd.old_start].world_pos[1], maxy = miny;
                    float minz = raw_old[pd.old_start].world_pos[2], maxz = minz;
                    const std::uint32_t step = std::max<std::uint32_t>(1u, vcnt / 16u);
                    for (std::uint32_t k = step; k < vcnt; k += step) {
                        const float *wp = raw_old[pd.old_start + k].world_pos;
                        if (wp[0] < minx) minx = wp[0]; else if (wp[0] > maxx) maxx = wp[0];
                        if (wp[1] < miny) miny = wp[1]; else if (wp[1] > maxy) maxy = wp[1];
                        if (wp[2] < minz) minz = wp[2]; else if (wp[2] > maxz) maxz = wp[2];
                    }
                    if (std::max({maxx - minx, maxy - miny, maxz - minz}) >= 220.0f) continue;
                }
                if (interp_rt_dyn_verts_.size() + vcnt > 150000u) break;

                const interpolation::Matrix m_old =
                    have_inv_view ? interpolation::multiply(inv_interp_view, dx.mv_old)
                                  : interpolation::identity();
                const bool use_pair = !zero_phase && dx.has_new &&
                                      static_cast<std::size_t>(pd.new_start) + vcnt <= raw_new.size();
                const interpolation::Matrix m_new =
                    (use_pair && have_inv_view) ? interpolation::multiply(inv_interp_view, dx.mv_new)
                                                : interpolation::identity();
                const std::size_t dst_off = interp_rt_dyn_verts_.size();
                interp_rt_dyn_verts_.resize(dst_off + vcnt);
                vk::RtVertex *dst = interp_rt_dyn_verts_.data() + dst_off;
                if (use_pair) {
                    for (std::uint32_t k = 0u; k < vcnt; ++k) {
                        const vk::RtVertex p0 = xform_pt(m_old, raw_old[pd.old_start + k].world_pos);
                        const vk::RtVertex p1 = xform_pt(m_new, raw_new[pd.new_start + k].world_pos);
                        const float ddx = p1.x - p0.x, ddy = p1.y - p0.y, ddz = p1.z - p0.z;
                        if (ddx * ddx + ddy * ddy + ddz * ddz < 600.0f * 600.0f) {
                            dst[k] = {p0.x * inv_p + p1.x * scene_phase,
                                      p0.y * inv_p + p1.y * scene_phase,
                                      p0.z * inv_p + p1.z * scene_phase};
                        } else {
                            dst[k] = p0;
                        }
                    }
                } else {
                    const auto skin_start = skin_draw_offsets.empty() ? 0u : skin_draw_offsets[i];
                    for (std::uint32_t k = 0u; k < vcnt; ++k) {
                        const float *pos = skin_start ? sampled_skin[skin_start - 1u + k].position.data()
                                                      : raw_old[pd.old_start + k].world_pos;
                        dst[k] = xform_pt(m_old, pos);
                    }
                }
            }
            const std::vector<vk::RtVertex> &dyn_ref =
                !interp_rt_dyn_verts_.empty() ? interp_rt_dyn_verts_ : blend_older_.rt_dyn_verts;
            const bool check_static = isolated_rt ? native_shadows_.rt_scene != blend_older_.scene : phase <= 0.0f;
            rt_shadows.update_bvh(recording_cmd(), ctx_, active_rt_slot(), blend_older_.rt_static_verts,
                                  blend_older_.rt_static_batches, dyn_ref, interp_view.data(), check_static);
            if (isolated_rt) native_shadows_.rt_scene = blend_older_.scene;
            sun_shadows.invalidate();
            if (isolated_sun) native_shadows_.sun_scene = 0u;
        } else if (phase <= 0.0f || update_native_sun) {
            rt_shadows.invalidate();
            render_sun_shadow_pass(interp_view, interp_light_in, blend_older_.shadow_verts, blend_older_.shadow_batches,
                                   blend_older_.actor_shadow_ranges, native, skin_draw_offsets,
                                   {sampled_skin, skin_vertices});
            if (isolated_sun) native_shadows_.sun_scene = blend_older_.scene;
        }
    }

    const auto cpu_time = [&] {
        return time_draw_cpu ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    };
    struct {
        std::uint64_t state_ns{}, emit_ns{}, water_ns{}, reflection_ns{}, soft_depth_ns{}, lighting_ns{};
        unsigned draws{}, through_draws{}, reflection_draws{};
    } draw_cpu;
    const auto setup_begin = cpu_time();
    mark_pass(kGpuSceneBegin);
    if (!pass_hdr) {
        transition_resource(interp_rt_.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    }
    transition_resource(interp_rt_.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

    // If MSAA 4x is active and no mid-pass snapshot (soft particles or forward water) will suspend & resume
    // this render pass, discard the 4x multisample tile after hardware resolve to save ~16-64 MB/subframe writeback!
    bool msaa_needs_store = false;
    if (pass_msaa) {
        for (const auto &rb : blend_older_.batches) {
            if (rb.setup.soft_billboard ||
                static_cast<MaterialClass>(rb.setup.material_id) == MaterialClass::Water ||
                static_cast<MaterialClass>(rb.setup.material_id) == MaterialClass::ShallowWater ||
                static_cast<MaterialClass>(rb.setup.material_id) == MaterialClass::CutoutPuddle) {
                msaa_needs_store = true;
                break;
            }
        }
    }
    const VkAttachmentStoreOp msaa_store_op =
        (pass_msaa && !msaa_needs_store) ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;

    std::array<VkRenderingAttachmentInfo, 2> color_atts{};
    color_atts[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_atts[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_atts[0].storeOp = msaa_store_op;
    color_atts[0].clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};

    color_atts[1].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_atts[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_atts[1].storeOp = msaa_store_op;
    color_atts[1].clearValue.color.uint32[0] = 0u;

    VkRenderingAttachmentInfo depth_att{};
    depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth_att.storeOp = msaa_store_op;
    depth_att.clearValue.depthStencil = {1.0f, 0u};

    if (pass_hdr) {
        transition_resource(images.hdr_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.mat_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        if (pass_msaa) {
            transition_resource(images.msaa_hdr_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            transition_resource(images.msaa_mat_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            transition_resource(images.msaa_depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
            color_atts[0].imageView = images.msaa_hdr_color.view;
            color_atts[0].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
            color_atts[0].resolveImageView = images.hdr_color.view;
            color_atts[0].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            color_atts[1].imageView = images.msaa_mat_id.view;
            color_atts[1].resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            color_atts[1].resolveImageView = images.mat_id.view;
            color_atts[1].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

            depth_att.imageView = images.msaa_depth.view;
            depth_att.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
            depth_att.resolveImageView = interp_rt_.depth.view;
            depth_att.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
        } else {
            color_atts[0].imageView = images.hdr_color.view;
            color_atts[1].imageView = images.mat_id.view;
            depth_att.imageView = interp_rt_.depth.view;
        }
    } else if (pass_msaa) {
        transition_resource(images.msaa_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.msaa_depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        color_atts[0].imageView = images.msaa_color.view;
        color_atts[0].resolveMode = VK_RESOLVE_MODE_AVERAGE_BIT;
        color_atts[0].resolveImageView = interp_rt_.color.view;
        color_atts[0].resolveImageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        depth_att.imageView = images.msaa_depth.view;
        depth_att.resolveMode = VK_RESOLVE_MODE_SAMPLE_ZERO_BIT;
        depth_att.resolveImageView = interp_rt_.depth.view;
        depth_att.resolveImageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    } else {
        color_atts[0].imageView = interp_rt_.color.view;
        depth_att.imageView = interp_rt_.depth.view;
    }

    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {pw, ph}}, 1, 0,
                       pass_hdr ? 2u : 1u, color_atts.data(), &depth_att, nullptr};
    sync_rendering_attachments(recording_cmd());
    vkCmdBeginRendering(recording_cmd(), &ri);

    // Upload 2D/flat vertices once for this subframe.
    VkDeviceSize flat_base_off = 0;
    bool flat_uploaded = false;
    if (!blend_older_.flat_verts.empty()) {
        const std::size_t fb = blend_older_.flat_verts.size() * sizeof(GpuVertex);
        auto vsl = f.vertices.allocate(fb, 16);
        if (vsl.ptr) {
            std::memcpy(vsl.ptr, blend_older_.flat_verts.data(), fb);
            if (pace_trace_) pace_flat_bytes_ += fb;
            flat_base_off = vsl.offset;
            flat_uploaded = true;
        }
    }

    VkDescriptorSet set0 = descriptors_.set();
    vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
    VkViewport vp_full = use_fsr
        ? VkViewport{0.0f, 0.0f,
                     static_cast<float>(fsr_render_w) * static_cast<float>(blend_older_.width) / 480.0f,
                     static_cast<float>(fsr_render_h) * static_cast<float>(blend_older_.height) / 272.0f,
                     0.0f, 1.0f}
        : VkViewport{0.0f, 0.0f, static_cast<float>(pw), static_cast<float>(ph), 0.0f, 1.0f};
    vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
    PassStateCache interp_state{};
    VkBuffer last_vb = VK_NULL_HANDLE;
    VkDeviceSize last_vb_off = UINT64_MAX;
    bool interp_saw_3d = false;
    bool interp_lit = false;
    bool interp_upscaled = false;
    bool interp_depth_snapped = false;
    bool interp_water_snapped = false;
    VkDeviceAddress interp_water_params_addr = 0u;
    const bool want_modern_water = want_vk_effect(LiveSettings::kVkEffectWaterReflections) &&
                                   !active_lighting().active_is_snowy_peak();

    std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> interp_vlights{};
    std::uint32_t interp_vl_count = 0u;
    if (have_interp_view) {
        interp_vl_count = build_view_lights(interp_view, blend_older_.vfx_lights, interp_vlights,
                                           native ? &blend_older_.scene_lights : nullptr);
    }

    const auto draw_recorded_batch = [&](const RecordedBatch &rb, bool clear, bool soft, bool msaa,
                                         VkDeviceAddress water_params_addr, bool reflection_replay) {
        VkDeviceAddress params_addr = 0;
        const bool apply_fsr_jitter = use_fsr && !clear && !rb.setup.through;
        const bool apply_taa_jitter = !use_fsr && use_taa && !clear && !rb.setup.through;
        const float jx_ndc = apply_fsr_jitter ? active_jitter_ndc_[0] : (apply_taa_jitter ? taa_jitter_ndc[0] : 0.0f);
        const float jy_ndc = apply_fsr_jitter ? active_jitter_ndc_[1] : (apply_taa_jitter ? taa_jitter_ndc[1] : 0.0f);
        const float lod_b = apply_fsr_jitter ? active_lod_bias_ : (apply_taa_jitter ? -0.5f : 0.0f);
        {
            ScopedTimer timer(time_draw_cpu && !reflection_replay, draw_cpu.state_ns);
            if (!bind_ge_draw_state(recording_cmd(), rb.setup, blend_older_.width, blend_older_.height, soft, msaa,
                                    pass_hdr, jx_ndc, jy_ndc, lod_b,
                                    params_addr, interp_state, water_params_addr, reflection_replay)) {
                return;
            }
        }

        ScopedTimer timer(time_draw_cpu && !reflection_replay, draw_cpu.emit_ns);
        std::uint32_t draw_vcount = rb.v_count;
        std::uint32_t first_vertex = 0;
        if (rb.use_gpu_raw) {
            if (static_cast<std::uint64_t>(rb.v_offset) + rb.v_count > interpolator_.max_in_vertices()) return;
            recording_frame().placement_output = placement_slot;
            VkBuffer gpu_vb = interpolator_.out_vertex_buffer(placement_slot);
            if (last_vb != gpu_vb || last_vb_off != 0) {
                const VkDeviceSize zero = 0;
                vkCmdBindVertexBuffers(recording_cmd(), 0, 1, &gpu_vb, &zero);
                last_vb = gpu_vb;
                last_vb_off = 0;
            }
            // place_v2.comp emits 2 clipped triangles (6 verts) per input triangle (3 verts).
            first_vertex = rb.v_offset * 2u;
            draw_vcount = rb.v_count * 2u;
        } else {
            if (!flat_uploaded) return;
            if (last_vb != f.vertices.buffer || last_vb_off != flat_base_off) {
                vkCmdBindVertexBuffers(recording_cmd(), 0, 1, &f.vertices.buffer, &flat_base_off);
                last_vb = f.vertices.buffer;
                last_vb_off = flat_base_off;
            }
            first_vertex = rb.v_offset;
        }
        vk::DrawPush push{params_addr, 0u};
        vkCmdPushConstants(recording_cmd(), pipelines_.ge_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(push), &push);
        vkCmdDraw(recording_cmd(), draw_vcount, 1, first_vertex, 0);
        if (time_draw_cpu) {
            if (reflection_replay) {
                ++draw_cpu.reflection_draws;
            } else {
                ++draw_cpu.draws;
                draw_cpu.through_draws += rb.setup.through;
            }
        }
        if (reflection_replay && prof_.enabled) {
            ++prof_.reflection_replay_batches;
            if (rb.setup.is_skinned) ++prof_.reflection_replay_skinned;
        }
    };

    // Seed the reflection source at the original water boundary, then add later
    // depth-writing geometry using the same interpolated vertices as the main scene.
    const auto replay_reflection_scene = [&](auto first) {
        ScopedTimer timer(time_draw_cpu, draw_cpu.reflection_ns);
        const std::uint32_t rw = images.water_bg_color.width;
        const std::uint32_t rh = images.water_bg_color.height;
        if (pass_hdr) {
            if (images.water_replay_mat.image == VK_NULL_HANDLE ||
                images.water_replay_mat.width != rw || images.water_replay_mat.height != rh) {
                retire_image(images.water_replay_mat);
                if (!images.water_replay_mat.create(ctx_, nullptr, rw, rh, VK_FORMAT_R8_UINT,
                                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return;
            }
            if (images.water_replay_mat.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                vk::Context::cmd_transition_image(recording_cmd(), images.water_replay_mat.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            }
            transition_resource(images.water_replay_mat, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        const auto depth_stages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        const auto depth_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        transition_resource(images.water_bg_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.water_bg_depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, depth_stages, depth_access);

        auto reflection_colors = color_atts;
        for (auto &att : reflection_colors) {
            att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            att.resolveMode = VK_RESOLVE_MODE_NONE;
            att.resolveImageView = VK_NULL_HANDLE;
        }
        reflection_colors[0].imageView = images.water_bg_color.view;
        // The GE HDR pipeline requires its material attachment. Replay masks its writes.
        if (pass_hdr) {
            reflection_colors[1].imageView = images.water_replay_mat.view;
            reflection_colors[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            reflection_colors[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
        auto reflection_depth = depth_att;
        reflection_depth.imageView = images.water_bg_depth.view;
        reflection_depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        reflection_depth.resolveMode = VK_RESOLVE_MODE_NONE;
        reflection_depth.resolveImageView = VK_NULL_HANDLE;
        auto reflection_pass = ri;
        reflection_pass.renderArea = {{0, 0}, {rw, rh}};
        reflection_pass.pColorAttachments = reflection_colors.data();
        reflection_pass.pDepthAttachment = &reflection_depth;
        vkCmdBeginRendering(recording_cmd(), &reflection_pass);
        VkViewport vp_refl{0.0f, 0.0f, static_cast<float>(rw), static_cast<float>(rh), 0.0f, 1.0f};
        vkCmdSetViewport(recording_cmd(), 0, 1, &vp_refl);
        interp_state.reset();

        for (auto it = first; it != blend_older_.batches.end(); ++it) {
            const auto &later = *it;
            if (later.v_count == 0 || later.setup.target != blend_older_.shown_addr) continue;
            if (later.setup.through && !later.setup.self_sampled) break;
            if (later.setup.through || later.setup.self_sampled) continue;
            const auto R = [&](std::uint32_t reg) { return key_reg(later.setup.key, reg); };
            if ((R(kClearMode) & 1u) || !(R(kZTestEnable) & 1u) || (R(kZWriteDisable) & 1u)) continue;
            const auto material = static_cast<MaterialClass>(later.setup.material_id);
            if (material == MaterialClass::Water || material == MaterialClass::ShallowWater ||
                material == MaterialClass::CutoutPuddle ||
                material == MaterialClass::WaterSparkle || material == MaterialClass::HazeIgnore ||
                material == MaterialClass::WeatherSheet || material == MaterialClass::Fire) continue;
            draw_recorded_batch(later, false, false, false, 0, true);
        }
        vkCmdEndRendering(recording_cmd());
        transition_resource(images.water_bg_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        transition_resource(images.water_bg_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };

    const auto finish_scene_lighting = [&] {
        ScopedTimer timer(time_draw_cpu, draw_cpu.lighting_ns);
        mark_pass(kGpuPostBegin);
        const vk::LightingGpuTiming timing{
            time_passes && native_lighting_timing_ ? native_gpu_queries_ : VK_NULL_HANDLE, kGpuTimestampCount};
        apply_post_3d(interp_rt_, interp_light_in, taa_prev_from_curr, taa_valid_reproj, false,
                      taa_jitter_uv, pass_hdr, interp_vlights.data(), interp_vl_count,
                      have_interp_view ? &interp_view : nullptr, /*force_skip_aa=*/use_fsr, timing);
        mark_pass(kGpuPostEnd);
    };
    bool timed_water = false;
    const auto loop_begin = cpu_time();
    for (auto it = blend_older_.batches.begin(); it != blend_older_.batches.end(); ++it) {
        const auto &rb = *it;
        if (rb.v_count == 0 || rb.setup.target != blend_older_.shown_addr) continue;
        const auto R = [&](std::uint32_t reg) { return key_reg(rb.setup.key, reg); };
        const bool clear = (R(kClearMode) & 1u) != 0;

        const auto mat_cls = static_cast<MaterialClass>(rb.setup.material_id);
        const bool is_untex_rain_streak = !clear && active_lighting().active_weather_is_rain() &&
                                          !(R(kTextureMapEnable) & 1u) && (R(kAlphaBlendEnable) & 1u) &&
                                          (((R(kBlendMode) >> 8u) & 0xFu) == 0u) &&
                                          (R(kZWriteDisable) & 1u) && rb.setup.through && rb.v_count >= 24u;
        if (!clear && (mat_cls == MaterialClass::WeatherSheet || is_untex_rain_streak) &&
            want_vk_effect(LiveSettings::kVkEffectWeather)) {
            continue;
        }
        if (!clear && !rb.setup.through && mat_cls == MaterialClass::Fire && rb.setup.is_additive_vfx &&
            want_vk_effect(LiveSettings::kVkEffectPbrMaterials)) {
            continue;
        }
        const std::uint32_t bm_raw = R(kBlendMode);
        const bool is_add_blend = is_water_overlay_blend(R(kAlphaBlendEnable), bm_raw, R(kBlendFixedB));
        const bool is_water_surf = !clear && !rb.setup.through &&
                                   (mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater ||
                                    mat_cls == MaterialClass::CutoutPuddle);
        const bool is_water_sparkle = !clear && !rb.setup.through &&
                                      mat_cls == MaterialClass::WaterSparkle && is_add_blend;

        // Snapshot opaque 3D depth once before depth-tested non-depth-writing camera-facing billboards (Soft Particles!).
        const bool is_soft_particle = !clear && !rb.setup.through && !is_water_surf && !is_water_sparkle &&
                                      rb.setup.soft_billboard &&
                                      want_vk_effect(LiveSettings::kVkEffectSoftParticles);
        if (is_soft_particle && !interp_depth_snapped) {
            ScopedTimer timer(time_draw_cpu, draw_cpu.soft_depth_ns);
            vkCmdEndRendering(recording_cmd());
            mark_pass(kGpuSoftDepthBegin);
            snapshot_soft_depth(interp_rt_);
            mark_pass(kGpuSoftDepthEnd);
            interp_depth_snapped = true;
            color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color_atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            sync_rendering_attachments(recording_cmd());
            vkCmdBeginRendering(recording_cmd(), &ri);
            vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
            vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
            interp_state.reset();
            last_vb = VK_NULL_HANDLE;
        }

        VkDeviceAddress water_params_addr = 0u;
        if (is_water_surf && want_modern_water && !interp_lit) {
            ScopedTimer timer(time_draw_cpu, draw_cpu.water_ns);
            if (!interp_water_snapped) {
                vkCmdEndRendering(recording_cmd());
                if (!timed_water) mark_pass(kGpuWaterBegin);
                interp_water_snapped = snapshot_water_bg(interp_rt_, pass_hdr);
                if (interp_water_snapped) replay_reflection_scene(it + 1);
                if (!timed_water) mark_pass(kGpuWaterEnd);
                timed_water = true;
                color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                color_atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                sync_rendering_attachments(recording_cmd());
                vkCmdBeginRendering(recording_cmd(), &ri);
                vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
                vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
                interp_state.reset();
                last_vb = VK_NULL_HANDLE;
            }
            if (interp_water_snapped) {
                if (interp_water_params_addr == 0u) {
                    auto wslice = f.params.allocate(sizeof(vk::WaterFrameParams), 16);
                    if (wslice.ptr) {
                        vk::WaterFrameParams wp{};
                        const float vp_w = use_fsr
                            ? static_cast<float>(fsr_render_w)
                            : static_cast<float>(std::min(480u, blend_older_.width) * static_cast<std::uint32_t>(scale_));
                        const float vp_h = use_fsr
                            ? static_cast<float>(fsr_render_h)
                            : static_cast<float>(std::min(272u, blend_older_.height) * static_cast<std::uint32_t>(scale_));
                        const float elapsed_sec = active_visual_time_sec_;
                        active_lighting().fill_water_frame_params(wp, interp_light_in,
                                                          have_interp_view ? interp_view.data() : nullptr,
                                                          vp_w, vp_h, elapsed_sec,
                                                          images.water_bg_color.bindless_slot, images.water_bg_depth.bindless_slot);
                        std::memcpy(wslice.ptr, &wp, sizeof(wp));
                        interp_water_params_addr = wslice.address;
                    }
                }
                water_params_addr = interp_water_params_addr;
            }
        }

        // Run enhanced lighting & AA strictly after 3D draws and before 2D HUD draws on 120/180 Hz subframes too!
        if (!clear) {
            if (!rb.setup.through) {
                interp_saw_3d = true;
            } else if (interp_saw_3d && !interp_lit && !rb.setup.self_sampled) {
                const bool need_boundary = pass_msaa || pass_hdr || use_fsr ||
                                           (active_lighting().ready() &&
                                            (live_->enhanced_lighting.load(std::memory_order_relaxed) ||
                                             aa == LiveSettings::kAaFxaa || aa == LiveSettings::kAaTaa));
                if (need_boundary) {
                    vkCmdEndRendering(recording_cmd());
                    finish_scene_lighting();
                    interp_lit = true;
                    if (phase <= 0.0f) {
                        capture_clean_3d_snapshot(interp_rt_);
                    }
                    // Switch to 1x single-sample RGBA8 attachments for crisp 2D HUD draws!
                    pass_msaa = false;
                    pass_hdr = false;
                    ri.colorAttachmentCount = 1u;
                    color_atts[0].resolveMode = VK_RESOLVE_MODE_NONE;
                    color_atts[0].resolveImageView = VK_NULL_HANDLE;
                    depth_att.resolveMode = VK_RESOLVE_MODE_NONE;
                    depth_att.resolveImageView = VK_NULL_HANDLE;
                    if (use_fsr && run_fsr_upscale_pass(interp_rt_, fsr_render_w, fsr_render_h, disp_w, disp_h,
                                                        scene_phase, fsr_jx, fsr_jy, fsr_need_reset_)) {
                        interp_upscaled = true;
                        fsr_need_reset_ = false;
                        fsr_prev_phase_ = scene_phase;
                        active_jitter_ndc_[0] = 0.0f;
                        active_jitter_ndc_[1] = 0.0f;
                        active_lod_bias_ = 0.0f;
                        transition_resource(fsr_out_color_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                        transition_resource(fsr_out_depth_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                        color_atts[0].imageView = fsr_out_color_.view;
                        color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                        color_atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                        depth_att.imageView = fsr_out_depth_.view;
                        depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        depth_att.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                        ri.renderArea = {{0, 0}, {disp_w, disp_h}};
                        vp_full = {0.0f, 0.0f,
                                   static_cast<float>(disp_w) * static_cast<float>(blend_older_.width) / 480.0f,
                                   static_cast<float>(disp_h) * static_cast<float>(blend_older_.height) / 272.0f,
                                   0.0f, 1.0f};
                    } else {
                        color_atts[0].imageView = interp_rt_.color.view;
                        depth_att.imageView = interp_rt_.depth.view;
                        transition_resource(interp_rt_.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                        transition_resource(interp_rt_.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                        color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                        color_atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                        depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                        depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    }
                    sync_rendering_attachments(recording_cmd());
                    vkCmdBeginRendering(recording_cmd(), &ri);
                    vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
                    vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
                    interp_state.reset();
                    last_vb = VK_NULL_HANDLE;
                }
            }
        }

        draw_recorded_batch(rb, clear, is_soft_particle, pass_msaa, water_params_addr, false);
    }

    vkCmdEndRendering(recording_cmd());
    mark_pass(kGpuSceneEnd);
    const auto loop_end = cpu_time();
    const auto lighting_in_loop_ns = draw_cpu.lighting_ns;
    active_jitter_ndc_[0] = 0.0f;
    active_jitter_ndc_[1] = 0.0f;
    active_lod_bias_ = 0.0f;
    if (interp_saw_3d && !interp_lit) {
        finish_scene_lighting();
        if (use_fsr && run_fsr_upscale_pass(interp_rt_, fsr_render_w, fsr_render_h, disp_w, disp_h,
                                            scene_phase, fsr_jx, fsr_jy, fsr_need_reset_)) {
            interp_upscaled = true;
            fsr_need_reset_ = false;
            fsr_prev_phase_ = scene_phase;
        }
    }
    if (time_gpu)
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, native_gpu_queries_, kGpuFrameEnd);
    last_interp_scene_ = blend_older_.scene;
    if (pace_trace_ && !camera_delta) ++pace_interp_rendered_;
    const PresentSource source{camera_delta ? SampleKind::NativeCamera : SampleKind::Interpolated,
                               blend_older_.scene, camera_delta ? 0u : blend_newer_.scene};
    const auto present_scene = [&](std::uint32_t slot, float uv_x, float uv_y) {
        const auto seq = submit_sequence_;
        const bool presented = show_to_swapchain(slot, uv_x, uv_y, true, source, non_blocking, phase);
        if (checked_reuse != 0 && submit_sequence_ != seq) {
            std::fprintf(stderr, "[vk][native-skin-reuse-check] seq=%llu scene=%llu checked=%u mismatches=%u\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene), checked_reuse, mismatched_reuse);
        }
        if (time_draw_cpu && submit_sequence_ != seq) {
            using Us = std::chrono::duration<double, std::micro>;
            std::fprintf(stderr,
                         "[vk][native-placement-cpu] seq=%llu scene=%llu total_us=%.2f transform_us=%.2f "
                         "skin_setup_us=%.2f skin_eval_us=%.2f skin_upload_us=%.2f vertices=%u upload_bytes=%zu "
                         "draws=%zu prepared=%d\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene),
                         Us(placement_elapsed).count(),
                         (Us(placement_elapsed) - Us(std::chrono::nanoseconds(skin_ns + skin_upload_ns))).count(),
                         (skin_ns - skin_eval_ns) / 1000.0, skin_eval_ns / 1000.0, skin_upload_ns / 1000.0,
                         skin_vertices, skin_vertices * sizeof(vk::SampledSkinVertex), ndraws, placement_ahead);
            std::fprintf(stderr,
                         "[vk][native-draw-cpu] seq=%llu scene=%llu setup_us=%.2f loop_us=%.2f "
                         "state_us=%.2f emit_us=%.2f water_us=%.2f reflection_us=%.2f soft_depth_us=%.2f "
                         "lighting_in_loop_us=%.2f lighting_tail_us=%.2f draws=%u through_draws=%u reflection_draws=%u\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene),
                         Us(loop_begin - setup_begin).count(), Us(loop_end - loop_begin).count(),
                         draw_cpu.state_ns / 1000.0, draw_cpu.emit_ns / 1000.0,
                         draw_cpu.water_ns / 1000.0, draw_cpu.reflection_ns / 1000.0, draw_cpu.soft_depth_ns / 1000.0,
                         lighting_in_loop_ns / 1000.0, (draw_cpu.lighting_ns - lighting_in_loop_ns) / 1000.0,
                         draw_cpu.draws, draw_cpu.through_draws, draw_cpu.reflection_draws);
        }
        return presented;
    };
    if (interp_upscaled) {
        transition_resource(fsr_out_color_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        maybe_save_vk_snapshot(fsr_out_color_, disp_w, disp_h);
        return present_scene(fsr_out_color_.bindless_slot, 1.0f, 1.0f);
    }
    transition_resource(interp_rt_.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    const float uv_x = std::min(1.0f, 480.0f / static_cast<float>(blend_older_.width));
    const float uv_y = std::min(1.0f, 272.0f / static_cast<float>(blend_older_.height));
    if (!preserving_guest_recording_) {
        maybe_save_vk_snapshot(interp_rt_.color,
                               std::min(480u, blend_older_.width) * static_cast<std::uint32_t>(scale_),
                               std::min(272u, blend_older_.height) * static_cast<std::uint32_t>(scale_));
    }
    return present_scene(interp_rt_.color.bindless_slot, uv_x, uv_y);
}

void VkBackend::present(std::uint32_t address, std::uint32_t stride, std::uint32_t pixel_format,
                        std::uint64_t guest_flip) {
    begin_list_recording();
    if (native_lock_trace_ && native_render_worker_.joinable()) ge_lock_is_flip_ = true;
    struct ReleaseRecording {
        VkBackend &backend;
        ~ReleaseRecording() { backend.end_list_recording(); }
    } release{*this};
    present_ready_image(std::chrono::steady_clock::now());
    if (graphics_failed_) return;
    pending_present_.reset();
    draw_batch();
    const bool is_vram_addr = (address & 0x0F000000u) == 0x04000000u;
    const std::uint32_t off = (address & 0x1FFFFFFFu) & 0x001FFFFFu;
    const bool deferred_flip = deferred_display_ && is_vram_addr && deferred_display_->target == off;
    const bool native_deferred_flip = deferred_flip && deferred_display_->native_trial;
    if (deferred_flip) {
        auto &display = *deferred_display_;
        display.light = cur_light_in_;
        display.lights = cur_vfx_lights_;
        display.view = cur_view_mat_;
        display.has_view = has_cur_view_mat_;
        display.visual_time = active_visual_time_sec_;
        if (display.native_trial) {
            // Complete fallback replay may happen after a newer GE scene is recorded.
            display.shadow_verts = cur_shadow_verts_;
            display.shadow_batches = cur_shadow_batches_;
            display.rt_static_verts = cur_rt_static_verts_;
            display.rt_static_batches = cur_rt_static_batches_;
            display.rt_dyn_verts = cur_rt_dyn_verts_;
        }
        if (display.replaces_target) {
            std::erase_if(ready_displays_, [off](const DeferredDisplay &previous) { return previous.target == off; });
        }
        if (pace_trace_) {
            std::fprintf(stderr, "[vk][deferred-display] complete frame=%llu target=%06x batches=%zu\n",
                         static_cast<unsigned long long>(display.frame), off, display.batches.size());
        }
        ready_displays_.push_back(std::move(display));
        deferred_display_.reset();
    } else {
        drain_deferred_displays();
    }
    have_state_ = false;
    last_state_gen_ = 0;
    ++frame_number_;
    if (pace_trace_) {
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[vk][scene] scene=%llu guest_flip=%llu host_us=%lld\n",
                     static_cast<unsigned long long>(frame_number_), static_cast<unsigned long long>(guest_flip),
                     static_cast<long long>(host_us));
    }
    active_visual_time_sec_ = static_cast<float>(frame_number_) / 30.0f;
    active_render_seq_ = pacer_.render_seq_id();

    // Publish quest HUD detection for Better Sharpness, Gathering Assistance, and Hunting Horn Songs.
    live_->quest_hud.store(quest_hud_this_flip_, std::memory_order_relaxed);
    quest_hud_this_flip_ = false;
    hud_layer_ = gpu::DrawInfo::kNoLayer;
    const float wide = live_->wide_aspect.load(std::memory_order_relaxed);
    frame_stretch_ = wide > 0.0f ? (wide / (480.0f / 272.0f)) : 1.0f;

    if (is_vram_addr && off != shown_addrs_[0]) {
        shown_addrs_[1] = shown_addrs_[0];
        shown_addrs_[0] = off;
    }
    auto it = is_vram_addr ? targets_.find(off) : targets_.end();
    bool have_gpu_frame = (it != targets_.end() && it->second.color.image != VK_NULL_HANDLE && it->second.last_draw + 4 >= frame_number_);
    const bool main_rt_was_skipped = pacer_.decoupled() && interp_can_blend_ && !main_display_replayed_;
    const bool defer_shown_copy = have_gpu_frame && main_rt_was_skipped && interp_rt_.color.bindless_slot != 0u &&
                                  !recording_frame().recording && !gpu_frame_slot_ready();
    if (deferred_flip) {
        copy_shown_to_vram(nullptr);
    } else if (have_gpu_frame) {
        RenderTarget &rt = it->second;
        if (frame_had_3d_ && !lit_3d_this_frame_ && !main_rt_was_skipped) {
            const bool had_hdr = main_hdr_started_;
            end_render_pass();
            std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> vlights{};
            const std::uint32_t vl_count = has_cur_view_mat_
                                               ? build_view_lights(cur_view_mat_, cur_vfx_lights_, vlights)
                                               : 0u;
            apply_post_3d(rt, cur_light_in_, nullptr, false, false, main_taa_jitter_uv_, had_hdr,
                          vlights.data(), vl_count);
            lit_3d_this_frame_ = true;
        }
        if (defer_shown_copy) {
            // This scene is rendered from the GPU interpolation buffers. Harvest completed copies,
            // but leave the next periodic VRAM copy for a flip with a free command slot.
            copy_shown_to_vram(nullptr);
        } else {
            if (frame_had_3d_ && !captured_clean_3d_) capture_clean_3d_snapshot(rt);
            end_render_pass();
            copy_shown_to_vram(&rt);
            if (rt.color.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
                ensure_recording();
                transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            }
        }
        if (rt.color.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            last_shown_slot_ = rt.color.bindless_slot;
            last_shown_scene_ = rt.content_scene;
            last_shown_uv_[0] = std::min(1.0f, 480.0f / static_cast<float>(rt.width));
            last_shown_uv_[1] = std::min(1.0f, 272.0f / static_cast<float>(rt.height));
            last_shown_linear_ = true;
        }
    } else {
        copy_shown_to_vram(nullptr);
        // CPU-drawn screen (boot logos, PSMF intro videos in VRAM 0x04xxxxxx OR main RAM 0x08xxxxxx).
        const std::uint32_t bpp = pixel_format == 3u ? 4u : 2u;
        const std::uint32_t min_stride =
            ((address & 0x0F000000u) == 0x04000000u || (address & 0x0F000000u) == 0x08000000u) ? 480u : 512u;
        const std::uint32_t s = std::max(stride, min_stride);
        const std::size_t needed = static_cast<std::size_t>(s) * 271u * bpp + 480u * bpp;
        decode_buf_.assign(480u * 272u, 0xFF000000u);
        if (memory_.contains(address, needed)) {
            const std::uint8_t *base = memory_.raw_pointer(address, needed);
            if (base) {
                for (std::uint32_t y = 0; y < 272u; ++y) {
                    const std::uint8_t *row = base + static_cast<std::size_t>(y) * s * bpp;
                    for (std::uint32_t x = 0; x < 480u; ++x) {
                        decode_buf_[y * 480u + x] = framebuffer_pixel(row + x * bpp, pixel_format);
                    }
                }
            }
        }
        if (upload_texture_2d(cpu_display_tex_, 480u, 272u, decode_buf_.data())) {
            last_shown_slot_ = cpu_display_tex_.bindless_slot;
            last_shown_scene_ = frame_number_;
            last_shown_uv_[0] = 1.0f;
            last_shown_uv_[1] = 1.0f;
            last_shown_linear_ = true;
        }
    }

    const auto now = std::chrono::steady_clock::now();
    if (flip_time_.time_since_epoch().count() != 0) {
        const auto dt = now - flip_time_;
        if (dt >= std::chrono::milliseconds(16) && dt <= std::chrono::milliseconds(60)) {
            // EMA-smoothed flip period eliminates OS wakeup jitter from subframe cadence.
            const auto prev_us = std::chrono::duration_cast<std::chrono::microseconds>(flip_period_).count();
            const auto dt_us = std::chrono::duration_cast<std::chrono::microseconds>(dt).count();
            const auto ema_us = (prev_us * 85 + dt_us * 15) / 100;
            flip_period_ = std::chrono::microseconds(std::clamp<long long>(ema_us, 16000, 50000));
        }
    }
    flip_time_ = now;
    const PresentSource shown_source{
        last_shown_scene_ == frame_number_ ? SampleKind::Guest : SampleKind::Repeat, last_shown_scene_};

    if (captures_scene()) {
        cur_snap_.scene = frame_number_;
        cur_snap_.shown_addr = off;
        std::swap(cur_snap_.shadow_verts, cur_shadow_verts_);
        std::swap(cur_snap_.shadow_batches, cur_shadow_batches_);
        std::swap(cur_snap_.rt_static_verts, cur_rt_static_verts_);
        std::swap(cur_snap_.rt_static_batches, cur_rt_static_batches_);
        std::swap(cur_snap_.rt_dyn_verts, cur_rt_dyn_verts_);
        cur_snap_.view_mat = cur_view_mat_;
        cur_snap_.has_view_mat = has_cur_view_mat_;
        cur_snap_.light_in = cur_light_in_;
        cur_snap_.vfx_lights = cur_vfx_lights_;
        cur_shadow_verts_.clear();
        cur_shadow_batches_.clear();
        cur_rt_static_verts_.clear();
        cur_rt_static_batches_.clear();
        cur_rt_dyn_verts_.clear();
        cur_shadow_batch_start_ = 0u;
        cur_rt_static_batch_start_ = 0u;
        if (it != targets_.end()) {
            cur_snap_.width = it->second.width;
            cur_snap_.height = it->second.height;
        }
        interpolation::mark_eligible(cur_snap_.summaries, off);
    }
    const bool vote_before_native = native_lighting_ && native_camera_capture_ && !pacer_.decoupled();
    if (vote_before_native) lighting_.end_frame_zone_vote();
    if (pacer_.decoupled()) {
        discard_native_scene();
        const bool was_blending = interp_can_blend_ && last_cam_motion_.valid;
        prev_cam_motion_ = last_cam_motion_;
        has_prev_cam_ = was_blending;
        interp_can_blend_ = false;
        if (have_newer_snap_) {
            // Rotate snapshots in-place via swap + clear to retain multi-MB vector capacities (zero heap churn).
            std::swap(blend_older_, blend_newer_);
            std::swap(blend_newer_, cur_snap_);
            cur_snap_.clear();
            cur_raw_batch_start_ = 0;

            raw_old_slot_ = raw_new_slot_;
            raw_new_slot_ = -1;
            if (!blend_newer_.raw_verts.empty()) {
                ScopedTimer up_scope(prof_.enabled, prof_.up_raw_ns);
                const int slot = pick_ready_raw_slot(raw_old_slot_, -1);
                if (slot >= 0 && upload_snap_raw(raw_ring_[slot], blend_newer_.raw_verts, true)) {
                    raw_new_slot_ = slot;
                    raw_next_slot_ = (slot + 1) % 3;
                }
            }

            if (have_gpu_frame && !blend_older_.unblendable && !blend_newer_.unblendable &&
                !blend_older_.raw_verts.empty() && interpolator_.ready()) {
                interpolation::CutThresholds thr{};
                const auto mt0 = prof_.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
                last_matching_ = interpolator_.matcher().match(blend_older_.summaries, blend_newer_.summaries, thr);
                if (prof_.enabled) {
                    prof_.match_ns += static_cast<std::uint64_t>(
                        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - mt0).count());
                }
                if (last_matching_.cut == nullptr) {
                    last_cam_motion_ = last_matching_.camera_found ? interpolation::rigid_motion(last_matching_.camera)
                                                                   : interpolation::RigidMotion{};
                    bool ok_old = (raw_old_slot_ >= 0 && raw_ring_[raw_old_slot_].buf != VK_NULL_HANDLE);
                    if (!ok_old) {
                        ScopedTimer up_scope(prof_.enabled, prof_.up_raw_ns);
                        const int slot = pick_ready_raw_slot(raw_new_slot_, -1);
                        if (slot >= 0 && upload_snap_raw(raw_ring_[slot], blend_older_.raw_verts, true)) {
                            raw_old_slot_ = slot;
                            raw_next_slot_ = (slot + 1) % 3;
                            ok_old = true;
                        }
                    }
                    if (prof_.enabled) {
                        prof_.raw_verts += blend_older_.raw_verts.size();
                        prof_.flat_verts += blend_older_.flat_verts.size();
                    }
                    interp_can_blend_ = ok_old;
                    if (interp_can_blend_) {
                        prepare_interp_draws(blend_older_);
                    }
                } else {
                    interpolator_.matcher().forget_motion();
                    has_prev_cam_ = false;
                    fsr_need_reset_ = true;
                    lighting_.reset_taa_history();
                    taa_have_prev_ = false;
                }
            } else {
                interpolator_.matcher().forget_motion();
                has_prev_cam_ = false;
                lighting_.reset_taa_history();
                taa_have_prev_ = false;
            }
        } else {
            std::swap(blend_newer_, cur_snap_);
            cur_snap_.clear();
            cur_raw_batch_start_ = 0;
            raw_old_slot_ = -1;
            raw_new_slot_ = -1;
            if (!blend_newer_.raw_verts.empty()) {
                const int slot = raw_next_slot_;
                raw_next_slot_ = (raw_next_slot_ + 1) % 3;
                if (upload_snap_raw(raw_ring_[slot], blend_newer_.raw_verts)) {
                    raw_new_slot_ = slot;
                }
            }
            have_newer_snap_ = true;
        }
        if (pacer_.presents_in_tick() >= 2u) ++pace_multi_tick_count_;
        if (pace_trace_ && !interp_can_blend_) ++pace_unblendable_;
        pacer_.on_sim_tick(now, interp_can_blend_);
        ++pace_sim_ticks_;

        // Monotonic forward motion: present t = 0.0 now if GPU/swapchain are ready (non-blocking so a
        // GPU/swapchain stall NEVER slows the 30 Hz gameplay thread!), then tick() synthesizes continuous
        // alpha in (0.0, 1.0] at the target FPS or uncapped host rate.
        const bool stall_active = test_render_stall_ms_ > 0 && last_present_wall_.time_since_epoch().count() != 0 &&
                                  (now - last_present_wall_) < std::chrono::milliseconds(test_render_stall_ms_);
        if (deferred_flip) {
            ++pace_stall_skips_;
        } else if (interp_can_blend_) {
            render_scene_sample(0.0f, true);
        } else if (stall_active) {
            ++pace_stall_skips_;
        } else if (have_gpu_frame && main_rt_was_skipped && interp_rt_.color.bindless_slot != 0u) {
            // main_rt was skipped during draw_batch() while decoupled pacing was active, so its pixels are stale
            // from before the last cut (e.g. quest HUD before QUEST CLEAR/RETIRE). Hold the latest fresh
            // interp_rt_ for this 1 transition frame; the next frame renders main_rt cleanly.
            const float iuv_x = std::min(1.0f, 480.0f / static_cast<float>(std::max(interp_rt_.width, 1u)));
            const float iuv_y = std::min(1.0f, 272.0f / static_cast<float>(std::max(interp_rt_.height, 1u)));
            present_ordinary(interp_rt_.color.bindless_slot, iuv_x, iuv_y, true,
                             {SampleKind::Repeat, last_interp_scene_});
        } else {
            // If lighting on main_rt was skipped assuming frame-gen would present interp_rt_,
            // run it now before falling back to main_rt on a camera cut (prevents 1-frame unlit flash).
            if (have_gpu_frame && frame_had_3d_ && !lit_3d_this_frame_ && it != targets_.end()) {
                const bool had_hdr = main_hdr_started_;
                end_render_pass();
                std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> vlights{};
                const std::uint32_t vl_count = has_cur_view_mat_
                                                   ? build_view_lights(cur_view_mat_, cur_vfx_lights_, vlights)
                                                   : 0u;
                apply_post_3d(it->second, cur_light_in_, nullptr, false, true, main_taa_jitter_uv_, had_hdr,
                              vlights.data(), vl_count);
                transition_resource(it->second.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                lit_3d_this_frame_ = true;
            }
            if (it != targets_.end()) {
                maybe_save_vk_snapshot(it->second.color,
                                       std::min(480u, it->second.width) * static_cast<std::uint32_t>(scale_),
                                       std::min(272u, it->second.height) * static_cast<std::uint32_t>(scale_));
            }
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_, shown_source);
        }
        interp_active_ = true;
    } else {
        pacer_.on_sim_tick(now, false);
        ++pace_sim_ticks_;
        if (native_camera_capture_ && (!deferred_flip || native_deferred_flip) && have_gpu_frame && frame_had_3d_) {
            publish_native_scene(guest_flip, now);
        } else {
            discard_native_scene();
        }
        if (native_deferred_flip && pace_trace_)
            std::fprintf(stderr, "[vk][native-guest-post] event=flip frame=%llu admitted=%d\n",
                         static_cast<unsigned long long>(frame_number_ - 1u), holds_guest_fallback());
        if (native_camera_capture_) {
            cur_snap_.clear();
            cur_raw_batch_start_ = 0;
        }
        const bool stall_active = test_render_stall_ms_ > 0 && last_present_wall_.time_since_epoch().count() != 0 &&
                                  (now - last_present_wall_) < std::chrono::milliseconds(test_render_stall_ms_);
        if (deferred_flip || stall_active) {
            ++pace_stall_skips_;
        } else if (native_scene_pending_) {
            // The consumer activates the scene on its next render opportunity.
        } else {
            if (it != targets_.end()) {
                maybe_save_vk_snapshot(it->second.color,
                                       std::min(480u, it->second.width) * static_cast<std::uint32_t>(scale_),
                                       std::min(272u, it->second.height) * static_cast<std::uint32_t>(scale_));
            }
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_, shown_source);
        }
    }

    submit_recorded_without_present();
    last_menu_draw_ = now;
    if (frame_had_3d_) {
        last_light_in_ = cur_light_in_;
    } else {
        // Loading screen / area transition (e.g. Swamp Area 5 -> Area 6): reset static ground-mist floor!
        lighting_.reset_froxel_history();
        if (native_lighting_) native_lighting_->reset_display_history();
        native_shadows_.area = 0u;
    }
    cur_vfx_lights_.clear();
    cur_shadow_verts_.clear();
    cur_shadow_batches_.clear();
    cur_rt_static_verts_.clear();
    cur_rt_static_batches_.clear();
    cur_rt_dyn_verts_.clear();
    cur_shadow_batch_start_ = 0u;
    cur_rt_static_batch_start_ = 0u;
    has_cur_view_mat_ = false;
    if (!vote_before_native) lighting_.end_frame_zone_vote();
    {
        static const bool s_wtrace = [] {
            const char *v = std::getenv("MHF_VK_TRACE_WATER");
            return v != nullptr && v[0] == '1';
        }();
        static const bool s_highlight_cave_layer = [] {
            const char *v = std::getenv("MHF_VK_HIGHLIGHT_CAVE_LAYER");
            return v != nullptr && v[0] == '1';
        }();
        wtrace_.enabled = s_wtrace;
        wtrace_.highlight_cave_layer = s_highlight_cave_layer;
        if (s_wtrace || s_highlight_cave_layer) {
            const int z = lighting_.active_zone();
            unsigned area = 0;
            {
                std::lock_guard<std::mutex> lock(live_->semantic_mutex);
                if (live_->scene_camera.valid) area = live_->scene_camera.ground_area;
            }
            if (z != wtrace_.last_zone || area != wtrace_.game_area) {
                wtrace_.last_zone = z;
                wtrace_.game_area = area;
                wtrace_.stable_frames = 0;
                wtrace_.frames_left = 0;
            } else if (z >= 0 || area != 0u) {
                ++wtrace_.stable_frames;
                if (wtrace_.stable_frames == 45 || (area != 0u && wtrace_.stable_frames == 240)) {
                    wtrace_.frames_left = 2; // 2 consecutive frames to observe UV scrolling!
                }
            }
            wtrace_.active_frame = s_wtrace && wtrace_.frames_left > 0;
            if (wtrace_.frames_left > 0) --wtrace_.frames_left;
            wtrace_.batch_idx = 0;
            wtrace_.reset_batch();
        }
    }
    reset_main_raster_state();
    main_display_replayed_ = false;
    cur_light_in_ = vk::LightingFrameInput{};
    frame_tex_cache_.clear();
    if ((frame_number_ % 60u) == 0u) {
        const std::uint64_t margin = pacer_.decoupled() ? 24u : 7u;
        if (pack_streamer_.trim_vram(ctx_, descriptors_, ctx_.graphics_timeline_value + margin, frame_number_,
                                     leased_scene_textures())) {
            pack_cache_.clear();
        }
    }
    apply_live_scale();
    apply_live_fps();
    native_camera_capture_ = native_camera_probe_ && !pacer_.decoupled() &&
                             (native_retain_scene_ || pacer_.fps_limit() == 0);

    if (pace_trace_ && pace_sim_ticks_ >= 30u) {
        const auto pnow = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(pnow - pace_window_start_).count();
        std::fprintf(stderr,
                     "[vk][pace] guestSceneFPS=%.2f queuedFPS=%.2f guestScenes=%llu presents=%llu multiTicks=%llu "
                     "stallSkips=%llu taggedDraws=%llu target=%d frame_gen=%d guest_presents=%u native_presents=%u "
                     "native_camera_presents=%u interp_presents=%u repeats=%u overlays=%u interp_rendered=%u unavailable_pairs=%u "
                     "acquire_retries=%u present_retries=%u raw_bytes=%zu flat_bytes=%zu deferred_bytes=%zu\n",
                     sec > 0.0 ? static_cast<double>(pace_sim_ticks_) / sec : 0.0,
                     sec > 0.0 ? static_cast<double>(pace_presents_) / sec : 0.0,
                     static_cast<unsigned long long>(pace_sim_ticks_),
                     static_cast<unsigned long long>(pace_presents_),
                     static_cast<unsigned long long>(pace_multi_tick_count_),
                     static_cast<unsigned long long>(pace_stall_skips_),
                     static_cast<unsigned long long>(pace_tagged_draws_),
                     pacer_.target_fps(), pacer_.frame_gen(),
                     pace_samples_[static_cast<std::size_t>(SampleKind::Guest)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Native)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::NativeCamera)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Interpolated)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Repeat)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Overlay)], pace_interp_rendered_,
                     pace_unblendable_, pace_acquire_retries_, pace_present_retries_,
                     pace_raw_bytes_, pace_flat_bytes_, pace_deferred_bytes_);
        std::fflush(stderr);
        pace_sim_ticks_ = 0;
        pace_presents_ = 0;
        pace_stall_skips_ = 0;
        pace_multi_tick_count_ = 0;
        pace_tagged_draws_ = 0;
        pace_samples_.fill(0);
        pace_interp_rendered_ = pace_unblendable_ = pace_acquire_retries_ = pace_present_retries_ = 0;
        pace_raw_bytes_ = pace_flat_bytes_ = pace_deferred_bytes_ = 0;
        pace_window_start_ = pnow;
    }

    if (prof_.enabled) {
        ++prof_.frames;
        if (want_vk_effect(LiveSettings::kVkEffectWaterReflections)) ++prof_.water_enabled_frames;
        if (prof_.frames >= 30u) {
            const auto pnow = std::chrono::steady_clock::now();
            const double sec = std::chrono::duration<double>(pnow - prof_.window_start).count();
            const double inv_f = 1.0 / static_cast<double>(prof_.frames);
            const double ms = 1e-6 * inv_f;
            std::fprintf(stderr,
                "[vk][prof] gameFPS=%.1f draws=%.0f batches=%.0f rawV=%.0f flatV=%.0f texHit=%.0f texMiss=%.0f packQ=%.0f | "
                "apply=%.2fms batch=%.2fms drawStart=%.2fms match=%.2fms upRaw=%.2fms interp=%.2fms(%.1fx) light=%.2fms waitGPU=%.2fms acq=%.2fms pres=%.2fms waterFrames=%u/%u waterBatches=%u reflectReplay=%u reflectSkinned=%u\n",
                sec > 0.0 ? static_cast<double>(prof_.frames) / sec : 0.0,
                static_cast<double>(prof_.draws) * inv_f,
                static_cast<double>(prof_.batches) * inv_f,
                static_cast<double>(prof_.raw_verts) * inv_f,
                static_cast<double>(prof_.flat_verts) * inv_f,
                static_cast<double>(prof_.tex_hits) * inv_f,
                static_cast<double>(prof_.tex_misses) * inv_f,
                static_cast<double>(prof_.pack_queries) * inv_f,
                static_cast<double>(prof_.apply_ns) * ms,
                static_cast<double>(prof_.batch_ns) * ms,
                static_cast<double>(prof_.draw_start_ns) * ms,
                static_cast<double>(prof_.match_ns) * ms,
                static_cast<double>(prof_.up_raw_ns) * ms,
                static_cast<double>(prof_.interp_ns) * ms,
                static_cast<double>(prof_.interp_calls) * inv_f,
                static_cast<double>(prof_.light_ns) * ms,
                static_cast<double>(prof_.wait_gpu_ns) * ms,
                static_cast<double>(prof_.acq_ns) * ms,
                static_cast<double>(prof_.pres_ns) * ms,
                prof_.water_enabled_frames, static_cast<unsigned>(prof_.frames), prof_.water_batches,
                prof_.reflection_replay_batches, prof_.reflection_replay_skinned);
            auto report_ring = [&](const char *name, vk::MappedRingBuffer FrameSlice::*member) {
                std::size_t peak = 0;
                std::size_t capacity = 0;
                unsigned failures = 0;
                for (auto &frame : frames_) {
                    auto &ring = frame.*member;
                    peak = std::max(peak, ring.peak);
                    capacity = ring.capacity;
                    failures += ring.failures;
                    ring.peak = ring.offset;
                    ring.failures = 0;
                }
                std::fprintf(stderr, " %s=%zu/%zu failures=%u", name, peak, capacity, failures);
            };
            std::fprintf(stderr, "[vk][rings] droppedVertexBatches=%u repeatedTransformFrames=%u",
                         prof_.dropped_vertex_batches, prof_.repeated_transform_frames);
            report_ring("vertices", &FrameSlice::vertices);
            report_ring("params", &FrameSlice::params);
            report_ring("staging", &FrameSlice::staging);
            std::fputc('\n', stderr);
            std::fflush(stderr);
            prof_ = ProfStats{};
            prof_.enabled = true;
            prof_.window_start = pnow;
        }
    }
}

bool VkBackend::try_yield_vertex_decode() {
    // Let one handoff render the active capture without starving pending preparation.
    if (!native_ge_yield_due_ || !native_retain_scene_ || !native_camera_window_ ||
        (native_scene_pending_ && (native_scene_pending_->used_active_handoff || !ready_displays_.empty())) ||
        !native_worker_has_scene() || graphics_failed_ || swapchain_dirty_ ||
        test_pack_trim_pending_ || test_texture_trim_pending_ ||
        (!batch_.empty() && setup_.self_sampled) || (lighting_.ready() && !native_lighting_)) return false;
    if (native_ge_idle_yield_ && !native_keep_guest_recording_ && frames_[frame_slot_].recording) return false;

    const auto now = std::chrono::steady_clock::now();
    if (now < *native_ge_yield_due_ || now < present_retry_ || now >= native_camera_window_->expires) return false;
    // Throttle host polling while the guest still owns the mutex.
    native_ge_yield_due_ = now + std::chrono::microseconds(500);
    if (!gpu_frame_slot_ready(true)) return false;
    if (native_ge_idle_yield_ && frames_[frame_slot_].recording) {
        if (const char *blocker = guest_recording_blocker()) {
            if (native_keep_guest_recording_ && pace_trace_ && guest_recording_trace_scene_ != frame_number_) {
                guest_recording_trace_scene_ = frame_number_;
                std::fprintf(stderr, "[vk][native-guest-open-blocked] scene=%llu reason=%s\n",
                             static_cast<unsigned long long>(frame_number_), blocker);
            }
            return false;
        }
    }
    const auto [width, height] = window_size();
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(width) != swapchain_.extent.width ||
        static_cast<std::uint32_t>(height) != swapchain_.extent.height) return false;
    if (submitted_image_) {
        if (!submitted_image_->queued_to_worker) return false;
        std::lock_guard lock(present_worker_mutex_);
        if (!present_completion_ || present_completion_->result != VK_SUCCESS) return false;
    }

    native_ge_yield_due_.reset();
    native_ge_handoff_ = true;
    return true;
}

void VkBackend::begin_list_recording() {
    if (!native_render_worker_.joinable()) return;
    const auto started = (pace_trace_ || native_lock_trace_) ? std::chrono::steady_clock::now()
                                                            : std::chrono::steady_clock::time_point{};
    ge_waiting_for_render_.store(true, std::memory_order_relaxed);
    std::unique_lock lock(render_access_mutex_);
    if (native_ge_handoff_ &&
        !native_ge_handoff_done_.wait_for(lock, std::chrono::milliseconds(1), [this] { return !native_ge_handoff_; })) {
        native_ge_handoff_ = false;
        if (native_lock_trace_)
            std::fprintf(stderr, "[vk][native-ge-handoff] scene=%llu pickup_timeout=1\n",
                         static_cast<unsigned long long>(frame_number_));
    }
    ge_waiting_for_render_.store(false, std::memory_order_relaxed);
    lock.release();
    if (native_lock_trace_) {
        ge_lock_requested_ = started;
        ge_lock_acquired_ = std::chrono::steady_clock::now();
        ge_lock_is_flip_ = false;
    }
    if (pace_trace_) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started);
        if (elapsed >= std::chrono::milliseconds(1))
            std::fprintf(stderr, "[vk][native-ge-wait] wait_us=%lld\n", static_cast<long long>(elapsed.count()));
    }
}

void VkBackend::end_list_recording() {
    if (!native_render_worker_.joinable()) return;
    ++display_work_generation_;
    const auto scene = frame_number_;
    const auto requested = ge_lock_requested_;
    const auto acquired = ge_lock_acquired_;
    const auto released = native_lock_trace_ ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
    const char *owner = ge_lock_is_flip_ ? "ge_flip" : "ge_list";
    render_access_mutex_.unlock();
    native_render_wake_.notify_one();
    if (native_lock_trace_ && (released - acquired >= std::chrono::microseconds(100) ||
                               acquired - requested >= std::chrono::microseconds(100))) {
        std::fprintf(stderr, "[vk][native-lock] owner=%s scene=%llu request_us=%lld begin_us=%lld end_us=%lld\n",
                     owner, static_cast<unsigned long long>(scene), render_trace_us(requested),
                     render_trace_us(acquired), render_trace_us(released));
    }
}

bool VkBackend::holds_guest_fallback() const noexcept {
    if (!native_defer_guest_post_ || ready_displays_.empty() ||
        !std::ranges::all_of(ready_displays_, &DeferredDisplay::native_trial)) return false;
    const auto scene = ready_displays_.back().frame + 1u;
    return (native_scene_pending_ && blend_newer_.scene == scene) ||
           (native_camera_window_ && blend_older_.scene == scene);
}

bool VkBackend::native_worker_has_scene() const noexcept {
    return (native_scene_pending_ || native_camera_window_) && !deferred_display_ &&
           (ready_displays_.empty() || holds_guest_fallback()) && !pending_present_;
}

void VkBackend::native_render_worker_main(std::stop_token stop) {
    using Clock = std::chrono::steady_clock;
    struct WaitSpan {
        std::string_view reason;
        Clock::time_point begin, end;
        long long slept_us{};
        unsigned polls{};
        std::uint64_t scene{}, guest_signal{}, native_signal{}, optional_signal{};
    } wait;
    const auto trace_wait = [&] {
        if (wait.polls == 0) return;
        std::fprintf(stderr, "[vk][native-wait] reason=%.*s scene=%llu begin_us=%lld end_us=%lld "
                             "wait_us=%lld polls=%u guest_signal=%llu native_signal=%llu optional_signal=%llu\n",
                     static_cast<int>(wait.reason.size()), wait.reason.data(), static_cast<unsigned long long>(wait.scene),
                     render_trace_us(wait.begin), render_trace_us(wait.end), wait.slept_us, wait.polls,
                     static_cast<unsigned long long>(wait.guest_signal), static_cast<unsigned long long>(wait.native_signal),
                     static_cast<unsigned long long>(wait.optional_signal));
        wait = {};
    };
    std::unique_lock lock(render_access_mutex_);
    auto requested = native_lock_trace_ ? Clock::now() : Clock::time_point{};
    auto acquired = requested;
    while (!stop.stop_requested()) {
        const auto generation = display_work_generation_;
        const auto changed = [this, generation] { return generation != display_work_generation_; };
        // The GE lets one ready native service pass before reclaiming priority.
        const bool handoff = std::exchange(native_ge_handoff_, false);
        if (handoff) native_ge_handoff_done_.notify_one();
        const bool ge_priority = !handoff && ge_waiting_for_render_.load(std::memory_order_relaxed);
        const bool has_scene = native_worker_has_scene();
        if (native_frames_[1].cmd && has_scene && !ge_priority && !handoff && !graphics_failed_ &&
            live_->window_pixels.load(std::memory_order_relaxed) != 0u)
            prepare_native_commands();
        if (native_stage_ahead_ && has_scene && !ge_priority && !handoff && native_scene_pending_ &&
            native_raw_scene_ != blend_newer_.scene && !graphics_failed_ &&
            live_->window_pixels.load(std::memory_order_relaxed) != 0u &&
            (native_raw_staging_.last_gpu_timeline == 0u ||
             ctx_.query_timeline(ctx_.graphics_timeline) >= native_raw_staging_.last_gpu_timeline)) {
            (void)stage_native_vertices(lock);
            if (native_lock_trace_) requested = acquired = Clock::now();
            continue;
        }
        if (native_placement_ahead_ && has_scene && !ge_priority && !handoff && !graphics_failed_)
            prepare_native_placement();
        if (native_shadow_ahead_ && has_scene && !ge_priority && !handoff && !graphics_failed_)
            prepare_native_shadows();
        const char *reason = "scene";
        const auto schedule = has_scene && (!ge_priority || native_ge_decode_yield_)
                                  ? display_wakeup(native_lock_trace_ ? &reason : nullptr) : std::nullopt;
        if (native_ge_decode_yield_)
            native_ge_yield_due_ = native_camera_window_ ? schedule : std::nullopt;
        const auto due = ge_priority ? std::nullopt : schedule;
        if (ge_priority) reason = "ge_priority";
        if (!due || *due > Clock::now()) {
            const bool measure = native_lock_trace_ && has_scene;
            const auto begin = measure ? Clock::now() : Clock::time_point{};
            if (measure && (wait.reason != reason || wait.scene != frame_number_ ||
                            wait.guest_signal != guest_slot_signal() ||
                            wait.native_signal != native_frame_signal() || wait.optional_signal != optional_submission_)) {
                trace_wait();
                wait = {reason, begin, {}, 0, 0, frame_number_, guest_slot_signal(),
                        native_frame_signal(), optional_submission_};
            }
            if (!measure) trace_wait();
            const bool updated = due ? native_render_wake_.wait_until(lock, stop, *due, changed)
                                     : native_render_wake_.wait(lock, stop, changed);
            if (native_lock_trace_) {
                acquired = Clock::now();
                requested = acquired;
                if (measure) {
                    wait.end = acquired;
                    wait.slept_us += render_trace_us(acquired) - render_trace_us(begin);
                    ++wait.polls;
                }
            }
            if (!due || updated) continue;
        }
        if (stop.stop_requested() || (!handoff && ge_waiting_for_render_.load(std::memory_order_relaxed))) continue;
        // A ready raw buffer can be staged while the present worker owns the previous image.
        const bool may_stage = !submitted_image_ ||
                               (may_queue_native_present_early() && submitted_image_->queued_to_worker);
        if (!native_stage_ahead_ && !handoff && native_scene_pending_ && may_stage && gpu_frame_slot_ready(true)) {
            const bool will_stage = native_raw_scene_ != blend_newer_.scene;
            if (!stage_native_vertices(lock) || stop.stop_requested() || !native_worker_has_scene()) continue;
            if (native_lock_trace_ && will_stage) requested = acquired = Clock::now();
        }
        const auto seq = submit_sequence_;
        recording_on_native_worker_ = true;
        service_display(true);
        // Enqueue the present before a GE list can delay the next service pass.
        if (submit_sequence_ != seq && may_queue_native_present_early())
            present_ready_image(Clock::now());
        recording_on_native_worker_ = false;
        const auto scene = frame_number_;
        const auto new_seq = submit_sequence_;
        const auto released = native_lock_trace_ ? Clock::now() : Clock::time_point{};
        lock.unlock();
        if (handoff && native_lock_trace_)
            std::fprintf(stderr, "[vk][native-ge-handoff] scene=%llu seq=%llu submitted=%d pickup_timeout=0\n",
                         static_cast<unsigned long long>(scene), static_cast<unsigned long long>(new_seq),
                         new_seq != seq);
        if (native_lock_trace_ && (new_seq != seq || released - acquired >= std::chrono::microseconds(100) ||
                                   acquired - requested >= std::chrono::microseconds(100))) {
            trace_wait();
            std::fprintf(stderr, "[vk][native-lock] owner=native_service scene=%llu seq=%llu submitted=%d "
                                 "request_us=%lld begin_us=%lld end_us=%lld\n",
                         static_cast<unsigned long long>(scene), static_cast<unsigned long long>(new_seq),
                         new_seq != seq, render_trace_us(requested), render_trace_us(acquired),
                         render_trace_us(released));
        }
        if (native_lock_trace_) requested = Clock::now();
        lock.lock();
        if (native_lock_trace_) acquired = Clock::now();
    }
    native_ge_handoff_ = false;
    native_ge_yield_due_.reset();
    lock.unlock();
    native_ge_handoff_done_.notify_one();
    trace_wait();
}

void VkBackend::prepare_native_commands() {
    auto &frame = native_frames_[native_frame_slot_];
    if (frame.prepared || frame.recording) return;
    const auto previous_signal = native_frame_signal();
    std::uint64_t completed = 0;
    if (previous_signal == 0u ||
        vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &completed) != VK_SUCCESS ||
        completed >= previous_signal || completed < frame.timeline_value) return;

    // Begin an empty buffer in the idle pool. Shared effects and swapchain
    // resources still enter the command stream only after normal admission.
    const auto start = pace_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto result = frame.begin(ctx_);
    if (result != VK_SUCCESS) {
        fail_graphics("native command preparation", result);
        return;
    }
    frame.prepared = true;
    if (pace_trace_) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        std::fprintf(stderr, "[vk][native-command-ahead] slot=%u slot_signal=%llu previous_signal=%llu "
                             "completed=%llu prepare_us=%lld placement_signal=%llu\n",
                     native_frame_slot_, static_cast<unsigned long long>(frame.timeline_value),
                     static_cast<unsigned long long>(previous_signal), static_cast<unsigned long long>(completed),
                     static_cast<long long>(elapsed.count()),
                     static_cast<unsigned long long>(placement_output_until_[native_frame_slot_]));
    }
}

void VkBackend::prepare_native_shadows() {
    auto &frame = native_frames_[native_frame_slot_];
    if (!frame.prepared || frame.recording || frame.shadow_scene || !native_scene_pending_ ||
        !want_vk_effect(LiveSettings::kVkEffectSunShadows)) return;
    const auto &scene = blend_newer_;
    if (scene.shadow_verts.empty() || scene.shadow_batches.empty()) return;
    const auto signal = native_frame_signal();
    if (ctx_.query_timeline(ctx_.graphics_timeline) >= signal) return;

    const auto start = native_admission_trace_ ? std::chrono::steady_clock::now()
                                               : std::chrono::steady_clock::time_point{};
    const auto bytes = scene.shadow_verts.size() * sizeof(vk::ShadowVertex);
    const auto count = std::min<std::size_t>(scene.shadow_batches.size(), 512u);
    const auto vertices = frame.vertices.allocate(bytes, 16);
    const auto params = frame.params.allocate(count * sizeof(vk::ShadowDrawParams), 16);
    if (!vertices.ptr || !params.ptr) {
        frame.vertices.reset();
        frame.params.reset();
        return;
    }
    std::memcpy(vertices.ptr, scene.shadow_verts.data(), bytes);
    const auto result = native_shadows_.sun.prepare_draws(frame.shadow_cmd, descriptors_.set(), scene.shadow_batches,
        frame.vertices.buffer, vertices.offset, params.ptr, params.address, count);
    if (result != VK_SUCCESS) {
        fail_graphics("native shadow preparation", result);
        return;
    }
    frame.shadow_scene = scene.scene;
    frame.shadow_vertices = vertices;
    frame.shadow_params = params;
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-shadow-ahead] scene=%llu signal=%llu prepare_us=%lld batches=%zu bytes=%zu\n",
                     static_cast<unsigned long long>(scene.scene), static_cast<unsigned long long>(signal),
                     render_trace_us(std::chrono::steady_clock::now()) - render_trace_us(start), count, bytes);
}

void VkBackend::prepare_native_placement() {
    auto &frame = native_frames_[native_frame_slot_];
    if (!frame.prepared || frame.recording) return;
    const InterpSnapshot *scene = nullptr;
    const auto *draws = &prepared_draws_;
    if (native_scene_pending_) {
        if (native_raw_ready_ && native_raw_scene_ == blend_newer_.scene) {
            scene = &blend_newer_;
            draws = &pending_native_draws_;
        }
    }
    if (!scene && native_camera_window_) {
        scene = &blend_older_;
    }
    if (!scene || frame.placement_scene == scene->scene || draws->size() != scene->summaries.size()) return;

    // This command buffer is still empty, so a newer scene can replace the cached upload.
    frame.params.reset();
    frame.placement = {};
    frame.placement_scene = scene->scene;
    const auto bytes = scene->summaries.size() * sizeof(vk::DrawTransform);
    if (bytes == 0 || bytes > frame.params.capacity) return;
    const auto start = pace_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    frame.placement = frame.params.allocate(bytes, 16);
    if (!frame.placement.ptr) return;
    auto *transforms = reinterpret_cast<vk::DrawTransform *>(frame.placement.ptr);
    std::size_t active_draws = 0;
    for (std::size_t i = 0; i < scene->summaries.size(); ++i) {
        const auto &pd = (*draws)[i];
        if (!pd.active) continue;
        ++active_draws;
        const auto &draw = scene->summaries[i];
        auto &tr = transforms[i];
        // Camera-eligible draws fill their matrices at the final render timestamp.
        if (!draw.eligible) {
            pack_3x4(draw.view, tr.mv_old);
            pack_3x4(draw.view, tr.mv_new);
        }
        std::copy_n(draw.projection.data(), 16, tr.proj);
        tr.pair_info[0] = pd.old_start;
        tr.pair_info[1] = pd.new_start;
        tr.pair_info[2] = 0u;
        tr.pair_info[3] = pd.max_deform_bits;
        set_placement_viewport(tr, scene->viewports[i]);
    }
    if (pace_trace_) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        std::fprintf(stderr, "[vk][native-placement-ahead] scene=%llu slot=%u draws=%zu bytes=%zu prepare_us=%lld\n",
                     static_cast<unsigned long long>(scene->scene), native_frame_slot_, active_draws, bytes,
                     static_cast<long long>(elapsed.count()));
    }
}

bool VkBackend::stage_native_vertices(std::unique_lock<std::mutex> &lock) {
    const auto scene = blend_newer_.scene;
    if (native_raw_scene_ == scene) return true;
    const auto stage_begin = (native_lock_trace_ || native_admission_trace_) ? std::chrono::steady_clock::now()
                                                                           : std::chrono::steady_clock::time_point{};
    const auto bytes = blend_newer_.raw_verts.size() * sizeof(vk::RawGpuVertex);
    // The active raw slot stays immutable even if the GE replaces the pending scene during the copy.
    auto &dst = (native_retain_scene_ || native_stage_ahead_) ? native_raw_staging_ : native_raw_;
    const bool gpu_busy = native_stage_ahead_ && pace_trace_ && native_raw_.last_gpu_timeline != 0u &&
                          ctx_.query_timeline(ctx_.graphics_timeline) < native_raw_.last_gpu_timeline;
    native_raw_scene_ = scene;
    native_raw_ready_ = false;
    if (!prepare_snap_raw(dst, bytes, true)) return true;

    // Keep the CPU inputs on the worker while the GE may replace the publication.
    // Scene identity and texture leases stay in the shared pending snapshot.
    auto &source = native_stage_inputs_;
    source.scene = scene;
    NativeCameraWindow coverage = native_scene_pending_->window;
    NativePoseEndpoint endpoint(coverage, blend_newer_);
    const bool log_endpoint = pace_trace_ && native_scene_pending_->guest_flip % 30u == 0u;
    const bool log_sample = log_endpoint || (pace_trace_ && native_stage_ahead_);
    const auto swap_inputs = [&] {
        source.raw_verts.swap(blend_newer_.raw_verts);
        source.summaries.swap(blend_newer_.summaries);
        source.draw_raw_start.swap(blend_newer_.draw_raw_start);
        source.draw_raw_count.swap(blend_newer_.draw_raw_count);
        if (native_skin_capture_) {
            source.skin_triangles.swap(blend_newer_.skin_triangles);
            source.skin_sources.swap(blend_newer_.skin_sources);
            source.skin_reuse.swap(blend_newer_.skin_reuse);
            source.actor_shadow_ranges.swap(blend_newer_.actor_shadow_ranges);
        }
    };
    swap_inputs();
    if (native_skin_capture_) {
        source.skin_palette_nodes = blend_newer_.skin_palette_nodes;
        if (log_endpoint) {
            source.skin_palette = blend_newer_.skin_palette;
            source.skin_palette_actor = blend_newer_.skin_palette_actor;
            source.skin_palette_conflict = blend_newer_.skin_palette_conflict;
        }
    }
    const auto stage_release = native_lock_trace_ ? std::chrono::steady_clock::now() : stage_begin;
    lock.unlock();
    if (native_lock_trace_ && stage_release - stage_begin >= std::chrono::microseconds(100)) {
        std::fprintf(stderr, "[vk][native-lock] owner=native_stage scene=%llu begin_us=%lld end_us=%lld\n",
                     static_cast<unsigned long long>(scene), render_trace_us(stage_begin), render_trace_us(stage_release));
    }
    const auto start = pace_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::memcpy(dst.mapped, source.raw_verts.data(), bytes);
    const auto copied = pace_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    prepare_native_draws(source, pending_native_draws_, log_endpoint && native_admission_trace_);
    endpoint.sample();
    const auto prepared = (pace_trace_ || native_lock_trace_ || native_admission_trace_)
                              ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (native_skin_capture_) check_native_actor_coverage(coverage, source, log_endpoint);
    const auto covered = (log_endpoint || native_admission_trace_) && native_skin_capture_
                             ? std::chrono::steady_clock::now() : prepared;
    if (log_endpoint && native_skin_capture_) trace_native_skin_parity(source);
    const auto checked = log_endpoint && native_skin_capture_ ? std::chrono::steady_clock::now() : covered;
    const bool profile_reuse = log_endpoint && (native_draw_cpu_trace_ || native_skin_reuse_);
    if (native_skin_reuse_ || profile_reuse)
        prepare_native_skin_reuse(source, native_skin_reuse_, profile_reuse);
    const auto staged = (profile_reuse || native_skin_reuse_) && (pace_trace_ || native_lock_trace_ || native_admission_trace_)
                            ? std::chrono::steady_clock::now() : checked;
    lock.lock();
    const auto resumed = (native_lock_trace_ || native_admission_trace_) ? std::chrono::steady_clock::now()
                                                                        : std::chrono::steady_clock::time_point{};
    if (native_lock_trace_) {
        if (resumed - staged >= std::chrono::microseconds(100)) {
            std::fprintf(stderr, "[vk][native-lock-wait] owner=native_stage scene=%llu begin_us=%lld end_us=%lld\n",
                         static_cast<unsigned long long>(scene), render_trace_us(staged), render_trace_us(resumed));
        }
    }

    const bool current = native_scene_pending_ && blend_newer_.scene == scene;
    if (current) {
        swap_inputs();
        auto &window = native_scene_pending_->window;
        window.actor_coverage = coverage.actor_coverage;
        window.shadow_coverage = coverage.shadow_coverage;
        endpoint.apply(window, blend_newer_, log_endpoint);
        native_raw_ready_ = true;
    }
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-admission] event=stage scene=%llu host_us=%lld start_us=%lld "
                             "cpu_done_us=%lld lock_us=%lld current=%d ahead=%d\n",
                     static_cast<unsigned long long>(scene), render_trace_us(std::chrono::steady_clock::now()),
                     render_trace_us(stage_begin), render_trace_us(staged), render_trace_us(resumed),
                     current, native_stage_ahead_);
    source.clear();
    if (pace_trace_) pace_raw_bytes_ += bytes;
    if (log_sample || (pace_trace_ && !current)) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(copied - start).count();
        const auto prep_us = std::chrono::duration_cast<std::chrono::microseconds>(prepared - copied).count();
        std::fprintf(stderr, "[vk][native-raw-stage] scene=%llu bytes=%zu unlocked_copy_us=%lld superseded=%d "
                             "ahead=%d gpu_busy=%d raw_capacity=%zu unlocked_prep_us=%lld unlocked_coverage_us=%lld unlocked_parity_us=%lld\n",
                     static_cast<unsigned long long>(scene), bytes, static_cast<long long>(us), !current,
                     native_stage_ahead_, gpu_busy, native_raw_.cap + native_raw_staging_.cap,
                     static_cast<long long>(prep_us),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(covered - prepared).count()),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(checked - covered).count()));
    }
    return current && !ge_waiting_for_render_.load(std::memory_order_relaxed);
}

std::optional<std::chrono::steady_clock::time_point> VkBackend::next_wakeup() const {
    if (!native_render_worker_.joinable()) return display_wakeup();
    std::unique_lock lock(render_access_mutex_, std::try_to_lock);
    if (!lock) return std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
    return native_worker_has_scene() ? std::nullopt : display_wakeup();
}

std::optional<std::chrono::steady_clock::time_point> VkBackend::display_wakeup(const char **wait_reason) const {
    const auto reason = [wait_reason](const char *value) {
        if (wait_reason) *wait_reason = value;
    };
    if (graphics_failed_ || live_->window_pixels.load(std::memory_order_relaxed) == 0u) {
        reason("inactive");
        return std::nullopt;
    }
    const auto now = std::chrono::steady_clock::now();
    if (test_render_stall_ms_ > 0 && last_present_wall_.time_since_epoch().count() != 0) {
        const auto stall_end = last_present_wall_ + std::chrono::milliseconds(test_render_stall_ms_);
        if (now < stall_end) {
            reason("test_stall");
            return stall_end;
        }
    }
    if (submitted_image_) {
        if (submitted_image_->queued_to_worker) {
            reason("present_return");
            std::lock_guard lock(present_worker_mutex_);
            return present_completion_ ? now : now + std::chrono::microseconds(500);
        }
        if (submitted_image_->ready || may_queue_native_present_early()) {
            reason("present_deadline");
            return pacer_.present_deadline(now);
        }
        reason("present_gpu");
        return now + std::chrono::microseconds(500);
    }
    if (deferred_display_) return std::nullopt;
    if (!ready_displays_.empty() && !holds_guest_fallback()) {
        return gpu_frame_slot_ready() ? now : now + std::chrono::microseconds(500);
    }
    if (pending_present_) {
        const auto slot_ready = gpu_frame_slot_ready() ? now : now + std::chrono::microseconds(500);
        return std::max(slot_ready, present_retry_);
    }
    if (now < native_test_deadline_ &&
        (native_scene_pending_ || (native_camera_window_ && now < native_camera_window_->expires))) {
        reason("native_deadline");
        return native_test_deadline_;
    }
    if (native_scene_pending_) {
        const int active_slot = native_camera_window_ ? raw_old_slot_ : -1;
        const bool can_render = native_camera_window_ && now < native_camera_window_->expires &&
                                ready_displays_.empty();
        const bool ready = gpu_frame_slot_ready(true) &&
                           (can_render || native_render_worker_.joinable() ||
                            pick_ready_raw_slot(active_slot, -1) >= 0);
        reason(ready || present_retry_ > now + std::chrono::microseconds(500) ? "present_retry" : "gpu_reuse");
        return std::max(ready ? now : now + std::chrono::microseconds(500), present_retry_);
    }
    if (native_camera_window_) {
        const auto &window = *native_camera_window_;
        if (now < window.expires) {
            const auto slot_ready = gpu_frame_slot_ready(true) ? now : now + std::chrono::microseconds(500);
            reason(slot_ready == now || present_retry_ > slot_ready ? "present_retry" : "gpu_reuse");
            return std::min(window.expires, std::max(slot_ready, present_retry_));
        }
        return now;
    }
    const bool optional_ready = gpu_frame_slot_ready(true);
    if (auto due = pacer_.next_wakeup(now, interp_active_, optional_ready)) {
        return std::max(optional_ready ? *due - render_lead_ : *due, present_retry_);
    }
    if (overlay_visible_ && overlay_continuous_ && last_shown_slot_ != 0) {
        return std::max({last_menu_draw_ + std::chrono::milliseconds(16), present_retry_, pacer_.present_deadline(now)});
    }
    return std::nullopt;
}

void VkBackend::tick() {
    if (native_render_worker_.joinable()) {
        std::unique_lock lock(render_access_mutex_, std::try_to_lock);
        if (lock && !native_worker_has_scene()) service_display();
    } else {
        service_display();
    }
}

void VkBackend::service_display(bool native_only) {
    if (live_->window_pixels.load(std::memory_order_relaxed) == 0u) {
        interp_active_ = false;
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    present_ready_image(now);
    if (graphics_failed_ || submitted_image_) return;
    if (deferred_display_) return;
    if (!ready_displays_.empty() && !holds_guest_fallback()) {
        if (gpu_frame_slot_ready()) present_deferred_display();
        return;
    }
    if (pending_present_) {
        const auto pending = *pending_present_;
        present_ordinary(pending.slot, pending.uv_x, pending.uv_y, pending.linear, pending.source);
        return;
    }
    if (now < native_test_deadline_ &&
        (native_scene_pending_ || (native_camera_window_ && now < native_camera_window_->expires))) return;
    if (native_scene_pending_) {
        if (now >= present_retry_ && gpu_frame_slot_ready(true) && activate_native_scene()) {
            render_native_camera(std::chrono::steady_clock::now());
            return;
        }
        if (!native_camera_window_ || !ready_displays_.empty()) return;
    }
    if (native_camera_window_) {
        if (now < native_camera_window_->expires) {
            render_native_camera(now);
            return;
        }
        const bool needs_fallback = native_camera_window_->last_phase < 0.0f;
        native_camera_window_.reset();
        native_test_deadline_ = {};
        if (!native_scene_pending_ && needs_fallback && ready_displays_.empty() && last_shown_slot_ != 0) {
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                             {SampleKind::Guest, last_shown_scene_});
            return;
        }
    }
    if (native_scene_pending_) return;
    if (native_only) return;
    if (pacer_.should_present(now + render_lead_, interp_active_, gpu_frame_slot_ready(true), false)) {
        const float phase = pacer_.compute_alpha(now + render_lead_);
        if (render_scene_sample(phase, true)) {
            last_menu_draw_ = now;
        }
        return;
    }
    if (overlay_visible_ && overlay_continuous_ && last_shown_slot_ != 0) {
        show_to_swapchain(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                          {SampleKind::Overlay, last_shown_scene_}, true, std::nullopt);
        last_menu_draw_ = now;
    }
}

} // namespace

std::unique_ptr<gpu::Backend> make_vk_backend(SDL_Window *window, int scale, psprecomp::GuestMemory &memory,
                                              bool smooth_textures, OverlayImage *overlay, int target_fps,
                                              LiveSettings *live) {
    auto backend = std::make_unique<VkBackend>(window, scale, memory, smooth_textures, overlay, target_fps, live);
    if (!backend->init()) return nullptr;
    return backend;
}

} // namespace mhf::psp
