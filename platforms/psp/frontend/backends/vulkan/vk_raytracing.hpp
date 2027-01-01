#pragma once

// Ultra-Efficient Hardware Ray-Traced Sun Shadows via VK_KHR_ray_query + Partitioned Static/Dynamic BLAS.
// Inspired by Clustered/Partitioned TLAS design:
// - Static zone terrain BLAS is built ONCE per zone (cached by vertex count & content hash, PREFER_FAST_TRACE).
// - Dynamic character BLAS (skinned hunter/monsters only) is rebuilt once per 30 Hz frame (PREFER_FAST_BUILD).
// - 2-instance TLAS traces 1 terminate-on-first-hit ray per half-res pixel (< 0.5 ms on RDNA 3.5+/RTX).
// - Zero VRAM allocated and zero GPU commands recorded when disabled or unsupported!

#include "vk_context.hpp"
#include "vk_descriptors.hpp"
#include "vk_lighting.hpp"
#include "vk_resources.hpp"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace mhf::psp::vk {

// TLAS instance masks. Shadow, AO and god-ray rays trace only the dynamic instance (kRtMaskDynamic); GI rays both.
inline constexpr std::uint8_t kRtMaskDynamic = 0x01u;
inline constexpr std::uint8_t kRtMaskStatic = 0x02u;

struct RtVertex {
    float x, y, z;
};
static_assert(sizeof(RtVertex) == 12);

struct RtStaticBatch {
    std::uint32_t v_offset = 0u;
    std::uint32_t v_count = 0u;
};

// Up to 64 triangles of one draw for the dynamic BLAS. Matches rt_place.comp.
struct RtPlaceChunk {
    std::uint32_t raw_first = 0u;
    std::uint32_t triangles = 0u;
    std::uint32_t out_first = 0u;
};
static_assert(sizeof(RtPlaceChunk) == 12);

struct RtPlacePush {
    VkDeviceAddress raw_verts_old = 0;
    VkDeviceAddress raw_verts_new = 0;
    VkDeviceAddress transforms = 0;
    VkDeviceAddress transform_of = 0;
    VkDeviceAddress skin_verts = 0;
    VkDeviceAddress bone_palettes = 0;
    VkDeviceAddress chunks = 0;
    VkDeviceAddress out_verts = 0; // filled by update_bvh
    float eye_to_world[12]{};      // 3x4 rows, to the world of update_bvh's view
    float phase = 0.0f;
    std::uint32_t chunk_count = 0u;
};
static_assert(sizeof(RtPlacePush) == 120);

// Dynamic meshes update_bvh places on the GPU, from a retained scene's raw vertices.
struct RtPlacedMeshes {
    RtPlacePush push{};
    std::uint32_t triangles = 0u;
};

struct alignas(16) RtShadowParams {
    float inv_view[16]{};
    float proj_info[4]{};
    float vz_and_size[4]{};
    float sun_dir_world[4]{};
    std::uint32_t out_slots[4]{}; // x = out_w, y = out_h, z = depth_slot, w = frame_idx
    VkDeviceAddress lights_bda = 0;
    std::uint32_t light_count = 0u;
    // bit0 = is_cave, bit1 = godrays, bit2 = MHF_VK_DEBUG_RTALBEDO view, bit3 = albedo set,
    // bit4..bit8 = probe GI (gi_bda set): bit4 = MHF_VK_DEBUG_RTGI=1 view, bit5 = write the GI factor,
    // bit6 = MHF_VK_DEBUG_RTGI=2 view, bit7 = MHF_VK_DEBUG_RTGI=3 view, bit8 = contact rays (vkRtGiContact)
    // bit9 = rotate shadow samples for temporal filtering, bit10 = full contact GI coverage (debug)
    std::uint32_t flags = 0u;
    VkDeviceAddress albedo_bda = 0; // static BLAS triangle albedo (RGBA8 sRGB), indexed by primitive
    VkDeviceAddress gi_bda = 0;     // this frame's RtGiParams
};
static_assert(sizeof(RtShadowParams) == 160);

// Probe GI parameters (rt_gi_common.glsl's RtGiParams).
struct alignas(16) RtGiParams {
    float ray_rot[12]{};              // 3 columns (xyz, pad): random rotation of the probe ray set
    float sun_dir[4]{};               // xyz = direction to the sun (world), w = 1 when the sun lights hits
    float sun_rgb[4]{};               // linear sun radiance
    float sky_rgb[4]{};               // linear sky radiance
    std::int32_t origin_cell[4]{};    // xyz = the grid's lowest world cell
    std::uint32_t dims[4]{};          // xyz = probes per axis, w = update divisor
    float grid[4]{};                  // x = spacing (cm), y = hysteresis, z = ray length (cm), w = strength
    std::uint32_t phase[4]{};         // x = update phase, y = epoch, z = flags (bit0 = albedo set), w = lights
    VkDeviceAddress irr_bda = 0;
    VkDeviceAddress depth_bda = 0;
    VkDeviceAddress state_bda = 0;
    VkDeviceAddress albedo_bda = 0;
    VkDeviceAddress static_vtx_bda = 0;
    VkDeviceAddress dyn_vtx_bda = 0;
    VkDeviceAddress avg_bda = 0;      // GiAvgBuf: the lit-surface probes' average (rt_gi_reduce.comp)
    std::uint32_t pad[2]{};
    struct Light {
        float pos_radius[4]; // xyz = world position (cm), w = radius (cm)
        float color[4];      // rgb = linear colour x intensity
    };
    static constexpr std::uint32_t kMaxLights = 16u;
    Light lights[kMaxLights]{};       // the game's dynamic point lights, in world space
};
static_assert(sizeof(RtGiParams) == 736);

// The light a probe ray's hit receives (linear), from the lighting pipeline's mood.
struct RtGiLight {
    float sun_dir_world[3]{0.0f, 1.0f, 0.0f};
    float sun_rgb[3]{};
    float sky_rgb[3]{};
    bool sun = true;       // false in caves
    float strength = 0.6f; // how far the composite moves the game's ambient toward the probes' (0..1)
    bool apply = true;     // false: update the probes only (a debug view shows them)
    bool rays = false;     // also trace one GI ray per pixel (needs the lighting pass's temporal resolve)
    const ViewPointLight *lights = nullptr; // the frame's dynamic point lights (view space, +Y down)
    std::uint32_t light_count = 0u;
};

class RayTracedShadows {
public:
    static constexpr int kRingSlots = 2; // matches VkBackend::kFramesInFlight

    // `static_slots`: static BLAS copies kept so a rebuild never touches one an in-flight frame uses (1 when the
    // caller's previous frame has always retired before the next records). Grown or resized buffers, structures and
    // the output image go to `retirer`, which must outlive this object.
    bool init(const Context &ctx, VkDescriptorSetLayout bindless_layout, Retirer &retirer,
              int static_slots = kRingSlots);
    void shutdown(const Context &ctx, BindlessDescriptors &desc);

    [[nodiscard]] bool ready() const noexcept { return pipe_ != VK_NULL_HANDLE; }
    [[nodiscard]] bool valid() const noexcept { return tlas_valid_[last_slot_] && out_.bindless_slot != 0u; }
    [[nodiscard]] std::uint32_t shadow_slot() const noexcept { return valid() ? out_.bindless_slot : 0u; }
    [[nodiscard]] VkImage shadow_image() const noexcept { return valid() ? out_.image : VK_NULL_HANDLE; }
    [[nodiscard]] VkImage gi_image() const noexcept { return (valid() && gi_written_) ? gi_out_.image : VK_NULL_HANDLE; }
    [[nodiscard]] bool has_pending_gi() const noexcept { return gi_params_for_trace_ != 0u; }
    void mark_post_barrier_done() noexcept {
        if (out_.image != VK_NULL_HANDLE) out_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (gi_written_ && gi_out_.image != VK_NULL_HANDLE) gi_out_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (refl_written_ && refl_out_.image != VK_NULL_HANDLE) refl_out_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    }

    void invalidate() noexcept {
        for (int i = 0; i < kRingSlots; ++i) tlas_valid_[i] = false;
    }

    void invalidate_mat_view(VkImageView view) noexcept {
        if (view == VK_NULL_HANDLE) return;
        for (auto &e : mat_cache_) {
            if (e.view == view) e.view = VK_NULL_HANDLE;
        }
    }

    void reset_zone_cache() noexcept {
        zone_chunks_.clear();
        zone_static_verts_.clear();
        zone_static_albedo_.clear();
        static_limit_reported_ = false;
        zone_candidates_.clear();
        candidate_count_ = 0;
        ++zone_static_gen_;
        active_static_slot_ = -1; // the old zone's BLAS
        empty_static_frames_ = 0u;
        has_last_cam_ = false;
        ++gi_epoch_; // the probes' irradiance belongs to the old zone
    }

    // Updates Partitioned Static + Dynamic BLAS and 2-instance TLAS for `frame_slot` (0..2, guaranteed GPU-idle).
    // Static zone chunks are accumulated persistently per zone so PSP CPU frustum culling never pops off-screen shadows!
    // `static_to_trace` (column-major, or nullptr when they already are) takes `static_verts` into the world the
    // trace and `view_mat` use. `static_albedo` holds one RGBA8 colour per `static_verts` triangle; the zone cache
    // keeps it in BLAS order. `placed`, when it has triangles, is the dynamic BLAS instead of `dyn_verts`.
    bool update_bvh(VkCommandBuffer cmd, const Context &ctx, int frame_slot,
                    const std::vector<RtVertex> &static_verts,
                    const std::vector<RtStaticBatch> &static_batches,
                    const std::vector<std::uint32_t> &static_albedo,
                    const std::vector<RtVertex> &dyn_verts,
                    const float view_mat[16],
                    const float static_to_trace[16],
                    bool check_static = true, const RtPlacedMeshes &placed = {});

    // Static triangles put into a BLAS since the last call (the frame log).
    [[nodiscard]] std::uint32_t take_static_triangles_built() noexcept { return std::exchange(static_built_, 0u); }

    // Updates this frame's share of the probe GI grid around the camera of `view_mat` (the probe trace; needs this
    // slot's TLAS from update_bvh). The next trace() in the frame can show the probes (MHF_VK_DEBUG_RTGI=1).
    // `full_w` x `full_h` is the frame trace() will run at (alloc_full_* is the ceiling allocation under DRS).
    bool update_gi(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc, VkDescriptorSet bindless_set,
                   int frame_slot, std::uint32_t full_w, std::uint32_t full_h, const float view_mat[16],
                   const RtGiLight &light, void *params_cpu, VkDeviceAddress params_bda,
                   std::uint32_t alloc_full_w = 0, std::uint32_t alloc_full_h = 0);
    // MHF_VK_DEBUG_RTGI: 0 off, 1 the probes' irradiance, 2 the ambient factor the composite applies, 3 probe states,
    // 4 the resolved factor, 5 the resolved factor with contact rays at every half-resolution texel.
    [[nodiscard]] static int gi_debug_view() noexcept;
    // The half-res probe GI output (lighting_composite's rt_gi) of the last trace(), 0 when it wrote none.
    [[nodiscard]] std::uint32_t gi_slot() const noexcept { return gi_written_ ? gi_out_.bindless_slot : 0u; }
    // Whether that output holds per-pixel GI rays (one sample a frame, to accumulate), and its active/alloc size.
    [[nodiscard]] bool gi_rays() const noexcept { return gi_written_ && gi_rays_; }
    [[nodiscard]] std::uint32_t gi_width() const noexcept { return active_hw_ != 0u ? active_hw_ : gi_out_.width; }
    [[nodiscard]] std::uint32_t gi_height() const noexcept { return active_hh_ != 0u ? active_hh_ : gi_out_.height; }
    [[nodiscard]] std::uint32_t alloc_gi_width() const noexcept { return gi_out_.width; }
    [[nodiscard]] std::uint32_t alloc_gi_height() const noexcept { return gi_out_.height; }
    // Point lights the last update_gi gave the probes (trace logs).
    [[nodiscard]] std::uint32_t gi_light_count() const noexcept { return gi_lights_; }
    // BDA of the current frame's RtGiParams written by update_gi() and consumed by trace(), 0 when probe GI is off.
    [[nodiscard]] VkDeviceAddress gi_params_bda() const noexcept { return gi_written_ ? last_gi_params_bda_ : 0u; }
    // Half-res RGBA16F selective RT specular reflections of the last trace(), 0 when off/unavailable.
    [[nodiscard]] std::uint32_t refl_slot() const noexcept { return refl_written_ ? refl_out_.bindless_slot : 0u; }
    [[nodiscard]] VkImage refl_image() const noexcept { return refl_written_ ? refl_out_.image : VK_NULL_HANDLE; }

    // Traces unified half-res RGBA8 hardware RT lighting (R=sun shadow, G=point-light shadow, B=RTAO, A=god-ray vis)
    // and optional half-res RGBA16F selective RT specular reflections for verified Metal and wet Wood.
    bool trace(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
               VkDescriptorSet bindless_set, int frame_slot, std::uint32_t full_w, std::uint32_t full_h,
               std::uint32_t depth_slot, const float view_mat[16], const LightingFrameInput &in,
               const float sun_dir_world[3], bool is_cave, bool want_godrays,
               VkDeviceAddress lights_bda, std::uint32_t light_count,
               void *params_cpu, VkDeviceAddress params_bda,
               bool defer_post_barrier = false,
               VkImageView mat_id_view = VK_NULL_HANDLE, bool wet_outdoors = false,
               std::uint32_t alloc_full_w = 0, std::uint32_t alloc_full_h = 0);

private:
    struct BlasSlot {
        VkAccelerationStructureKHR as = VK_NULL_HANDLE;
        Buffer as_buf; // stores `as`
        Buffer vtx_buf;
        Buffer albedo_buf; // static slots only: one RGBA8 per triangle
        VkDeviceAddress device_addr = 0;
        std::uint64_t cached_gen = 0;
        std::uint64_t last_used_seq = 0;
        std::uint32_t cached_tris = 0;
        void destroy_now(const Context &ctx) noexcept;
    };

    // Keeps `b` at least `needed` bytes (and `min_alloc`); a buffer that is too small is retired, since the recording
    // may already use it, and replaced with one 1.5x the size.
    bool ensure_buf(const Context &ctx, Buffer &b, const char *name, VkDeviceSize needed, VkBufferUsageFlags usage,
                    bool host_visible, VkDeviceSize min_alloc = 256u);
    // Room for the vertices of `triangles` in `slot`, for build_blas.
    bool ensure_vertices(const Context &ctx, BlasSlot &slot, std::uint32_t triangles, VkDeviceSize min_alloc);
    // Builds `slot` from the vertices in its buffer.
    bool build_blas(VkCommandBuffer cmd, const Context &ctx, BlasSlot &slot, Buffer &scratch, std::uint32_t tri_count,
                    VkBuildAccelerationStructureFlagsKHR flags, VkDeviceSize min_as_alloc);
    bool ensure_output(const Context &ctx, BindlessDescriptors &desc, std::uint32_t hw, std::uint32_t hh);
    void refresh_rt_set(const Context &ctx, int fs);
    // Counts a game frame on which the chunk of shape `shape` was drawn at `anchor` (trace space); true once it is
    // static enough to join the zone.
    bool seen_enough(std::uint64_t shape, const RtVertex &anchor);
    // True when the zone already holds a chunk of shape `shape` at `anchor` (trace space).
    [[nodiscard]] bool in_zone(std::uint64_t shape, const RtVertex &anchor) const;
    // Copies the zone albedo of the triangles `slot` was just built from into its host-visible albedo buffer.
    bool upload_albedo(const Context &ctx, BlasSlot &slot);

    VkDescriptorSetLayout rt_set_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool rt_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet rt_sets_[kRingSlots]{};
    VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    VkPipelineLayout place_layout_ = VK_NULL_HANDLE;
    VkPipeline place_pipe_ = VK_NULL_HANDLE; // rt_place.comp
    VkPipeline gi_pipe_ = VK_NULL_HANDLE; // rt_gi_probes.comp, same layout as pipe_

    // Persistent per-zone static chunk cache (prevents PSP frustum culling from popping off-screen building/tree shadows).
    // Chunks are keyed by their shape (the vertices relative to the first) and placed by their first vertex, the
    // anchor, so the float noise the trace-space transform leaves (a few tenths of a unit) never splits a chunk.
    std::unordered_map<std::uint64_t, std::vector<RtVertex>> zone_chunks_; // shape -> anchors of the zone's chunks
    std::vector<RtVertex> trace_scratch_; // this frame's static vertices in the trace's world
    std::vector<RtVertex> zone_static_verts_;
    std::vector<std::uint32_t> zone_static_albedo_; // one per zone_static_verts_ triangle
    // Chunks not yet in the zone: one joins after it is drawn unchanged on kFramesToConfirm game frames, so a moving
    // prop the game draws without skinning (birds, drifting leaves) never fills the cache with its every position.
    struct Sighting {
        RtVertex anchor{};
        std::uint64_t last_frame = 0;
        std::uint32_t frames = 0;
    };
    std::unordered_map<std::uint64_t, std::vector<Sighting>> zone_candidates_; // shape -> sightings
    std::size_t candidate_count_ = 0;
    std::uint64_t static_frame_ = 0; // counts the update_bvh calls that check the static chunks
    std::uint64_t zone_static_gen_ = 1u;
    std::uint32_t empty_static_frames_ = 0u;
    std::uint32_t static_built_ = 0u;
    std::uint64_t static_built_frame_ = 0u; // static_frame_ of the newest build
    float last_cam_world_[3]{};
    bool has_last_cam_ = false;
    bool static_limit_reported_ = false;

    BlasSlot static_blas_[kRingSlots]{};
    int active_static_slot_ = -1;
    int static_slots_ = kRingSlots;
    std::uint64_t use_seq_ = 10u;

    BlasSlot dyn_blas_[kRingSlots]{};
    VkAccelerationStructureKHR tlas_[kRingSlots]{};
    Buffer tlas_buf_[kRingSlots]{};
    Buffer inst_buf_[kRingSlots]{};
    VkDeviceSize scratch_alignment_ = 1;
    Buffer scratch_buf_[kRingSlots]{}; // shared by the BLAS and TLAS builds of one slot, with barriers between
    bool tlas_valid_[kRingSlots]{};
    VkDeviceAddress tlas_albedo_[kRingSlots]{}; // albedo of the static BLAS each TLAS holds (0 = none)
    VkDeviceAddress tlas_static_vtx_[kRingSlots]{}; // vertices of the static BLAS each TLAS holds (0 = none)
    VkDeviceAddress tlas_dyn_vtx_[kRingSlots]{};    // vertices of the dynamic BLAS each TLAS holds (0 = none)
    bool rt_desc_dirty_[kRingSlots]{true, true};
    int last_slot_ = 0;

    // Probe GI grid (rt_gi_common.glsl). Device-local, shared by both slots: each update orders after the last.
    Buffer gi_irr_;
    Buffer gi_depth_;
    Buffer gi_state_;
    Buffer gi_avg_;
    VkPipeline gi_reduce_pipe_ = VK_NULL_HANDLE;
    bool gi_apply_ = false;   // this frame's update_gi asked the composite to use the probes
    bool gi_written_ = false; // the last trace() wrote gi_out_
    bool gi_rays_ = false;    // this frame's update_gi asked for per-pixel GI rays
    std::uint32_t gi_lights_ = 0u;
    bool gi_cleared_ = false;
    std::int32_t gi_epoch_ = 1;
    std::uint32_t gi_frame_ = 0u;
    VkDeviceAddress gi_params_for_trace_ = 0; // set by update_gi, read by this frame's trace()
    bool gi_barrier_pending_ = false;
    VkDeviceAddress last_gi_params_bda_ = 0;  // valid for downstream passes (e.g. froxel fog) after trace()

    Retirer *retirer_ = nullptr;
    Image out_; // half-res RGBA8 result, shared by both slots; lighting samples its bindless slot
    Image gi_out_; // half-res RGBA8 probe GI ambient factor (rt_shadows.comp's u_rt_gi_out), as out_
    Image refl_out_; // half-res RGBA16F selective specular reflection (rt_shadows.comp's u_rt_refl_out)
    std::uint32_t active_hw_ = 0u, active_hh_ = 0u;
    bool refl_written_ = false;
    VkDescriptorSetLayout mat_set_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool mat_pool_ = VK_NULL_HANDLE;
    static constexpr std::size_t kMatSetCache = 16u;
    struct MatSetEntry {
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet set = VK_NULL_HANDLE;
    };
    MatSetEntry mat_cache_[kMatSetCache]{};
    std::size_t mat_cache_next_ = 0u;
    VkDescriptorSet get_or_bind_mat_set(const Context &ctx, VkImageView view);
};

} // namespace mhf::psp::vk
