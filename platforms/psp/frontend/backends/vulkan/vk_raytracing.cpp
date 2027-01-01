#include "vk_raytracing.hpp"
#include "vk_shaders_spv.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace mhf::psp::vk {

namespace {

// Hashes a chunk's shape: its vertices relative to the first, sampled (up to 16) and quantized to 4 units, so the
// float noise of the move into the trace's world (a few tenths of a unit) leaves the same chunk the same hash.
std::uint64_t hash_rt_shape(const RtVertex *verts, std::uint32_t count) noexcept {
    std::uint64_t h = static_cast<std::uint64_t>(count) * 0x9E3779B97F4A7C15ull;
    if (count == 0u) return h;
    const RtVertex o = verts[0];
    const std::uint32_t step = std::max<std::uint32_t>(1u, count / 16u);
    const auto q = [](float d) {
        return static_cast<std::uint32_t>(static_cast<std::int32_t>(std::lround(d * 0.25f)));
    };
    for (std::uint32_t i = 1u; i < count; i += step) {
        const auto qx = q(verts[i].x - o.x);
        const auto qy = q(verts[i].y - o.y);
        const auto qz = q(verts[i].z - o.z);
        h ^= (static_cast<std::uint64_t>(qx) << 21u) ^
             (static_cast<std::uint64_t>(qy) << 42u) ^
             static_cast<std::uint64_t>(qz);
        h *= 0xBF58476D1CE4E5B9ull;
    }
    return h;
}

void invert_rigid_col(const float v[16], float out[16]) noexcept {
    out[0] = v[0]; out[1] = v[4]; out[2]  = v[8];  out[3]  = 0.0f;
    out[4] = v[1]; out[5] = v[5]; out[6]  = v[9];  out[7]  = 0.0f;
    out[8] = v[2]; out[9] = v[6]; out[10] = v[10]; out[11] = 0.0f;
    const float tx = v[12], ty = v[13], tz = v[14];
    out[12] = -(v[0] * tx + v[1] * ty + v[2] * tz);
    out[13] = -(v[4] * tx + v[5] * ty + v[6] * tz);
    out[14] = -(v[8] * tx + v[9] * ty + v[10] * tz);
    out[15] = 1.0f;
}

} // namespace

void RayTracedShadows::BlasSlot::destroy_now(const Context &ctx) noexcept {
    if (as != VK_NULL_HANDLE && vkDestroyAccelerationStructureKHR) {
        vkDestroyAccelerationStructureKHR(ctx.device, as, nullptr);
        as = VK_NULL_HANDLE;
    }
    as_buf.destroy_now(ctx);
    vtx_buf.destroy_now(ctx);
    albedo_buf.destroy_now(ctx);
    device_addr = 0;
    cached_gen = 0;
    last_used_seq = 0;
    cached_tris = 0;
}

bool RayTracedShadows::init(const Context &ctx, VkDescriptorSetLayout bindless_layout, Retirer &retirer,
                            int static_slots) {
    retirer_ = &retirer;
    static_slots_ = std::clamp(static_slots, 1, kRingSlots);
    if (!ctx.caps.ray_query || !vkCreateAccelerationStructureKHR || !vkCmdBuildAccelerationStructuresKHR ||
        !vkGetAccelerationStructureBuildSizesKHR || !vkGetAccelerationStructureDeviceAddressKHR) {
        return false;
    }

    VkPhysicalDeviceAccelerationStructurePropertiesKHR as_props{};
    as_props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ACCELERATION_STRUCTURE_PROPERTIES_KHR;
    VkPhysicalDeviceProperties2 props{};
    props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    props.pNext = &as_props;
    vkGetPhysicalDeviceProperties2(ctx.physical_device, &props);
    scratch_alignment_ = as_props.minAccelerationStructureScratchOffsetAlignment;

    auto fail_init = [&]() noexcept -> bool {
        if (pipe_ != VK_NULL_HANDLE) { vkDestroyPipeline(ctx.device, pipe_, nullptr); pipe_ = VK_NULL_HANDLE; }
        if (place_pipe_ != VK_NULL_HANDLE) { vkDestroyPipeline(ctx.device, place_pipe_, nullptr); place_pipe_ = VK_NULL_HANDLE; }
        if (place_layout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(ctx.device, place_layout_, nullptr); place_layout_ = VK_NULL_HANDLE; }
        if (pipe_layout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(ctx.device, pipe_layout_, nullptr); pipe_layout_ = VK_NULL_HANDLE; }
        if (mat_pool_ != VK_NULL_HANDLE) { vkDestroyDescriptorPool(ctx.device, mat_pool_, nullptr); mat_pool_ = VK_NULL_HANDLE; }
        if (rt_pool_ != VK_NULL_HANDLE) { vkDestroyDescriptorPool(ctx.device, rt_pool_, nullptr); rt_pool_ = VK_NULL_HANDLE; }
        for (int i = 0; i < kRingSlots; ++i) rt_sets_[i] = VK_NULL_HANDLE;
        if (mat_set_layout_ != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(ctx.device, mat_set_layout_, nullptr); mat_set_layout_ = VK_NULL_HANDLE; }
        if (rt_set_layout_ != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(ctx.device, rt_set_layout_, nullptr); rt_set_layout_ = VK_NULL_HANDLE; }
        return false;
    };

    // Set 1: binding 0 = TLAS, binding 1 = RGBA8 shadow output, binding 2 = RGBA8 probe GI output,
    //        binding 3 = RGBA16F selective specular reflection output.
    VkDescriptorSetLayoutBinding bindings[4]{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    bindings[0].descriptorCount = 1;
    bindings[0].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    bindings[1].descriptorCount = 1;
    bindings[1].stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[2] = bindings[1];
    bindings[2].binding = 2;
    bindings[3] = bindings[1];
    bindings[3].binding = 3;

    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 4, bindings};
    if (vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &rt_set_layout_) != VK_SUCCESS) return fail_init();

    VkDescriptorSetLayoutBinding mat_binding{0, VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    VkDescriptorSetLayoutCreateInfo mat_dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &mat_binding};
    if (vkCreateDescriptorSetLayout(ctx.device, &mat_dslci, nullptr, &mat_set_layout_) != VK_SUCCESS) return fail_init();

    VkDescriptorPoolSize psizes[2]{
        {VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR, static_cast<std::uint32_t>(kRingSlots)},
        {VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, static_cast<std::uint32_t>(3 * kRingSlots)},
    };
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
                                    static_cast<std::uint32_t>(kRingSlots), 2, psizes};
    if (vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &rt_pool_) != VK_SUCCESS) return fail_init();

    VkDescriptorPoolSize mat_psize{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, static_cast<std::uint32_t>(kMatSetCache)};
    VkDescriptorPoolCreateInfo mat_dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
                                        static_cast<std::uint32_t>(kMatSetCache), 1, &mat_psize};
    if (vkCreateDescriptorPool(ctx.device, &mat_dpci, nullptr, &mat_pool_) != VK_SUCCESS) return fail_init();

    VkDescriptorSetLayout layouts[kRingSlots];
    for (int i = 0; i < kRingSlots; ++i) layouts[i] = rt_set_layout_;
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, rt_pool_,
                                     static_cast<std::uint32_t>(kRingSlots), layouts};
    if (vkAllocateDescriptorSets(ctx.device, &dsai, rt_sets_) != VK_SUCCESS) return fail_init();

    VkDescriptorSetLayout set_layouts[3] = {bindless_layout, rt_set_layout_, mat_set_layout_};
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VkDeviceAddress)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 3, set_layouts, 1, &pcr};
    if (vkCreatePipelineLayout(ctx.device, &plci, nullptr, &pipe_layout_) != VK_SUCCESS) return fail_init();

    // Wave32 where the device lets us choose: AMD's advice for divergent ray-query kernels (both rt_shadows.comp and
    // rt_gi_probes.comp; context enables subgroupSizeControl whenever the device supports it).
    VkPhysicalDeviceVulkan13Features f13{}; f13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES; f13.pNext = nullptr;
    VkPhysicalDeviceFeatures2 feats{}; feats.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2; feats.pNext = &f13;
    vkGetPhysicalDeviceFeatures2(ctx.physical_device, &feats);
    VkPhysicalDeviceVulkan13Properties p13{}; p13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_PROPERTIES; p13.pNext = nullptr;
    VkPhysicalDeviceProperties2 props13{}; props13.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2; props13.pNext = &p13;
    vkGetPhysicalDeviceProperties2(ctx.physical_device, &props13);
    VkPipelineShaderStageRequiredSubgroupSizeCreateInfo wave32{
        VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_REQUIRED_SUBGROUP_SIZE_CREATE_INFO, nullptr, 32u};
    const bool use_wave32 = f13.subgroupSizeControl && p13.minSubgroupSize <= 32u && p13.maxSubgroupSize >= 32u &&
                            (p13.requiredSubgroupSizeStages & VK_SHADER_STAGE_COMPUTE_BIT) != 0u;

    auto mod = ctx.create_scoped_shader_module(shaders::kRtShadowsCompSpv);
    if (!mod) return fail_init();

    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, use_wave32 ? &wave32 : nullptr, 0,
                  VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", nullptr};
    cpci.layout = pipe_layout_;
    const VkResult res = vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &cpci, nullptr, &pipe_);
    if (res != VK_SUCCESS) return fail_init();

    const VkPushConstantRange place_range{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(RtPlacePush)};
    const VkPipelineLayoutCreateInfo place_info{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 0, nullptr, 1,
                                                &place_range};
    if (vkCreatePipelineLayout(ctx.device, &place_info, nullptr, &place_layout_) != VK_SUCCESS) return fail_init();
    auto place_mod = ctx.create_scoped_shader_module(shaders::kRtPlaceCompSpv);
    if (!place_mod) return fail_init();
    VkComputePipelineCreateInfo place_cpci{};
    place_cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    place_cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT,
                        place_mod, "main", nullptr};
    place_cpci.layout = place_layout_;
    if (vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &place_cpci, nullptr, &place_pipe_) != VK_SUCCESS)
        return fail_init();

    // Probe GI is optional: without its pipeline the shadows still work.
    if (auto gi_mod = ctx.create_scoped_shader_module(shaders::kRtGiProbesCompSpv)) {
        cpci.stage.module = gi_mod;
        if (vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &cpci, nullptr, &gi_pipe_) != VK_SUCCESS) {
            gi_pipe_ = VK_NULL_HANDLE;
        }
        cpci.stage.pNext = nullptr;
    }
    if (gi_pipe_ != VK_NULL_HANDLE) {
        if (auto red_mod = ctx.create_scoped_shader_module(shaders::kRtGiReduceCompSpv)) {
            cpci.stage.module = red_mod;
            if (vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &cpci, nullptr, &gi_reduce_pipe_) !=
                VK_SUCCESS) {
                gi_reduce_pipe_ = VK_NULL_HANDLE;
            }
        }
        // The probes and the composite's reference come as a pair.
        if (gi_reduce_pipe_ == VK_NULL_HANDLE) {
            vkDestroyPipeline(ctx.device, gi_pipe_, nullptr);
            gi_pipe_ = VK_NULL_HANDLE;
        }
    }
    return true;
}

void RayTracedShadows::shutdown(const Context &ctx, BindlessDescriptors &desc) {
    if (pipe_ != VK_NULL_HANDLE) { vkDestroyPipeline(ctx.device, pipe_, nullptr); pipe_ = VK_NULL_HANDLE; }
    if (place_pipe_ != VK_NULL_HANDLE) { vkDestroyPipeline(ctx.device, place_pipe_, nullptr); place_pipe_ = VK_NULL_HANDLE; }
    if (place_layout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(ctx.device, place_layout_, nullptr); place_layout_ = VK_NULL_HANDLE; }
    if (gi_pipe_ != VK_NULL_HANDLE) { vkDestroyPipeline(ctx.device, gi_pipe_, nullptr); gi_pipe_ = VK_NULL_HANDLE; }
    if (gi_reduce_pipe_ != VK_NULL_HANDLE) {
        vkDestroyPipeline(ctx.device, gi_reduce_pipe_, nullptr);
        gi_reduce_pipe_ = VK_NULL_HANDLE;
    }
    gi_irr_.destroy_now(ctx);
    gi_avg_.destroy_now(ctx);
    gi_depth_.destroy_now(ctx);
    gi_state_.destroy_now(ctx);
    gi_cleared_ = false;
    if (pipe_layout_ != VK_NULL_HANDLE) { vkDestroyPipelineLayout(ctx.device, pipe_layout_, nullptr); pipe_layout_ = VK_NULL_HANDLE; }
    if (rt_pool_ != VK_NULL_HANDLE) { vkDestroyDescriptorPool(ctx.device, rt_pool_, nullptr); rt_pool_ = VK_NULL_HANDLE; }
    if (mat_pool_ != VK_NULL_HANDLE) { vkDestroyDescriptorPool(ctx.device, mat_pool_, nullptr); mat_pool_ = VK_NULL_HANDLE; }
    for (auto &e : mat_cache_) e = {};
    mat_cache_next_ = 0u;
    for (int i = 0; i < kRingSlots; ++i) {
        rt_sets_[i] = VK_NULL_HANDLE;
        if (tlas_[i] != VK_NULL_HANDLE && vkDestroyAccelerationStructureKHR) {
            vkDestroyAccelerationStructureKHR(ctx.device, tlas_[i], nullptr);
            tlas_[i] = VK_NULL_HANDLE;
        }
        tlas_buf_[i].destroy_now(ctx);
        inst_buf_[i].destroy_now(ctx);
        scratch_buf_[i].destroy_now(ctx);
        static_blas_[i].destroy_now(ctx);
        dyn_blas_[i].destroy_now(ctx);
        tlas_valid_[i] = false;
        rt_desc_dirty_[i] = true;
    }
    if (rt_set_layout_ != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(ctx.device, rt_set_layout_, nullptr); rt_set_layout_ = VK_NULL_HANDLE; }
    if (mat_set_layout_ != VK_NULL_HANDLE) { vkDestroyDescriptorSetLayout(ctx.device, mat_set_layout_, nullptr); mat_set_layout_ = VK_NULL_HANDLE; }
    active_static_slot_ = -1;
    reset_zone_cache();
    out_.destroy_now(ctx, &desc);
    gi_out_.destroy_now(ctx, &desc);
    refl_out_.destroy_now(ctx, &desc);
    refl_written_ = false;
}

bool RayTracedShadows::ensure_buf(const Context &ctx, Buffer &b, const char *name, VkDeviceSize needed,
                                  VkBufferUsageFlags usage, bool host_visible, VkDeviceSize min_alloc) {
    if (needed < min_alloc) needed = min_alloc;
    if (!b.empty() && b.size >= needed) return true;
    retirer_->retire(b, after_recording(ctx));
    const VkDeviceSize alloc_sz = std::max<VkDeviceSize>(needed, (needed * 3u) / 2u);
    if (!b.create(ctx, name, alloc_sz, usage | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                  host_visible ? upload_memory() : device_memory())) {
        return false;
    }
    return b.address != 0;
}

namespace {

// How far apart two placements of a chunk may be (trace space) and still count as the same place.
constexpr float kAnchorTolerance = 8.0f;

bool near_anchor(const RtVertex &a, const RtVertex &b) noexcept {
    return std::fabs(a.x - b.x) <= kAnchorTolerance && std::fabs(a.y - b.y) <= kAnchorTolerance &&
           std::fabs(a.z - b.z) <= kAnchorTolerance;
}

} // namespace

bool RayTracedShadows::in_zone(std::uint64_t shape, const RtVertex &anchor) const {
    const auto it = zone_chunks_.find(shape);
    if (it == zone_chunks_.end()) return false;
    return std::any_of(it->second.begin(), it->second.end(),
                       [&](const RtVertex &a) { return near_anchor(a, anchor); });
}

bool RayTracedShadows::seen_enough(std::uint64_t shape, const RtVertex &anchor) {
    constexpr std::uint32_t kFramesToConfirm = 3u;
    if (candidate_count_ > 65536u) {
        zone_candidates_.clear();
        candidate_count_ = 0;
    }
    std::vector<Sighting> &list = zone_candidates_[shape];
    auto it = std::find_if(list.begin(), list.end(), [&](const Sighting &s) { return near_anchor(s.anchor, anchor); });
    if (it == list.end()) {
        list.push_back({anchor, static_frame_, 1u});
        ++candidate_count_;
        return false;
    }
    if (it->last_frame != static_frame_) {
        it->last_frame = static_frame_;
        ++it->frames;
    }
    if (it->frames < kFramesToConfirm) return false;
    list.erase(it);
    --candidate_count_;
    return true;
}

bool RayTracedShadows::upload_albedo(const Context &ctx, BlasSlot &slot) {
    const std::size_t tris = slot.cached_tris;
    if (!ensure_buf(ctx, slot.albedo_buf, "rt blas albedo", tris * sizeof(std::uint32_t),
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true, 256u * 1024u)) {
        return false;
    }
    auto *dst = static_cast<std::uint32_t *>(slot.albedo_buf.mapped);
    const std::size_t n = std::min(tris, zone_static_albedo_.size());
    std::memcpy(dst, zone_static_albedo_.data(), n * sizeof(std::uint32_t));
    std::fill(dst + n, dst + tris, 0xFF808080u);
    return true;
}

bool RayTracedShadows::ensure_vertices(const Context &ctx, BlasSlot &slot, std::uint32_t triangles,
                                       VkDeviceSize min_alloc) {
    return ensure_buf(ctx, slot.vtx_buf, "rt blas vertices", VkDeviceSize{triangles} * 3u * sizeof(RtVertex),
                      VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR |
                          VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, // probe GI reads hit normals from it
                      true, min_alloc);
}

bool RayTracedShadows::build_blas(VkCommandBuffer cmd, const Context &ctx, BlasSlot &slot, Buffer &scratch,
                                  std::uint32_t tri_count, VkBuildAccelerationStructureFlagsKHR flags,
                                  VkDeviceSize min_as_alloc) {
    if (tri_count == 0u) return false;
    VkAccelerationStructureGeometryTrianglesDataKHR tris{}; tris.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_TRIANGLES_DATA_KHR; tris.pNext = nullptr;
    tris.vertexFormat = VK_FORMAT_R32G32B32_SFLOAT;
    tris.vertexData.deviceAddress = slot.vtx_buf.address;
    tris.vertexStride = sizeof(RtVertex);
    tris.maxVertex = tri_count * 3u - 1u;
    tris.indexType = VK_INDEX_TYPE_NONE_KHR;

    VkAccelerationStructureGeometryKHR geom{}; geom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR; geom.pNext = nullptr;
    geom.geometryType = VK_GEOMETRY_TYPE_TRIANGLES_KHR;
    geom.flags = VK_GEOMETRY_OPAQUE_BIT_KHR;
    geom.geometry.triangles = tris;

    VkAccelerationStructureBuildGeometryInfoKHR bgi{}; bgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR; bgi.pNext = nullptr;
    bgi.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
    bgi.flags = flags;
    bgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    bgi.geometryCount = 1;
    bgi.pGeometries = &geom;

    VkAccelerationStructureBuildSizesInfoKHR sizes{}; sizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR; sizes.pNext = nullptr;
    vkGetAccelerationStructureBuildSizesKHR(ctx.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &bgi, &tri_count, &sizes);

    if (slot.as == VK_NULL_HANDLE || slot.as_buf.size < sizes.accelerationStructureSize) {
        // Earlier submissions may still trace the old structure; this slot is idle, so it is unused after this one.
        retirer_->retire(slot.as, slot.as_buf, after_recording(ctx));
        const VkDeviceSize as_alloc = std::max(sizes.accelerationStructureSize, min_as_alloc);
        if (!ensure_buf(ctx, slot.as_buf, "rt blas storage", as_alloc,
                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false, as_alloc)) {
            return false;
        }
        VkAccelerationStructureCreateInfoKHR asci{}; asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR; asci.pNext = nullptr;
        asci.buffer = slot.as_buf.buffer;
        asci.size = slot.as_buf.size;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL_KHR;
        if (vkCreateAccelerationStructureKHR(ctx.device, &asci, nullptr, &slot.as) != VK_SUCCESS) return false;
        VkAccelerationStructureDeviceAddressInfoKHR adai{VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_DEVICE_ADDRESS_INFO_KHR, nullptr, slot.as};
        slot.device_addr = vkGetAccelerationStructureDeviceAddressKHR(ctx.device, &adai);
    }

    if (!ensure_buf(ctx, scratch, "rt scratch",
                    std::max<VkDeviceSize>(sizes.buildScratchSize + scratch_alignment_ - 1u, 4u * 1024u * 1024u),
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false)) {
        return false;
    }
    const VkDeviceAddress aligned_scratch = (scratch.address + scratch_alignment_ - 1u) & ~(scratch_alignment_ - 1u);
    bgi.dstAccelerationStructure = slot.as;
    bgi.scratchData.deviceAddress = aligned_scratch;

    VkAccelerationStructureBuildRangeInfoKHR range{tri_count, 0u, 0u, 0u};
    const VkAccelerationStructureBuildRangeInfoKHR *prange = &range;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &bgi, &prange);

    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR,
                        VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR | VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dep);
    slot.cached_tris = tri_count;
    return true;
}

bool RayTracedShadows::update_bvh(VkCommandBuffer cmd, const Context &ctx, int frame_slot,
                                  const std::vector<RtVertex> &static_verts,
                                  const std::vector<RtStaticBatch> &static_batches,
                                  const std::vector<std::uint32_t> &static_albedo,
                                  const std::vector<RtVertex> &dyn_verts,
                                  const float view_mat[16],
                                  const float static_to_trace[16],
                                  bool check_static, const RtPlacedMeshes &placed) {
    if (!ready()) return false;
    const int fs = ((frame_slot % kRingSlots) + kRingSlots) % kRingSlots;
    tlas_valid_[fs] = false;
    last_slot_ = fs;
    ++use_seq_;

    // 0. Detect zone transitions (loading fade or large camera teleport) and accumulate unseen static chunks
    //    persistently per zone so PSP CPU frustum culling NEVER pops off-screen building/tree shadows!
    if (view_mat != nullptr) {
        float inv_v[16]{};
        invert_rigid_col(view_mat, inv_v);
        const float cx = inv_v[12], cy = inv_v[13], cz = inv_v[14];
        if (has_last_cam_) {
            const float dx = cx - last_cam_world_[0];
            const float dy = cy - last_cam_world_[1];
            const float dz = cz - last_cam_world_[2];
            if (dx * dx + dy * dy + dz * dz > 6000.0f * 6000.0f) {
                reset_zone_cache();
            }
        }
        last_cam_world_[0] = cx;
        last_cam_world_[1] = cy;
        last_cam_world_[2] = cz;
        has_last_cam_ = true;
    }

    if (check_static) {
    ++static_frame_;
    // The static vertices in the trace's world (the caller's transform, or as they are).
    std::vector<RtVertex> &trace_verts = trace_scratch_;
    if (static_to_trace != nullptr) {
        const float *m = static_to_trace;
        trace_verts.resize(static_verts.size());
        for (std::size_t i = 0; i < static_verts.size(); ++i) {
            const RtVertex &p = static_verts[i];
            trace_verts[i] = {m[0] * p.x + m[4] * p.y + m[8] * p.z + m[12],
                              m[1] * p.x + m[5] * p.y + m[9] * p.z + m[13],
                              m[2] * p.x + m[6] * p.y + m[10] * p.z + m[14]};
        }
    } else {
        trace_verts = static_verts;
    }
    if (trace_verts.size() < 3u) {
        if (++empty_static_frames_ >= 6u) {
            reset_zone_cache();
        }
    } else {
        empty_static_frames_ = 0u;
        constexpr std::size_t kMaxZoneStaticVerts = 300000u;
        bool added_any = false;
        // Grey for any triangle the caller gave no colour (the two lists always match when it does).
        const auto append_albedo = [&](std::uint32_t v_offset, std::uint32_t tri_verts) {
            const std::size_t first = v_offset / 3u;
            for (std::size_t t = first; t < first + tri_verts / 3u; ++t)
                zone_static_albedo_.push_back(t < static_albedo.size() ? static_albedo[t] : 0xFF808080u);
        };
        const auto add_chunk = [&](std::uint32_t v_offset, std::uint32_t tri_verts) {
            const RtVertex *src = trace_verts.data() + v_offset;
            const std::uint64_t shape = hash_rt_shape(src, tri_verts);
            if (in_zone(shape, src[0]) || !seen_enough(shape, src[0])) return;
            if (zone_static_verts_.size() + tri_verts > kMaxZoneStaticVerts) {
                if (!static_limit_reported_) {
                    std::fprintf(stderr, "[vk][static-bvh-limit] cached_vertices=%zu chunk_vertices=%u limit=%zu\n",
                                 zone_static_verts_.size(), tri_verts, kMaxZoneStaticVerts);
                    static_limit_reported_ = true;
                }
                return;
            }
            zone_chunks_[shape].push_back(src[0]);
            zone_static_verts_.insert(zone_static_verts_.end(), src, src + tri_verts);
            append_albedo(v_offset, tri_verts);
            added_any = true;
        };
        if (!static_batches.empty()) {
            for (const RtStaticBatch &b : static_batches) {
                if (b.v_count < 3u || b.v_offset + b.v_count > trace_verts.size()) continue;
                add_chunk(b.v_offset, (b.v_count / 3u) * 3u);
            }
        } else {
            add_chunk(0u, static_cast<std::uint32_t>((trace_verts.size() / 3u) * 3u));
        }
        if (added_any) ++zone_static_gen_;
    }
    }

    // 1. Static zone BLAS: rebuilt into a guaranteed GPU-idle slot when chunks joined the zone. A walk brings new ones
    // on most game frames, and every build covers the whole zone, so they wait for each other: only probe GI and
    // reflections see this BLAS. A zone that grew by half is built at once, so a new one fills up quickly.
    constexpr std::uint64_t kFramesBetweenBuilds = 8u;
    bool have_static = false;
    VkDeviceAddress static_addr = 0;
    if (zone_static_verts_.size() >= 3u) {
        const BlasSlot *active = active_static_slot_ >= 0 && static_blas_[active_static_slot_].as != VK_NULL_HANDLE
                                     ? &static_blas_[active_static_slot_] : nullptr;
        if (active && (active->cached_gen == zone_static_gen_ ||
                       (static_frame_ < static_built_frame_ + kFramesBetweenBuilds &&
                        zone_static_verts_.size() / 3u < active->cached_tris * 3u / 2u))) {
            static_blas_[active_static_slot_].last_used_seq = use_seq_;
            static_addr = static_blas_[active_static_slot_].device_addr;
            have_static = true;
        } else {
            // Find a slot guaranteed NOT referenced by any in-flight TLAS (use_seq_ - last_used_seq >= static_slots_).
            int free_slot = -1;
            for (int s = 0; s < static_slots_; ++s) {
                if (use_seq_ >= static_blas_[s].last_used_seq + static_cast<std::uint64_t>(static_slots_)) {
                    free_slot = s;
                    break;
                }
            }
            if (free_slot >= 0) {
                auto &blas = static_blas_[free_slot];
                const auto triangles = static_cast<std::uint32_t>(zone_static_verts_.size() / 3u);
                const bool room = ensure_vertices(ctx, blas, triangles, 4u * 1024u * 1024u);
                if (room) std::memcpy(blas.vtx_buf.mapped, zone_static_verts_.data(), triangles * 3u * sizeof(RtVertex));
                if (room &&
                    build_blas(cmd, ctx, blas, scratch_buf_[fs], triangles,
                               VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR, 8u * 1024u * 1024u) &&
                    upload_albedo(ctx, static_blas_[free_slot])) {
                    static_built_ += triangles;
                    static_built_frame_ = static_frame_;
                    static_blas_[free_slot].cached_gen = zone_static_gen_;
                    static_blas_[free_slot].last_used_seq = use_seq_;
                    active_static_slot_ = free_slot;
                    static_addr = static_blas_[free_slot].device_addr;
                    have_static = true;
                }
            } else if (active_static_slot_ >= 0 && static_blas_[active_static_slot_].as != VK_NULL_HANDLE) {
                // All slots in flight this frame: safely reuse the previous static BLAS for one frame.
                static_blas_[active_static_slot_].last_used_seq = use_seq_;
                static_addr = static_blas_[active_static_slot_].device_addr;
                have_static = true;
            }
        }
    }

    // 2. Dynamic character BLAS (hunter + monsters + small rigid weapons/props): rebuilt every native frame,
    // so FAST_BUILD avoids ~0.35ms/frame BVH build spikes on dense character scenes (static BLAS uses FAST_TRACE).
    bool have_dyn = false;
    const auto dyn_triangles = placed.triangles ? placed.triangles : static_cast<std::uint32_t>(dyn_verts.size() / 3u);
    if (dyn_triangles != 0u && ensure_vertices(ctx, dyn_blas_[fs], dyn_triangles, 1u * 1024u * 1024u)) {
        const auto &vertices = dyn_blas_[fs].vtx_buf;
        if (placed.triangles) {
            RtPlacePush push = placed.push;
            push.out_verts = vertices.address;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, place_pipe_);
            vkCmdPushConstants(cmd, place_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
            vkCmdDispatch(cmd, push.chunk_count, 1u, 1u);
            // rt_place.comp's vertices to the build below and to the hit normals of probe GI and the traces.
            VkBufferMemoryBarrier2 written{};
            written.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2;
            written.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            written.srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
            written.dstStageMask = VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR |
                                   VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
            written.dstAccessMask = VK_ACCESS_2_SHADER_READ_BIT;
            written.srcQueueFamilyIndex = written.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
            written.buffer = vertices.buffer;
            written.size = VkDeviceSize{dyn_triangles} * 3u * sizeof(RtVertex);
            const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 1, &written, 0, nullptr};
            vkCmdPipelineBarrier2(cmd, &dep);
        } else {
            std::memcpy(vertices.mapped, dyn_verts.data(), dyn_triangles * 3u * sizeof(RtVertex));
        }
        have_dyn = build_blas(cmd, ctx, dyn_blas_[fs], scratch_buf_[fs], dyn_triangles,
                              VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_BUILD_BIT_KHR, 2u * 1024u * 1024u);
    }

    if (!have_static && !have_dyn) {
        tlas_valid_[fs] = false;
        return false;
    }

    // 3. Per-frame-in-flight 2-Instance TLAS (Static zone + Dynamic characters).
    VkAccelerationStructureInstanceKHR insts[2]{};
    std::uint32_t icount = 0u;
    auto push_inst = [&](VkDeviceAddress blas_addr, std::uint32_t custom_idx, std::uint8_t mask) {
        VkAccelerationStructureInstanceKHR &in = insts[icount++];
        in.transform.matrix[0][0] = 1.0f;
        in.transform.matrix[1][1] = 1.0f;
        in.transform.matrix[2][2] = 1.0f;
        in.instanceCustomIndex = custom_idx;
        in.mask = mask;
        in.flags = VK_GEOMETRY_INSTANCE_TRIANGLE_FACING_CULL_DISABLE_BIT_KHR;
        in.accelerationStructureReference = blas_addr;
    };
    if (have_static) push_inst(static_addr, 0u, kRtMaskStatic);
    tlas_albedo_[fs] = have_static ? static_blas_[active_static_slot_].albedo_buf.address : 0u;
    tlas_static_vtx_[fs] = have_static ? static_blas_[active_static_slot_].vtx_buf.address : 0u;
    if (have_dyn) push_inst(dyn_blas_[fs].device_addr, 1u, kRtMaskDynamic);
    tlas_dyn_vtx_[fs] = have_dyn ? dyn_blas_[fs].vtx_buf.address : 0u;

    if (!ensure_buf(ctx, inst_buf_[fs], "rt instances", sizeof(insts),
                    VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY_BIT_KHR, true)) {
        return false;
    }
    std::memcpy(inst_buf_[fs].mapped, insts, icount * sizeof(VkAccelerationStructureInstanceKHR));

    VkAccelerationStructureGeometryInstancesDataKHR idata{}; idata.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_INSTANCES_DATA_KHR; idata.pNext = nullptr;
    idata.arrayOfPointers = VK_FALSE;
    idata.data.deviceAddress = inst_buf_[fs].address;

    VkAccelerationStructureGeometryKHR tgeom{}; tgeom.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_GEOMETRY_KHR; tgeom.pNext = nullptr;
    tgeom.geometryType = VK_GEOMETRY_TYPE_INSTANCES_KHR;
    tgeom.geometry.instances = idata;

    VkAccelerationStructureBuildGeometryInfoKHR tbgi{}; tbgi.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_GEOMETRY_INFO_KHR; tbgi.pNext = nullptr;
    tbgi.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
    tbgi.flags = VK_BUILD_ACCELERATION_STRUCTURE_PREFER_FAST_TRACE_BIT_KHR;
    tbgi.mode = VK_BUILD_ACCELERATION_STRUCTURE_MODE_BUILD_KHR;
    tbgi.geometryCount = 1;
    tbgi.pGeometries = &tgeom;

    VkAccelerationStructureBuildSizesInfoKHR tsizes{}; tsizes.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_BUILD_SIZES_INFO_KHR; tsizes.pNext = nullptr;
    vkGetAccelerationStructureBuildSizesKHR(ctx.device, VK_ACCELERATION_STRUCTURE_BUILD_TYPE_DEVICE_KHR,
                                            &tbgi, &icount, &tsizes);

    if (tlas_[fs] == VK_NULL_HANDLE || tlas_buf_[fs].size < tsizes.accelerationStructureSize) {
        retirer_->retire(tlas_[fs], tlas_buf_[fs], after_recording(ctx));
        if (!ensure_buf(ctx, tlas_buf_[fs], "rt tlas storage", tsizes.accelerationStructureSize,
                        VK_BUFFER_USAGE_ACCELERATION_STRUCTURE_STORAGE_BIT_KHR, false)) {
            return false;
        }
        VkAccelerationStructureCreateInfoKHR asci{}; asci.sType = VK_STRUCTURE_TYPE_ACCELERATION_STRUCTURE_CREATE_INFO_KHR; asci.pNext = nullptr;
        asci.buffer = tlas_buf_[fs].buffer;
        asci.size = tlas_buf_[fs].size;
        asci.type = VK_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL_KHR;
        if (vkCreateAccelerationStructureKHR(ctx.device, &asci, nullptr, &tlas_[fs]) != VK_SUCCESS) return false;
        rt_desc_dirty_[fs] = true;
    }

    if (!ensure_buf(ctx, scratch_buf_[fs], "rt scratch", tsizes.buildScratchSize + scratch_alignment_ - 1u,
                    VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false)) {
        return false;
    }
    tbgi.dstAccelerationStructure = tlas_[fs];
    tbgi.scratchData.deviceAddress = (scratch_buf_[fs].address + scratch_alignment_ - 1u) & ~(scratch_alignment_ - 1u);

    VkAccelerationStructureBuildRangeInfoKHR trange{icount, 0u, 0u, 0u};
    const VkAccelerationStructureBuildRangeInfoKHR *ptrange = &trange;
    vkCmdBuildAccelerationStructuresKHR(cmd, 1, &tbgi, &ptrange);

    VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR, VK_ACCESS_2_ACCELERATION_STRUCTURE_WRITE_BIT_KHR,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_ACCELERATION_STRUCTURE_READ_BIT_KHR};
    VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dep);
    tlas_valid_[fs] = true;
    return true;
}

bool RayTracedShadows::ensure_output(const Context &ctx, BindlessDescriptors &desc, std::uint32_t hw, std::uint32_t hh) {
    if (out_.bindless_slot != 0u && out_.width == hw && out_.height == hh &&
        gi_out_.bindless_slot != 0u && refl_out_.bindless_slot != 0u) return true;
    // Wait for graphics and async compute before resizing outputs and rewriting rt_sets_[0..1],
    // since ensure_output may be called while the other ring slot is still running on the GPU.
    if (out_.image != VK_NULL_HANDLE && ctx.wait_idle() != VK_SUCCESS) return false;
    // Lighting samples the slots, and a retained scene may still record them. The GI & reflection outputs always
    // exist when RT is active so the shader bindings remain valid even when skipped on a frame.
    retirer_->retire(out_, &desc, after_retained_scenes(ctx));
    retirer_->retire(gi_out_, &desc, after_retained_scenes(ctx));
    retirer_->retire(refl_out_, &desc, after_retained_scenes(ctx));
    constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    if (!out_.create(ctx, &desc, "rt shadow output", hw, hh, VK_FORMAT_R8G8B8A8_UNORM, kUsage,
                     VK_IMAGE_ASPECT_COLOR_BIT) ||
        !gi_out_.create(ctx, &desc, "rt gi output", hw, hh, VK_FORMAT_R8G8B8A8_UNORM, kUsage,
                        VK_IMAGE_ASPECT_COLOR_BIT) ||
        !refl_out_.create(ctx, &desc, "rt refl output", hw, hh, VK_FORMAT_R16G16B16A16_SFLOAT, kUsage,
                          VK_IMAGE_ASPECT_COLOR_BIT) ||
        out_.bindless_slot == 0u || gi_out_.bindless_slot == 0u || refl_out_.bindless_slot == 0u) {
        out_.destroy_now(ctx, &desc);
        gi_out_.destroy_now(ctx, &desc);
        refl_out_.destroy_now(ctx, &desc);
        return false;
    }
    for (int i = 0; i < kRingSlots; ++i) rt_desc_dirty_[i] = true;
    return true;
}

VkDescriptorSet RayTracedShadows::get_or_bind_mat_set(const Context &ctx, VkImageView view) {
    if (view == VK_NULL_HANDLE || mat_pool_ == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    for (const auto &e : mat_cache_) {
        if (e.view == view && e.set != VK_NULL_HANDLE) return e.set;
    }
    auto &slot = mat_cache_[mat_cache_next_];
    mat_cache_next_ = (mat_cache_next_ + 1u) % kMatSetCache;
    if (slot.set == VK_NULL_HANDLE) {
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, mat_pool_, 1, &mat_set_layout_};
        if (vkAllocateDescriptorSets(ctx.device, &ai, &slot.set) != VK_SUCCESS) return VK_NULL_HANDLE;
    }
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, slot.set, 0, 0, 1,
                           VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, nullptr, nullptr};
    vkUpdateDescriptorSets(ctx.device, 1, &w, 0, nullptr);
    slot.view = view;
    return slot.set;
}

// Writes slot `fs`'s TLAS and output images into its set when any changed (before any command uses the set).
void RayTracedShadows::refresh_rt_set(const Context &ctx, int fs) {
    if (!rt_desc_dirty_[fs]) return;
    VkWriteDescriptorSetAccelerationStructureKHR asw{
        VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET_ACCELERATION_STRUCTURE_KHR, nullptr, 1, &tlas_[fs]};
    VkDescriptorImageInfo dii{VK_NULL_HANDLE, out_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo gii{VK_NULL_HANDLE, gi_out_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorImageInfo rii{VK_NULL_HANDLE, refl_out_.view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet writes[4]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].pNext = &asw;
    writes[0].dstSet = rt_sets_[fs];
    writes[0].dstBinding = 0;
    writes[0].descriptorCount = 1;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = rt_sets_[fs];
    writes[1].dstBinding = 1;
    writes[1].descriptorCount = 1;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    writes[1].pImageInfo = &dii;
    writes[2] = writes[1];
    writes[2].dstBinding = 2;
    writes[2].pImageInfo = &gii;
    writes[3] = writes[1];
    writes[3].dstBinding = 3;
    writes[3].pImageInfo = &rii;
    vkUpdateDescriptorSets(ctx.device, 4, writes, 0, nullptr);
    rt_desc_dirty_[fs] = false;
}

namespace {

// The probe grid (rt_gi_common.glsl): a camera-centred 24 x 8 x 24 clipmap, 4.0 m apart (±48 m X/Z, ±16 m Y).
constexpr std::uint32_t kGiDims[3]{24u, 8u, 24u};
constexpr std::uint32_t kGiProbes = kGiDims[0] * kGiDims[1] * kGiDims[2];
constexpr std::uint32_t kGiIrrTexels = 36u;   // 6 x 6 octahedral
constexpr std::uint32_t kGiDepthTexels = 64u; // 8 x 8 octahedral
constexpr float kGiSpacing = 400.0f;
constexpr float kGiHysteresis = 0.95f; // per probe update
constexpr float kGiRayLength = 6000.0f;

// How many frames a full grid update takes (MHF_VK_GI_DIV, 1..16; default 6).
std::uint32_t gi_update_divisor() {
    static const std::uint32_t div = [] {
        const char *v = std::getenv("MHF_VK_GI_DIV");
        const long n = v != nullptr ? std::strtol(v, nullptr, 10) : 6;
        return static_cast<std::uint32_t>(std::clamp(n, 1L, 16L));
    }();
    return div;
}

// A uniformly random rotation (Shoemake's quaternion) for frame `n`, as 3 columns of xyz + pad.
void random_rotation(std::uint32_t n, float out[12]) {
    std::uint32_t h = n * 747796405u + 2891336453u;
    const auto next = [&h] {
        h ^= h >> 16u;
        h *= 0x7FEB352Du;
        h ^= h >> 15u;
        h *= 0x846CA68Bu;
        h ^= h >> 16u;
        return static_cast<float>(h >> 8u) * (1.0f / 16777216.0f);
    };
    const float u1 = next(), u2 = next() * 6.2831853f, u3 = next() * 6.2831853f;
    const float a = std::sqrt(1.0f - u1), b = std::sqrt(u1);
    const float x = a * std::sin(u2), y = a * std::cos(u2), z = b * std::sin(u3), w = b * std::cos(u3);
    const float m[9]{1 - 2 * (y * y + z * z), 2 * (x * y + w * z), 2 * (x * z - w * y),
                     2 * (x * y - w * z), 1 - 2 * (x * x + z * z), 2 * (y * z + w * x),
                     2 * (x * z + w * y), 2 * (y * z - w * x), 1 - 2 * (x * x + y * y)};
    for (int c = 0; c < 3; ++c) {
        for (int r = 0; r < 3; ++r) out[c * 4 + r] = m[c * 3 + r];
        out[c * 4 + 3] = 0.0f;
    }
}

// The strongest (up to RtGiParams::kMaxLights) of the frame's point lights, from view space (+Y down) to the trace
// world through `inv_view` (PSP view +Y up -> world). Returns how many it wrote.
std::uint32_t world_lights(const ViewPointLight *lights, std::uint32_t count, const float inv_view[16],
                           RtGiParams::Light (&out)[RtGiParams::kMaxLights]) {
    if (lights == nullptr) return 0u;
    std::array<std::uint32_t, 64> order{};
    const std::uint32_t total = std::min<std::uint32_t>(count, static_cast<std::uint32_t>(order.size()));
    const std::uint32_t keep = std::min(total, RtGiParams::kMaxLights);
    for (std::uint32_t l = 0u; l < total; ++l) order[l] = l;
    const auto power = [&](std::uint32_t l) {
        const ViewPointLight &vl = lights[l];
        return vl.color_intensity[3] * vl.pos_radius[3] *
               (vl.color_intensity[0] + vl.color_intensity[1] + vl.color_intensity[2]);
    };
    std::partial_sort(order.begin(), order.begin() + keep, order.begin() + total,
                      [&](std::uint32_t a, std::uint32_t b) { return power(a) > power(b); });
    std::uint32_t n = 0u;
    for (std::uint32_t k = 0u; k < keep; ++k) {
        const ViewPointLight &vl = lights[order[k]];
        if (vl.pos_radius[3] <= 0.0f || vl.color_intensity[3] <= 0.0f) continue;
        const float v[3]{vl.pos_radius[0], -vl.pos_radius[1], vl.pos_radius[2]};
        RtGiParams::Light &dst = out[n++];
        for (int a = 0; a < 3; ++a) {
            dst.pos_radius[a] = inv_view[a] * v[0] + inv_view[4 + a] * v[1] + inv_view[8 + a] * v[2] + inv_view[12 + a];
            dst.color[a] = vl.color_intensity[a] * vl.color_intensity[3];
        }
        dst.pos_radius[3] = vl.pos_radius[3];
    }
    return n;
}

} // namespace

int RayTracedShadows::gi_debug_view() noexcept {
    static const int mode = [] {
        const char *v = std::getenv("MHF_VK_DEBUG_RTGI");
        return v != nullptr && v[0] >= '1' && v[0] <= '5' ? v[0] - '0' : 0;
    }();
    return mode;
}

bool RayTracedShadows::update_gi(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                 VkDescriptorSet bindless_set, int frame_slot, std::uint32_t full_w,
                                 std::uint32_t full_h, const float view_mat[16], const RtGiLight &light,
                                 void *params_cpu, VkDeviceAddress params_bda,
                                 std::uint32_t alloc_full_w, std::uint32_t alloc_full_h) {
    gi_params_for_trace_ = 0u;
    const int fs = ((frame_slot % kRingSlots) + kRingSlots) % kRingSlots;
    if (gi_pipe_ == VK_NULL_HANDLE || !tlas_valid_[fs] || tlas_[fs] == VK_NULL_HANDLE || params_cpu == nullptr ||
        params_bda == 0u) {
        return false;
    }
    const std::uint32_t aw = alloc_full_w >= full_w ? alloc_full_w : full_w;
    const std::uint32_t ah = alloc_full_h >= full_h ? alloc_full_h : full_h;
    // trace() uses the same set later in this command buffer: settle its image now so it is not rewritten then.
    if (!ensure_output(ctx, desc, std::max(aw / 2u, 1u), std::max(ah / 2u, 1u))) return false;
    refresh_rt_set(ctx, fs);

    const VkDeviceAddress irr_before = gi_irr_.address, depth_before = gi_depth_.address;
    const VkDeviceAddress state_before = gi_state_.address, avg_before = gi_avg_.address;
    constexpr VkBufferUsageFlags kUsage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (!ensure_buf(ctx, gi_irr_, "rt gi irradiance", VkDeviceSize{kGiProbes} * kGiIrrTexels * 8u, kUsage, false) ||
        !ensure_buf(ctx, gi_depth_, "rt gi depth", VkDeviceSize{kGiProbes} * kGiDepthTexels * 4u, kUsage, false) ||
        !ensure_buf(ctx, gi_state_, "rt gi probe state", VkDeviceSize{kGiProbes} * 32u, kUsage, false) ||
        !ensure_buf(ctx, gi_avg_, "rt gi average", 64u, kUsage, false)) {
        return false;
    }
    if (gi_irr_.address != irr_before || gi_depth_.address != depth_before || gi_state_.address != state_before ||
        gi_avg_.address != avg_before) {
        gi_cleared_ = false;
    }
    if (!gi_cleared_) {
        // A zero state holds epoch 0, which no grid uses: every probe (and the average) starts "not valid yet".
        vkCmdFillBuffer(cmd, gi_state_.buffer, 0, VK_WHOLE_SIZE, 0u);
        vkCmdFillBuffer(cmd, gi_avg_.buffer, 0, VK_WHOLE_SIZE, 0u);
        VkMemoryBarrier2 fill{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_CLEAR_BIT,
                              VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
        VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &fill, 0, nullptr, 0, nullptr};
        vkCmdPipelineBarrier2(cmd, &dep);
        gi_cleared_ = true;
    }

    float inv_v[16];
    invert_rigid_col(view_mat, inv_v);
    const std::uint32_t div = gi_update_divisor();
    RtGiParams gp{};
    random_rotation(gi_frame_, gp.ray_rot);
    gp.sun_dir[0] = light.sun_dir_world[0];
    gp.sun_dir[1] = std::max(light.sun_dir_world[1], 0.38f); // as the sun shadows trace it
    gp.sun_dir[2] = light.sun_dir_world[2];
    const float len = std::sqrt(gp.sun_dir[0] * gp.sun_dir[0] + gp.sun_dir[1] * gp.sun_dir[1] +
                                gp.sun_dir[2] * gp.sun_dir[2]);
    for (int c = 0; c < 3; ++c) gp.sun_dir[c] /= len;
    gp.sun_dir[3] = light.sun ? 1.0f : 0.0f;
    std::copy_n(light.sun_rgb, 3, gp.sun_rgb);
    std::copy_n(light.sky_rgb, 3, gp.sky_rgb);
    for (int a = 0; a < 3; ++a) {
        const int cam_cell = static_cast<int>(std::floor(inv_v[12 + a] / kGiSpacing));
        gp.origin_cell[a] = cam_cell - static_cast<int>(kGiDims[a] / 2u);
        gp.dims[a] = kGiDims[a];
    }
    gp.dims[3] = div;
    gp.grid[0] = kGiSpacing;
    gp.grid[1] = kGiHysteresis;
    gp.grid[2] = kGiRayLength;
    gp.grid[3] = light.strength;
    gp.phase[0] = gi_frame_ % div;
    gp.phase[1] = static_cast<std::uint32_t>(gi_epoch_);
    gp.phase[2] = tlas_albedo_[fs] != 0u ? 1u : 0u;
    gp.irr_bda = gi_irr_.address;
    gp.depth_bda = gi_depth_.address;
    gp.state_bda = gi_state_.address;
    gp.albedo_bda = tlas_albedo_[fs];
    gp.static_vtx_bda = tlas_static_vtx_[fs];
    gp.dyn_vtx_bda = tlas_dyn_vtx_[fs];
    gp.avg_bda = gi_avg_.address;
    const std::uint32_t n_lights = world_lights(light.lights, light.light_count, inv_v, gp.lights);
    gp.phase[3] = n_lights;
    gi_lights_ = n_lights;
    std::memcpy(params_cpu, &gp, sizeof(gp));
    ++gi_frame_;

    // The grid is shared by both slots: order after the last update and the last frame's reads of it.
    VkMemoryBarrier2 before{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    VkDependencyInfo dep_before{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &before, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dep_before);

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gi_pipe_);
    VkDescriptorSet sets[2] = {bindless_set, rt_sets_[fs]};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 2, sets, 0, nullptr);
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params_bda), &params_bda);
    vkCmdDispatch(cmd, (kGiProbes - gp.phase[0] + div - 1u) / div, 1u, 1u);

    // Then the lit-surface average the composite compares against.
    VkMemoryBarrier2 mid{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    VkDependencyInfo dep_mid{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mid, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dep_mid);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, gi_reduce_pipe_);
    vkCmdDispatch(cmd, 1u, 1u, 1u);

    gi_barrier_pending_ = true;
    gi_params_for_trace_ = params_bda;
    gi_apply_ = light.apply;
    gi_rays_ = light.rays;
    return true;
}

bool RayTracedShadows::trace(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                             VkDescriptorSet bindless_set, int frame_slot, std::uint32_t full_w, std::uint32_t full_h,
                             std::uint32_t depth_slot, const float view_mat[16], const LightingFrameInput &in,
                             const float sun_dir_world[3], bool is_cave, bool want_godrays,
                             VkDeviceAddress lights_bda, std::uint32_t light_count,
                             void *params_cpu, VkDeviceAddress params_bda,
                             bool defer_post_barrier, VkImageView mat_id_view, bool wet_outdoors,
                             std::uint32_t alloc_full_w, std::uint32_t alloc_full_h) {
    const int fs = ((frame_slot % kRingSlots) + kRingSlots) % kRingSlots;
    if (!ready() || !tlas_valid_[fs] || tlas_[fs] == VK_NULL_HANDLE || depth_slot == 0u || !params_cpu || params_bda == 0) {
        return false;
    }
    const std::uint32_t hw = std::max(full_w / 2u, 1u);
    const std::uint32_t hh = std::max(full_h / 2u, 1u);
    const std::uint32_t aw = alloc_full_w >= full_w ? alloc_full_w : full_w;
    const std::uint32_t ah = alloc_full_h >= full_h ? alloc_full_h : full_h;
    if (!ensure_output(ctx, desc, std::max(aw / 2u, 1u), std::max(ah / 2u, 1u))) return false;
    active_hw_ = hw;
    active_hh_ = hh;
    const VkDescriptorSet mat_set = get_or_bind_mat_set(ctx, mat_id_view);
    if (mat_set == VK_NULL_HANDLE) return false; // the pipeline needs all three sets

    refresh_rt_set(ctx, fs);

    const bool have_gi = gi_params_for_trace_ != 0u;
    gi_written_ = have_gi && gi_apply_;
    refl_written_ = gi_written_ && refl_out_.bindless_slot != 0u;
    {
        std::array<VkImageMemoryBarrier2, 3> bars{};
        std::uint32_t count = 0;
        auto push = [&](Image &img) {
            const bool fresh = img.layout == VK_IMAGE_LAYOUT_UNDEFINED;
            bars[count++] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                             fresh ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                             fresh ? 0u : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                             img.layout, VK_IMAGE_LAYOUT_GENERAL,
                             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                             img.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            img.layout = VK_IMAGE_LAYOUT_GENERAL;
        };
        push(out_);
        // The trace pipeline binds the GI & reflection storage images even on frames that skip storing to them.
        if (gi_out_.layout != VK_IMAGE_LAYOUT_GENERAL) push(gi_out_);
        if (refl_out_.layout != VK_IMAGE_LAYOUT_GENERAL) push(refl_out_);
        VkMemoryBarrier2 gi_mem{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_READ_BIT};
        const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0,
                                   gi_barrier_pending_ ? 1u : 0u, gi_barrier_pending_ ? &gi_mem : nullptr,
                                   0, nullptr, count, bars.data()};
        gi_barrier_pending_ = false;
        vkCmdPipelineBarrier2(cmd, &dep);
    }

    RtShadowParams rp{};
    invert_rigid_col(view_mat, rp.inv_view);
    const float p00 = std::fabs(in.proj[0]) > 1e-4f ? in.proj[0] : 1.0f;
    const float p11 = std::fabs(in.proj[5]) > 1e-4f ? in.proj[5] : 1.76f;
    rp.proj_info[0] = 1.0f / p00;
    rp.proj_info[1] = 1.0f / p11;
    rp.proj_info[2] = in.proj[10];
    rp.proj_info[3] = std::fabs(in.proj[14]) > 1e-4f ? in.proj[14] : -10.0f;
    rp.vz_and_size[0] = in.vz_scale;
    rp.vz_and_size[1] = in.vz_center;
    rp.vz_and_size[2] = static_cast<float>(full_w);
    rp.vz_and_size[3] = static_cast<float>(full_h);
    rp.sun_dir_world[0] = sun_dir_world[0];
    rp.sun_dir_world[1] = std::max(sun_dir_world[1], 0.38f);
    rp.sun_dir_world[2] = sun_dir_world[2];
    rp.sun_dir_world[3] = 0.018f; // ~1 degree soft sun angular cone
    rp.out_slots[0] = hw;
    rp.out_slots[1] = hh;
    rp.out_slots[2] = depth_slot;
    rp.out_slots[3] = static_cast<std::uint32_t>(((in.render_seq != 0u) ? in.render_seq : in.frame_index) & 0xFFFFu);
    rp.lights_bda = lights_bda;
    rp.light_count = light_count;
    static const bool s_debug_albedo = [] {
        const char *v = std::getenv("MHF_VK_DEBUG_RTALBEDO");
        return v != nullptr && v[0] == '1';
    }();
    rp.flags = (in.temporal_shadows ? 512u : 0u) | (is_cave ? 1u : 0u) | (want_godrays ? 2u : 0u) | (s_debug_albedo ? 4u : 0u) |
               (tlas_albedo_[fs] != 0u ? 8u : 0u) | (have_gi && gi_debug_view() == 1 ? 16u : 0u) |
               (gi_written_ ? 32u : 0u) | (have_gi && gi_debug_view() == 2 ? 64u : 0u) |
               (have_gi && gi_debug_view() == 3 ? 128u : 0u) | (gi_written_ && gi_rays_ ? 256u : 0u) |
               (gi_debug_view() == 5 ? 1024u : 0u) | (refl_written_ ? 2048u : 0u) |
               (refl_written_ && wet_outdoors && !is_cave ? 4096u : 0u);
    rp.albedo_bda = tlas_albedo_[fs];
    rp.gi_bda = gi_params_for_trace_;
    last_gi_params_bda_ = gi_written_ ? gi_params_for_trace_ : 0u;
    gi_params_for_trace_ = 0u;
    std::memcpy(params_cpu, &rp, sizeof(rp));

    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_);
    const VkDescriptorSet sets[3] = {bindless_set, rt_sets_[fs], mat_set};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 3, sets, 0, nullptr);
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params_bda), &params_bda);
    vkCmdDispatch(cmd, (hw + 7u) / 8u, (hh + 7u) / 8u, 1u);

    if (!defer_post_barrier) {
        std::array<VkImageMemoryBarrier2, 3> bars{};
        std::uint32_t count = 0;
        auto push = [&](Image &img) {
            bars[count++] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                             VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                             VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                             VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                             img.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            img.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        };
        push(out_);
        if (gi_written_) push(gi_out_);
        if (refl_written_) push(refl_out_);
        const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, count, bars.data()};
        vkCmdPipelineBarrier2(cmd, &dep);
    }
    return true;
}

} // namespace mhf::psp::vk
