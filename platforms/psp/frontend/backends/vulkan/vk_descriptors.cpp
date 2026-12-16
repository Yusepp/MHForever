#include "vk_descriptors.hpp"

#include <algorithm>
#include <array>
#include <cstdio>

namespace mhf::psp::vk {

std::uint32_t BindlessDescriptors::sampler_index(bool linear, bool mips, bool clamp_s, bool clamp_t, int anisotropy) noexcept {
    std::uint32_t aniso_tier = 0u;
    if (mips) {
        if (anisotropy >= 16) aniso_tier = 3u;
        else if (anisotropy >= 8) aniso_tier = 2u;
        else if (anisotropy >= 4) aniso_tier = 1u;
    }
    return (linear ? 1u : 0u) | (mips ? 2u : 0u) | (clamp_s ? 4u : 0u) | (clamp_t ? 8u : 0u) | (aniso_tier << 4u);
}

bool BindlessDescriptors::init(const Context &ctx) {
    // 1. Pre-create all immutable samplers: the 64 encoded ones, then the shadow comparison sampler.
    samplers_.resize(kSamplerCount, VK_NULL_HANDLE);
    constexpr float kAnisoLevels[4] = {1.0f, 4.0f, 8.0f, 16.0f};
    for (std::uint32_t i = 0; i < kShadowCompareSampler; ++i) {
        const bool linear = (i & 1u) != 0u;
        const bool mips = (i & 2u) != 0u;
        const bool clamp_s = (i & 4u) != 0u;
        const bool clamp_t = (i & 8u) != 0u;
        const float aniso = std::min(kAnisoLevels[(i >> 4u) & 3u], ctx.caps.max_anisotropy);

        VkSamplerCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.minFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.mipmapMode = linear ? VK_SAMPLER_MIPMAP_MODE_LINEAR : VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = clamp_s ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sci.addressModeV = clamp_t ? VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE : VK_SAMPLER_ADDRESS_MODE_REPEAT;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        sci.anisotropyEnable = (mips && aniso > 1.0f) ? VK_TRUE : VK_FALSE;
        sci.maxAnisotropy = aniso;
        sci.maxLod = mips ? VK_LOD_CLAMP_NONE : 0.0f;
        if (vkCreateSampler(ctx.device, &sci, nullptr, &samplers_[i]) != VK_SUCCESS) {
            std::fprintf(stderr, "[vk] failed to create sampler %u\n", i);
            shutdown(ctx);
            return false;
        }
    }

    {
        VkFormatProperties fp{};
        vkGetPhysicalDeviceFormatProperties(ctx.physical_device, VK_FORMAT_D32_SFLOAT, &fp);
        const bool linear = (fp.optimalTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_FILTER_LINEAR_BIT) != 0u;
        VkSamplerCreateInfo sci{};
        sci.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
        sci.magFilter = linear ? VK_FILTER_LINEAR : VK_FILTER_NEAREST;
        sci.minFilter = sci.magFilter;
        sci.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
        sci.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        sci.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        sci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_BORDER;
        sci.borderColor = VK_BORDER_COLOR_FLOAT_OPAQUE_WHITE;
        sci.compareEnable = VK_TRUE;
        sci.compareOp = VK_COMPARE_OP_LESS_OR_EQUAL;
        if (vkCreateSampler(ctx.device, &sci, nullptr, &samplers_[kShadowCompareSampler]) != VK_SUCCESS) {
            std::fprintf(stderr, "[vk] failed to create the shadow comparison sampler\n");
            shutdown(ctx);
            return false;
        }
    }

    // 2. Global Descriptor Set Layout (Set 0).
    std::array<VkDescriptorSetLayoutBinding, 2> bindings{};
    bindings[0].binding = 0;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    bindings[0].descriptorCount = kMaxTextures;
    bindings[0].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;

    bindings[1].binding = 1;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_SAMPLER;
    bindings[1].descriptorCount = kSamplerCount;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT | VK_SHADER_STAGE_COMPUTE_BIT;
    bindings[1].pImmutableSamplers = samplers_.data();

    std::array<VkDescriptorBindingFlags, 2> bflags = {
        VK_DESCRIPTOR_BINDING_PARTIALLY_BOUND_BIT | VK_DESCRIPTOR_BINDING_UPDATE_AFTER_BIND_BIT,
        0u,
    };
    VkDescriptorSetLayoutBindingFlagsCreateInfo bfci{
        VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_BINDING_FLAGS_CREATE_INFO, nullptr,
        static_cast<std::uint32_t>(bflags.size()), bflags.data()};

    VkDescriptorSetLayoutCreateInfo dslci{};
    dslci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    dslci.pNext = &bfci;
    dslci.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_UPDATE_AFTER_BIND_POOL_BIT;
    dslci.bindingCount = static_cast<std::uint32_t>(bindings.size());
    dslci.pBindings = bindings.data();
    if (vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &layout_) != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] failed to create bindless descriptor set layout\n");
        shutdown(ctx);
        return false;
    }

    // 3. Descriptor Pool & Set.
    std::array<VkDescriptorPoolSize, 2> sizes = {{
        {VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, kMaxTextures},
        {VK_DESCRIPTOR_TYPE_SAMPLER, kSamplerCount},
    }};
    VkDescriptorPoolCreateInfo dpci{};
    dpci.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    dpci.flags = VK_DESCRIPTOR_POOL_CREATE_UPDATE_AFTER_BIND_BIT;
    dpci.maxSets = 1;
    dpci.poolSizeCount = static_cast<std::uint32_t>(sizes.size());
    dpci.pPoolSizes = sizes.data();
    if (vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &pool_) != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }

    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, pool_, 1, &layout_};
    if (vkAllocateDescriptorSets(ctx.device, &dsai, &set_) != VK_SUCCESS) {
        shutdown(ctx);
        return false;
    }

    // 4. Create 1x1 fallback white image at slot 0, cleared & transitioned to SHADER_READ_ONLY_OPTIMAL.
    if (!fallback_.create(ctx, nullptr, "bindless fallback", 1, 1, VK_FORMAT_R8G8B8A8_UNORM,
                          VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
        shutdown(ctx);
        return false;
    }

    // One-time clear to opaque white + transition UNDEFINED -> SHADER_READ_ONLY_OPTIMAL so slot 0 is always valid.
    VkCommandPool tmp_pool = VK_NULL_HANDLE;
    VkCommandBuffer tmp_cmd = VK_NULL_HANDLE;
    VkFence fence = VK_NULL_HANDLE;
    bool fallback_ready = false;
    VkCommandPoolCreateInfo cpci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                 VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, ctx.families.graphics};
    if (vkCreateCommandPool(ctx.device, &cpci, nullptr, &tmp_pool) == VK_SUCCESS) {
        VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr,
                                         tmp_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, nullptr, 0};
        if (vkAllocateCommandBuffers(ctx.device, &cbai, &tmp_cmd) == VK_SUCCESS &&
            vkCreateFence(ctx.device, &fci, nullptr, &fence) == VK_SUCCESS) {
            VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                        VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
            if (vkBeginCommandBuffer(tmp_cmd, &bi) == VK_SUCCESS) {
                Context::cmd_transition_image(tmp_cmd, fallback_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                              VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                              VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                              VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                VkClearColorValue white{{1.0f, 1.0f, 1.0f, 1.0f}};
                VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
                vkCmdClearColorImage(tmp_cmd, fallback_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &white, 1, &range);
                Context::cmd_transition_image(tmp_cmd, fallback_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                              VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                              VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                              VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                              VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                if (vkEndCommandBuffer(tmp_cmd) == VK_SUCCESS) {
                    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, tmp_cmd, 0};
                    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbsi, 0, nullptr};
                    VkResult sr = VK_ERROR_UNKNOWN;
                    {
                        std::lock_guard lock(ctx.graphics_queue_mutex);
                        sr = vkQueueSubmit2(ctx.graphics_queue, 1, &si, fence);
                    }
                    if (sr == VK_SUCCESS) {
                        fallback_ready = (vkWaitForFences(ctx.device, 1, &fence, VK_TRUE, UINT64_MAX) == VK_SUCCESS);
                    }
                }
            }
        }
        if (fence != VK_NULL_HANDLE) vkDestroyFence(ctx.device, fence, nullptr);
        vkDestroyCommandPool(ctx.device, tmp_pool, nullptr);
    }
    if (!fallback_ready) {
        shutdown(ctx);
        return false;
    }

    fallback_.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    update_texture(ctx, 0u, fallback_.view);
    return true;
}

void BindlessDescriptors::shutdown(const Context &ctx) {
    fallback_.destroy_now(ctx, nullptr);
    if (pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(ctx.device, pool_, nullptr);
        pool_ = VK_NULL_HANDLE;
        set_ = VK_NULL_HANDLE;
    }
    if (layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(ctx.device, layout_, nullptr);
        layout_ = VK_NULL_HANDLE;
    }
    for (VkSampler s : samplers_) {
        if (s != VK_NULL_HANDLE) vkDestroySampler(ctx.device, s, nullptr);
    }
    samplers_.clear();
    free_slots_.clear();
    pending_frees_.clear();
    next_slot_ = 1u;
}

std::uint32_t BindlessDescriptors::allocate_texture(const Context &ctx, VkImageView view) {
    std::uint32_t slot = 0;
    if (!free_slots_.empty()) {
        slot = free_slots_.back();
        free_slots_.pop_back();
    } else if (next_slot_ < kMaxTextures) {
        slot = next_slot_++;
    } else {
        return 0u;
    }
    update_texture(ctx, slot, view);
    return slot;
}

void BindlessDescriptors::update_texture(const Context &ctx, std::uint32_t slot, VkImageView view,
                                         VkImageLayout layout) {
    VkDescriptorImageInfo info{};
    info.imageView = view;
    info.imageLayout = layout;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = set_;
    write.dstBinding = 0;
    write.dstArrayElement = slot;
    write.descriptorCount = 1;
    write.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
    write.pImageInfo = &info;
    vkUpdateDescriptorSets(ctx.device, 1, &write, 0, nullptr);
}

void BindlessDescriptors::free_texture(std::uint32_t slot, std::uint64_t retire_value) {
    if (slot == 0u) return;
    if (retire_value == 0u) {
        free_slots_.push_back(slot);
        return;
    }
    pending_frees_.push_back({slot, retire_value});
}

void BindlessDescriptors::collect_retired(std::uint64_t completed_timeline) {
    // Entries arrive with different retirement horizons (+1 vs +7 for retained scenes), so scan rather than popping only front.
    std::erase_if(pending_frees_, [&](const PendingFree &p) {
        if (p.retire_value > completed_timeline) return false;
        free_slots_.push_back(p.slot);
        return true;
    });
}

} // namespace mhf::psp::vk
