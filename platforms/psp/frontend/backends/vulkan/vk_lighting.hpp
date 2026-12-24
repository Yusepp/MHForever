#pragma once

// Vulkan 1.3+ Compute Lighting & Atmosphere Pipeline:
// - Half-res multi-bounce horizon GTAO + two-scale contact/projected sun shadows + bilateral denoise
// - Fog: 3D froxel volume (vk_froxel_fog) or analytic height fog, plus the half-res Swamp ground mist
// - Quarter-res 13-tap Karis emissive bloom, SSGI-lite indirect bounce, Kawase blur & 4x2 dynamic flash
// - Full-res unified composite (AO, hemisphere bounce, specular/rim, fog, bloom, vignette, debanding)
// - Full-res pre-HUD FXAA 3.11 edge anti-aliasing (fxaa_prehud.comp)
//
// Runs strictly after 3D draws and BEFORE 2D HUD draws (both on the game's 30 Hz frames and native frames),
// so HUD/UI/menus stay crisp and the 4x HUD-free killcam captures the enhanced lighting too.

#include "vk_context.hpp"
#include "vk_descriptors.hpp"
#include "vk_froxel_fog.hpp"
#include "vk_grading.hpp"
#include "vk_resources.hpp"
#include "../gpu_common.hpp"
#include "texture_pack.hpp"
#include "weather_wind.hpp"
#include "lighting_zone.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace mhf::psp::vk {

// The average colour (0..1) of a texture as the game uploaded it; false if it cannot be read.
bool texture_mean_rgb(const textures::TextureFacts &f, const textures::MemoryReader &reader, float out[3]);

enum class BiomeKind : std::uint8_t {
    DefaultOutdoor = 0,
    PokkeVillage,
    SnowyPeak,
    IceCave,
    CozyIndoor,
    DarkCave,
    Desert,
    DesertSandstorm,
    ForestHills,
    GreatForest,
    Jungle,
    Swamp,
    Volcano,
    Tower,
    FortressSiege,
    Arena,
};

struct alignas(16) ViewPointLight {
    float pos_radius[4]{};      // xyz = view-space pos (+Y down, -Z forward), w = radius
    float color_intensity[4]{}; // rgb = linear HDR color, w = intensity
};
static_assert(sizeof(ViewPointLight) == 32);

// For the temporal filter: rows of prev_from_curr (3x4) and the previous projection's proj00/proj11.
struct TemporalReprojection {
    float rows[3][4]{};
    float prev_p00 = 1.35f, prev_p11 = 2.40f;
    VkImage motion_image = VK_NULL_HANDLE;
    VkImageView motion_view = VK_NULL_HANDLE;
    std::uint32_t obj_motion_slot = 0; // render-res eye-space object motion to the previous frame (0 = camera only)
};

// A ping-pong pair of history images for one temporal resolve, each with its storage set (sets are the
// owner's; images are created on first use and recreated on a size change).
struct TemporalHistory {
    std::array<Image, 2> images;
    std::array<VkDescriptorSet, 2> sets{};
    std::uint32_t cur = 0; // the image written next
    bool valid = false;    // images[cur ^ 1] holds the previous dispatch's result

    [[nodiscard]] Image &out() noexcept { return images[cur]; }
    [[nodiscard]] const Image &in() const noexcept { return images[cur ^ 1u]; }
    [[nodiscard]] VkDescriptorSet out_set() const noexcept { return sets[cur]; }
    bool ensure(const Context &ctx, BindlessDescriptors &desc, const char *name, std::uint32_t w, std::uint32_t h,
                VkFormat format);
    void advance() noexcept { valid = true; cur ^= 1u; }
    void destroy(const Context &ctx, BindlessDescriptors &desc);
};

struct alignas(16) LightingComputeParams {
    float proj_info[4]{};         // x = 1/proj00, y = 1/proj11, z = proj10, w = proj14
    float vz_and_size[4]{};       // x = vz_scale, y = vz_center, z = full_w, w = full_h
    float sun_dir_view[4]{};      // xyz = normalized sun dir (+Y down view), w = is_cave (0 or 1)
    float sun_screen[4]{};        // xy = sun UV in [0,1], z = sun_facing [0,1], w = frame_jitter
    float shadow_tint[4]{};       // rgb = biome/sky shadow tint, a = ao_strength
    float fog_color[4]{};         // rgb = biome/PSP fog color, a = fog_density
    float scatter_color[4]{};     // rgb = volumetric sun scatter color, a = scatter_strength
    float bloom_rim[4]{};         // x = bloom_threshold, y = bloom_strength, z = rim_strength, w = key_strength
    float world_up_view[4]{};     // xyz = normalized world-up (+Y down view), w = ssgi_strength
    float ground_bounce[4]{};     // rgb = biome ground/magma bounce tint, a = hemi_strength
    float spec_contact[4]{};      // x = spec_strength, y = spec_gloss, z = contact_shadow_str, w = vibrance
    std::uint32_t tex_slots[4]{}; // x = color_slot, y = depth_slot, z = gtao_slot, w = vol_slot
    std::uint32_t aux_slots[4]{}; // x = bloom_slot, y = linear_sampler, z = out_w, w = out_h
    std::uint32_t ext_slots[4]{}; // x = ssgi_slot, y = gtao_raw/flash_slot, z = biome_id, w = flags (bits 16..19 = MHF_VK_DEBUG_LIGHTING)
    std::uint32_t phase1_slots[4]{}; // x = gbuf_normal_slot, y = exposure_slot, z = hdr_flags (bit0=hdr, bit1=exp_reset), w = ground weather (0 absent, 1..1025)
    VkDeviceAddress lights_bda{0};
    std::uint32_t light_count{0};
    std::uint32_t lights_pad{0};
    float shadow_from_view[16]{}; // column-major: PSP view (+Y up) -> shadow clip space
    std::uint32_t shadow_info[4]{}; // x = shadow_map_slot, y = nearest_sampler, z = rt_shadow_slot, w = noise3d_slot
    float inv_view[16]{};           // column-major: PSP view (+Y up) -> world space (cm)
    float env_time[4]{};            // x = elapsed_sec, y = cam_world_y, z = vapor_strength, w = has_inv_view
    float ground_fog_info[4]{};     // x = fluid_origin_x, y = ground_floor_y, z = fluid_origin_z, w = fluid_world_size
    float mist_shape[4]{};          // x = base_h_cm, y = surge_h_cm, z = base_dens, w = surge_dens
    float mist_tint[4]{};           // rgb = multiplicative mist tint, w = mist_enabled (1.0 or 0.0)
    float ground_hf_info[4]{};      // x = hf_origin_x, y = hf_origin_z, z = hf_cell_size, w = hf_grid_n (64.0 or 0.0)
    float snow_grid_info[4]{};      // x = snow_origin_x, y = snow_origin_z, z = snow_world_size, w = snow_enabled
    float mist_motion[4]{};         // x = seconds since the ground-mist fluid last stepped, y = half-res mist slot,
                                    // z = temporal debug history slot, w = sun penumbra scale (biome, storm)
    std::uint32_t grade_info[4]{};  // x = grade LUT atlas slot (0 = no grading), y = LUT row A | row B << 8 |
                                    // rows << 16, z = weight of B (0..65535), w = overlay row | weight << 16
    std::uint32_t rt_gi[4]{};       // x = half-res GI output slot (0 = off), y = 1: temporal resolve, z = debug view,
                                    // w = raw RT shadow slot for volumetric visibility (0 = off)
};
static_assert(sizeof(LightingComputeParams) == 544);

struct alignas(16) SnowDeformParams {
    float grid_info[4]{};            // origin_x, origin_z, world_size, heal_rate
    std::int32_t shift_and_flags[4]{}; // shift_tx, shift_tz, prev_slot, reset_flag
    std::uint32_t counts[4]{};       // stamp_count, grid_size, 0, 0
    float stamp_pos_rad[16][4]{};    // world_x, world_z, radius_cm, depth
    float stamp_dir_kind[16][4]{};   // dir_x, dir_z, length_cm, is_boot
};
static_assert(sizeof(SnowDeformParams) == 560);

struct alignas(16) WeatherParams {
    float view[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float cam_pos_time[4]{};     // xyz = camera world pos (cm), w = elapsed_sec (120 Hz)
    float cam_right_kind[4]{};   // xyz = camera world right, w = float(weather_kind: 1..5)
    float cam_up_intensity[4]{}; // xyz = camera world up, w = intensity (0..1)
    float wind_flash[4]{};       // xyz = wind velocity (cm/s), w = lightning_flash (0..1)
    float proj_info[4]{};        // x = 1/p00, y = 1/p11, z = p10, w = p14
    float vz_and_size[4]{};      // x = vz_scale, y = vz_center, z = full_w, w = full_h
    float tint_and_floor[4]{};   // rgb = base weather tint (sRGB), w = ground floor_y (cm)
    std::uint32_t slots[4]{};    // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = instance_count
    float wind_offset[4]{};      // xyz = the wind's drift so far (cm, integrated on the CPU), w = 0
};
static_assert(sizeof(WeatherParams) == 208);

struct alignas(16) CombatVfxParams {
    float view[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float proj_info[4]{};
    float vz_and_size[4]{};
    float time_and_count[4]{};   // x = elapsed_sec, y = float(hit_count), z = 0, w = 0
    std::uint32_t slots[4]{};    // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = 0
    float hit_pos_age[8][4]{};   // xyz = world impact pos, w = age_sec
    float hit_dir_str[8][4]{};   // xyz = spray dir, w = strength
    float hit_col_kind[8][4]{};  // rgb = tint (sRGB), w = float(kind) + (heavy ? 16 : 0)
};
static_assert(sizeof(CombatVfxParams) == 512);

// Matches gathering_cue_common.glsl.
struct alignas(16) GatheringCueParams {
    float view[16]{};
    float inv_view[16]{};
    float proj_info[4]{};
    float vz_and_size[4]{};
    float time_and_level[4]{};   // x = elapsed_sec, y = 1 subtle or 2 clear, z = 1 in the dark, w = 0
    float glow[4]{};             // rgb = colour of the light in the cracks
    std::uint32_t slots[4]{};    // x = depth slot, y = has material IDs, z = instances, w = spots
    float spots[SceneCamera::kMaxGatheringSpots][4]{}; // xyz = world position, w = its number of lines, 0 = bugs
    static constexpr std::uint32_t kMaxLines = 48u;    // the game needs up to 28 in an area
    float lines[kMaxLines][2][3]{}; // world position of both ends, spot after spot
    std::uint32_t line_tiles[kMaxLines][2]{}; // 8 by 8 screen tiles
    float line_depth[kMaxLines][2]{};
    std::uint32_t spot_tiles[SceneCamera::kMaxGatheringSpots][2]{};
};
static_assert(sizeof(GatheringCueParams) == 2512);

struct alignas(16) VolFireParams {
    float inv_view[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float view[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float proj_info[4]{};
    float vz_and_size[4]{};
    float time_and_count[4]{};    // x = elapsed_sec (120 Hz), y = float(fire_count), zw = half-res fire target size
    std::uint32_t slots[4]{};     // x = depth_slot, y = fire_noise_slot, z = linear_sampler, w = fire_half_slot
    float fire_pos_rad[16][4]{};  // xyz = world base center (cm), w = radius_xz (cm)
    float fire_heights[4][4]{};   // 16 packed heights (cm)
};
static_assert(sizeof(VolFireParams) == 512);

struct FireVolume {
    float x = 0.0f;
    float base_y = 0.0f;
    float z = 0.0f;
    float radius = 30.0f;
    float height = 60.0f;
};

// Shared by the three SMAA 1x passes (shaders/smaa_common.glsl).
struct alignas(16) SmaaComputeParams {
    std::uint32_t slots[4]{};    // x = color, y = edges, z = blend weights, w = area texture
    std::uint32_t samplers[4]{}; // x = search texture, y = linear clamp sampler, z = point clamp sampler, w = 0
    std::uint32_t size[4]{};     // xy = pass size in pixels
};
static_assert(sizeof(SmaaComputeParams) == 48);

// Pre-HUD anti-aliasing pass run on the tonemapped scene.
enum class AaPass : std::uint8_t { None, Fxaa, Smaa };

struct LightingGpuTiming {
    enum Pass : std::uint32_t {
        Froxel, Gather, Exposure, Denoise, Composite, Weather, Fire, WeatherParticles, Aa,
        Gtao, BloomExtract, Ssgi, RtShadows, RtGi, GatheringCues, CombatVfx, Count
    };
    VkQueryPool pool = VK_NULL_HANDLE;
    std::uint32_t first_query = 0;

    static constexpr std::uint32_t query_count = Count * 2u;

    [[nodiscard]] constexpr std::uint32_t index(Pass pass, bool end) const noexcept {
        return first_query + 2u * pass + end;
    }

    void mark(VkCommandBuffer cmd, Pass pass, bool end,
              VkPipelineStageFlags2 stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) const {
        if (pool) vkCmdWriteTimestamp2(cmd, stage, pool, index(pass, end));
    }
};

struct LightingFrameInput {
    SceneCamera fog_camera{};
    static constexpr std::size_t kMaxViewLights = 64;
    float proj[16]{};         // active 3D perspective projection matrix (column-major)
    float view_rot[9]{1.0f, 0.0f, 0.0f,
                      0.0f, 1.0f, 0.0f,
                      0.0f, 0.0f, 1.0f}; // row-major 3x3 world -> view rotation
    bool has_view_rot = false;
    float vz_scale = 32767.5f;
    float vz_center = 32767.5f;
    // Live GE directional light 0. MHFU keeps it in camera space (the camera sits in its world matrices, so it turns
    // with the camera); to_world_light0 turns it into the world with view_rot.
    float light0_dir[3]{0.35f, 0.78f, 0.52f};
    bool has_light0 = false;
    bool light0_world = false;
    float psp_fog_rgb[3]{0.72f, 0.78f, 0.86f};

    float psp_fog_intensity = 0.0f; // live PSP fog density at mid-range (0 = clear area, 1 = dense/surging fog)
    bool has_psp_fog = false;
    float translucent_fog_signal = 0.0f;
    std::uint64_t frame_index = 0; // Authoritative 30 Hz sim_tick_id (fluid, snow, hit spawns, exposure)
    std::uint64_t render_seq = 0;  // Per-present monotonic render_seq_id (RT blue-noise seed, temporal passes)
    std::uint32_t rt_gi_slot = 0;  // RayTracedShadows::gi_slot() of this frame's trace (0 = no probe GI)
    VkDeviceAddress rt_gi_params_bda = 0; // RayTracedShadows::gi_params_bda() for volumetric fog indirect light
    bool temporal_shadows = false;
    bool rt_gi_rays = false;       // it holds per-pixel GI rays, which the temporal filter accumulates
    std::uint32_t rt_gi_w = 0, rt_gi_h = 0;
    VkImage rt_shadow_defer_img = VK_NULL_HANDLE; // GENERAL -> SHADER_READ_ONLY_OPTIMAL deferred into Barrier 1
    VkImage rt_gi_defer_img = VK_NULL_HANDLE;
    std::uint32_t rt_refl_slot = 0; // RayTracedShadows::refl_slot() for Phase 7 selective RT reflections
    VkImage rt_refl_defer_img = VK_NULL_HANDLE;
    FogActor fog_actors[FroxelFog::kMaxActors]{};
    std::uint32_t fog_actor_count = 0u;
    static constexpr std::size_t kMaxFireVolumes = 16;
    FireVolume fire_volumes[kMaxFireVolumes]{};
    std::uint32_t fire_volume_count = 0u;
};

// light0_dir to world space: transpose(view_rot) * light0 (view_rot is the world -> view rotation).
inline void to_world_light0(LightingFrameInput &in) noexcept {
    if (!in.has_light0 || in.light0_world || !in.has_view_rot) return;
    const float l[3]{in.light0_dir[0], in.light0_dir[1], in.light0_dir[2]};
    for (unsigned axis = 0; axis < 3u; ++axis)
        in.light0_dir[axis] = in.view_rot[axis] * l[0] + in.view_rot[3u + axis] * l[1] + in.view_rot[6u + axis] * l[2];
    in.light0_world = true;
}

class LightingPipeline {
public:
    // `retirer` takes resized images and upload buffers; it must outlive this object.
    bool init(const Context &ctx, VkDescriptorSetLayout bindless_layout, Retirer &retirer, const LiveSettings *live,
              bool classify_textures = true);
    void shutdown(const Context &ctx, BindlessDescriptors &desc);

    [[nodiscard]] bool ready() const noexcept {
        return gtao_pipe_ != VK_NULL_HANDLE && gtao_denoise_pipe_ != VK_NULL_HANDLE &&
               bloom_pipe_ != VK_NULL_HANDLE &&
               ssgi_pipe_ != VK_NULL_HANDLE && ssgi_source_pipe_ != VK_NULL_HANDLE && mist_pipe_ != VK_NULL_HANDLE &&
               glow_blur_pipe_ != VK_NULL_HANDLE &&
               comp_pipe_ != VK_NULL_HANDLE &&
               comp_inplace_pipe_ != VK_NULL_HANDLE && comp_pipe_rt_ != VK_NULL_HANDLE &&
               comp_inplace_pipe_rt_ != VK_NULL_HANDLE && exposure_pipe_ != VK_NULL_HANDLE &&
               fxaa_pipe_ != VK_NULL_HANDLE && smaa_edges_pipe_ != VK_NULL_HANDLE &&
               smaa_weights_pipe_ != VK_NULL_HANDLE && smaa_blend_pipe_ != VK_NULL_HANDLE;
    }

    // Zone & material detection: resolves PPSSPP (data, clut) key once per unique `content_hash` (cached O(1)).
    MaterialClass note_texture(std::uint64_t content_hash, const textures::TextureFacts &facts,
                               const textures::MemoryReader &reader,
                               std::uint32_t *out_data_hash = nullptr,
                               std::uint32_t *out_clut_hash = nullptr);
    void end_frame_zone_vote() noexcept;
    // Native display renders several times per game frame: refresh SSGI (soft indirect bounce) every other
    // dispatch and reuse the previous result in between.
    void set_ssgi_alternate(bool alternate) noexcept { ssgi_alternate_ = alternate; }
    // The camera change since this pipeline's previous dispatch; absent (cuts, non-native frames) restarts the
    // temporal filter's history.
    void set_temporal_reprojection(const std::optional<TemporalReprojection> &r) noexcept { temporal_reproj_ = r; }
    // Bindless slot of the far sun-shadow cascade (SunShadowMap::far_slot), 0 = cascade 0 only.
    void set_far_shadow_slot(std::uint32_t slot) noexcept { far_shadow_slot_ = slot; }
    [[nodiscard]] std::uint32_t grade_lut_slot() const noexcept {
        return shared_grade_lut_slot_ != 0u ? shared_grade_lut_slot_ : grade_lut_tex_.bindless_slot;
    }
    void set_shared_grade_lut(std::uint32_t slot) noexcept { shared_grade_lut_slot_ = slot; }
    void set_scene_environment(int zone, const LightingFrameInput &in) noexcept;

    // Runs enabled lighting/atmosphere compute passes on `scene_color` using `kParamSlotsPerDispatch`
    // contiguous `LightingComputeParams` slots starting at `params_cpu_ptr` / `params_bda`.
    // When `hdr_input_slot != 0`, reads 3D linear HDR color from `hdr_input_slot` and optional R8_UINT
    // MaterialClass IDs from `mat_id_view`, tonemapping into `scene_color` (left in VK_IMAGE_LAYOUT_GENERAL).
    bool dispatch(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                  VkImage scene_color, VkImageView scene_color_view, std::uint32_t scene_color_slot,
                  std::uint32_t scene_depth_slot, std::uint32_t scene_w, std::uint32_t scene_h,
                  const LightingFrameInput &in,
                  void *params_cpu_ptr, VkDeviceAddress params_bda, AaPass aa = AaPass::Fxaa,
                  std::uint32_t hdr_input_slot = 0, std::uint32_t gbuf_normal_slot = 0,
                  VkDeviceAddress lights_bda = 0, std::uint32_t light_count = 0,
                  std::uint32_t shadow_map_slot = 0, const float *shadow_from_view = nullptr,
                  std::uint32_t rt_shadow_slot = 0, const float *view_mat = nullptr,
                  float elapsed_sec = 0.0f, VkImageView mat_id_view = VK_NULL_HANDLE,
                  std::uint32_t soft_depth_slot = 0, bool has_water_draws = false,
                  LightingGpuTiming timing = {}, bool has_poison_water = false,
                  VkFormat scene_color_format = VK_FORMAT_R8G8B8A8_UNORM);

    // Standalone pre-HUD FXAA or SMAA pass (used when Enhanced Lighting is off for this frame).
    // Expects `scene_color` in VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL; leaves it in VK_IMAGE_LAYOUT_GENERAL.
    // `params_cpu_ptr` / `params_bda` hold one LightingComputeParams slot.
    bool dispatch_aa_only(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc, AaPass aa,
                          VkImage scene_color, VkImageView scene_color_view,
                          std::uint32_t scene_w, std::uint32_t scene_h,
                          void *params_cpu_ptr, VkDeviceAddress params_bda, LightingGpuTiming timing = {},
                          VkFormat scene_color_format = VK_FORMAT_R8G8B8A8_UNORM);

    // How many gathering spots `in` asks to show (0 with the cues off).
    [[nodiscard]] static std::uint32_t gathering_cue_spots(const LightingFrameInput &in) noexcept {
        return in.fog_camera.valid && in.fog_camera.gathering_cue_level > 0 ? in.fog_camera.gathering_spot_count : 0u;
    }
    // The gathering cues alone, for frames without dispatch(): ice caves, or Enhanced Lighting off.
    // Expects `scene_color` in VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL; leaves it in VK_IMAGE_LAYOUT_GENERAL.
    // `params_cpu_ptr` / `params_bda` hold one GatheringCueParams.
    bool dispatch_gathering_cues(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                 VkImage scene_color, VkImageView scene_color_view, std::uint32_t scene_depth_slot,
                                 std::uint32_t scene_w, std::uint32_t scene_h, const LightingFrameInput &in,
                                 void *params_cpu_ptr, VkDeviceAddress params_bda, float elapsed_sec,
                                 VkFormat scene_color_format);

    void reset_exposure() noexcept { exposure_reset_ = true; }
    void reset_froxel_history() noexcept {
        froxel_.reset_history();
        froxel_has_valid_ = false;
        froxel_volume_valid_ = false;
    }
    void reset_display_history() noexcept {
        ao_hist_.valid = ssgi_hist_.valid = gi_hist_.valid = shadow_hist_.valid = false;
        ssgi_valid_ = false;
        reset_exposure();
        reset_froxel_history();
    }
    [[nodiscard]] bool active_is_cave() const noexcept { return active_is_cave_; }
    [[nodiscard]] bool active_mist_enabled(const LightingFrameInput &in) const noexcept;
    [[nodiscard]] VkImageView ensure_fallback_mat_view(VkCommandBuffer cmd) {
        ensure_fallback_mat(cmd);
        return fallback_mat_tex_.view;
    }
    [[nodiscard]] bool active_is_ice_cave() const noexcept { return active_biome_ == BiomeKind::IceCave; }
    [[nodiscard]] bool active_is_snowy_peak() const noexcept { return active_biome_ == BiomeKind::SnowyPeak; }
    [[nodiscard]] bool active_weather_is_rain() const noexcept { return active_weather_is_rain_; }
    // The area has its own moon at night (a night: zone sun): the moonlit grade and thinner haze sheets.
    [[nodiscard]] bool moonlit() const noexcept { return moonlit_; }
    [[nodiscard]] int active_zone() const noexcept { return active_zone_; }
    [[nodiscard]] std::uint32_t noise3d_slot() const noexcept { return noise3d_tex_.bindless_slot; }
    void fill_water_frame_params(struct WaterFrameParams &out, const LightingFrameInput &in,
                                 const float *view_mat, float vp_w, float vp_h, float elapsed_sec,
                                 std::uint32_t bg_color_slot, std::uint32_t bg_depth_slot) const noexcept;
    void resolve_sun_dir_world(const LightingFrameInput &in, float out[3]) const noexcept;
    // The linear sun and sky radiance a probe GI ray's hit receives, from the current mood (last frame's blend).
    void gi_light(float sun_rgb[3], float sky_rgb[3]) const noexcept;
    void resolve_active_weather(const LightingFrameInput &in, WeatherKind &out_kind,
                                float &out_intensity, float &out_flash) const noexcept;

    // Invalidates any cached VkImageView -> VkDescriptorSet entry matching a retired view.
    void invalidate_scene_view(VkImageView view) noexcept {
        if (view == VK_NULL_HANDLE) return;
        for (auto &v : scene_set_views_) {
            if (v == view) v = VK_NULL_HANDLE;
        }
        for (auto &v : mat_set_views_) {
            if (v == view) v = VK_NULL_HANDLE;
        }
    }

    // Number of LightingComputeParams structs needed per dispatch
    // (11 lighting passes + 3 froxel passes + 2 snow/water + 1 HiZ + 1 weather + 2 combat VFX + 2 volumetric fire
    // + 1 SSGI source + 4 temporal resolves + 5 gathering cues).
    static constexpr std::size_t kParamSlotsPerDispatch = 32;

private:
    [[nodiscard]] GatheringCueParams gathering_cue_params(const LightingFrameInput &in, std::uint32_t depth_slot,
                                                          std::uint32_t w, std::uint32_t h, float elapsed_sec,
                                                          bool has_mat_id) const noexcept;
    void draw_gathering_cues(VkCommandBuffer cmd, VkPipeline pipe, VkDeviceAddress params_bda,
                             std::uint32_t spots) const;
    bool ensure_targets(const Context &ctx, BindlessDescriptors &desc, std::uint32_t full_w, std::uint32_t full_h);
    bool ensure_mist_target(const Context &ctx, BindlessDescriptors &desc, std::uint32_t hw, std::uint32_t hh);
    bool ensure_lit_tmp(const Context &ctx, BindlessDescriptors &desc, std::uint32_t full_w, std::uint32_t full_h,
                        VkFormat format);
    bool ensure_snow_targets(const Context &ctx, BindlessDescriptors &desc);
    bool ensure_noise3d(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc);
    bool ensure_grade_lut(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc);
    // The composite's grade rows and weights for this frame (GradeBlend), or none when grading is off.
    void fill_grade(LightingComputeParams &p, std::uint32_t mask, std::uint64_t frame_index, WeatherKind weather,
                    float weather_intensity, float fog_surge) noexcept;
    bool ensure_fire_noise(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc);
    bool ensure_fire_half(const Context &ctx, BindlessDescriptors &desc, std::uint32_t w, std::uint32_t h);
    bool ensure_smaa_targets(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                             std::uint32_t full_w, std::uint32_t full_h);
    // Runs the three SMAA passes from `color_slot` (sampled, exactly w x h) into the storage set `out_set`.
    // The caller has made the color readable; `params_*` hold one LightingComputeParams slot.
    void run_smaa(VkCommandBuffer cmd, BindlessDescriptors &desc, std::uint32_t color_slot, VkDescriptorSet out_set,
                  std::uint32_t w, std::uint32_t h, void *params_cpu_ptr, VkDeviceAddress params_bda);
    VkDescriptorSet get_or_bind_scene_set(const Context &ctx, VkImageView scene_color_view);
    VkDescriptorSet get_or_bind_mat_set(const Context &ctx, VkImageView mat_id_view);
    void dispatch_snow_heightfield(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                   const LightingFrameInput &in, LightingComputeParams *slots,
                                   VkDeviceAddress params_bda, LightingComputeParams &comp_params);
    void ensure_fallback_mat(VkCommandBuffer cmd);
    void fill_biome_params(LightingComputeParams &p, const LightingFrameInput &in) noexcept;

    // Creates `tex` and records the copy of `bytes` into it; the staging buffer is retired after this recording.
    bool upload_static_texture(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc, Image &tex,
                               const char *name, VkFormat format, std::uint32_t w, std::uint32_t h,
                               const std::vector<std::uint8_t> &bytes);

    static constexpr std::size_t kSceneSetCount = 16;

    VkDescriptorSetLayout storage_layout_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout dual_storage_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool storage_pool_ = VK_NULL_HANDLE;
    VkDescriptorSet gtao_set_ = VK_NULL_HANDLE;
    VkDescriptorSet gtao_blur_set_ = VK_NULL_HANDLE;
    VkDescriptorSet bloom_set_ = VK_NULL_HANDLE;
    VkDescriptorSet bloom_ssgi_set_ = VK_NULL_HANDLE;
    VkDescriptorSet bloom_blur_set_ = VK_NULL_HANDLE;
    VkDescriptorSet ssgi_set_ = VK_NULL_HANDLE;
    VkDescriptorSet ssgi_blur_set_ = VK_NULL_HANDLE;
    VkDescriptorSet ssgi_source_set_ = VK_NULL_HANDLE;
    VkDescriptorSet mist_set_ = VK_NULL_HANDLE;
    VkDescriptorSet lit_tmp_set_ = VK_NULL_HANDLE;
    VkDescriptorSet exposure_set_ = VK_NULL_HANDLE;
    VkDescriptorSet smaa_edges_set_ = VK_NULL_HANDLE;
    VkDescriptorSet smaa_weights_set_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, 2> snow_sets_{};
    std::array<VkDescriptorSet, kSceneSetCount> scene_sets_{};
    std::array<VkImageView, kSceneSetCount> scene_set_views_{};
    std::size_t scene_set_cursor_ = 0;

    VkPipelineLayout pipe_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout dual_pipe_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout comp_pipe_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout weather_layout_ = VK_NULL_HANDLE;
    FroxelFog froxel_;
    std::uint32_t froxel_subframe_idx_ = 0u;
    bool froxel_has_valid_ = false;
    bool froxel_volume_valid_ = false;
    float smoothed_wetness_ = 0.0f;
    float wetness_last_sec_ = -1.0f;
    std::uint16_t wetness_area_ = 0u;
    float froxel_last_ground_info_[4]{};
    float froxel_last_hf_info_[4]{};
    VkPipeline gtao_pipe_ = VK_NULL_HANDLE;
    VkPipeline gtao_denoise_pipe_ = VK_NULL_HANDLE;
    VkPipeline temporal_resolve_pipe_ = VK_NULL_HANDLE;
    VkPipeline temporal_ssgi_pipe_ = VK_NULL_HANDLE;
    VkPipeline temporal_shadow_pipe_ = VK_NULL_HANDLE;
    VkPipeline temporal_gi_pipe_ = VK_NULL_HANDLE;
    VkPipeline bloom_pipe_ = VK_NULL_HANDLE;
    VkPipeline bloom_ssgi_pipe_ = VK_NULL_HANDLE;
    VkPipeline ssgi_pipe_ = VK_NULL_HANDLE;
    VkPipeline ssgi_source_pipe_ = VK_NULL_HANDLE;
    VkPipeline mist_pipe_ = VK_NULL_HANDLE; // composite layout
    VkPipeline glow_blur_pipe_ = VK_NULL_HANDLE;
    VkPipeline comp_pipe_ = VK_NULL_HANDLE;
    VkPipeline comp_inplace_pipe_ = VK_NULL_HANDLE;
    VkPipeline comp_pipe_rt_ = VK_NULL_HANDLE;
    VkPipeline comp_inplace_pipe_rt_ = VK_NULL_HANDLE;
    VkPipeline exposure_pipe_ = VK_NULL_HANDLE;
    VkPipeline fxaa_pipe_ = VK_NULL_HANDLE;
    VkPipeline smaa_edges_pipe_ = VK_NULL_HANDLE;
    VkPipeline smaa_weights_pipe_ = VK_NULL_HANDLE;
    VkPipeline smaa_blend_pipe_ = VK_NULL_HANDLE;
    VkPipeline snow_deform_pipe_ = VK_NULL_HANDLE;
    std::array<VkPipeline, 2> weather_reactive_pipe_{}; // [0]=RGBA8, [1]=A2B10G10R10
    std::array<VkPipeline, 2> weather_pipe_{};
    std::array<VkPipeline, 2> combat_vfx_reactive_pipe_{};
    std::array<VkPipeline, 2> combat_vfx_pipe_{};
    std::array<VkPipeline, 2> gathering_cue_reactive_pipe_{};
    std::array<VkPipeline, 2> gathering_cue_pipe_{};
    VkPipeline vol_fire_pipe_ = VK_NULL_HANDLE;
    std::array<VkPipeline, 2> vol_fire_composite_reactive_pipe_{};
    std::array<VkPipeline, 2> vol_fire_composite_pipe_{};

    static constexpr std::uint32_t kSnowGridSize = 512u;
    static constexpr float kSnowWorldSize = 2400.0f; // 24m x 24m rolling snow heightfield (4.6875 cm/texel)
    Retirer *retirer_ = nullptr;
    std::array<Image, 2> snow_tex_{};
    int snow_idx_ = 0;
    bool snow_valid_ = false;
    std::uint16_t snow_area_ = 0u;
    float snow_origin_x_ = 0.0f;
    float snow_origin_z_ = 0.0f;
    std::uint64_t snow_last_frame_ = UINT64_MAX;
    bool snow_boot_left_ = false;
    float snow_stride_accum_ = 0.0f;

    Image gtao_tex_;       // half-res RGBA8 (ao, nx, ny, contact_shadow)
    Image gtao_blur_tex_;  // half-res RGBA8 (denoised ao, crisp nx, ny, denoised contact_shadow)
    Image bloom_tex_;      // quarter-res RGBA16F (Karis-extracted emissive bloom.rgb)
    Image bloom_blur_tex_; // quarter-res RGBA16F (Kawase-smoothed bloom.rgb)
    Image ssgi_tex_;       // quarter-res RGBA16F (colored indirect bounce.rgb)
    Image ssgi_blur_tex_;  // quarter-res RGBA16F (Kawase-smoothed indirect bounce.rgb)
    Image ssgi_source_tex_; // quarter-res RGBA16F (scene color.rgb, linear eye depth.a: what the bounce taps read)
    Image mist_tex_;       // half-res RGBA16F (ground mist scatter.rgb, transmittance.a; the composite upsamples it)
    Image lit_tmp_tex_;    // full-res RGBA8 (composite output -> FXAA/SMAA input; lazily allocated)
    Image exposure_tex_;   // 1x1 R16F persistent adaptive eye exposure
    Image noise3d_tex_;    // 256x128 R8_UNORM (8x4 tile atlas of 32x32x32 Perlin-Worley vapor noise, 32 KB)
    Image grade_lut_tex_;  // 1024 x (32 * biomes) RGBA16F colour grade LUT atlas (vk_grading.hpp, 4 MB)
    std::uint32_t shared_grade_lut_slot_ = 0; // borrow from guest lighting_ to avoid duplicate 5 MB LUT atlas
    // 264x132 RG8 (8x4 atlas of 33x33 tiles: 32^3 value-noise lattice, +1 wrap texel; R = slice z, G = slice z+1)
    Image fire_noise_tex_;
    Image fire_half_tex_;  // half-res RGBA16F premultiplied volumetric fire (composited over the scene)
    WeatherWind weather_wind_{}; // the weather particles' gusting drift
    bool exposure_reset_ = true;
    bool exposure_initialized_ = false;
    bool ssgi_alternate_ = false;
    bool ssgi_valid_ = false;  // ssgi_blur_tex_ holds a result for the current targets
    bool ssgi_parity_ = false;
    std::uint32_t native_frame_counter_ = 0; // dispatches with the temporal filter on: its noise seed
    // Temporal filter histories: half-res RGBA16F (ao, contact, length, eye depth) and quarter-res RGBA32F
    // (bounce rgb, packed eye depth and length; temporal_resolve_ssgi.comp).
    TemporalHistory ao_hist_;
    TemporalHistory ssgi_hist_;
    TemporalHistory shadow_hist_;
    TemporalHistory gi_hist_; // the ray-traced GI factor (per-pixel GI rays)
    std::optional<TemporalReprojection> temporal_reproj_;
    std::uint32_t far_shadow_slot_ = 0u;
    std::uint64_t exposure_last_frame_ = UINT64_MAX;
    Image smaa_edges_tex_;   // full-res RGBA8 SMAA edges (rg used)
    Image smaa_weights_tex_; // full-res RGBA8 SMAA blending weights
    Image smaa_area_tex_;    // 160x560 RG8 SMAA area lookup (third_party/smaa/AreaTex.h)
    Image smaa_search_tex_;  // 64x16 R8 SMAA search lookup (third_party/smaa/SearchTex.h)

    const LiveSettings *live_ = nullptr;
    // Zone & biome classification tables (populated once from LiveSettings).
    struct ZoneInfo {
        BiomeKind biome = BiomeKind::DefaultOutdoor;
        bool is_cave = false;
        // The host's per-zone sun (shadow_zone_suns): height in degrees (<= 0: the game's light), darkness 0..1
        // (< 0: default), turn in degrees. Night quests use the zone's "night:" entry when it has one.
        struct Sun {
            float height_deg = -1.0f;
            float darkness = -1.0f;
            float turn = 0.0f;
        };
        Sun sun{};
        Sun night_sun{};
        bool has_night_sun = false;
        GroundMistProfile mist{};
    };
    // The active zone's sun for this frame (day or night entry), or nullptr outside the zone table.
    [[nodiscard]] const ZoneInfo::Sun *active_zone_sun(const LightingFrameInput &in) const noexcept;
    std::vector<ZoneInfo> zones_;
    std::unordered_map<std::uint32_t, int> tex_to_zone_;
    // Clean-room MaterialClass lookup keyed by (data_hash, clut_hash) + optional zone_hint.
    struct MatKey {
        std::uint32_t data = 0u;
        std::uint32_t clut = 0u;
        bool operator==(const MatKey &) const = default;
    };
    struct MatKeyHash {
        std::size_t operator()(const MatKey &k) const noexcept {
            return (static_cast<std::size_t>(k.data) << 1u) ^ (static_cast<std::size_t>(k.clut) * 0x9E3779B9u);
        }
    };
    struct MatEntry {
        int zone_hint = -1;
        MaterialClass mat = MaterialClass::Unknown;
    };
    std::unordered_map<MatKey, std::vector<MatEntry>, MatKeyHash> tex_to_mat_;
    struct CachedTexSem {
        int zone = -1;
        std::uint32_t data_hash = 0u;
        std::uint32_t clut_hash = 0u;
        bool has_key = false;
        std::int8_t poison = -1; // water only: its own colours are poison purple (-1 = not looked at yet)
    };
    std::unordered_map<std::uint64_t, CachedTexSem> content_hash_sem_;
    // Dedicated Set 3 for R8_UINT MaterialClass surface attachment (utexture2D u_mat_id).
    static constexpr std::size_t kMatSetCount = 4;
    VkDescriptorSetLayout mat_set_layout_ = VK_NULL_HANDLE;
    VkDescriptorPool mat_pool_ = VK_NULL_HANDLE;
    std::array<VkDescriptorSet, kMatSetCount> mat_sets_{};
    std::array<VkImageView, kMatSetCount> mat_set_views_{};
    std::size_t mat_set_cursor_ = 0;
    Image fallback_mat_tex_;
    bool fallback_mat_cleared_ = false;
    // Analytic interactive water ripple ring buffer (continuous on native frames, 0 VRAM).
    struct RippleRing {
        float x = 0.0f;
        float z = 0.0f;
        float birth_sec = -100.0f;
        float radius = 80.0f;
    };
    struct PrevRippleActor {
        float x = 0.0f;
        float z = 0.0f;
        bool valid = false;
    };
    static constexpr std::size_t kMaxRipples = 24u;
    std::array<RippleRing, kMaxRipples> ripples_{};
    std::size_t ripple_cursor_ = 0u;
    std::array<PrevRippleActor, SceneCamera::kMaxWakeActors> prev_ripple_actors_{};
    std::array<PrevRippleActor, SceneCamera::kMaxWakeActors> snow_prev_actors_{};
    std::uint16_t ripple_area_ = 0u;
    std::unique_ptr<textures::Pack> zone_keys_;
    std::vector<std::uint32_t> zone_votes_;
    int active_zone_ = -1;
    // The sun direction resolve_sun_dir_world gives for held_sun_zone_ (see there).
    mutable float held_sun_[3]{};
    mutable bool has_held_sun_ = false;
    mutable int held_sun_zone_ = -1;
    mutable bool held_sun_night_ = false;
    LightingZoneSelector zone_selector_;
    BiomeKind active_biome_ = BiomeKind::DefaultOutdoor;
    bool active_is_cave_ = false;
    bool active_weather_is_rain_ = false;
    bool moonlit_ = false; // this frame's area has its own moon at night (set by fill_biome_params)
    struct ActiveCombatHit {
        SceneCombatHit hit{};
        float birth_sec = -100.0f;
    };
    std::array<ActiveCombatHit, SceneCamera::kMaxCombatHits> combat_hits_{};
    std::size_t combat_hit_cursor_ = 0u;
    std::uint32_t combat_hit_last_seq_ = 0u;
    std::uint16_t combat_hit_area_ = 0u;

    // Smoothly interpolated mood state (prevents abrupt lighting pops on outdoor <-> cave transitions).
    struct SmoothedMood {
        bool valid = false;
        std::uint64_t last_frame = UINT64_MAX;
        float shadow_tint[4]{};
        float fog_color[4]{};
        float scatter_color[4]{};
        float bloom_rim[4]{};
        float ground_bounce[4]{};
        float spec_contact[4]{};
        float ssgi_str = 0.0f;
    } mood_{};
    GradeBlend grade_blend_{};
    std::uint64_t grade_frame_ = UINT64_MAX;
};

} // namespace mhf::psp::vk
