#include "vk_interpolate.hpp"
#include "vk_shaders_spv.hpp"
#include "../gpu_common.hpp"

namespace mhf::psp::vk {

bool GpuInterpolator::init(const Context &ctx) {
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(PlacePush)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1, &pcr};
    if (vkCreatePipelineLayout(ctx.device, &plci, nullptr, &layout_) != VK_SUCCESS) return false;

    auto mod = ctx.create_scoped_shader_module(shaders::kPlaceV2CompSpv);
    if (!mod) {
        shutdown(ctx);
        return false;
    }

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cpci.layout = layout_;
    const VkResult r = vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &cpci, nullptr, &pipe_);
    if (r != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }

    {
        VkPushConstantRange plane_pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(WaterPlanePush)};
        VkPipelineLayoutCreateInfo plane_plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1,
                                              &plane_pcr};
        auto plane_mod = ctx.create_scoped_shader_module(shaders::kWaterPlaneCompSpv);
        // The water mirror is optional: without it the water keeps its screen-space reflection.
        if (plane_mod && vkCreatePipelineLayout(ctx.device, &plane_plci, nullptr, &plane_layout_) == VK_SUCCESS) {
            VkComputePipelineCreateInfo plane_cpci = cpci;
            plane_cpci.stage.module = plane_mod;
            plane_cpci.layout = plane_layout_;
            if (vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &plane_cpci, nullptr, &plane_pipe_) != VK_SUCCESS)
                plane_pipe_ = VK_NULL_HANDLE;
        }
    }

    // Double-buffered 1x clip-space output vertex capacity (one per frame-in-flight) so consecutive native frames
    // never overwrite each other's vertex stream and can overlap asynchronously on the GPU.
    const VkDeviceSize out_bytes = VkDeviceSize{max_in_vertices_} * sizeof(gpu_common::GpuVertex);
    const VkDeviceSize motion_bytes = VkDeviceSize{max_in_vertices_} * 2u * sizeof(std::uint32_t);
    for (int i = 0; i < kOutSlots; ++i) {
        if (!out_buf_[i].create(ctx, "interpolated vertices", out_bytes,
                                VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                device_memory()) ||
            !motion_buf_[i].create(ctx, "interpolated motion", motion_bytes,
                                   VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                   device_memory()) ||
            out_buf_[i].address == 0 || motion_buf_[i].address == 0) {
            shutdown(ctx);
            return false;
        }
    }
    if (!plane_history_.create(ctx, "water plane history", 16u,
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                   VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                               device_memory()) ||
        plane_history_.address == 0) {
        shutdown(ctx);
        return false;
    }
    plane_history_clear_ = true;
    return true;
}

void GpuInterpolator::shutdown(const Context &ctx) {
    for (int i = 0; i < kOutSlots; ++i) {
        out_buf_[i].destroy_now(ctx);
        motion_buf_[i].destroy_now(ctx);
    }
    plane_history_.destroy_now(ctx);
    if (pipe_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(ctx.device, pipe_, nullptr);
        pipe_ = VK_NULL_HANDLE;
    }
    if (plane_pipe_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(ctx.device, plane_pipe_, nullptr);
        plane_pipe_ = VK_NULL_HANDLE;
    }
    if (plane_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, plane_layout_, nullptr);
        plane_layout_ = VK_NULL_HANDLE;
    }
    if (layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, layout_, nullptr);
        layout_ = VK_NULL_HANDLE;
    }
}

void GpuInterpolator::dispatch_place_v2(VkCommandBuffer cmd, int slot, VkDeviceAddress raw_verts_old_bda,
                                        VkDeviceAddress raw_verts_new_bda, VkDeviceAddress transforms_bda,
                                        std::uint32_t vertex_count, float phase, bool motion,
                                        float motion_dphase, VkDeviceAddress skin_verts_bda,
                                        VkDeviceAddress bone_palettes_bda) {
    if (!ready() || vertex_count == 0) return;
    const int s = slot & 1;
    const std::uint32_t count = vertex_count <= max_in_vertices_ ? vertex_count : max_in_vertices_;

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
    PlacePush push{raw_verts_old_bda, raw_verts_new_bda ? raw_verts_new_bda : raw_verts_old_bda,
                   transforms_bda, out_buf_[s].address, count, phase, motion_buf_[s].address, motion_dphase,
                   motion ? 1u : 0u, skin_verts_bda, bone_palettes_bda};
    vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    const std::uint32_t tri_count = count / 3u;
    vkCmdDispatch(cmd, (tri_count + 63u) / 64u, 1u, 1u);

    VkBufferMemoryBarrier2 barrier{};
    barrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    barrier.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    barrier.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    barrier.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_ATTRIBUTE_INPUT_BIT;
    barrier.dstAccessMask = VK_ACCESS_2_VERTEX_ATTRIBUTE_READ_BIT;
    barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    barrier.buffer = out_buf_[s].buffer;
    barrier.offset = 0;
    barrier.size = static_cast<VkDeviceSize>(count) * sizeof(gpu_common::GpuVertex);
    // The GE vertex shader reads object motion through its buffer address.
    VkBufferMemoryBarrier2 barriers[2]{barrier, barrier};
    barriers[1].dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT;
    barriers[1].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    barriers[1].buffer = motion_buf_[s].buffer;
    barriers[1].size = static_cast<VkDeviceSize>(count) * 2u * sizeof(std::uint32_t);

    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.bufferMemoryBarrierCount = motion ? 2u : 1u;
    dep.pBufferMemoryBarriers = barriers;
    vkCmdPipelineBarrier2(cmd, &dep);
}

bool GpuInterpolator::dispatch_water_plane(VkCommandBuffer cmd, int slot, VkDeviceAddress ranges_bda,
                                           std::uint32_t range_count, VkDeviceAddress mirror_bda, float target_w,
                                           float target_h) {
    if (plane_pipe_ == VK_NULL_HANDLE || range_count == 0) return false;
    if (plane_history_clear_) {
        vkCmdFillBuffer(cmd, plane_history_.buffer, 0, 16u, 0u);
        plane_history_clear_ = false;
    }
    // Scope input synchronization to place_v2's vertex output and the 16-byte plane history buffer so
    // water_plane.comp never waits on unrelated compute passes (e.g. RT GI or the previous frame's post-3D).
    VkBufferMemoryBarrier2 before[2]{};
    before[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    before[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    before[0].srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    before[0].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    before[0].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    before[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before[0].buffer = out_buf_[slot & 1].buffer;
    before[0].offset = 0;
    before[0].size = VK_WHOLE_SIZE;

    before[1].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    before[1].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_CLEAR_BIT;
    before[1].srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT;
    before[1].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    before[1].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    before[1].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before[1].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    before[1].buffer = plane_history_.buffer;
    before[1].offset = 0;
    before[1].size = VK_WHOLE_SIZE;

    VkDependencyInfo dep{};
    dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    dep.bufferMemoryBarrierCount = 2u;
    dep.pBufferMemoryBarriers = before;
    vkCmdPipelineBarrier2(cmd, &dep);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, plane_pipe_);
    WaterPlanePush push{out_buf_[slot & 1].address, ranges_bda, mirror_bda, range_count, target_w, target_h, 0u,
                        plane_history_.address};
    vkCmdPushConstants(cmd, plane_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, 1u, 1u, 1u);

    VkMemoryBarrier2 after{};
    after.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2;
    after.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    after.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    after.dstStageMask = VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
    after.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT;
    VkDependencyInfo after_dep{};
    after_dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    after_dep.memoryBarrierCount = 1u;
    after_dep.pMemoryBarriers = &after;
    vkCmdPipelineBarrier2(cmd, &after_dep);
    return true;
}

} // namespace mhf::psp::vk
