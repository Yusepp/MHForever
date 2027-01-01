// Internal declaration of the Vulkan backend, shared by vk_backend.cpp, vk_native.cpp, vk_scene.cpp and vk_present.cpp.
#pragma once

#include "vk_backend.hpp"
#include "base/resolution.hpp"
#include "base/thread_name.hpp"
#include "bone_slerp.hpp"
#include "../dynamic_resolution.hpp"
#include "frustum_cull.hpp"
#include "mhf/psp/trace.hpp"
#include "frame_gen_clock.hpp"
#include "frame_pacer.hpp"
#include "vk_buffers.hpp"
#include "vk_context.hpp"
#include "vk_descriptors.hpp"
#include "vk_interpolate.hpp"
#include "vk_lighting.hpp"
#include "vk_material_audit.hpp"
#include "vk_pipelines.hpp"
#include "vk_raytracing.hpp"
#include "vk_resources.hpp"
#include "vk_shadows.hpp"
#include "vk_swapchain.hpp"
#include "vk_transfer.hpp"
#include "vk_upscaler.hpp"
#include "ge.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <bit>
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
#include <functional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mhf::psp::vkimpl {


using namespace gpu_common;

inline long long render_trace_us(std::chrono::steady_clock::time_point when) {
    return static_cast<long long>(
        std::chrono::duration_cast<std::chrono::microseconds>(when.time_since_epoch()).count());
}

constexpr int kFramesInFlight = 2;
// Guest vs. native ring sizes (measured peaks across Jungle/Swamp: vertices 3.6 MB, params 0.11 MB, staging 8.6 MB;
// native frames draw 3D from device-local interpolated vertices and do not stage PSP textures).
constexpr std::size_t kGuestVertexRingBytes = 8u * 1024u * 1024u;
constexpr std::size_t kGuestParamsRingBytes = 2u * 1024u * 1024u;
constexpr std::size_t kGuestStagingRingBytes = 12u * 1024u * 1024u;
constexpr std::size_t kNativeVertexRingBytes = 4u * 1024u * 1024u;
constexpr std::size_t kNativeParamsRingBytes = 4u * 1024u * 1024u;
constexpr std::size_t kNativeStagingRingBytes = 8u * 1024u * 1024u;
constexpr std::size_t kMaxCachedTextures = 8192u;
constexpr std::size_t kMaxPackCacheEntries = 32768u;
constexpr float kMaxDeformShared = 180.0f;
// Frame generation: frames shown per real frame at most, B included (Auto at real frames up to 6.25 refreshes apart).
constexpr std::size_t kFgBundle = 7u;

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

struct RenderTarget {
    std::uint32_t address = 0;
    std::uint32_t stride = 512;
    std::uint32_t width = 512;
    std::uint32_t height = 272;
    std::uint32_t format = 3;
    std::uint64_t last_draw = 0;
    std::uint64_t content_scene = 0;
    std::uint64_t last_vram_copy = 0;
    vk::Image color;
    vk::Image depth;

    [[nodiscard]] std::uint32_t bytes_per_pixel() const noexcept { return format == 3u ? 4u : 2u; }
};

struct CachedTexture {
    vk::Image image;
    std::uint64_t last_used = 0;
};

struct DrawSetup {
    DrawKey key{};
    std::uint32_t tex_slot = 0;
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
    bool poison_water = false; // material_id is ShallowWater; the water shader shades it as poison
    bool pack_active = false;
    std::uint16_t audit_tint = 0;
    std::uint32_t tex_mean = 0u; // the texture's average colour, RGBA8 with alpha 0 = unknown (RT hit albedo)
    bool is_skinned = false;
    bool is_additive_vfx = false;
    bool soft_billboard = false;
};

enum NativeGpuTimestamp : std::uint32_t {
    kGpuFrameBegin, kGpuFrameEnd, kGpuPlacementBegin, kGpuPlacementEnd,
    kGpuShadowBegin, kGpuSceneBegin, kGpuRasterEnd, kGpuSceneEnd,
    kGpuWaterBegin, kGpuWaterEnd, kGpuSoftDepthBegin, kGpuSoftDepthEnd,
    kGpuPostBegin, kGpuPostEnd, kGpuUpscaleBegin, kGpuUpscaleEnd, kGpuTimestampCount
};
// Then the lighting pass's queries, then those of the async compute queue, which resets its own.
inline constexpr std::uint32_t kGpuAsyncTimestamps = kGpuTimestampCount + vk::LightingGpuTiming::query_count;
enum NativeAsyncTimestamp : std::uint32_t {
    kGpuBvhBegin = kGpuAsyncTimestamps, kGpuBvhEnd, kGpuGiBegin, kGpuGiEnd, kGpuQueryCount
};

// The passes of the [vk][gpu-passes] and [vk][slow-frame] lines, as query pairs. The lighting pass runs inside the
// scene's, and its gather passes overlap each other.
struct GpuPass {
    const char *name;
    std::uint32_t begin, end;
};
constexpr GpuPass lighting_gpu_pass(const char *name, vk::LightingGpuTiming::Pass pass) {
    const vk::LightingGpuTiming timing{VK_NULL_HANDLE, kGpuTimestampCount};
    return {name, timing.index(pass, false), timing.index(pass, true)};
}
inline constexpr std::array kGpuPasses{
    GpuPass{"frame", kGpuFrameBegin, kGpuFrameEnd},
    GpuPass{"placement", kGpuPlacementBegin, kGpuPlacementEnd},
    GpuPass{"sun_map", kGpuShadowBegin, kGpuSceneBegin},
    GpuPass{"scene", kGpuSceneBegin, kGpuRasterEnd},
    GpuPass{"rt_wait", kGpuRasterEnd, kGpuPostBegin}, // lighting waits for the async work
    GpuPass{"async_bvh", kGpuBvhBegin, kGpuBvhEnd},
    GpuPass{"async_gap", kGpuBvhEnd, kGpuGiBegin}, // includes scheduling and any remaining graphics dependency
    GpuPass{"async_gi", kGpuGiBegin, kGpuGiEnd},
    GpuPass{"water", kGpuWaterBegin, kGpuWaterEnd},
    GpuPass{"soft_depth", kGpuSoftDepthBegin, kGpuSoftDepthEnd},
    GpuPass{"post", kGpuPostBegin, kGpuPostEnd},
    lighting_gpu_pass("rt_shadows", vk::LightingGpuTiming::RtShadows),
    lighting_gpu_pass("rt_gi", vk::LightingGpuTiming::RtGi),
    lighting_gpu_pass("froxel", vk::LightingGpuTiming::Froxel),
    lighting_gpu_pass("gather", vk::LightingGpuTiming::Gather),
    lighting_gpu_pass("denoise", vk::LightingGpuTiming::Denoise),
    lighting_gpu_pass("composite", vk::LightingGpuTiming::Composite),
    lighting_gpu_pass("weather", vk::LightingGpuTiming::Weather),
    lighting_gpu_pass("fire", vk::LightingGpuTiming::Fire),
    lighting_gpu_pass("weather_particles", vk::LightingGpuTiming::WeatherParticles),
    lighting_gpu_pass("gathering_cues", vk::LightingGpuTiming::GatheringCues),
    lighting_gpu_pass("combat_vfx", vk::LightingGpuTiming::CombatVfx),
    GpuPass{"upscale", kGpuUpscaleBegin, kGpuUpscaleEnd},
    GpuPass{"hud", kGpuUpscaleEnd, kGpuSceneEnd},
};

// The rest of what a native frame cost since the one before it, for the same lines.
struct NativeFrameWork {
    std::uint32_t gap_us = 0, cpu_us = 0, ge_us = 0, slot_wait_us = 0; // ge: display lists holding the render lock
    std::uint32_t batches = 0, raw_verts = 0, rt_triangles = 0, rt_static_triangles = 0; // static: built this frame
    std::uint32_t textures = 0, texture_bytes = 0, pack_textures = 0, pack_bytes = 0;    // uploaded
    std::uint32_t pipelines = 0, pipeline_us = 0;                                        // compiled
};

struct FrameSlice {
    VkCommandPool pool = VK_NULL_HANDLE;
    VkCommandBuffer cmd = VK_NULL_HANDLE;
    VkCommandBuffer pre_cmd = VK_NULL_HANDLE; // the part of the frame that does not wait for async work
    VkCommandPool async_pool = VK_NULL_HANDLE;
    VkCommandBuffer async_bvh_cmd = VK_NULL_HANDLE; // ray tracing structures: does not wait for the frame before
    VkCommandBuffer async_cmd = VK_NULL_HANDLE;     // probe GI: does
    VkSemaphore image_available = VK_NULL_HANDLE;
    std::uint64_t timeline_value = 0;
    std::uint64_t async_timeline_value = 0;
    std::uint64_t pending_compute_wait = 0;
    vk::MappedRingBuffer vertices;
    vk::MappedRingBuffer params;
    vk::MappedRingBuffer staging;
    vk::Buffer overlay_staging;
    bool overlay_staging_used = false;
    int placement_output = -1;
    bool recording = false;
    bool cross_submit_pending = false;
    bool in_render_pass = false;
    bool pass_hdr = false;
    std::uint32_t target_addr = UINT32_MAX;

    FrameSlice() = default;
    FrameSlice(const FrameSlice &) = delete;
    FrameSlice &operator=(const FrameSlice &) = delete;

    bool init(const vk::Context &ctx, std::size_t vertex_bytes = kGuestVertexRingBytes,
              std::size_t params_bytes = kGuestParamsRingBytes, std::size_t staging_bytes = kGuestStagingRingBytes) {
        auto fail = [&]() {
            destroy(ctx);
            return false;
        };
        const VkCommandPoolCreateInfo pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                               VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, ctx.families.graphics};
        if (vkCreateCommandPool(ctx.device, &pool_info, nullptr, &pool) != VK_SUCCESS) return fail();
        std::array<VkCommandBuffer, 2> cmds{};
        const VkCommandBufferAllocateInfo alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                                pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2u};
        if (vkAllocateCommandBuffers(ctx.device, &alloc, cmds.data()) != VK_SUCCESS) return fail();
        cmd = cmds[0];
        pre_cmd = cmds[1];
        const VkCommandPoolCreateInfo async_pool_info{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                                      VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, ctx.families.compute};
        if (vkCreateCommandPool(ctx.device, &async_pool_info, nullptr, &async_pool) != VK_SUCCESS) return fail();
        const VkCommandBufferAllocateInfo async_alloc{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                                      async_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 2u};
        if (vkAllocateCommandBuffers(ctx.device, &async_alloc, cmds.data()) != VK_SUCCESS) return fail();
        async_bvh_cmd = cmds[0];
        async_cmd = cmds[1];
        const VkSemaphoreCreateInfo semaphore{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
        if (vkCreateSemaphore(ctx.device, &semaphore, nullptr, &image_available) != VK_SUCCESS) return fail();
        if (!vertices.create(ctx, "frame vertex ring", vertex_bytes, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT) ||
            !params.create(ctx, "frame params ring", params_bytes, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT) ||
            !staging.create(ctx, "frame staging ring", staging_bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT))
            return fail();
        return true;
    }

    VkResult begin(const vk::Context &ctx) {
        const auto result = vkResetCommandPool(ctx.device, pool, 0);
        if (result != VK_SUCCESS) return result;
        if (async_pool != VK_NULL_HANDLE) {
            const auto ar = vkResetCommandPool(ctx.device, async_pool, 0);
            if (ar != VK_SUCCESS) return ar;
        }
        vertices.reset();
        params.reset();
        staging.reset();
        overlay_staging_used = false;
        placement_output = -1;
        pending_compute_wait = 0;
        in_render_pass = false;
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
        overlay_staging.destroy_now(ctx);
        if (image_available) vkDestroySemaphore(ctx.device, image_available, nullptr);
        if (async_pool) vkDestroyCommandPool(ctx.device, async_pool, nullptr);
        if (pool) vkDestroyCommandPool(ctx.device, pool, nullptr);
        // The rings stay in place (slices point at them); everything else returns to its initial value.
        pool = VK_NULL_HANDLE;
        cmd = VK_NULL_HANDLE;
        pre_cmd = VK_NULL_HANDLE;
        async_pool = VK_NULL_HANDLE;
        async_bvh_cmd = VK_NULL_HANDLE;
        async_cmd = VK_NULL_HANDLE;
        image_available = VK_NULL_HANDLE;
        timeline_value = 0;
        async_timeline_value = 0;
        pending_compute_wait = 0;
        placement_output = -1;
        recording = false;
        in_render_pass = false;
        pass_hdr = false;
        target_addr = UINT32_MAX;
    }
};

struct DisplayScratch {
    explicit DisplayScratch(const char *label) : name(label) {}
    const char *name; // labels the allocations (MHF_TRACE=memory)
    vk::Image soft_depth_copy, water_bg_color, water_bg_depth, water_replay_mat;
    vk::Image hdr_color, mat_id;
    vk::Image obj_motion; // native FSR pass: eye-space object displacement to the previous frame
    vk::Image water_planar_color, water_planar_depth; // the scene mirrored in the water plane (half res)

    auto images() noexcept {
        return std::array{&soft_depth_copy, &water_bg_color, &water_bg_depth, &water_replay_mat,
                          &hdr_color, &mat_id, &obj_motion, &water_planar_color, &water_planar_depth};
    }
};

class VkBackend final : public gpu::Backend {
public:
    VkBackend(SDL_Window *window, int scale, psprecomp::GuestMemory &memory, bool smooth_textures,
              OverlayImage *overlay, int target_fps, LiveSettings *live)
        : window_(window), scale_(std::clamp(scale, 1, kResolutionTierCount)), memory_(memory), overlay_(overlay),
          target_fps_(target_fps), live_(live ? live : &own_live_) {
        if (!live) own_live_.smooth_textures = smooth_textures;
    }

    ~VkBackend() override { shutdown(); }

    bool init();

    void triangle(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) override;
    bool triangle_unclipped(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) override;
    [[nodiscard]] bool wants_clip_coords(std::uint32_t target, bool through, bool clear) const noexcept override {
        return through || clear || !native_presents_guest_scenes() || !is_shown_target(target);
    }
    [[nodiscard]] bool find_static_draw(std::uint64_t key) noexcept override;
    bool replay_static_draw(const gpu::Ge &ge, const gpu::DrawInfo &draw, std::uint64_t key) override;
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
    void destroy_device_objects();
    // Hands `res` to the retirer and clears the backend's borrowed copies of its view and bindless slot.
    void retire_image(vk::Image &res);
    void collect_retired(std::uint64_t completed);
    void trim_game_texture_cache(bool force_test = false);

    // False once the renderer has stopped: there is no command buffer to record into.
    [[nodiscard]] bool ensure_recording(bool defer_cross_submit = false,
                                        std::source_location from = std::source_location::current());
    // Stop the renderer when a wait fails; waits_ok also catches the waits of lighting and the upscaler.
    [[nodiscard]] bool wait_gpu(VkSemaphore timeline, std::uint64_t value, const char *operation);
    [[nodiscard]] bool waits_ok();
    void emit_cross_submit_barrier();
    // Submits the frame's ray tracing structures and probe GI to the compute queue; its lighting waits for them.
    [[nodiscard]] bool submit_async_rt();
    // Submits what is recorded so far, so that it need not wait for the async work the rest of the frame does.
    [[nodiscard]] bool submit_before_async_wait();
    [[nodiscard]] FrameSlice &recording_frame() noexcept {
        return recording_native_ ? native_frames_[native_slot_] : frames_[frame_slot_];
    }
    [[nodiscard]] VkCommandBuffer recording_cmd() const noexcept {
        return recording_native_ ? native_frames_[native_slot_].cmd : frames_[frame_slot_].cmd;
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
        // The isolated native stream has its own BVH buffers, one ring slot per native frame slot.
        return recording_native_ && native_shadows_.rt.ready() ? native_slot_ : effect_slot_;
    }
    void end_render_pass();
    void begin_target_pass(RenderTarget &rt, bool use_hdr = false);
    void transition_resource(vk::Image &res, VkImageLayout new_layout,
                             VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access);
    [[nodiscard]] int effective_aa_mode() const noexcept {
        return LiveSettings::normalize_aa_mode(live_->aa_mode.load(std::memory_order_relaxed));
    }
    [[nodiscard]] bool want_enhanced_3d_hdr() const noexcept {
        if (!active_lighting().ready() || !live_->enhanced_lighting.load(std::memory_order_relaxed) ||
            active_lighting().active_is_ice_cave()) return false;
        constexpr std::uint32_t kNonFxaaMask = LiveSettings::kVkEffectComputeMask & ~LiveSettings::kVkEffectFxaa;
        return (live_->vulkan_effects_mask.load(std::memory_order_relaxed) & kNonFxaaMask) != 0u;
    }
    bool ensure_hdr_targets(std::uint32_t pw, std::uint32_t ph);
    bool ensure_obj_motion_target(std::uint32_t pw, std::uint32_t ph);

    RenderTarget &ensure_target(std::uint32_t address, std::uint32_t stride, std::uint32_t format, std::uint32_t min_h);
    void resolve_texture(const gpu::Ge &ge);
    void apply_state(const gpu::Ge &ge);
    void draw_batch();
    void close_rt_static_batch();
    [[nodiscard]] std::uint32_t rt_hit_albedo(const gpu::Vertex &a, const gpu::Vertex &b,
                                              const gpu::Vertex &c) const noexcept;
    void reset_main_raster_state();
    void trace_stalled_target_use(const char *kind, std::uint32_t source, std::uint32_t destination);
    bool upload_texture_2d(vk::Image &dst, std::uint32_t w, std::uint32_t h, const void *rgba_pixels);
    void upload_overlay_if_needed();
    // Uploads the picture unless it is the one of `uploaded_generation`; the caller holds its mutex.
    bool upload_overlay_image(vk::Image &dst, const OverlayImage &src, std::uint64_t uploaded_generation);
    void upload_perf_panel_if_needed();
    void submit_recorded_without_present();
    void maybe_save_vk_snapshot(vk::Image &src, std::uint32_t vis_w, std::uint32_t vis_h);
    enum class SampleKind : std::uint8_t { Guest, Native, NativeCamera, Interpolated, Repeat, Overlay, Count };
    struct PresentSource {
        SampleKind kind;
        std::uint64_t scene;
        std::uint64_t next_scene = 0;
    };
    static const char *sample_kind_name(SampleKind kind);
    bool show_to_swapchain(std::uint32_t tex_slot, float uv_max_x, float uv_max_y, bool linear_filter,
                           PresentSource source, bool non_blocking);
    bool submit_swapchain_image(std::uint32_t swap_img_idx, PresentSource source);
    // Draws a texture (and the overlay) into an acquired swapchain image and leaves it ready to present.
    void record_swapchain_blit(std::uint32_t img_idx, std::uint32_t tex_slot, float uv_max_x, float uv_max_y,
                               bool linear_filter);
    void present_ready_image(std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool may_queue_native_present_early() const noexcept;
    void present_worker_main(std::stop_token stop);
    void present_watch_main(std::stop_token stop);
    void gpu_watch_main(std::stop_token stop);
    void wake_native_worker();
    [[nodiscard]] std::uint64_t native_gpu_wait_value() const;
    void native_render_worker_main(std::stop_token stop);
    [[nodiscard]] bool stage_native_vertices(std::unique_lock<std::mutex> &lock);
    [[nodiscard]] bool native_worker_has_scene() const noexcept;
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    display_wakeup(const char **wait_reason = nullptr) const;
    [[nodiscard]] std::optional<std::chrono::steady_clock::time_point>
    display_wakeup_for(const char **wait_reason, bool render_ahead) const;
    // Frame generation: real native frames render without waiting for the generated frames' presents, but never more
    // than two bundles ahead (Auto: at most a few refreshes queued, so real frames stay free of the display's cadence).
    [[nodiscard]] bool fg_backlogged() const noexcept {
        if (!frame_gen_active()) return false;
        // Auto emits frames at the content rate and its clock keeps the queue short (FrameGenClock); its bound is only
        // a safety net. A tight one would hold each real frame until whole refreshes drained and so lock real frames
        // to a fraction of the refresh.
        // xN: as FSR 3.1's swapchain, one bundle waits for the display while the next real frame renders (a bound
        // of one bundle held each real frame until the one before started to show, leaving the GPU idle).
        const std::size_t bound = native_fg_ == 1 ? kFgBundle + kFgAutoQueue : 2u * static_cast<std::size_t>(native_fg_);
        if (fg_queue_.size() >= bound) return true;
        // The cap paces real frames on an even grid (fg_present_bundle).
        return fg_real_cap_period() > std::chrono::nanoseconds::zero() &&
               std::chrono::steady_clock::now() < fg_real_due();
    }
    // The cap counts shown frames: xN shows N per real frame, so its real frames are N cap periods apart; Auto needs
    // no more than one real frame per shown one. Zero: no cap.
    [[nodiscard]] std::chrono::nanoseconds fg_real_cap_period() const noexcept {
        const double cap = fg_past_refresh() && swapchain_.present_mode != VK_PRESENT_MODE_FIFO_KHR
                               ? pacer_.cap_fps() : pacer_.generated_cap_fps(fg_every_refresh());
        return std::chrono::nanoseconds(cap > 0.0 ? static_cast<std::int64_t>(1e9 * std::max(native_fg_, 1) / cap) : 0);
    }
    [[nodiscard]] std::chrono::steady_clock::time_point fg_real_due() const noexcept {
        return std::chrono::steady_clock::time_point(std::chrono::nanoseconds(fg_real_due_ns_));
    }
    static constexpr std::chrono::microseconds kFgGridSlack{1000}; // late presents within this keep the grid
    static constexpr std::size_t kFgAutoQueue = 2; // Auto: frames that may wait for the display beyond a full bundle
    [[nodiscard]] bool fg_display_paced() const noexcept {
        return native_fg_ == 1 && swapchain_.present_mode == VK_PRESENT_MODE_FIFO_KHR &&
               fg_shown_period_ns() == fg_refresh_ns();
    }
    // The display takes one frame each refresh: Auto is planned for that, and a fixed refresh allows nothing else.
    [[nodiscard]] bool fg_every_refresh() const noexcept { return native_fg_ == 1 || fg_refresh_check_.fixed(); }
    // xN with the frame rate limit off or above the refresh: MAILBOX, and each refresh shows the newest frame.
    [[nodiscard]] bool fg_past_refresh() const noexcept { return native_fg_ >= 2 && pacer_.past_refresh(); }
    // FIFO shows every frame, but under Gamescope a VRR display may then stay on its fixed refresh instead of following
    // the frames. So FIFO is for Auto at the full refresh, and for displays without VRR, where MAILBOX would drop one
    // of two frames that land in the same refresh.
    [[nodiscard]] bool fg_wants_fifo() const noexcept {
        return native_fg_ != 0 && !fg_past_refresh() &&
               (swapchain_.timing.vrr != 1 || fg_refresh_check_.fixed() ||
                (native_fg_ == 1 && fg_shown_period_ns() == fg_refresh_ns()));
    }
    VkResult wait_present_backlog();
    [[nodiscard]] VkResult present_backlog(VkSwapchainKHR swapchain, const vk::Swapchain::Timing &timing,
                                           std::uint64_t next_id) const;
    [[nodiscard]] bool recreate_swapchain(int width, int height);
    [[nodiscard]] bool fg_render_ahead() const noexcept { return frame_gen_active() && !fg_backlogged(); }

    void service_display(bool native_only = false);
    [[nodiscard]] std::pair<int, int> window_size() const noexcept {
        const auto pixels = live_->window_pixels.load(std::memory_order_relaxed);
        return {static_cast<int>(pixels >> 32u), static_cast<int>(pixels & 0xFFFFFFFFu)};
    }
    bool submit_graphics(const VkSubmitInfo2 &info, std::uint64_t signal, const VkSubmitInfo2 *before = nullptr,
                         std::uint64_t before_signal = 0);
    [[nodiscard]] bool finish_recording();
    void fail_graphics(const char *operation, VkResult result);
    void present_ordinary(std::uint32_t slot, float uv_x, float uv_y, bool linear, PresentSource source);
    void apply_live_scale();
    void reset_resolution_history() noexcept;
    void apply_live_fps();
    struct InterpSnapshot;
    struct PreparedScene;
    static void prepare_native_draws(const InterpSnapshot &scene, PreparedScene &prepared, bool trace = false);
    void finish_prepared_scene();
    struct NativeRenderSample {
        interpolation::Matrix camera_delta;
        double visual_time_sec;
        const interpolation::Matrix &inverse_camera;
        const interpolation::Matrix &sampled_view;
        // Camera zooms (dialog framing) change the projection between ticks: draws that use the
        // newest camera projection are drawn with this sampled one instead.
        const std::array<float, 16> *current_projection = nullptr;
        std::array<float, 16> sampled_projection{};
    };
    bool render_scene_sample(float phase, NativeRenderSample &native);
    void publish_native_scene(std::uint64_t guest_flip, std::chrono::steady_clock::time_point now);
    bool activate_native_scene(bool superseded = false);
    void discard_native_scene() noexcept;
    [[nodiscard]] vk::BindlessDescriptors::TextureSlots leased_scene_textures() const noexcept;
    void trace_native_object_motion(const NativeRenderSample &sample) const;
    // Moves paired objects' sun shadow casters to where this native frame draws them.
    // Reads the casters from `vertices` and writes moved ones to `out` (write-combined upload memory: never read).
    void blend_native_shadow_casters(std::span<const vk::ShadowVertex> vertices, vk::ShadowVertex *out,
                                     const NativeRenderSample &native) const;
    [[nodiscard]] bool native_prior_ready() const noexcept {
        return native_back_ > 0.0f && native_pair_scene_ != 0u && native_pair_prior_scene_ == native_pair_scene_;
    }
    void render_native_camera(std::chrono::steady_clock::time_point now);
    [[nodiscard]] bool gpu_frame_slot_ready(bool optional = false, int placement_slot = -1) const;
    [[nodiscard]] std::uint64_t guest_slot_signal() const noexcept {
        return frames_[frame_slot_].timeline_value;
    }
    // A native frame with its own slots and effect resources stays out of the guest's slots: stamped into them, it
    // made the next guest recording wait (under the render lock) for native frames and their frame generation.
    [[nodiscard]] bool native_has_own_slots() const noexcept {
        return recording_native_ && !native_shares_guest_slot();
    }
    void advance_submission_slots() noexcept {
        if (native_has_own_slots()) return;
        effect_slot_ = (effect_slot_ + 1) % kFramesInFlight;
        frame_slot_ = (frame_slot_ + 1) % kFramesInFlight;
    }
    // The newest native submission, and the one the next native frame reuses the slot of (the older one).
    [[nodiscard]] std::uint64_t native_frame_signal() const noexcept {
        return std::max(native_frames_[0].timeline_value, native_frames_[1].timeline_value);
    }
    [[nodiscard]] int native_next_slot() const noexcept {
        return native_frames_[1].timeline_value < native_frames_[0].timeline_value ? 1 : 0;
    }
    [[nodiscard]] std::uint64_t native_reuse_signal() const noexcept {
        return native_frames_[native_next_slot()].timeline_value;
    }
    [[nodiscard]] int native_placement_slot() const noexcept {
        return native_frames_[0].cmd != VK_NULL_HANDLE ? native_next_slot() : effect_slot_ & 1;
    }
    // Native frames use guest effect resources (indexed by the shared slot) when their own failed to allocate.
    [[nodiscard]] bool native_shares_guest_slot() const noexcept {
        return native_frames_[0].cmd == VK_NULL_HANDLE || !native_lighting_ ||
               (sun_shadows_.ready() && !native_shadows_.sun.ready()) ||
               (rt_shadows_.ready() && !native_shadows_.rt.ready());
    }
    // What the GPU must have finished before the next native frame records: the last use of its slot and of its
    // placement output (the frame before last), so one native frame can be on the GPU while the next records.
    [[nodiscard]] std::uint64_t native_wait_signal() const noexcept {
        const auto own = std::max(native_reuse_signal(),
                                  placement_output_until_[static_cast<std::size_t>(native_placement_slot())]);
        return native_shares_guest_slot() ? std::max(own, guest_slot_signal()) : own;
    }
    [[nodiscard]] bool raw_slot_ready(int slot) const;
    [[nodiscard]] int pick_ready_raw_slot(int exclude_a, int exclude_b) const;
    // A skipped SDR effect leaves valid color. HDR needs a completed conversion before presentation.
    [[nodiscard]] bool apply_post_3d(
        RenderTarget &rt, const vk::LightingFrameInput &in, bool use_hdr = false,
        const vk::ViewPointLight *view_lights = nullptr, std::uint32_t view_light_count = 0,
        const interpolation::Matrix *view_mat = nullptr, bool force_skip_aa = false,
        vk::LightingGpuTiming lighting_timing = {}, vk::MappedRingBuffer::Slice reserved = {},
        std::uint32_t active_w = 0, std::uint32_t active_h = 0);
    bool run_fsr_upscale_pass(RenderTarget &rt, std::uint32_t render_w, std::uint32_t render_h,
                              std::uint32_t alloc_w, std::uint32_t alloc_h,
                              std::uint32_t disp_w, std::uint32_t disp_h, float jx, float jy, bool reset_history);
    void fill_motion_projection(vk::MotionVectorParams &mvp, std::uint32_t render_w, std::uint32_t render_h, float jx,
                                float jy) const;
    void render_sun_shadow_pass(const interpolation::Matrix &view_mat, const vk::LightingFrameInput &light_in,
                                const std::vector<vk::ShadowVertex> &verts,
                                const std::vector<vk::ShadowBatch> &batches,
                                const NativeRenderSample *native = nullptr);
    std::uint32_t build_view_lights(const interpolation::Matrix &view_mat,
                                    const std::vector<SemanticPointLight> &vfx_lights,
                                    std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> &out_lights,
                                    const SemanticSceneFrame *scene_lights = nullptr) const;
    void snapshot_soft_depth(RenderTarget &rt, std::uint32_t active_w = 0, std::uint32_t active_h = 0);
    bool snapshot_water_bg(RenderTarget &rt, bool use_hdr, std::uint32_t active_w = 0, std::uint32_t active_h = 0);
    [[nodiscard]] double drs_target_frame_us() const noexcept {
        if (!frame_gen_active()) {
            const double cap = pacer_.cap_fps();
            if (cap > 0.0) return 1e6 / cap;
            return static_cast<double>(fg_refresh_ns()) / 1000.0;
        }
        if (native_fg_ >= 2) {
            const double cap = pacer_.cap_fps();
            const double shown_fps = cap > 0.0 ? cap : (1e9 / static_cast<double>(fg_refresh_ns()));
            const double real_fps = std::max(shown_fps / static_cast<double>(native_fg_), 30.0);
            return 1e6 / real_fps;
        }
        const double shown_fps = 1e9 / static_cast<double>(fg_shown_period_ns());
        const double real_fps = std::max(shown_fps * 0.5, std::min(shown_fps, 60.0));
        return 1e6 / real_fps;
    }
    [[nodiscard]] bool enhanced_lighting_active() const noexcept {
        return live_->enhanced_lighting.load(std::memory_order_relaxed) && !active_lighting().active_is_ice_cave();
    }
    [[nodiscard]] bool want_vk_effect(std::uint32_t bit) const noexcept {
        return enhanced_lighting_active() &&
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
        std::uint32_t eds3_attachments = 0;
        VkBool32 blend_en = VK_FALSE;
        VkColorBlendEquationEXT blend_eq{};
        VkColorComponentFlags write_mask = 0;
        VkColorComponentFlags mat_write_mask = 0;
        bool motion_write = false;
        VkRect2D area{}; // drawing stays inside it, unless empty
        void reset() noexcept { *this = PassStateCache{}; }
    };
    PassStateCache main_pass_state_{};
    // While set, HDR GE pipelines carry the object motion attachment (native FSR scene pass).
    bool obj_motion_pass_ = false;
    // While set, 2D HUD draws accumulate premultiplied alpha into hud_layer_ for post-FSR/post-FG composition.
    bool hud_layer_pass_ = false;
    bool reversed_z_pass_ = false;

    void fill_ge_draw_params(const DrawSetup &setup, std::uint32_t rt_w, std::uint32_t rt_h, bool is_soft_particle,
                             bool hdr_3d, float jitter_ndc_x, float jitter_ndc_y, float mip_lod_bias,
                             VkDeviceAddress water_params_addr, bool reflection_replay, vk::DrawParams &dp);
    [[nodiscard]] bool bind_ge_draw_state(VkCommandBuffer cmd, const DrawSetup &setup, std::uint32_t rt_w,
                                          std::uint32_t rt_h, bool is_soft_particle, bool hdr_3d,
                                          float jitter_ndc_x, float jitter_ndc_y, float mip_lod_bias,
                                          VkDeviceAddress &out_params_addr, PassStateCache &cache,
                                          VkDeviceAddress water_params_addr = 0, bool reflection_replay = false,
                                          VkExtent2D fsr_extent = {}, bool skip_params_alloc = false,
                                          bool target_10bit = false);
    void reset_interp_state() noexcept {
        pending_present_.reset();
        pacer_.reset();
        cur_snap_.clear();
        blend_older_.clear();
        blend_newer_.clear();
        cur_raw_batch_start_ = 0;
        raw_old_slot_ = -1;
        discard_native_scene();
    }
    void read_back();
    void capture_clean_3d_snapshot(RenderTarget &rt);
    bool capture_killcam_image(vk::Image &source, std::uint32_t sw, std::uint32_t sh, std::uint32_t target);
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
        bool is_scenery = false; // unskinned 3D that writes depth
        bool in_world = false;   // its vertices are in the game's world, not in the eye space of a quest's camera
        // The shared transform (PreparedScene) that puts all of it on the screen, so its aabb can be culled;
        // UINT32_MAX when its draws use several or one moves on its own.
        std::uint32_t placement = UINT32_MAX;
        cull::Aabb aabb{}; // of its raw vertices
    };
    // A run of shadow vertices from one draw; raw_start is its raw triangle when the GE did not clip it.
    struct ShadowSource {
        std::uint32_t begin, end, draw, raw_start;
    };
    struct InterpSnapshot {
        static constexpr std::uint32_t kNoPalette = UINT32_MAX;
        std::uint64_t scene{};
        std::uint32_t shown_addr = 0;
        std::uint32_t width = 512, height = 272;
        bool unblendable = false;
        std::vector<interpolation::DrawSummary> summaries;
        std::vector<std::array<float, 8>> viewports;
        std::vector<std::uint32_t> draw_raw_start;
        std::vector<std::uint32_t> draw_raw_count;
        std::vector<std::uint8_t> draw_rt_flags; // bit0 = rt_caster, bit1 = dynamic (skinned or non-identity world)
        std::vector<bones::BonePalette> bone_palettes; // of the skinned draws alone, in drawing order
        std::vector<std::uint32_t> draw_palette;       // per draw: its index there, or kNoPalette
        std::vector<std::uint32_t> draw_skin_start;
        std::vector<vk::RawGpuVertex> raw_verts;
        std::vector<vk::SkinGpuVertex> skin_verts;
        std::uint32_t skin_verts_count = 0u; // carried into native_pair_staged_ for bounds validation
        std::vector<GpuVertex> flat_verts;
        std::vector<RecordedBatch> batches;
        vk::BindlessDescriptors::TextureSlots texture_slots{};
        std::vector<vk::ShadowVertex> shadow_verts;
        std::vector<vk::ShadowBatch> shadow_batches;
        std::vector<ShadowSource> shadow_sources; // which draw (and raw triangle) each run of shadow_verts came from
        std::vector<vk::RtVertex> rt_static_verts;
        std::vector<vk::RtStaticBatch> rt_static_batches;
        std::vector<std::uint32_t> rt_static_albedo; // one RGBA8 per rt_static_verts triangle
        interpolation::Matrix rt_static_view{interpolation::identity()}; // GE world -> eye of rt_static_verts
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
            bone_palettes.clear();
            draw_palette.clear();
            draw_skin_start.clear();
            raw_verts.clear();
            skin_verts.clear();
            skin_verts_count = 0u;
            flat_verts.clear();
            batches.clear();
            texture_slots.reset();
            shadow_verts.clear();
            shadow_batches.clear();
            shadow_sources.clear();
            rt_static_verts.clear();
            rt_static_batches.clear();
            rt_static_albedo.clear();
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
        vk::Buffer buffer; // host-visible raw_verts (+ optional trailing skin_verts) read by address
        VkDeviceAddress skin_address = 0;
        std::uint64_t last_gpu_timeline = 0;
    };
    bool prepare_snap_raw(SnapRawBuf &dst, std::size_t bytes);
    bool upload_snap_raw(SnapRawBuf &dst, const std::vector<vk::RawGpuVertex> &verts,
                         const std::vector<vk::SkinGpuVertex> &skin_verts);

    SDL_Window *window_ = nullptr;
    int scale_ = 4;
    psprecomp::GuestMemory &memory_;
    OverlayImage *overlay_ = nullptr;
    int target_fps_ = 0;
    FramePacer pacer_;
    struct PendingPresent { std::uint32_t slot; float uv_x, uv_y; bool linear; PresentSource source; };
    std::optional<PendingPresent> pending_present_;
    struct NativeFrameTiming {
        std::uint64_t present_id = 0;
        std::int64_t start_ns = 0, sample_ns = 0;
        double tick = 0.0; // the content in game ticks: the scene before it plus the phase
    };
    struct SubmittedImage {
        std::uint32_t image;
        std::uint64_t timeline, scene, tick;
        std::chrono::steady_clock::time_point submitted_at;
        PresentSource source;
        std::uint64_t sequence;
        std::int64_t gpu_ready_us = 0;
        std::int64_t present_job_us = 0;
        bool early_present = false;
        bool ready = false;
        bool queued_to_worker = false;
        NativeFrameTiming native_timing{};   // render start and content time (native frames)
        std::chrono::nanoseconds fg_spacing{-1}; // frame generation: time after the previous present (< 0: none)
        std::uint32_t fg_bundle_frames = 0;       // Auto, a bundle's first image until it is ready: the bundle's size
        bool fg_bundle_first = false;             // frame generation: a bundle's first image
        std::uint64_t present_id = 0;             // its VK_KHR_present_id, given when handed to a present
        std::int64_t content_ns = 0;              // native and generated frames: the content time it shows (traces)
        double content_tick = 0.0;                // and that in game ticks
    };
    std::optional<SubmittedImage> submitted_image_;
    std::deque<SubmittedImage> fg_queue_; // frame generation: rendered images waiting for their present time
    struct PresentJob {
        VkSwapchainKHR swapchain;
        VkSemaphore render_finished;
        std::uint32_t image;
        std::uint64_t id;
        vk::Swapchain::Timing timing;
        // Frame generation: presented one spacing after the timed present before it, once the GPU reached
        // ready_timeline (0: untimed, at once).
        std::chrono::nanoseconds spacing{};
        std::int64_t content_ns = 0; // xN: shown at an even delay from this instead (FrameShowClock),
        std::int64_t min_step_ns = 0; // and at least this long after the frame before
        std::uint64_t ready_timeline = 0;
        std::chrono::steady_clock::time_point ready_at{}; // when the GPU reached it (present_watch_main), if watched
        std::chrono::steady_clock::time_point not_before{}; // untimed: the frame rate limit's deadline
        bool display_paced = false; // Auto at the full refresh: FIFO spaces the frames, the worker holds the backlog
        std::int64_t submitted_ns = 0; // when the GPU got the frame (note_fg_done)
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
        std::chrono::steady_clock::time_point ready_at{}; // timed jobs: the GPU was done (or the job began)
        std::uint64_t timing_counter = 0;                 // Swapchain::Timing::counter after this present
        std::uint64_t refresh_ns = 0;                     // the swapchain's refresh when its timing changed, else 0
        int vrr = -1;                                     // with refresh_ns: 1 variable, 0 fixed, -1 unknown
    };
    PresentCompletion queue_present(const PresentJob &job);
    std::chrono::steady_clock::time_point wait_present_gpu(std::uint64_t timeline);
    void hand_timed_presents();
    void read_scanout_reports(const PresentJob &job, PresentCompletion &completion);
    // Display feedback from present-timing reports (real display stages only): render start -> display latency and
    // the refresh interval, for frame generation and the pace summary.
    NativeFrameTiming native_frame_timing_{};             // the native frame awaiting presentation
    std::array<NativeFrameTiming, 16> native_timing_ring_{}; // presented, awaiting a display report
    unsigned native_timing_next_ = 0;
    std::int64_t native_vblank_ns_ = 0;           // steady-clock time of the latest display report
    std::int64_t native_display_latency_ns_ = 0;  // EMA of render start -> display
    std::int64_t native_refresh_ns_ = 0;          // driver refresh, or the shortest recent scanout interval
    std::int64_t native_refresh_probe_ns_ = 0;    // shortest interval in the current window of reports
    unsigned native_refresh_samples_ = 0;
    std::vector<std::int32_t> pace_content_us_;
    // How evenly motion advances on screen: each shown frame's content step, in game ticks, against its time on screen.
    struct ShownContent {
        std::uint64_t present_id = 0;
        std::int64_t content_ns = 0;
        double tick = 0.0;
    };
    std::array<ShownContent, 64> pace_content_ring_{}; // presented, awaiting a display report
    std::size_t pace_content_next_ = 0;
    ShownContent pace_shown_{};     // the last one on screen
    std::int64_t pace_shown_ns_ = 0;
    std::vector<std::int32_t> pace_step_error_us_;
    std::uint32_t pace_steps_back_ = 0, pace_steps_held_ = 0;
    void record_shown_content(std::uint64_t id, std::int64_t shown_ns) {
        const auto shown = std::find_if(pace_content_ring_.begin(), pace_content_ring_.end(),
                                        [id](const ShownContent &c) { return c.present_id == id; });
        if (id == 0u || shown == pace_content_ring_.end()) return;
        pace_content_us_.push_back(static_cast<std::int32_t>((shown_ns - shown->content_ns) / 1000));
        const double step = shown->tick - pace_shown_.tick;
        // A longer step is a scene change or a pause; the ids restart with each swapchain.
        if (id > pace_shown_.present_id && std::abs(step) < 4.0) {
            const auto tick_us = static_cast<double>(pacer_.tick_period_us());
            pace_step_error_us_.push_back(static_cast<std::int32_t>(
                step * tick_us - static_cast<double>(shown_ns - pace_shown_ns_) / 1000.0));
            pace_steps_back_ += step < -0.001;
            pace_steps_held_ += std::abs(step) <= 0.001;
        }
        pace_shown_ = *shown;
        pace_shown_ns_ = shown_ns;
        shown->present_id = 0;
    }
    static std::int64_t steady_ns(std::chrono::steady_clock::time_point t) noexcept {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
    }
    void record_native_display(const ScanoutReport &report, std::int64_t shown_ns) {
        for (auto &frame : native_timing_ring_) {
            if (frame.present_id != report.id) continue;
            const auto latency = shown_ns - frame.start_ns;
            if (latency > 0 && latency < 250'000'000)
                native_display_latency_ns_ = native_display_latency_ns_ ? (native_display_latency_ns_ * 7 + latency) / 8
                                                                        : latency;
            frame.present_id = 0;
            return;
        }
    }
    void record_perf_present(SampleKind kind, std::uint64_t render, std::chrono::steady_clock::time_point at);
    // Scanout intervals feed the pace summary; MHF_PACE_TRACE=2 also logs each report.
    void note_fg_scanout(std::uint64_t id, std::int64_t shown_ns) {
        if (auto &presented = fg_presented_[id % fg_presented_.size()]; id != 0u && presented.id == id) {
            fg_display_queue_.add(shown_ns - presented.at_ns);
            presented = {};
        }
        // Only xN under MAILBOX shows frames off the refresh; past it, every display shows one each refresh.
        const std::int64_t gap = shown_ns - std::exchange(fg_last_scanout_ns_, shown_ns);
        if (native_fg_ < 2 || swapchain_.timing.vrr != 1 || swapchain_.prefer_fifo || fg_past_refresh() ||
            fg_refresh_check_.fixed()) return;
        fg_refresh_check_.add(gap, fg_refresh_ns());
        if (fg_refresh_check_.fixed()) // apply_display_pacing, next, switches to FIFO
            std::fprintf(stderr, "[vk][frame-gen] the display reports VRR but steps at its refresh: "
                                 "one frame each refresh\n");
    }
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
                if (pace_trace_) record_shown_content(report.id, shown_ns);
            }
            if (pace_trace_ && pace_last_scanout_ns_ != 0u && report.time_ns > pace_last_scanout_ns_)
                pace_scanout_gaps_us_.push_back(static_cast<std::uint32_t>(
                    std::min<std::uint64_t>((report.time_ns - pace_last_scanout_ns_) / 1000u, UINT32_MAX)));
            pace_last_scanout_ns_ = report.time_ns;
            note_fg_scanout(report.id, shown_ns);
            if (frame_trace_)
                std::fprintf(stderr, "[vk][scanout] present_id=%llu stage=0x%x time_ns=%llu\n",
                             static_cast<unsigned long long>(report.id), report.stage,
                             static_cast<unsigned long long>(report.time_ns));
        }
    }
    mutable std::mutex present_worker_mutex_;
    std::condition_variable_any present_worker_wake_;
    std::deque<PresentJob> present_jobs_;               // in present order
    std::deque<PresentCompletion> present_completions_; // in the same order, taken by present_ready_image
    std::jthread present_worker_;
    // xN frames first wait here for the GPU (present_watch_main), then go to present_jobs_.
    std::condition_variable_any present_watch_wake_;
    std::deque<PresentJob> present_watch_jobs_;
    std::jthread present_watch_;
    mutable std::mutex render_access_mutex_;
    std::condition_variable_any native_render_wake_;
    // Wakes the render worker when what it waits for is done (a present returned, the GPU reached a value), rather
    // than on its next poll; the poll stays as the fallback. Set before notifying, read by the worker's wait.
    std::atomic<bool> native_wake_pending_{false};
    // The GPU timeline value the render worker waits for next (0: none), watched by gpu_watch_.
    std::mutex gpu_watch_mutex_;
    std::condition_variable_any gpu_watch_wake_;
    std::uint64_t gpu_watch_value_{};
    std::jthread gpu_watch_;
    std::condition_variable native_ge_handoff_done_;
    std::optional<std::chrono::steady_clock::time_point> native_ge_yield_due_;
    bool native_ge_handoff_{};
    std::atomic<bool> ge_waiting_for_render_{false};
    std::uint64_t display_work_generation_{};
    bool recording_on_native_worker_{};
    bool native_lock_trace_{};
    std::array<std::uint64_t, 2> placement_output_until_{};
    bool ge_lock_is_flip_{};
    std::chrono::steady_clock::time_point ge_lock_requested_{};
    std::chrono::steady_clock::time_point ge_lock_acquired_{};
    bool native_pass_timing_{};                              // time each pass, not only the frame
    bool native_pass_trace_{}, native_lighting_trace_{};     // log each frame's
    [[nodiscard]] std::uint32_t native_gpu_query_count() const noexcept {
        return native_pass_timing_ ? kGpuQueryCount : 2u;
    }
    NativeFrameWork frame_work_;                                  // since the newest native frame
    std::array<NativeFrameWork, kFramesInFlight> native_frame_work_{}; // of each native slot's frame
    std::array<double, kGpuPasses.size()> gpu_pass_sum_us_{}, gpu_pass_mean_us_{}; // this second; smoothed
    unsigned gpu_pass_frames_ = 0;
    std::uint32_t gpu_pass_static_tris_ = 0; // built into the static BVH in that second
    std::int64_t gpu_pass_log_ns_ = 0, slow_frame_log_ns_ = 0;
    // Adds a finished native frame's pass times to the per-second line, and logs the frame when it was slow.
    void note_gpu_passes(const std::array<double, kGpuPasses.size()> &pass_us, const NativeFrameWork &work);
    VkQueryPool native_gpu_queries_ = VK_NULL_HANDLE;
    std::uint64_t native_gpu_mask_{};
    double native_gpu_ns_per_tick_{};
    std::array<std::uint64_t, kFramesInFlight> native_gpu_sample_seq_{}; // per native slot: the frame its queries time
    std::array<float, kFramesInFlight> native_gpu_sample_drs_scale_{};   // DRS scale at which that slot's frame rendered
    double native_gpu_busy_us_ = 0.0, native_cpu_busy_us_ = 0.0;          // smoothed, for the [vk][rate] line
    [[nodiscard]] std::uint32_t native_gpu_query_base() const noexcept {
        return static_cast<std::uint32_t>(native_slot_) * native_gpu_query_count();
    }
    std::jthread native_render_worker_;
    std::chrono::microseconds render_lead_{3000};
    // When the GPU should finish the native frames submitted to it, and the longest recent time from a frame's start
    // to it being shown: each frame samples the camera that long before it shows, so motion stays even when the game's
    // display lists make one start late and the next right after it.
    std::int64_t native_gpu_free_ns_ = 0;
    std::int64_t native_show_lead_ns_ = 0;
    std::int64_t native_last_sample_ns_ = 0;
    std::int64_t native_handover_ns_ = 0; // the longest recent time from a scene's start to it being drawable
    [[nodiscard]] std::int64_t native_gpu_cost_ns() const noexcept {
        return static_cast<std::int64_t>((native_gpu_busy_us_ + (frame_gen_active() ? fg_gpu_busy_us_ : 0.0)) * 1000.0);
    }
    // Frame generation: the last bundle the GPU finished, and its time for each with all other work on it (the game's
    // own frame, the compositor), which our timestamps miss. Written by present_watch_main; a new mode measures again.
    std::atomic<std::uint64_t> fg_done_timeline_{0};
    std::atomic<std::int64_t> fg_done_ns_{0}, fg_turn_ns_{0};
    void note_fg_done(std::uint64_t timeline, std::int64_t submitted_ns, std::int64_t done_ns) noexcept {
        if (timeline <= fg_done_timeline_.load(std::memory_order_relaxed)) return; // the rest of a bundle
        const auto took = done_ns - std::max(submitted_ns, fg_done_ns_.load(std::memory_order_relaxed));
        const auto turn = fg_turn_ns_.load(std::memory_order_relaxed);
        if (took > 0 && took < 100'000'000)
            fg_turn_ns_.store(turn == 0 ? took : turn + (took - turn) / 8, std::memory_order_relaxed);
        fg_done_ns_.store(done_ns, std::memory_order_relaxed);
        fg_done_timeline_.store(timeline, std::memory_order_release);
    }
    std::int64_t native_submit_ns_ = 0; // the newest native submission
    void note_native_submit() noexcept {
        const auto now = std::chrono::steady_clock::now().time_since_epoch();
        native_submit_ns_ = std::chrono::nanoseconds(now).count();
        native_gpu_free_ns_ = std::max(native_gpu_free_ns_, native_submit_ns_) + native_gpu_cost_ns();
    }
    // The next native frame's commands should reach the GPU just before it runs out of work: recording any earlier
    // only makes the picture older. Now, when nothing native is on the GPU.
    [[nodiscard]] std::chrono::steady_clock::time_point
    native_gpu_start_due(std::chrono::steady_clock::time_point now) const {
        if (ctx_.query_timeline(ctx_.graphics_timeline) >= native_frame_signal()) return now;
        const auto record = std::chrono::nanoseconds(static_cast<std::int64_t>(native_cpu_busy_us_ * 1000.0));
        auto free_ns = native_gpu_free_ns_;
        if (const auto turn = fg_turn_ns_.load(std::memory_order_relaxed); frame_gen_active() && turn > 0) {
            // From the real end of the frame before the newest: a guess of our own work alone starts each frame too
            // early, until it waits a whole turn on the GPU.
            const bool known = fg_done_timeline_.load(std::memory_order_acquire) >= native_reuse_signal();
            free_ns = std::max(known ? fg_done_ns_.load(std::memory_order_relaxed) : 0, native_submit_ns_) + turn;
        }
        return std::max(now, std::chrono::steady_clock::time_point(std::chrono::nanoseconds(free_ns)) -
                                 record - std::chrono::microseconds(1500)); // wake-up and scene hand-over
    }
    std::chrono::steady_clock::time_point present_retry_{};
    bool graphics_failed_ = false;
    std::uint32_t quest_presents_{};
    int test_gpu_stall_ms_{};
    VkSemaphore test_gpu_gate_{VK_NULL_HANDLE};
    std::jthread test_gpu_release_;
    std::chrono::steady_clock::time_point stall_trace_until_{};
    std::uint32_t stall_batch_list_{};
    std::uint32_t stall_batch_command_{};
    std::uint32_t stall_trace_target_{UINT32_MAX};
    unsigned stall_trace_uses_{};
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
    std::uint64_t pace_tagged_draws_ = 0;
    std::uint64_t submit_sequence_ = 0;
    std::uint64_t last_render_timeline_ = 0; // last render-batch graphics_timeline value (excludes frame-gen blit waits)
    std::array<unsigned, static_cast<std::size_t>(SampleKind::Count)> pace_samples_{};
    unsigned pace_acquire_retries_{}, pace_present_retries_{};
    std::size_t pace_raw_bytes_{}, pace_flat_bytes_{};
    std::size_t pace_raw_verts_peak_{}; // the largest guest scene of the window
    std::uint64_t last_shown_scene_{};
    bool last_shown_unlit_ = false; // the shown guest frame holds 3D whose lighting the native renderer replaced
    int unlit_holds_ = 0;           // consecutive guest frames held back for that reason
    struct NativeCameraWindow {
        RenderCameraInput before{}, previous, current;
        bool has_before = false;
        interpolation::Matrix inverse_current;
        std::chrono::steady_clock::time_point start, end, expires;
        float last_phase = -1.0f;
        bool stationary = false;
        bool endpoint_only = false;
        bool projection_blend = false; // a perspective zoom between the endpoints
    };
    struct NativeScenePublication {
        NativeCameraWindow window;
        std::chrono::steady_clock::time_point published_at;
        std::uint64_t guest_flip;
        bool used_active_handoff = false;
    };
    // Pairs the scene's draws with the active (previous) scene's; returns the paired scene or 0.
    std::uint64_t pair_native_draws(const InterpSnapshot &scene, const NativeCameraWindow &window);
    // blend_newer_ is the one pending scene; blend_older_ stays paired with the active camera.
    std::optional<NativeScenePublication> native_scene_pending_;
    std::optional<NativeCameraWindow> native_camera_window_;
    [[nodiscard]] std::optional<RenderCameraInput> newest_turn(const NativeCameraWindow &window) const;
    const bool early_turn_ = std::getenv("MHF_TEST_LATE_CAMERA") == nullptr; // to compare against
    // Per native slot: the game textures its submitted frame draws, held until the GPU is done with it.
    std::array<vk::BindlessDescriptors::TextureSlots, kFramesInFlight> submitted_native_textures_{};
    std::array<std::uint64_t, kFramesInFlight> native_texture_timeline_{};
    bool native_admission_trace_{};
    bool native_draw_cpu_trace_{};
    // Last observed readiness for the pending scene and its required signal.
    mutable std::uint64_t admission_trace_scene_{}, admission_trace_signal_{};
    mutable bool admission_trace_ready_{};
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
    MaterialAudit material_audit_;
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
    vk::Image fsr_out_color_;
    vk::Image fsr_out_depth_;
    // Double-buffered transparent 2D HUD targets (indexed by native_slot_), composited after FSR4 and Frame Gen.
    std::array<vk::Image, kFramesInFlight> hud_targets_{};
    std::uint32_t pending_hud_slot_ = 0u;
    float pending_hud_uv_[2]{1.0f, 1.0f};
    std::uint32_t fsr_jitter_idx_ = 0;
    // Object motion: the previous native frame's scene and phase, and the attachment this frame's FSR reads.
    std::uint64_t native_motion_scene_ = 0;
    float native_motion_phase_ = 1.0f;
    bool fg_motion_known_ = true; // the objects' motion since the last native frame is known
    std::uint32_t obj_motion_slot_ = 0;
    bool fsr_need_reset_ = true;
    // Native frames reproject FSR history with the camera change since the previous native frame,
    // not with the guest-tick camera motion. Empty reprojection on a native frame resets history.
    interpolation::Matrix native_history_view_{};
    // The projection the camera draws of this native frame and of the one before it used.
    std::array<float, 16> native_proj_{}, native_prev_proj_{};
    bool native_history_valid_ = false;
    std::optional<interpolation::Matrix> native_prev_from_curr_;
    std::chrono::steady_clock::time_point native_fsr_last_{};
    std::vector<vk::ShadowVertex> cur_shadow_verts_;
    std::vector<vk::ShadowBatch> cur_shadow_batches_;
    std::vector<ShadowSource> cur_shadow_sources_;
    std::vector<vk::RtVertex> cur_rt_static_verts_;
    std::vector<vk::RtStaticBatch> cur_rt_static_batches_;
    std::vector<std::uint32_t> cur_rt_static_albedo_; // one RGBA8 per cur_rt_static_verts_ triangle
    std::vector<vk::RtVertex> cur_rt_dyn_verts_;
    std::vector<vk::RtPlaceChunk> rt_place_chunks_; // the active scene's dynamic BLAS (finish_prepared_scene)
    std::uint32_t rt_place_triangles_ = 0u;
    std::uint32_t cur_shadow_batch_start_ = 0u;
    std::uint32_t cur_rt_static_batch_start_ = 0u;
    bool setup_is_shadow_caster_ = false;
    bool setup_is_rt_caster_ = false;
    bool setup_is_rt_static_ = false; // non-skinned depth-writing 3D: the static (GI) BVH
    bool setup_is_static_terrain_ = false; // non-skinned depth-writing identity-world 3D (High & Ultra)
    bool setup_is_scenery_ = false;        // as static terrain, with any world matrix
    bool setup_track_aabb_ = false;        // scenery and water
    cull::Aabb cur_batch_aabb_{};
    bool cur_draw_in_world_ = false;       // the draw being captured has an identity world matrix and a camera view
    bool cur_batch_in_world_ = true;       // so do all of the batch's so far
    void expand_batch_aabb(const float p[3]) noexcept {
        cur_batch_aabb_.expand(p[0], p[1], p[2]);
        cur_batch_in_world_ &= cur_draw_in_world_;
    }
    bool setup_rt_world_identity_ = false;
    bool setup_skip_batch_verts_ = false;

    // Cross-frame cache of decoded vertices for static 3D terrain/prop draws (GE thread only).
    struct StaticDrawEntry;
    using StaticDraw = std::pair<const std::uint64_t, StaticDrawEntry>; // stays in place while it is in the cache
    struct StaticDrawEntry {
        StaticDraw *next = nullptr; // drawn after it the last time
        std::vector<vk::RawGpuVertex> verts; // position and normal before the world matrix
        std::vector<std::uint32_t> rt_albedo;
        std::uint32_t rt_tex_mean = 0u;
        std::uint8_t rt_material_id = 0u;
        std::uint64_t last_scene = 0u; // when it was last drawn
    };
    static constexpr std::size_t kMaxStaticCacheVerts = 500000u;
    std::unordered_map<std::uint64_t, StaticDrawEntry> static_draw_cache_;
    StaticDraw *found_static_draw_ = nullptr; // by the last find_static_draw that found one
    std::size_t static_draw_cache_verts_ = 0u;
    // Keys missed lately, by their low bits. Only a key missed twice is worth storing: hundreds of draws per scene
    // change every time (scrolling texture coordinates, lighting) and would fill the cache in under a second.
    std::vector<std::uint64_t> static_draw_missed_ = std::vector<std::uint64_t>(1u << 16u);
    void make_static_draw_room(std::size_t verts);
    std::uint64_t cur_static_cache_key_ = 0u; // of the draw being decoded, when it is worth storing
    std::vector<vk::RawGpuVertex> cur_static_verts_; // its vertices for the cache
    std::size_t cur_static_raw_start_ = 0u;
    std::size_t cur_static_rt_albedo_start_ = 0u;
    std::uint64_t static_cache_hits_ = 0u;
    std::uint64_t static_cache_misses_ = 0u;

    vk::Image blur_a_;
    vk::Image blur_b_;
    std::uint32_t blur_src_slot_ = 0;

    void build_menu_blur(std::uint32_t src_slot, float uv_max_x, float uv_max_y);

    std::array<FrameSlice, kFramesInFlight> frames_{};
    int frame_slot_ = 0;
    int effect_slot_ = 0;
    // Native frames alternate between two slots (command buffer, upload rings, timing queries): the next one
    // records while the GPU still draws the last one.
    std::array<FrameSlice, kFramesInFlight> native_frames_{};
    int native_slot_ = 0;
    bool recording_native_ = false;

    // Frame generation on the native render clock (vk_frame_gen.cpp). native_fg_ is 0 (off), 1 (Auto: one frame per
    // refresh) or the frames shown per real frame (2..4); the history keeps the last two real frames.
    struct FrameGenHistory {
        vk::Image pre;   // display size, before the HUD
        vk::Image final; // display size, as shown
        vk::Image linz;  // render size, linear eye depth
        vk::Image mv;    // render size, uv motion to the real frame before
        vk::Image lo;    // half render size, the nearest of each 2x2 pixels: motion xy, linear depth z
    };
    int native_fg_ = 0;
    std::array<FrameGenHistory, 2> fg_hist_{};
    std::array<vk::Image, 3> fg_fill_{}; // one motion field per generated frame
    // Splat keys per generated frame and field texel: nearest depth (high 32 bits) and its motion (half2, low 32 bits).
    vk::Buffer fg_keys_; // per-pixel packed depth keys of the generated frames

    std::array<vk::Image, 3> fg_out_{};
    std::uint32_t fg_disp_w_ = 0, fg_disp_h_ = 0, fg_render_w_ = 0, fg_render_h_ = 0;
    std::uint32_t fg_active_disp_w_ = 0, fg_active_disp_h_ = 0, fg_active_render_w_ = 0, fg_active_render_h_ = 0;
    std::array<std::uint32_t, 2> fg_slot_disp_w_{}, fg_slot_disp_h_{}, fg_slot_render_w_{}, fg_slot_render_h_{};
    DynamicResolutionController drs_{};
    std::chrono::steady_clock::time_point drs_last_update_{};
    bool drs_last_enabled_ = false;
    std::uint32_t fg_cur_ = 0;
    bool fg_cur_valid_ = false;     // fg_hist_[fg_cur_] holds a whole real frame
    bool fg_pair_valid_ = false;    // ... and the other slot the real frame just before it
    bool fg_pre_captured_ = false;  // this native frame's pre-HUD picture is captured
    std::chrono::steady_clock::time_point fg_last_real_{};   // when the newest real frame was captured
    std::chrono::nanoseconds fg_real_period_{};              // smoothed interval between real frames
    std::chrono::steady_clock::time_point fg_present_at_{};  // the previous frame generation present on its grid
    std::int64_t native_rate_last_ns_ = 0, native_rate_period_ns_ = 0; // real native frame interval (menu)
    std::int64_t pace_log_ns_ = 0;                                     // the last [vk][rate] line
    std::chrono::nanoseconds native_render_cost_{3'000'000}; // smoothed native frame start -> done on the GPU
    std::chrono::nanoseconds native_render_spread_{1'000'000}; // its smoothed mean deviation
    void note_native_render_cost(std::chrono::nanoseconds cost) noexcept {
        if (cost <= std::chrono::nanoseconds::zero() || cost >= std::chrono::milliseconds(50)) return;
        native_render_spread_ = (native_render_spread_ * 3 + abs(cost - native_render_cost_)) / 4;
        native_render_cost_ = (native_render_cost_ * 7 + cost) / 8;
    }
    // The FPS limit against the display: Auto's VRR cap and the present mode (MAILBOX when uncapped).
    void apply_display_pacing();
    // Capped, without frame generation: when the next native frame should start (the cap's deadline less its render
    // time, within the camera window); otherwise now.
    [[nodiscard]] std::chrono::steady_clock::time_point native_render_start_due(std::chrono::steady_clock::time_point now) const {
        if (native_fg_ != 0 || !native_camera_window_) return now;
        // The mean plus twice its deviation (as TCP times retransmits): late enough to be new, rarely past the deadline.
        const auto due = pacer_.render_start_due(now, native_render_cost_ + native_render_spread_ * 2 +
                                                          std::chrono::microseconds(300));
        return due < native_camera_window_->expires ? due : now;
    }
    // xN pacing as in FSR 3.1's swapchain: the last intervals between real bundles becoming ready on the GPU. Frames
    // are spaced a little under their mean (fg_xn_spacing), so the display drains the queue slightly faster than real
    // frames arrive and never holds them back: the GPU sets the real rate, not the spacing derived from it.
    struct FgReadyIntervals {
        std::array<std::int64_t, 10> ns{};
        std::uint32_t count = 0;
        std::chrono::steady_clock::time_point last{};
        [[nodiscard]] bool full() const noexcept { return count >= ns.size(); }
        [[nodiscard]] double mean() const noexcept {
            double sum = 0.0;
            for (const auto v : ns) sum += static_cast<double>(v);
            return sum / static_cast<double>(ns.size());
        }
        [[nodiscard]] double deviation() const noexcept {
            const double m = mean();
            double sum = 0.0;
            for (const auto v : ns) sum += (static_cast<double>(v) - m) * (static_cast<double>(v) - m);
            return std::sqrt(sum / static_cast<double>(ns.size()));
        }
    } fg_ready_{};
    std::int64_t fg_last_sample_ns_ = 0;   // content time of the newest real frame
    double fg_last_tick_ = 0.0;            // and in game ticks
    FixedRefreshCheck fg_refresh_check_{};
    std::int64_t fg_last_scanout_ns_ = 0;
    DisplayQueue fg_display_queue_{};
    struct FgPresented { std::uint64_t id = 0; std::int64_t at_ns = 0; };
    std::array<FgPresented, 32> fg_presented_{}; // by present id, until their scanout reports
    FrameGenClock fg_auto_clock_{};        // Auto: the content time of each shown frame
    // The blits of a bundle into its swapchain images, apart from the native slot: they wait for those images, and the
    // slot must not (under FIFO an acquired image can stay on screen for a while).
    struct FrameGenPresentCmd {
        VkCommandPool pool = VK_NULL_HANDLE;
        VkCommandBuffer cmd = VK_NULL_HANDLE;
        std::array<VkSemaphore, kFgBundle> image_available{}; // synced with `timeline` (blits), not the native slot
        std::uint64_t timeline = 0; // signalled once its blits are done
    };
    std::array<FrameGenPresentCmd, 4> fg_present_cmds_{};
    std::uint32_t fg_present_next_ = 0;
    std::int64_t fg_real_due_ns_ = 0; // FPS limit: the next real frame starts no earlier (a grid, rebased when late)
    std::uint32_t fg_outs_ = 0;            // generated frames of the bundle being built, at these phases
    std::array<float, 4> fg_phases_{};
    VkDescriptorSetLayout fg_set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout fg_pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline fg_pipe_ = VK_NULL_HANDLE;
    VkDescriptorPool fg_pool_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, 2> fg_sets_{};
    std::array<std::uint64_t, 2> fg_set_timeline_{};
    VkDescriptorSet fg_set_ = VK_NULL_HANDLE; // the one of fg_sets_ naming the current images
    std::uint32_t fg_set_index_ = 0;
    VkQueryPool fg_queries_ = VK_NULL_HANDLE; // begin/end of the generation (pace trace)
    std::array<bool, 4> fg_query_written_{}; // per fg_present_cmds_ slot
    double fg_gpu_busy_us_ = 0.0;         // smoothed GPU time of a bundle's generation
    double fg_gpu_us_sum_ = 0.0;
    std::uint32_t fg_gpu_samples_ = 0;
    bool init_frame_gen();
    void destroy_frame_gen();
    void release_frame_gen_images();
    void fg_images(const std::function<void(vk::Image &, bool shown)> &fn);
    bool ensure_frame_gen_images(std::uint32_t disp_w, std::uint32_t disp_h, std::uint32_t render_w,
                                 std::uint32_t render_h);
    void fg_storage_layout();
    void fg_dispatch(std::uint32_t mode, std::uint32_t layers, std::uint32_t src_slot, VkDeviceAddress params);
    bool fg_capture_pre(vk::Image &color, vk::Image &depth, std::uint32_t disp_w, std::uint32_t disp_h,
                        std::uint32_t render_w, std::uint32_t render_h,
                        std::uint32_t max_disp_w, std::uint32_t max_disp_h,
                        std::uint32_t max_render_w, std::uint32_t max_render_h, float jx, float jy);
    void fg_capture_final(vk::Image &color, bool separate_hud = false);
    void fg_generate(const float *phases, std::uint32_t outs);
    std::uint32_t fg_plan_bundle(std::array<float, kFgBundle> &phases);
    [[nodiscard]] std::int64_t fg_refresh_ns() const noexcept;
    // Auto: how long each shown frame stays on screen (a refresh, or the cap's period where that is longer).
    [[nodiscard]] std::int64_t fg_shown_period_ns() const noexcept;
    bool fg_present_bundle(std::uint64_t scene);
    bool fg_take_present_slot(std::chrono::steady_clock::time_point now, std::chrono::nanoseconds spacing);
    void fg_note_ready(std::chrono::steady_clock::time_point ready) noexcept;
    // The content time a real frame started at `start` draws.
    [[nodiscard]] std::int64_t fg_sample_ns(std::int64_t start) const noexcept;
    void fg_note_auto_ready(std::chrono::steady_clock::time_point now);
    [[nodiscard]] std::chrono::nanoseconds fg_xn_spacing(std::uint32_t frames) const noexcept;
    // The present worker shows every frame, so a busy render lock (GE lists, staging) cannot delay one.
    [[nodiscard]] bool fg_timed(const SubmittedImage &image) const noexcept {
        return native_fg_ >= 1 && image.fg_spacing.count() >= 0 && present_worker_.joinable();
    }
    void reset_frame_gen() noexcept;
    void set_frame_gen_mode(int mode);
    [[nodiscard]] bool frame_gen_active() const noexcept { return native_fg_ >= 1 && fg_sets_[0] != VK_NULL_HANDLE; }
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
        bool texture_mips = false;
        bool linear_override = false;
        bool is_killcam = false;
        std::uint8_t material_id = 0;
        bool poison_water = false;
        bool pack_active = false;
        std::uint32_t tex_mean = 0u;
        std::uint32_t tex_data_hash = 0;
        std::uint32_t tex_clut_hash = 0;
        float uv_xform[4]{1.0f, 1.0f, 0.0f, 0.0f};
    };
    struct PackCacheEntry {
        std::uint32_t slot = 0;
        bool has_mips = false, made_mips = false;
        bool linear_override = false;
        bool pending = false;
        std::uint64_t last_try_frame = 0;
    };
    // Per-frame fast texture-parameter cache (eliminates redundant full-texture hashing when many monsters
    // share textures across hundreds of skinned draw calls) + persistent pack-lookup cache keyed by content hash.
    std::unordered_map<std::uint64_t, FrameTexBinding> frame_tex_cache_;
    std::unordered_map<std::uint64_t, PackCacheEntry> pack_cache_;
    std::unordered_map<std::uint64_t, std::uint32_t> tex_mean_cache_; // content hash -> DrawSetup::tex_mean
    vk::Retirer retirer_; // retired images and buffers of the backend and its subsystems

    vk::Image cpu_display_tex_;
    vk::Image copy_tex_;
    DisplayScratch guest_scratch_{"guest scratch"}, native_scratch_{"native scratch"};
    bool main_has_water_ = false;
    bool main_has_poison_water_ = false;
    vk::Image overlay_tex_;
    bool main_depth_snapped_ = false;
    bool main_water_snapped_ = false;
    vk::RingRef main_water_params_; // the guest frame's water block, reallocated once its ring moved on
    unsigned stale_ring_refs_ = 0;
    bool main_hdr_started_ = false;
    std::uint32_t main_backdrop_target_ = UINT32_MAX;
    bool main_3d_finished_ = false;
    std::uint64_t overlay_gen_ = 0;
    // The performance overlay's panel (LiveSettings::perf).
    vk::Image perf_tex_;
    std::uint64_t perf_gen_ = 0;
    bool perf_visible_ = false;
    std::chrono::steady_clock::time_point perf_published_{};
    std::uint64_t perf_render_ = 0; // the native render the overlay last counted as a real frame
    std::uint64_t overlay_shown_at_ms_ = 0;
    bool overlay_visible_ = false;
    bool overlay_continuous_ = false;
    float overlay_aspect_ = 0.0f;
    std::chrono::steady_clock::time_point last_menu_draw_{};
    // Without a native scene (2D and loading screens) the in-game menu redraws over the last guest frame.
    [[nodiscard]] bool menu_redraws_guest_frame() const noexcept {
        return overlay_visible_ && overlay_continuous_ && last_shown_slot_ != 0 && !last_shown_unlit_;
    }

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
        vk::Image image;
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
    vk::Image killcam_clean_;
    vk::Image killcam_staging_;
    std::uint32_t killcam_clean_target_ = UINT32_MAX;
    bool killcam_clean_valid_ = false;
    KillcamSlot killcam_pinned_{};
    std::array<KillcamSlot, kKillcamSlots> killcam_slots_{};
    std::size_t killcam_next_slot_ = 0;
    std::uint32_t killcam_ram_addr_ = 0;
    std::uint32_t killcam_ram_bpp_ = 4;
    std::uint32_t killcam_ram_stride_ = 512;
    std::uint64_t killcam_ram_verified_frame_ = 0;
    // The killcam images exist only around quests: from a quest HUD until a minute of guest frames after the last
    // one. The post-quest countdown shows the HUD; the slow-motion kill replay, a few seconds long, may not.
    static constexpr std::uint64_t kKillcamQuestGraceFrames = 30u * 60u;
    std::uint64_t killcam_quest_frame_ = 0; // frame_number_ of the latest quest HUD; 0 = none since the release
    [[nodiscard]] bool killcam_wanted() const noexcept {
        return killcam_quest_frame_ != 0u && frame_number_ - killcam_quest_frame_ <= kKillcamQuestGraceFrames;
    }
    [[nodiscard]] int guest_scale() const noexcept { return mhf::guest_scale(scale_); }
    // Keep an extra scale step through 4x without growing the rolling images beyond 4x at 8x rendering.
    [[nodiscard]] std::uint32_t killcam_scale() const noexcept {
        const auto scale = static_cast<std::uint32_t>(guest_scale());
        return std::max(scale / 2u, std::min(4u, (scale * 3u + 2u) / 4u));
    }
    void release_killcam();
    bool frame_had_3d_ = false;
    bool captured_clean_3d_ = false;
    bool lit_3d_this_frame_ = false;
    bool guest_incomplete_ = false;
    unsigned incomplete_frames_ = 0;
    bool guest_unlit_ = false;          // this guest frame skipped lighting because native display replaces it
    std::uint64_t killcam_native_scene_ = 0; // scene of the last native killcam snapshot
    bool killcam_clean_native_ = false;      // killcam_clean_ came from a native frame
    bool native_last_publish_ok_ = false; // the latest guest scene was admitted for native display
    // Guest frames that native rendering will replace: the previous scene was admitted, this one has no
    // framebuffer feedback (killcam, self-sampling), so it will not be shown.
    [[nodiscard]] bool native_presents_guest_scenes() const noexcept {
        return native_last_publish_ok_ &&
               !cur_snap_.unblendable && native_camera_window_.has_value() &&
               std::chrono::steady_clock::now() < native_camera_window_->expires;
    }
    vk::LightingFrameInput cur_light_in_{};
    vk::LightingFrameInput last_light_in_{};
    interpolation::Matrix cur_view_mat_{interpolation::identity()};
    bool has_cur_view_mat_ = false;
    std::vector<SemanticPointLight> cur_vfx_lights_;
    bool lit_moonlit_ = false; // the last lit frame was in a moonlit area (its haze sheets are thinned)
    float batch_world_sum_[3]{0.0f, 0.0f, 0.0f};
    float batch_world_min_[3]{1e20f, 1e20f, 1e20f};
    float batch_world_max_[3]{-1e20f, -1e20f, -1e20f};
    float batch_col_sum_[3]{0.0f, 0.0f, 0.0f};
    std::uint32_t batch_world_cnt_ = 0;
    float batch_skin_min_[3]{1e20f, 1e20f, 1e20f};
    float batch_skin_max_[3]{-1e20f, -1e20f, -1e20f};
    std::uint32_t batch_skin_cnt_ = 0;
    vk::Image vram_rb_img_;
    vk::Buffer vram_rb_buf_;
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
    std::uint32_t batch_skipped_verts_ = 0u;
    [[nodiscard]] bool batch_empty() const noexcept { return batch_.empty() && batch_skipped_verts_ == 0u; }
    void clear_batch() noexcept {
        batch_.clear();
        batch_skipped_verts_ = 0u;
    }
    std::vector<std::uint32_t> decode_buf_;

    // Retained scenes: the one being captured, the active one and the pending one.
    InterpSnapshot cur_snap_;
    InterpSnapshot blend_older_;
    InterpSnapshot blend_newer_;
    std::uint32_t cur_raw_batch_start_ = 0;
    bool cur_draw_eligible_ = false;
    std::uint32_t cur_draw_index_ = 0;

    // 3-slot ring so each 30 Hz scene uploads raw_verts once, and never overwrites a buffer still referenced by an
    // in-flight frame's place_v2.comp.
    SnapRawBuf raw_ring_[3];
    SnapRawBuf native_raw_;
    SnapRawBuf native_raw_staging_;
    SnapRawBuf native_raw_spare_; // staged into while the GPU, behind, still reads the oldest scene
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
    bool native_object_blend_ = true; // MHF_NATIVE_OBJECT_BLEND=0 turns it off
    struct NativeKeyCount {
        std::uint64_t key = 0;
        std::uint32_t count = 0;
    };
    std::vector<NativeKeyCount> native_key_counts_;
    std::array<unsigned, 4> native_pair_counts_{}; // eligible, paired, vertex-paired, bone-SLERP draws of the last pairing
    std::vector<vk::RawGpuVertex> native_pair_prior_raw_; // CPU side of native_raw_prev_ (shadows, motion trace)
    std::uint64_t native_pair_prior_scene_{};
    float native_back_ = 0.0f;                     // the last native frame's blend weight toward the previous scene
    unsigned pace_pair_eligible_ = 0, pace_pair_matched_ = 0, pace_pair_vertex_ = 0, pace_pair_bone_ = 0, pace_pair_late_ = 0;
    std::vector<std::uint32_t> planar_ranges_; // scratch: placed vertex ranges of the open water, for the mirror plane
    // One draw of a retained scene as native placement reads it; the matrices a paired draw blends with live in
    // native_pairs_.
    struct PreparedDraw {
        static constexpr std::uint32_t kUnpaired = UINT32_MAX;
        std::uint32_t old_start = 0;       // first raw vertex in the current scene
        std::uint32_t new_start = 0;       // the partner's first raw vertex, for a vertex pair
        std::uint32_t max_deform_bits = 0; // place_v2's per-vertex step guard, as float bits
        std::uint32_t pair = kUnpaired;    // index into native_pairs_
        bool active = false;               // has vertices
    };
    // A retained scene ready for native placement. Most draws only follow the camera, so a native frame writes one
    // DrawTransform for each distinct view, projection and viewport, and one for each paired draw after those.
    struct PreparedScene {
        std::vector<PreparedDraw> draws;
        std::vector<std::uint32_t> transform_of; // per draw: its DrawTransform, below shared.size() if it is shared
        std::vector<std::uint32_t> shared;       // a draw using each shared DrawTransform
        std::unordered_map<std::uint64_t, std::uint32_t> shared_by_hash; // into shared, while preparing
        std::uint32_t terrain_draw = UINT32_MAX; // the largest scenery draw in world coordinates: the camera's view
    };
    // A draw paired with the same draw in the previous scene. Native pairs run backwards: eye_old is the current draw,
    // eye_new its previous-scene partner and prev_view the partner's view, both carried into the current camera's eye
    // space.
    // A skinned draw's eye-space bones in both scenes, decomposed for the native frames' quaternion blend.
    struct PairBones {
        std::uint8_t count = 0;
        std::array<bones::DecomposedBone, 8> older{};
        std::array<bones::DecomposedBone, 8> newer{};
    };
    struct NativePair {
        std::uint32_t draw = 0;      // index in the current scene
        std::uint32_t prior_draw = 0; // its partner's index in the previous scene
        std::uint32_t prior = PreparedDraw::kUnpaired; // the partner's own pair, in native_prior_pairs_
        std::uint32_t new_start = 0; // with has_vertex_pair
        bool has_rigid = false;      // rm holds the motion from eye_old to eye_new
        bool has_vertex_pair = false;
        bool has_inv_world_old = false;
        bool eye_fixed = false; // given in eye space and the same in both scenes (an area's tint): stays with the camera
        bool unique_skin = false; // the only skinned instance of its mesh in both scenes
        std::uint32_t bones = PreparedDraw::kUnpaired; // in the scene's PairBones; a mesh's draws come in runs that share them
        std::uint32_t skin_start = 0; // with bones
        interpolation::Matrix eye_old{};
        interpolation::Matrix eye_new{};
        interpolation::Matrix inv_world_old{};
        interpolation::Matrix prev_view{};
        interpolation::RigidMotion rm{};
    };
    // A shared transform as the frame being recorded placed it.
    struct PlacedView {
        interpolation::Matrix to_eye; // from raw vertices
        const interpolation::Matrix *projection; // in blend_older_ or the native sample
    };
    struct IndirectGroupScratch {
        std::uint32_t first_batch = 0;
        std::uint32_t count = 0;
        std::uint32_t group_id = 0;
        std::uint32_t cmd_base = 0;
        VkDeviceAddress params_base_addr = 0;
    };
    struct WaterIndirectGroupScratch {
        std::uint32_t rep_batch = 0;
        std::uint32_t count = 0;
        std::uint32_t group_id = 0;
        std::uint32_t cmd_base = 0;
        VkDeviceAddress params_base_addr = 0;
    };
    std::vector<PlacedView> placed_views_; // of this native frame, one for each prepared_.shared
    std::vector<cull::Frustum> scene_frusta_;
    std::vector<IndirectGroupScratch> scene_indirect_groups_;
    std::vector<WaterIndirectGroupScratch> scene_water_replay_groups_;
    std::vector<WaterIndirectGroupScratch> scene_water_planar_groups_;
    std::vector<std::uint32_t> scene_water_replay_indices_;
    std::vector<std::uint32_t> scene_water_planar_indices_;
    PreparedScene prepared_;         // the active scene
    PreparedScene pending_prepared_; // the staged one
    std::vector<NativePair> native_pairs_;        // the active scene's pairs; prepared_.draws index them
    std::vector<NativePair> native_prior_pairs_;  // the scene's before it: where a frame drawn before the tick had them
    interpolation::Matrix native_pair_camera_{interpolation::identity()}; // that scene's eye space to the active one's
    interpolation::Matrix native_pair_result_camera_{interpolation::identity()}; // written by native_pair_job_
    std::vector<NativePair> native_pair_results_; // written by native_pair_job_, copied into native_pairs_
    // The bones of native_pairs_, native_prior_pairs_ and native_pair_results_.
    std::vector<PairBones> native_pair_bones_, native_prior_pair_bones_, native_pair_bone_results_;
    [[nodiscard]] const NativePair *native_pair(const PreparedDraw &draw) const noexcept {
        return draw.pair < native_pairs_.size() ? &native_pairs_[draw.pair] : nullptr;
    }
    [[nodiscard]] const NativePair *native_prior_pair(const NativePair &pair) const noexcept {
        return pair.prior < native_prior_pairs_.size() && !native_prior_pairs_[pair.prior].eye_fixed
                   ? &native_prior_pairs_[pair.prior] : nullptr;
    }
    std::chrono::steady_clock::time_point native_pair_launched_{}, native_pair_deferred_{};
    // Persistent single-slot worker for pair_native_draws (replaces 30 Hz std::async OS thread spawn/join).
    struct NativePairWorker {
        std::mutex mutex;
        std::condition_variable_any cv;
        std::function<std::uint64_t()> task;
        std::uint64_t result = 0;
        bool has_job = false;
        bool done = false;
        std::jthread thread;

        void stop() {
            if (thread.joinable()) {
                thread.request_stop();
                cv.notify_all();
                thread.join();
            }
        }
        bool valid() {
            std::lock_guard lock(mutex);
            return has_job;
        }
        bool is_ready() {
            std::lock_guard lock(mutex);
            return !has_job || done;
        }
        void wait() {
            std::unique_lock lock(mutex);
            cv.wait(lock, [this] { return !has_job || done; });
        }
        std::uint64_t get() {
            std::unique_lock lock(mutex);
            cv.wait(lock, [this] { return !has_job || done; });
            has_job = false;
            done = false;
            return result;
        }
        void start(std::function<std::uint64_t()> fn) {
            {
                std::unique_lock lock(mutex);
                cv.wait(lock, [this] { return !has_job || done; });
                task = std::move(fn);
                has_job = true;
                done = false;
                if (!thread.joinable()) {
                    thread = std::jthread([this](std::stop_token st) {
                        set_thread_name("mhf-pair");
                        std::unique_lock lk(mutex);
                        while (cv.wait(lk, st, [this] { return static_cast<bool>(task); })) {
                            auto job = std::move(task);
                            task = nullptr;
                            lk.unlock();
                            const std::uint64_t r = job();
                            lk.lock();
                            result = r;
                            done = true;
                            cv.notify_all();
                        }
                    });
                }
            }
            cv.notify_one();
        }
    };
    NativePairWorker native_pair_job_; // last: stops and joins before the members it reads go
    int raw_old_slot_ = -1;
    int raw_next_slot_ = 0;


    RenderTarget interp_rt_;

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

// Separate dynamic rendering instances need an explicit dependency even
// when their attachment layouts stay the same.
inline void sync_rendering_attachments(VkCommandBuffer cmd) {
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

inline void set_placement_viewport(vk::DrawTransform &tr, const std::array<float, 8> &vp, bool reversed_z = false) {
    tr.vp_scale[0] = vp[0];
    tr.vp_scale[1] = vp[1];
    tr.vp_scale[2] = reversed_z ? -vp[2] : vp[2];
    tr.vp_scale[3] = 0.0f;
    tr.vp_center[0] = vp[3] - vp[6];
    tr.vp_center[1] = vp[4] - vp[7];
    tr.vp_center[2] = reversed_z ? (65535.0f - vp[5]) : vp[5];
    tr.vp_center[3] = 1.0f;
}

} // namespace mhf::psp::vkimpl
