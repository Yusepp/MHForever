#pragma once

// Next-Gen GPU Compute Frame Interpolation (place_v2.comp) + Matcher integration.
// Re-projects raw 3D world-space vertices directly into a device-local GpuVertex buffer on the GPU for every
// native frame between two game ticks — supporting dual-stream per-vertex skinned/deforming interpolation,
// UV/color/fog blending, and deterministic Sutherland-Hodgman near-plane clipping (2 output tris per input tri).

#include "vk_buffers.hpp"
#include "vk_context.hpp"
#include "vk_resources.hpp"
#include "frame_matching.hpp"

#include <cstdint>

namespace mhf::psp::vk {

struct alignas(16) RawGpuVertex {
    float world_pos[3]{};
    std::uint32_t draw_idx{0};
    float uv[2]{};
    std::uint32_t color_rgba{0xFFFFFFFFu};
    std::uint32_t spec_rgba{0xFF000000u};
    float fog{1.0f};
    float world_normal[3]{}; // skinned world-space unit normal (0,0,0 = absent)
};
static_assert(sizeof(RawGpuVertex) == 48);

// Per-vertex bind-pose skinning inputs (stored only for skinned draws: monsters, hunter, Palicoes, NPCs).
struct alignas(16) SkinGpuVertex {
    float bind_pos[3]{};
    std::uint32_t bind_normal_oct{0}; // oct-encoded unit bind-pose normal (0 = absent)
    std::uint16_t weights[8]{};       // fixed-point weight * 32768 (exact for PSP u8/128 and u16/32768)
};
static_assert(sizeof(SkinGpuVertex) == 32);

// Per-skinned-draw GPU bone palette: 8 current eye-space 3x4 row-major bones + 8 previous-frame bones for motion.
struct alignas(16) BonePaletteGpu {
    float curr[8][12]{};
    float prev[8][12]{};
};
static_assert(sizeof(BonePaletteGpu) == 768);

struct alignas(16) DrawTransform {
    float mv_old[12]{};   // 3x4 affine rows: eye_blend * inverse(older_world)
    float mv_new[12]{};   // 3x4 affine rows: eye_blend * inverse(newer_world)
    float proj[16]{};     // 4x4 column-major projection matrix
    float vp_scale[4]{};  // x_scale, y_scale, z_scale, unused
    float vp_center[4]{}; // x_center - off_x, y_center - off_y, z_center, overlay_stretch
    std::uint32_t pair_info[4]{}; // older_raw_start, newer_raw_start, flags, float_bits(max_deform_dist)
    float mv_prev[12]{};  // 3x4 affine rows: previous-frame eye position from the current one (same camera)
};
static_assert(sizeof(DrawTransform) == 256);

struct PlacePush {
    VkDeviceAddress raw_verts_old{0};
    VkDeviceAddress raw_verts_new{0};
    VkDeviceAddress transforms{0};
    VkDeviceAddress out_verts{0};
    std::uint32_t vertex_count{0};
    float phase{0.0f};
    VkDeviceAddress out_motion{0};
    float motion_dphase{0.0f};
    std::uint32_t motion_on{0};
    VkDeviceAddress skin_verts{0};
    VkDeviceAddress bone_palettes{0};
    VkDeviceAddress transform_of{0}; // per draw: its index into transforms
};
static_assert(sizeof(PlacePush) == 80);

// Matches zone_cull.comp.
struct alignas(16) ZoneCullBatch {
    float aabb_min[3]{};
    std::uint32_t first_vertex{0};
    float aabb_max[3]{};
    std::uint32_t vertex_count{0};
    std::uint32_t draw_params_idx{0};
    std::uint32_t group_id{0};
    std::uint32_t group_cmd_base{0};
    std::uint32_t frustum{0}; // one-based index of its frustum, 0 = always visible
};
static_assert(sizeof(ZoneCullBatch) == 48);

struct ZoneCullPush {
    VkDeviceAddress batches{0};
    VkDeviceAddress out_cmds{0};
    VkDeviceAddress out_counts{0};
    VkDeviceAddress frusta{0}; // 6 planes each
    std::uint32_t batch_count{0};
    std::uint32_t pad{0};
};
static_assert(sizeof(ZoneCullPush) == 40);

// Matches water_cull.comp.
struct alignas(16) WaterCullBatch {
    std::uint32_t first_vertex{0};
    std::uint32_t vertex_count{0};
    std::uint32_t draw_params_idx{0};
    std::uint32_t group_id{0};
    std::uint32_t group_cmd_base{0};
    std::uint32_t is_mirror{0};
    std::uint32_t pad0{0};
    std::uint32_t pad1{0};
};
static_assert(sizeof(WaterCullBatch) == 32);

struct WaterCullPush {
    VkDeviceAddress placed{0};
    VkDeviceAddress batches{0};
    VkDeviceAddress out_cmds{0};
    VkDeviceAddress out_counts{0};
    VkDeviceAddress mirror{0};
    float target_w{480.0f};
    float target_h{272.0f};
    std::uint32_t has_mirror{0};
    std::uint32_t pad{0};
};
static_assert(sizeof(WaterCullPush) == 56);

// Matches water_plane.comp.
struct WaterPlanePush {
    VkDeviceAddress placed{0};
    VkDeviceAddress ranges{0}; // uvec2 per water batch: first placed vertex, placed vertex count
    VkDeviceAddress mirror{0}; // MirrorParams
    std::uint32_t range_count{0};
    float target_w{480.0f};
    float target_h{272.0f};
    std::uint32_t pad{0};
    VkDeviceAddress history{0}; // vec4: last height, valid, rival streak, unused (water_plane.comp)
};
static_assert(sizeof(WaterPlanePush) == 48);

class GpuInterpolator {
public:
    bool init(const Context &ctx);
    void shutdown(const Context &ctx);

    [[nodiscard]] bool ready() const noexcept { return pipe_ != VK_NULL_HANDLE; }

    // Dispatches place_v2.comp to transform & clip `vertex_count` raw vertices into `out_vertex_buffer(slot)`
    // (2x output vertices per input triangle for deterministic Sutherland-Hodgman near-plane clipping),
    // inserting a Synchronization2 COMPUTE -> VERTEX_ATTRIBUTE_READ barrier.
    void dispatch_place_v2(VkCommandBuffer cmd, int slot, VkDeviceAddress raw_verts_old_bda,
                           VkDeviceAddress raw_verts_new_bda, VkDeviceAddress transforms_bda,
                           VkDeviceAddress transform_of_bda,
                           std::uint32_t vertex_count, float phase, bool motion = false,
                           float motion_dphase = 0.0f, VkDeviceAddress skin_verts_bda = 0,
                           VkDeviceAddress bone_palettes_bda = 0);

    // Dispatches water_plane.comp over the placed water batches of `slot`: writes the plane of the water the screen
    // shows most of into the MirrorParams at `mirror_bda`, for the vertex and fragment shaders that follow.
    bool dispatch_water_plane(VkCommandBuffer cmd, int slot, VkDeviceAddress ranges_bda, std::uint32_t range_count,
                              VkDeviceAddress mirror_bda, float target_w, float target_h);

    // Dispatches zone_cull.comp to frustum-cull scenery draws for vkCmdDrawIndirectCount.
    bool dispatch_zone_cull(VkCommandBuffer cmd, int slot, VkDeviceAddress batches_bda, std::uint32_t batch_count,
                            std::uint32_t group_count, VkDeviceAddress frusta_bda);

    // Dispatches water_cull.comp to frustum/water-plane cull & compact reflection batches (skinned + static).
    bool dispatch_water_cull(VkCommandBuffer cmd, int slot, VkDeviceAddress batches_bda, std::uint32_t batch_count,
                             std::uint32_t group_count, VkDeviceAddress mirror_bda, float target_w, float target_h);

    [[nodiscard]] bool zone_cull_ready() const noexcept { return cull_pipe_ != VK_NULL_HANDLE; }
    [[nodiscard]] bool water_cull_ready() const noexcept { return water_cull_pipe_ != VK_NULL_HANDLE; }
    [[nodiscard]] VkBuffer indirect_cmd_buffer(int slot) const noexcept { return indirect_cmd_buf_[slot & 1].buffer; }
    [[nodiscard]] VkBuffer indirect_count_buffer(int slot) const noexcept { return indirect_count_buf_[slot & 1].buffer; }
    [[nodiscard]] VkBuffer water_cmd_buffer(int slot) const noexcept { return water_cmd_buf_[slot & 1].buffer; }
    [[nodiscard]] VkBuffer water_count_buffer(int slot) const noexcept { return water_count_buf_[slot & 1].buffer; }
    static constexpr std::uint32_t kMaxIndirectBatches = 4096u;
    static constexpr std::uint32_t kMaxIndirectGroups = 1024u;

    [[nodiscard]] VkBuffer out_vertex_buffer(int slot) const noexcept { return out_buf_[slot & 1].buffer; }
    // Per output vertex object motion (two packed half-float words), written when dispatched with motion.
    [[nodiscard]] VkDeviceAddress out_motion_address(int slot) const noexcept { return motion_buf_[slot & 1].address; }
    // Makes room for `vertices` in the slot's output, so no scene is too big for the native path. The slot's earlier
    // buffers are retired at `safe_after`. False only when the GPU is out of memory; the slot then keeps what it had.
    [[nodiscard]] bool reserve(const Context &ctx, Retirer &retirer, int slot, std::uint32_t vertices,
                               std::uint64_t safe_after);
    [[nodiscard]] std::uint32_t capacity(int slot) const noexcept { return capacity_[slot & 1]; }
    static constexpr std::uint32_t kInitialVertices = 262144u; // about 12 MiB per slot; the busiest maps use 100k

private:
    static constexpr int kOutSlots = 2;

    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkPipeline pipe_ = VK_NULL_HANDLE;
    VkPipelineLayout plane_layout_ = VK_NULL_HANDLE;
    VkPipeline plane_pipe_ = VK_NULL_HANDLE;
    VkPipelineLayout cull_layout_ = VK_NULL_HANDLE;
    VkPipeline cull_pipe_ = VK_NULL_HANDLE;
    VkPipelineLayout water_cull_layout_ = VK_NULL_HANDLE;
    VkPipeline water_cull_pipe_ = VK_NULL_HANDLE;
    // One per frame in flight, so consecutive native frames never overwrite a stream the GPU still reads.
    Buffer out_buf_[kOutSlots];
    Buffer motion_buf_[kOutSlots];
    Buffer indirect_cmd_buf_[kOutSlots];
    Buffer indirect_count_buf_[kOutSlots];
    Buffer water_cmd_buf_[kOutSlots];
    Buffer water_count_buf_[kOutSlots];
    Buffer plane_history_; // the mirror plane of the last dispatch, so one frame's stray peak cannot move it
    bool plane_history_clear_ = true;
    std::uint32_t capacity_[kOutSlots]{};
};

} // namespace mhf::psp::vk
