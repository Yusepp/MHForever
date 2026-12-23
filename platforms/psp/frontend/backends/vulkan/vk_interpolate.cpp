#include "vk_interpolate.hpp"
#include "vk_shaders_spv.hpp"
#include "../gpu_common.hpp"

#include <algorithm>
#include <bit>
#include <cstdio>
#include <utility>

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

    if (ctx.caps.multi_draw_indirect) {
        VkPushConstantRange cull_pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(ZoneCullPush)};
        VkPipelineLayoutCreateInfo cull_plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1,
                                             &cull_pcr};
        auto cull_mod = ctx.create_scoped_shader_module(shaders::kZoneCullCompSpv);
        if (cull_mod && vkCreatePipelineLayout(ctx.device, &cull_plci, nullptr, &cull_layout_) == VK_SUCCESS) {
            VkComputePipelineCreateInfo cull_cpci = cpci;
            cull_cpci.stage.module = cull_mod;
            cull_cpci.layout = cull_layout_;
            if (vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &cull_cpci, nullptr, &cull_pipe_) != VK_SUCCESS)
                cull_pipe_ = VK_NULL_HANDLE;
        }
        if (cull_pipe_ != VK_NULL_HANDLE) {
            const VkDeviceSize cmd_bytes = VkDeviceSize{kMaxIndirectBatches} * sizeof(VkDrawIndirectCommand);
            const VkDeviceSize cnt_bytes = VkDeviceSize{kMaxIndirectGroups} * sizeof(std::uint32_t);
            for (int i = 0; i < kOutSlots; ++i) {
                if (!indirect_cmd_buf_[i].create(ctx, "zone indirect cmds", cmd_bytes,
                                                 VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                     VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                 device_memory()) ||
                    !indirect_count_buf_[i].create(ctx, "zone indirect counts", cnt_bytes,
                                                   VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                       VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                       VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                   device_memory()) ||
                    indirect_cmd_buf_[i].address == 0 || indirect_count_buf_[i].address == 0) {
                    vkDestroyPipeline(ctx.device, cull_pipe_, nullptr);
                    cull_pipe_ = VK_NULL_HANDLE;
                    break;
                }
            }
        }
        VkPushConstantRange wcull_pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(WaterCullPush)};
        VkPipelineLayoutCreateInfo wcull_plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1,
                                              &wcull_pcr};
        auto wcull_mod = ctx.create_scoped_shader_module(shaders::kWaterCullCompSpv);
        if (wcull_mod && vkCreatePipelineLayout(ctx.device, &wcull_plci, nullptr, &water_cull_layout_) == VK_SUCCESS) {
            VkComputePipelineCreateInfo wcull_cpci = cpci;
            wcull_cpci.stage.module = wcull_mod;
            wcull_cpci.layout = water_cull_layout_;
            if (vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &wcull_cpci, nullptr, &water_cull_pipe_) != VK_SUCCESS)
                water_cull_pipe_ = VK_NULL_HANDLE;
        }
        if (water_cull_pipe_ != VK_NULL_HANDLE) {
            const VkDeviceSize cmd_bytes = VkDeviceSize{kMaxIndirectBatches} * sizeof(VkDrawIndirectCommand);
            const VkDeviceSize cnt_bytes = VkDeviceSize{kMaxIndirectGroups} * sizeof(std::uint32_t);
            for (int i = 0; i < kOutSlots; ++i) {
                if (!water_cmd_buf_[i].create(ctx, "water indirect cmds", cmd_bytes,
                                              VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                  VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                              device_memory()) ||
                    !water_count_buf_[i].create(ctx, "water indirect counts", cnt_bytes,
                                                VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                                                    VK_BUFFER_USAGE_TRANSFER_DST_BIT |
                                                    VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                                                device_memory()) ||
                    water_cmd_buf_[i].address == 0 || water_count_buf_[i].address == 0) {
                    vkDestroyPipeline(ctx.device, water_cull_pipe_, nullptr);
                    water_cull_pipe_ = VK_NULL_HANDLE;
                    break;
                }
            }
        }
    }

    // Double-buffered 1x clip-space output vertex capacity (one per frame-in-flight) so consecutive native frames
    // never overwrite each other's vertex stream and can overlap asynchronously on the GPU.
    Retirer none; // nothing to retire yet
    for (int i = 0; i < kOutSlots; ++i) {
        if (!reserve(ctx, none, i, kInitialVertices, 0)) {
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

bool GpuInterpolator::reserve(const Context &ctx, Retirer &retirer, int slot, std::uint32_t vertices,
                              std::uint64_t safe_after) {
    const int s = slot & 1;
    if (vertices <= capacity_[s]) return true;
    const std::uint32_t room = std::bit_ceil(vertices);
    Buffer out, motion;
    if (!out.create(ctx, "interpolated vertices", VkDeviceSize{room} * sizeof(gpu_common::GpuVertex),
                    VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT |
                        VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                    device_memory()) ||
        !motion.create(ctx, "interpolated motion", VkDeviceSize{room} * 2u * sizeof(std::uint32_t),
                       VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                       device_memory()) ||
        out.address == 0 || motion.address == 0) {
        out.destroy_now(ctx);
        motion.destroy_now(ctx);
        return false;
    }
    if (capacity_[s] != 0) {
        retirer.retire(out_buf_[s], safe_after);
        retirer.retire(motion_buf_[s], safe_after);
        std::fprintf(stderr, "[vk] native vertex output grows from %u to %u vertices\n", capacity_[s], room);
    }
    out_buf_[s] = std::move(out);
    motion_buf_[s] = std::move(motion);
    capacity_[s] = room;
    return true;
}

void GpuInterpolator::shutdown(const Context &ctx) {
    for (int i = 0; i < kOutSlots; ++i) {
        capacity_[i] = 0;
        out_buf_[i].destroy_now(ctx);
        motion_buf_[i].destroy_now(ctx);
        indirect_cmd_buf_[i].destroy_now(ctx);
        indirect_count_buf_[i].destroy_now(ctx);
        water_cmd_buf_[i].destroy_now(ctx);
        water_count_buf_[i].destroy_now(ctx);
    }
    plane_history_.destroy_now(ctx);
    if (water_cull_pipe_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(ctx.device, water_cull_pipe_, nullptr);
        water_cull_pipe_ = VK_NULL_HANDLE;
    }
    if (water_cull_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, water_cull_layout_, nullptr);
        water_cull_layout_ = VK_NULL_HANDLE;
    }
    if (cull_pipe_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(ctx.device, cull_pipe_, nullptr);
        cull_pipe_ = VK_NULL_HANDLE;
    }
    if (cull_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, cull_layout_, nullptr);
        cull_layout_ = VK_NULL_HANDLE;
    }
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
                                        VkDeviceAddress transform_of_bda,
                                        std::uint32_t vertex_count, float phase, bool motion,
                                        float motion_dphase, VkDeviceAddress skin_verts_bda,
                                        VkDeviceAddress bone_palettes_bda) {
    if (!ready() || vertex_count == 0) return;
    const int s = slot & 1;
    const std::uint32_t count = std::min(vertex_count, capacity_[s]); // the caller reserved this much

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
    PlacePush push{raw_verts_old_bda, raw_verts_new_bda ? raw_verts_new_bda : raw_verts_old_bda,
                   transforms_bda, out_buf_[s].address, count, phase, motion_buf_[s].address, motion_dphase,
                   motion ? 1u : 0u, skin_verts_bda, bone_palettes_bda, transform_of_bda};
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

bool GpuInterpolator::dispatch_zone_cull(VkCommandBuffer cmd, int slot, VkDeviceAddress batches_bda,
                                         std::uint32_t batch_count, std::uint32_t group_count,
                                         VkDeviceAddress frustum_bda, bool frustum_valid) {
    if (cull_pipe_ == VK_NULL_HANDLE || batch_count == 0u || group_count == 0u ||
        batch_count > kMaxIndirectBatches || group_count > kMaxIndirectGroups ||
        batches_bda == 0u || frustum_bda == 0u) {
        return false;
    }
    const int s = slot & 1;
    const VkDeviceSize cnt_bytes = VkDeviceSize{group_count} * sizeof(std::uint32_t);
    vkCmdFillBuffer(cmd, indirect_count_buf_[s].buffer, 0, cnt_bytes, 0u);

    VkBufferMemoryBarrier2 clear_bar{};
    clear_bar.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    clear_bar.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    clear_bar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    clear_bar.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    clear_bar.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    clear_bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    clear_bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    clear_bar.buffer = indirect_count_buf_[s].buffer;
    clear_bar.offset = 0;
    clear_bar.size = cnt_bytes;
    VkDependencyInfo clear_dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 1, &clear_bar, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &clear_dep);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cull_pipe_);
    ZoneCullPush push{batches_bda, indirect_cmd_buf_[s].address, indirect_count_buf_[s].address,
                      frustum_bda, batch_count, frustum_valid ? 1u : 0u};
    vkCmdPushConstants(cmd, cull_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (batch_count + 63u) / 64u, 1u, 1u);

    VkBufferMemoryBarrier2 bars[2]{};
    bars[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    bars[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    bars[0].srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    bars[0].dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    bars[0].dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    bars[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bars[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bars[0].buffer = indirect_cmd_buf_[s].buffer;
    bars[0].offset = 0;
    bars[0].size = VkDeviceSize{batch_count} * sizeof(VkDrawIndirectCommand);
    bars[1] = bars[0];
    bars[1].buffer = indirect_count_buf_[s].buffer;
    bars[1].size = cnt_bytes;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 2, bars, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dep);
    return true;
}

bool GpuInterpolator::dispatch_water_cull(VkCommandBuffer cmd, int slot, VkDeviceAddress batches_bda,
                                          std::uint32_t batch_count, std::uint32_t group_count,
                                          VkDeviceAddress mirror_bda, float target_w, float target_h) {
    if (water_cull_pipe_ == VK_NULL_HANDLE || batch_count == 0u || group_count == 0u ||
        batch_count > kMaxIndirectBatches || group_count > kMaxIndirectGroups || batches_bda == 0u) {
        return false;
    }
    const int s = slot & 1;
    const VkDeviceSize cnt_bytes = VkDeviceSize{group_count} * sizeof(std::uint32_t);
    vkCmdFillBuffer(cmd, water_count_buf_[s].buffer, 0, cnt_bytes, 0u);

    // Order place_v2.comp / water_plane.comp writes and the count clear before water_cull.comp reads them.
    VkMemoryBarrier2 comp_bar{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
    VkBufferMemoryBarrier2 clear_bar{};
    clear_bar.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    clear_bar.srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    clear_bar.srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    clear_bar.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    clear_bar.dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    clear_bar.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    clear_bar.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    clear_bar.buffer = water_count_buf_[s].buffer;
    clear_bar.offset = 0;
    clear_bar.size = cnt_bytes;
    VkDependencyInfo pre_dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &comp_bar, 1, &clear_bar, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &pre_dep);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, water_cull_pipe_);
    WaterCullPush push{out_buf_[s].address, batches_bda, water_cmd_buf_[s].address, water_count_buf_[s].address,
                       mirror_bda, target_w, target_h, mirror_bda != 0u ? 1u : 0u, 0u};
    vkCmdPushConstants(cmd, water_cull_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, batch_count, 1u, 1u);

    VkBufferMemoryBarrier2 bars[2]{};
    bars[0].sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
    bars[0].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
    bars[0].srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    bars[0].dstStageMask = VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    bars[0].dstAccessMask = VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT;
    bars[0].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bars[0].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    bars[0].buffer = water_cmd_buf_[s].buffer;
    bars[0].offset = 0;
    bars[0].size = VkDeviceSize{batch_count} * sizeof(VkDrawIndirectCommand);
    bars[1] = bars[0];
    bars[1].buffer = water_count_buf_[s].buffer;
    bars[1].size = cnt_bytes;
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 2, bars, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dep);
    return true;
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
