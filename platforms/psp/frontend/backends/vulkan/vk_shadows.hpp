#pragma once

// Vulkan 1.3+ 2-Cascade Projected Orthographic Sun Shadow Map (2048x2048 D32_SFLOAT, depth-only).
// Cascade 0 covers 21m x 21m (~1.0 cm/texel) around hunter & monster; Cascade 1 covers 105m x 105m.
// Texel-snapped around the camera focus with per-cascade light-space AABB culling and 12-tap PCSS.

#include "vk_context.hpp"
#include "vk_descriptors.hpp"
#include "vk_resources.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace mhf::psp::vk {

struct ShadowVertex {
    float x, y, z;
    float u, v;
};
static_assert(sizeof(ShadowVertex) == 20);

struct ShadowBatch {
    std::uint32_t v_offset = 0;
    std::uint32_t v_count = 0;
    std::uint32_t tex_slot = 0;
    std::uint32_t sampler_idx = 0;
    std::uint32_t alpha_bits = 1u;
    std::uint32_t textured = 0u;
    float uv_xform[4]{1.0f, 1.0f, 0.0f, 0.0f};
    float aabb_min[3]{1e20f, 1e20f, 1e20f};
    float aabb_max[3]{-1e20f, -1e20f, -1e20f};
    bool has_aabb = false;
};

struct alignas(16) ShadowDrawParams {
    float shadow_vp[16]{};
    float uv_xform[4]{1.0f, 1.0f, 0.0f, 0.0f};
    std::uint32_t tex_alpha[4]{};
};
static_assert(sizeof(ShadowDrawParams) == 96);

class SunShadowMap {
public:
    static constexpr std::uint32_t kMapSize = 2048u;
    // Cascade 1 (far map): same size, centre and light basis as cascade 0, 5x the footprint (105 m) and 2.5x the
    // depth range, so its clip coordinates are cascade 0's scaled: xy * kFarXy, (z - 0.5) * kFarZ + 0.5.
    // sun_shadow_common.glsl far_cascade_clip() mirrors both.
    static constexpr float kFarXy = 0.20f;
    static constexpr float kFarZ = 0.4f;

    SunShadowMap() = default;
    SunShadowMap(const SunShadowMap &) = delete;
    SunShadowMap &operator=(const SunShadowMap &) = delete;

    bool init(const Context &ctx, VkDescriptorSetLayout bindless_layout, BindlessDescriptors &desc);
    void shutdown(const Context &ctx, BindlessDescriptors &desc);

    [[nodiscard]] bool ready() const noexcept { return pipe_ != VK_NULL_HANDLE && opaque_pipe_ != VK_NULL_HANDLE; }
    [[nodiscard]] std::uint32_t map_slot() const noexcept { return valid_ ? depth_.bindless_slot : 0u; }
    [[nodiscard]] std::uint32_t far_slot() const noexcept { return valid_ && far_valid_ ? far_.bindless_slot : 0u; }
    [[nodiscard]] bool valid() const noexcept { return valid_; }
    [[nodiscard]] const float *shadow_vp() const noexcept { return shadow_vp_; }

    void invalidate() noexcept { valid_ = false; }

    // Renders the depth-only sun shadow map for the current 30 Hz frame.
    // Must be called OUTSIDE an active VkRendering pass.
    // Leaves the shadow depth image in VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL.
    bool render(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                const float view_mat[16], const float sun_dir_world[3],
                const std::vector<ShadowVertex> &verts, const std::vector<ShadowBatch> &batches,
                VkBuffer vb_handle, VkDeviceSize vb_offset,
                void *params_cpu, VkDeviceAddress params_bda, std::size_t max_batches, bool far);

    // Computes column-major `out_shadow_from_view = shadow_vp * inverse(view_mat)` for sampling in lighting_composite.
    void compute_shadow_from_view(const float view_mat[16], float out_shadow_from_view[16]) const noexcept;

private:
    void render_cascade(VkCommandBuffer cmd, VkDescriptorSet bindless_set, Image &img, std::uint32_t cascade,
                        const std::vector<ShadowBatch> &batches, VkBuffer vb_handle, VkDeviceSize vb_offset,
                        VkDeviceAddress params_bda, std::size_t max_batches);
    void record_draws(VkCommandBuffer cmd, VkDescriptorSet bindless_set, std::uint32_t cascade,
                      const std::vector<ShadowBatch> &batches, VkBuffer vb_handle, VkDeviceSize vb_offset,
                      VkDeviceAddress params_bda, std::size_t max_batches) const;

    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;        // alpha-tested cutouts (has fragment shader with discard)
    VkPipeline opaque_pipe_ = VK_NULL_HANDLE; // opaque depth-only (vertex-only, preserves Early-Z / Hi-Z)

    Image depth_; // 2048x2048 D32_SFLOAT sun shadow map, cascade 0 (21 m)
    Image far_;   // 2048x2048 D32_SFLOAT cascade 1 (105 m)

    float shadow_vp_[16]{};
    bool valid_ = false;
    bool far_valid_ = false; // the far cascade was drawn this frame (Soft & far sun shadows)
};

} // namespace mhf::psp::vk
