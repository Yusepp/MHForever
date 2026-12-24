#pragma once

// Dynamic-rendering graphics pipelines for Present, Overlay, Blur, and specialized GE Draw passes.
// Uses VK_EXT_extended_dynamic_state3 (blend enable/equations/color mask) when available, with a hashed
// pipeline cache fallback when EDS3 is absent.

#include "vk_context.hpp"

#include <cstdint>
#include <stop_token>
#include <thread>
#include <unordered_map>

namespace mhf::psp::vk {

// Matches GLSL DrawParams in ge_draw.vert / ge_draw.frag (112 bytes, scalar layout).
struct alignas(16) DrawParams {
    float uv_xform[4]{1.0f, 1.0f, 0.0f, 0.0f};
    float env_and_flags[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float fog_and_zmin[4]{0.0f, 0.0f, 0.0f, 0.0f};
    float target_size[2]{480.0f, 272.0f};
    float zmax_pad[2]{65535.0f, 0.0f};
    std::uint32_t tex_idx{0};
    std::uint32_t sampler_idx{0};
    std::uint32_t tex_func_bits{0};
    std::uint32_t alpha_bits{1}; // 0..2 alpha func, 8..15 ref, 16..23 mask; 24..30 reactive weight, 31 weight by colour
    float jitter_and_lod[4]{0.0f, 0.0f, 0.0f, 0.0f}; // xy = NDC jitter (TAA), z = mip LOD bias, w = unused
    std::uint32_t material[4]{}; // xy = water parameters address, z = water flags, w = material ID and flags
};
static_assert(sizeof(DrawParams) == 112);

// Matches GLSL WaterFrameParams in ge_draw_water.frag (640 bytes, scalar layout).
struct alignas(16) WaterFrameParams {
    float inv_view[16]{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    float proj_info[4]{1.0f, 1.0f, -1.0f, -60.0f};
    float vz_and_size[4]{32500.0f, 32500.0f, 1920.0f, 1088.0f};
    float sun_dir_view[4]{0.34f, -0.78f, 0.52f, 0.0f};
    float world_up_view[4]{0.0f, -1.0f, 0.0f, 0.0f};
    float sky_zenith[4]{0.18f, 0.34f, 0.54f, 0.0f};
    float sky_horizon[4]{0.42f, 0.52f, 0.60f, 0.0f};
    float deep_col[4]{0.03f, 0.11f, 0.15f, 0.0f};
    float sigma_abs[4]{0.011f, 0.005f, 0.004f, 0.0f};
    std::uint32_t slots[4]{0u, 0u, 0u, 0u};
    std::uint32_t ripple_count{0u};
    float rain_intensity{0.0f};
    float storm_night_mood{0.0f};
    std::uint32_t pad{0u};
    float ripples[24][4]{};
    std::uint32_t planar[4]{0u, 0u, 0u, 0u}; // mirror colour slot, depth slot, on, unused
    VkDeviceAddress planar_mirror{0};        // MirrorParams, whose plane water_plane.comp fills on the GPU
    std::uint32_t planar_pad[2]{};
};
static_assert(sizeof(WaterFrameParams) == 640);

struct PresentPush {
    float uv_max[2]{1.0f, 1.0f};
    std::uint32_t tex_idx{0};
    std::uint32_t sampler_idx{0};
    float alpha{1.0f};
};

struct BlurPush {
    float uv_off[2]{0.0f, 0.0f};
    float uv_scale[2]{1.0f, 1.0f};
    float dir[2]{0.0f, 0.0f};
    float dim{1.0f};
    std::uint32_t tex_idx{0};
    std::uint32_t sampler_idx{0};
    std::uint32_t hud_idx{0};
    float hud_scale[2]{1.0f, 1.0f};
};
static_assert(sizeof(BlurPush) == 48);

struct DrawPush {
    VkDeviceAddress params_addr{0};
    std::uint32_t draw_idx{0};
    std::uint32_t motion_on{0};
    VkDeviceAddress motion_addr{0}; // motion_on 1: per-vertex object motion from place_v2; 2: MirrorParams
};
static_assert(sizeof(DrawPush) == 24);

// Matches GLSL MirrorBuf in ge_draw.vert: the planar water reflection pass mirrors each placed vertex in eye space.
struct alignas(16) MirrorParams {
    float proj[4]{};  // 1/P00, 1/P11, P10, P14 of the game's projection
    float depth[4]{}; // |GE depth scale|, GE depth centre, unused, unused
    float plane[4]{}; // world up in +Y-down view space, w = water height along it
};
static_assert(sizeof(MirrorParams) == 48);

// Key for GE pipeline lookup. With EDS3 enabled, blend/mask fields are zeroed so at most ~12 pipelines exist total.
struct GePipelineKey {
    std::uint8_t spec_clear{0};
    std::uint8_t spec_textured{1};
    std::uint8_t spec_alpha_test{1};
    std::uint8_t spec_zrange{0};
    std::uint8_t hdr_3d{0};
    std::uint8_t obj_motion{0}; // hdr_3d pass with a third (object motion) attachment
    std::uint8_t mat_write{1};
    std::uint8_t motion_write{1}; // object motion RGB: only surfaces that also write depth
    std::uint8_t is_water{0};
    std::uint8_t spec_proc_mat{0};
    std::uint8_t tessellated{0};
    std::uint8_t color_10bit{0};
    std::uint8_t blend_enable{0};
    std::uint8_t color_op{0};
    std::uint8_t src_factor{1};
    std::uint8_t dst_factor{0};
    std::uint8_t color_mask{0xFu};

    bool operator==(const GePipelineKey &) const = default;
    [[nodiscard]] std::uint64_t hash() const noexcept {
        const std::uint64_t spec_bits = (static_cast<std::uint64_t>(spec_clear & 1u)) |
                                        (static_cast<std::uint64_t>(spec_textured & 1u) << 1u) |
                                        (static_cast<std::uint64_t>(spec_alpha_test & 1u) << 2u) |
                                        (static_cast<std::uint64_t>(spec_zrange & 1u) << 3u) |
                                        (static_cast<std::uint64_t>(obj_motion & 1u) << 4u) |
                                        (static_cast<std::uint64_t>(hdr_3d & 1u) << 5u) |
                                        (static_cast<std::uint64_t>(mat_write & 1u) << 6u) |
                                        (static_cast<std::uint64_t>(is_water & 1u) << 7u);
        return spec_bits | (static_cast<std::uint64_t>(blend_enable) << 8u) |
               (static_cast<std::uint64_t>(color_op) << 16u) | (static_cast<std::uint64_t>(src_factor) << 24u) |
               (static_cast<std::uint64_t>(dst_factor) << 32u) | (static_cast<std::uint64_t>(color_mask) << 40u) |
               (static_cast<std::uint64_t>(spec_proc_mat & 1u) << 48u) |
               (static_cast<std::uint64_t>(motion_write & 1u) << 49u) |
               (static_cast<std::uint64_t>(tessellated & 1u) << 50u) |
               (static_cast<std::uint64_t>(color_10bit & 1u) << 51u);
    }
};

struct Pipelines {
    VkPipelineLayout present_layout = VK_NULL_HANDLE;
    VkPipelineLayout blur_layout = VK_NULL_HANDLE;
    VkPipelineLayout ge_layout = VK_NULL_HANDLE;
    VkShaderStageFlags ge_push_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;

    VkFormat present_format = VK_FORMAT_UNDEFINED;
    VkPipeline present_pipe = VK_NULL_HANDLE;
    VkPipeline overlay_pipe = VK_NULL_HANDLE;
    VkPipeline blur_pipe = VK_NULL_HANDLE;

    VkShaderModule ge_vert = VK_NULL_HANDLE;
    VkShaderModule ge_tesc = VK_NULL_HANDLE;
    VkShaderModule ge_tese = VK_NULL_HANDLE;
    VkShaderModule ge_frag = VK_NULL_HANDLE;
    VkShaderModule ge_water_frag = VK_NULL_HANDLE;
    VkFormat color_format = VK_FORMAT_R8G8B8A8_UNORM;
    // RGBA16F preserves destination alpha (needed for PSP DST_ALPHA / ONE_MINUS_DST_ALPHA cave-entrance masks).
    VkFormat hdr_color_format = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkFormat mat_id_format = VK_FORMAT_R8_UINT;
    VkFormat obj_motion_format = VK_FORMAT_R16G16B16A16_SFLOAT;
    VkFormat gbuf_format = VK_FORMAT_R8G8B8A8_UNORM;
    VkFormat depth_format = VK_FORMAT_D32_SFLOAT;

    std::unordered_map<std::uint64_t, VkPipeline> ge_pipes;
    std::uint32_t compiled = 0, compile_us = 0; // since the frame log last took them

    Pipelines() = default;
    Pipelines(const Pipelines &) = delete;
    Pipelines &operator=(const Pipelines &) = delete;

    bool init(const Context &ctx, VkDescriptorSetLayout bindless_layout, VkFormat swap_fmt);
    void shutdown(const Context &ctx);
    [[nodiscard]] bool rebuild_swapchain_pipelines(const Context &ctx, VkFormat swap_fmt);

    [[nodiscard]] VkPipeline get_ge_pipeline(const Context &ctx, GePipelineKey key);

private:
    [[nodiscard]] VkPipeline create_ge_pipeline(const Context &ctx, const GePipelineKey &key) const;
    void warm_cache(const Context &ctx, std::stop_token stop) const;

    std::jthread cache_warmer_; // reads the shader modules and the layout: shutdown() joins it first
};

} // namespace mhf::psp::vk
