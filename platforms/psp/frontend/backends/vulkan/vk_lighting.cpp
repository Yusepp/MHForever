#include "vk_lighting.hpp"
#include "vk_raytracing.hpp"
#include "vk_grading.hpp"
#include "vk_pipelines.hpp"
#include "vk_shaders_spv.hpp"

#include <AreaTex.h>
#include <SearchTex.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <limits>
#include <tuple>
#include <unordered_set>

namespace mhf::psp::vk {

namespace {

struct BiomePreset {
    float shadow_rgb[3];
    float ao_str;
    float fog_rgb[3];
    float fog_dens;
    float scat_rgb[3];
    float scat_str;
    float bloom_th, bloom_str, rim_str, key_str;
    float ground_rgb[3];
    float hemi_str;
    float spec_str, spec_gloss, contact_str, ssgi_str, vibrance;
};

// Authentic MHFU biome lighting/atmosphere presets indexed by `BiomeKind`.
constexpr BiomePreset kBiomePresets[] = {
    // DefaultOutdoor
    {{0.78f, 0.82f, 0.90f}, 0.60f, {0.70f, 0.78f, 0.88f}, 0.00040f, {1.00f, 0.94f, 0.82f}, 0.22f,
     0.80f, 0.26f, 0.14f, 0.14f, {0.38f, 0.40f, 0.36f}, 0.09f, 0.12f, 28.0f, 0.52f, 0.22f, 0.06f},
    // PokkeVillage (Pokke Village, Farm & lower snowy valley)
    {{0.74f, 0.83f, 0.96f}, 0.56f, {0.80f, 0.88f, 0.96f}, 0.00032f, {0.96f, 0.97f, 1.00f}, 0.22f,
     0.84f, 0.26f, 0.14f, 0.14f, {0.82f, 0.88f, 0.96f}, 0.10f, 0.15f, 36.0f, 0.52f, 0.20f, 0.05f},
    // SnowyPeak (high slopes Areas 6-8 & Peak)
    {{0.68f, 0.80f, 0.98f}, 0.56f, {0.82f, 0.89f, 0.98f}, 0.00046f, {0.92f, 0.97f, 1.00f}, 0.24f,
     0.85f, 0.24f, 0.17f, 0.14f, {0.84f, 0.91f, 1.00f}, 0.11f, 0.19f, 44.0f, 0.54f, 0.16f, 0.04f},
    // IceCave (Snowy Mountains Areas 3-5) — restrained key/hemi so low-poly cave trim never facets
    {{0.62f, 0.78f, 0.96f}, 0.64f, {0.34f, 0.46f, 0.58f}, 0.00034f, {0.78f, 0.92f, 1.00f}, 0.00f,
     0.76f, 0.32f, 0.12f, 0.03f, {0.46f, 0.66f, 0.82f}, 0.04f, 0.18f, 44.0f, 0.30f, 0.34f, 0.06f},
    // CozyIndoor (Pokke Hall, House, Kitchen)
    {{0.76f, 0.70f, 0.66f}, 0.68f, {0.32f, 0.26f, 0.22f}, 0.00022f, {1.00f, 0.84f, 0.62f}, 0.00f,
     0.75f, 0.30f, 0.09f, 0.08f, {0.56f, 0.38f, 0.22f}, 0.09f, 0.13f, 32.0f, 0.34f, 0.36f, 0.05f},
    // DarkCave (Swamp, Desert Areas 7 and 10, Old Jungle, Great Forest 7/8)
    {{0.68f, 0.72f, 0.78f}, 0.72f, {0.24f, 0.28f, 0.34f}, 0.00032f, {0.90f, 0.84f, 0.72f}, 0.00f,
     0.74f, 0.32f, 0.09f, 0.08f, {0.34f, 0.34f, 0.38f}, 0.07f, 0.16f, 38.0f, 0.36f, 0.38f, 0.05f},
    // Desert (Desert & Old Desert)
    {{0.82f, 0.76f, 0.70f}, 0.56f, {0.92f, 0.83f, 0.66f}, 0.00034f, {1.00f, 0.90f, 0.68f}, 0.26f,
     0.82f, 0.24f, 0.16f, 0.17f, {0.88f, 0.72f, 0.48f}, 0.12f, 0.13f, 26.0f, 0.58f, 0.20f, 0.07f},
    // DesertSandstorm (Desert Area 2)
    {{0.86f, 0.78f, 0.64f}, 0.52f, {0.88f, 0.76f, 0.56f}, 0.00072f, {1.00f, 0.86f, 0.62f}, 0.30f,
     0.82f, 0.22f, 0.13f, 0.11f, {0.86f, 0.72f, 0.50f}, 0.12f, 0.09f, 20.0f, 0.34f, 0.18f, 0.04f},
    // ForestHills
    {{0.72f, 0.80f, 0.86f}, 0.60f, {0.74f, 0.84f, 0.88f}, 0.00034f, {1.00f, 0.96f, 0.80f}, 0.26f,
     0.82f, 0.24f, 0.15f, 0.16f, {0.44f, 0.62f, 0.34f}, 0.10f, 0.13f, 30.0f, 0.56f, 0.20f, 0.08f},
    // GreatForest
    {{0.68f, 0.80f, 0.72f}, 0.66f, {0.66f, 0.78f, 0.68f}, 0.00054f, {0.94f, 1.00f, 0.76f}, 0.36f,
     0.80f, 0.26f, 0.16f, 0.15f, {0.34f, 0.56f, 0.32f}, 0.11f, 0.17f, 40.0f, 0.54f, 0.24f, 0.09f},
    // Jungle (Jungle & Old Jungle)
    {{0.70f, 0.82f, 0.78f}, 0.64f, {0.70f, 0.82f, 0.78f}, 0.00046f, {0.96f, 0.98f, 0.82f}, 0.30f,
     0.80f, 0.25f, 0.15f, 0.15f, {0.38f, 0.56f, 0.38f}, 0.10f, 0.20f, 44.0f, 0.54f, 0.22f, 0.08f},
    // Swamp (Swamp & Old Swamp) — subtle distant mist without double-fogging over PSP's native Swamp fog.
    {{0.68f, 0.74f, 0.84f}, 0.66f, {0.42f, 0.50f, 0.58f}, 0.00020f, {0.78f, 0.86f, 0.94f}, 0.16f,
     0.80f, 0.22f, 0.10f, 0.12f, {0.28f, 0.36f, 0.44f}, 0.08f, 0.14f, 46.0f, 0.46f, 0.26f, 0.05f},
    // Volcano (Volcano, Old Volcano & Battleground) — warm magma bounce, rich smoky ember haze & deep charcoal shadows.
    {{0.86f, 0.60f, 0.50f}, 0.64f, {0.62f, 0.32f, 0.18f}, 0.00050f, {1.00f, 0.54f, 0.20f}, 0.34f,
     0.68f, 0.42f, 0.20f, 0.15f, {1.00f, 0.38f, 0.10f}, 0.24f, 0.16f, 30.0f, 0.48f, 0.42f, 0.09f},
    // Tower (Ancient Tower 1/2/3)
    {{0.78f, 0.76f, 0.86f}, 0.64f, {0.88f, 0.86f, 0.82f}, 0.00044f, {1.00f, 0.92f, 0.72f}, 0.36f,
     0.78f, 0.28f, 0.18f, 0.16f, {0.78f, 0.70f, 0.56f}, 0.11f, 0.15f, 32.0f, 0.56f, 0.24f, 0.07f},
    // FortressSiege (Castle Schrade, Fortress & Town)
    {{0.68f, 0.72f, 0.80f}, 0.68f, {0.58f, 0.62f, 0.68f}, 0.00050f, {0.94f, 0.88f, 0.80f}, 0.24f,
     0.76f, 0.28f, 0.17f, 0.14f, {0.44f, 0.42f, 0.40f}, 0.09f, 0.16f, 34.0f, 0.52f, 0.28f, 0.05f},
    // Arena (Arena & Great Arena)
    {{0.80f, 0.78f, 0.76f}, 0.56f, {0.86f, 0.84f, 0.78f}, 0.00018f, {1.00f, 0.94f, 0.80f}, 0.16f,
     0.82f, 0.22f, 0.15f, 0.15f, {0.78f, 0.70f, 0.56f}, 0.10f, 0.14f, 30.0f, 0.56f, 0.18f, 0.06f},
};
static_assert(std::size(kBiomePresets) == static_cast<std::size_t>(BiomeKind::Arena) + 1u);

enum PassSlot : std::size_t {
    kPassGtao = 0,
    // Slot 1 is spare (was the 2D volumetric fog).
    kPassBloom = 2,
    kPassSsgi = 3,
    kPassGtaoDenoise = 4,
    kPassBloomBlur = 5,
    kPassSsgiBlur = 6,
    kPassComposite = 8,
    kPassAa = 9,
    kPassExposure = 10,
    kPassSsgiSource = 22, // after the froxel, snow and effect slots (11-21)
    kPassTemporalAo = 23,
    kPassTemporalSsgi = 24,
    kPassTemporalGi = 25,
    kPassTemporalShadow = 26,
};

} // namespace

namespace {

// Points binding 0 of a lighting storage set at `view`. The sets are not update-after-bind: callers make sure no
// submitted frame still uses `set`.
void write_storage_image(const Context &ctx, VkDescriptorSet set, VkImageView view) {
    const VkDescriptorImageInfo info{VK_NULL_HANDLE, view, VK_IMAGE_LAYOUT_GENERAL};
    const VkWriteDescriptorSet write{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, set, 0, 0, 1,
                                     VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &info, nullptr, nullptr};
    vkUpdateDescriptorSets(ctx.device, 1, &write, 0, nullptr);
}

} // namespace

bool LightingPipeline::init(const Context &ctx, VkDescriptorSetLayout bindless_layout, Retirer &retirer,
                            const LiveSettings *live, bool classify_textures) {
    retirer_ = &retirer;
    VkDescriptorSetLayoutBinding b{};
    b.binding = 0;
    b.descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    b.descriptorCount = 1;
    b.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT;
    VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &b};
    if (vkCreateDescriptorSetLayout(ctx.device, &dslci, nullptr, &storage_layout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayoutBinding, 2> db{b, b};
    db[1].binding = 1;
    VkDescriptorSetLayoutCreateInfo dual_dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 2, db.data()};
    if (vkCreateDescriptorSetLayout(ctx.device, &dual_dslci, nullptr, &dual_storage_layout_) != VK_SUCCESS) return false;

    constexpr std::uint32_t kTotalSets = 23u + static_cast<std::uint32_t>(kSceneSetCount);
    VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, kTotalSets + 2u};
    VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, kTotalSets + 1u, 1, &ps};
    if (vkCreateDescriptorPool(ctx.device, &dpci, nullptr, &storage_pool_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayout, kTotalSets + 1u> dsls{};
    dsls.fill(storage_layout_);
    dsls[kTotalSets] = dual_storage_layout_;
    std::array<VkDescriptorSet, kTotalSets + 1u> sets{};
    VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, storage_pool_,
                                     kTotalSets + 1u, dsls.data()};
    if (vkAllocateDescriptorSets(ctx.device, &dsai, sets.data()) != VK_SUCCESS) return false;
    bloom_ssgi_set_ = sets[kTotalSets];
    gtao_set_ = sets[0];
    gtao_blur_set_ = sets[1];
    // sets[2] is spare (was the 2D volumetric fog).
    bloom_set_ = sets[3];
    bloom_blur_set_ = sets[4];
    ssgi_set_ = sets[5];
    ssgi_blur_set_ = sets[6];
    lit_tmp_set_ = sets[7];
    exposure_set_ = sets[8];
    smaa_edges_set_ = sets[9];
    smaa_weights_set_ = sets[10];
    snow_sets_[0] = sets[11];
    snow_sets_[1] = sets[12];
    ssgi_source_set_ = sets[13];
    mist_set_ = sets[14];
    ao_hist_.sets = {sets[15], sets[16]};
    ssgi_hist_.sets = {sets[17], sets[18]};
    shadow_hist_.sets = {sets[21], sets[22]};
    gi_hist_.sets = {sets[19], sets[20]};
    for (std::size_t i = 0; i < kSceneSetCount; ++i) {
        scene_sets_[i] = sets[23 + i];
    }
    scene_set_cursor_ = 0;

    std::array<VkDescriptorSetLayout, 2> pipe_sets = {bindless_layout, storage_layout_};
    VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(VkDeviceAddress)};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, pipe_sets.data(), 1, &pcr};
    if (vkCreatePipelineLayout(ctx.device, &plci, nullptr, &pipe_layout_) != VK_SUCCESS) return false;

    std::array<VkDescriptorSetLayout, 2> dual_pipe_sets = {bindless_layout, dual_storage_layout_};
    VkPipelineLayoutCreateInfo dplci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, dual_pipe_sets.data(), 1, &pcr};
    if (vkCreatePipelineLayout(ctx.device, &dplci, nullptr, &dual_pipe_layout_) != VK_SUCCESS) return false;

    // Initialize True 3D Froxel Volumetric Fog (160x90x64 RGBA16F) and Set 3 (R8_UINT MaterialClass).
    if (!froxel_.init(ctx, bindless_layout)) return false;

    {
        VkDescriptorSetLayoutBinding mb{};
        mb.binding = 0;
        mb.descriptorType = VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;
        mb.descriptorCount = 1;
        mb.stageFlags = VK_SHADER_STAGE_COMPUTE_BIT | VK_SHADER_STAGE_FRAGMENT_BIT; // fragment: gathering cues
        VkDescriptorSetLayoutCreateInfo mdsl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0, 1, &mb};
        if (vkCreateDescriptorSetLayout(ctx.device, &mdsl, nullptr, &mat_set_layout_) != VK_SUCCESS) return false;

        VkDescriptorPoolSize mps{VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, static_cast<std::uint32_t>(kMatSetCount)};
        VkDescriptorPoolCreateInfo mdpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0,
                                         static_cast<std::uint32_t>(kMatSetCount), 1, &mps};
        if (vkCreateDescriptorPool(ctx.device, &mdpci, nullptr, &mat_pool_) != VK_SUCCESS) return false;

        std::array<VkDescriptorSetLayout, kMatSetCount> mdsls{};
        mdsls.fill(mat_set_layout_);
        VkDescriptorSetAllocateInfo mdsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, mat_pool_,
                                          static_cast<std::uint32_t>(kMatSetCount), mdsls.data()};
        if (vkAllocateDescriptorSets(ctx.device, &mdsai, mat_sets_.data()) != VK_SUCCESS) return false;
        mat_set_views_.fill(VK_NULL_HANDLE);
        mat_set_cursor_ = 0;

        // 1x1 R8_UINT fallback texture (cleared to MaterialClass::Unknown = 0) when HDR/MRT is inactive.
        if (!fallback_mat_tex_.create(ctx, nullptr, "lighting fallback material", 1u, 1u, VK_FORMAT_R8_UINT,
                                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                      VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
        fallback_mat_cleared_ = false;
    }

    std::array<VkDescriptorSetLayout, 4> comp_sets = {bindless_layout, storage_layout_, froxel_.sample_set_layout(), mat_set_layout_};
    VkPipelineLayoutCreateInfo cplci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 4, comp_sets.data(), 1, &pcr};
    if (vkCreatePipelineLayout(ctx.device, &cplci, nullptr, &comp_pipe_layout_) != VK_SUCCESS) return false;

    auto make_pipe_layout = [&](const auto &spv, VkPipelineLayout layout, const VkSpecializationInfo *spec) -> VkPipeline {
        auto mod = ctx.create_scoped_shader_module(spv);
        if (!mod) return VK_NULL_HANDLE;
        VkComputePipelineCreateInfo ci{};
        ci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
        ci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main", spec};
        ci.layout = layout;
        VkPipeline pipe = VK_NULL_HANDLE;
        vkCreateComputePipelines(ctx.device, ctx.pipeline_cache, 1, &ci, nullptr, &pipe);
        return pipe;
    };
    auto make_pipe = [&](const auto &spv) -> VkPipeline { return make_pipe_layout(spv, pipe_layout_, nullptr); };

    gtao_pipe_ = make_pipe(shaders::kGtaoCompSpv);
    gtao_denoise_pipe_ = make_pipe(shaders::kGtaoDenoiseCompSpv);
    temporal_resolve_pipe_ = make_pipe(shaders::kTemporalResolveCompSpv);
    temporal_ssgi_pipe_ = make_pipe(shaders::kTemporalResolveSsgiCompSpv);
    temporal_shadow_pipe_ = make_pipe(shaders::kTemporalResolveShadowCompSpv);
    temporal_gi_pipe_ = make_pipe(shaders::kTemporalResolveGiCompSpv);
    bloom_pipe_ = make_pipe(shaders::kBloomExtractCompSpv);
    bloom_ssgi_pipe_ = make_pipe_layout(shaders::kBloomSsgiExtractCompSpv, dual_pipe_layout_, nullptr);
    ssgi_pipe_ = make_pipe(shaders::kSsgiBounceCompSpv);
    ssgi_source_pipe_ = make_pipe(shaders::kSsgiSourceCompSpv);
    glow_blur_pipe_ = make_pipe(shaders::kGlowBlurCompSpv);
    auto make_comp_pipe = [&](std::uint32_t inplace, std::uint32_t has_rt) -> VkPipeline {
        const std::array<std::uint32_t, 2> vals{inplace, has_rt};
        const std::array<VkSpecializationMapEntry, 2> entries{{
            {0, 0, sizeof(std::uint32_t)},
            {1, sizeof(std::uint32_t), sizeof(std::uint32_t)},
        }};
        const VkSpecializationInfo spec{static_cast<std::uint32_t>(entries.size()), entries.data(), sizeof(vals), vals.data()};
        return make_pipe_layout(shaders::kLightingCompositeCompSpv, comp_pipe_layout_, &spec);
    };
    comp_pipe_ = make_comp_pipe(0u, 0u);
    comp_inplace_pipe_ = make_comp_pipe(1u, 0u);
    comp_pipe_rt_ = make_comp_pipe(0u, 1u);
    comp_inplace_pipe_rt_ = make_comp_pipe(1u, 1u);
    mist_pipe_ = make_pipe_layout(shaders::kGroundMistCompSpv, comp_pipe_layout_, nullptr);
    exposure_pipe_ = make_pipe(shaders::kExposureCompSpv);
    fxaa_pipe_ = make_pipe(shaders::kFxaaPrehudCompSpv);
    smaa_edges_pipe_ = make_pipe(shaders::kSmaaEdgesCompSpv);
    smaa_weights_pipe_ = make_pipe(shaders::kSmaaWeightsCompSpv);
    smaa_blend_pipe_ = make_pipe(shaders::kSmaaBlendCompSpv);
    snow_deform_pipe_ = make_pipe(shaders::kSnowDeformCompSpv);

    // With object motion available, merge particle coverage into its reactive channel without touching XYZ.
    VkPhysicalDeviceFeatures features{};
    vkGetPhysicalDeviceFeatures(ctx.physical_device, &features);
    const char *single_target = std::getenv("MHF_VK_SINGLE_TARGET_PARTICLES");
    const bool single_target_particles = ctx.caps.vendor_id == 0x10deu || (single_target && single_target[0] == '1');
    const auto make_reactive = [&](VkGraphicsPipelineCreateInfo info, VkFormat color_fmt, VkPipeline &pipe) {
        // RTX device loss at the composite/particle boundary. Keep motion read-only
        // on NVIDIA and use the single-target particle pipelines as a workaround.
        if (!features.independentBlend || single_target_particles) return;
        auto rendering = *static_cast<const VkPipelineRenderingCreateInfo *>(info.pNext);
        const VkFormat formats[] = {color_fmt, VK_FORMAT_R16G16B16A16_SFLOAT};
        rendering.colorAttachmentCount = 2;
        rendering.pColorAttachmentFormats = formats;
        info.pNext = &rendering;
        auto blend = *info.pColorBlendState;
        VkPipelineColorBlendAttachmentState attachments[] = {blend.pAttachments[0], blend.pAttachments[0]};
        attachments[1].colorWriteMask = VK_COLOR_COMPONENT_A_BIT;
        attachments[1].alphaBlendOp = VK_BLEND_OP_MAX;
        attachments[1].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        attachments[1].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        blend.attachmentCount = 2;
        blend.pAttachments = attachments;
        info.pColorBlendState = &blend;
        vkCreateGraphicsPipelines(ctx.device, ctx.pipeline_cache, 1, &info, nullptr, &pipe);
    };
    const auto make_overlay_variants = [&](VkGraphicsPipelineCreateInfo gpci, VkPipelineRenderingCreateInfo rci,
                                           std::array<VkPipeline, 2> &pipes,
                                           std::array<VkPipeline, 2> &reactive_pipes) {
        gpci.pNext = &rci;
        const VkFormat fmts[2] = {VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_A2B10G10R10_UNORM_PACK32};
        const std::size_t n = ctx.caps.color_10bit ? 2u : 1u;
        for (std::size_t i = 0; i < n; ++i) {
            rci.pColorAttachmentFormats = &fmts[i];
            vkCreateGraphicsPipelines(ctx.device, ctx.pipeline_cache, 1, &gpci, nullptr, &pipes[i]);
            make_reactive(gpci, fmts[i], reactive_pipes[i]);
        }
    };

    // Stateless Toroidal 3D Weather Volume graphics pipeline (pre-HUD, alpha-blended onto RGBA8).
    {
        VkPushConstantRange wpcr{VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(VkDeviceAddress)};
        const VkDescriptorSetLayout wsets[2] = {bindless_layout, mat_set_layout_};
        VkPipelineLayoutCreateInfo wplci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, wsets, 1, &wpcr};
        if (vkCreatePipelineLayout(ctx.device, &wplci, nullptr, &weather_layout_) == VK_SUCCESS) {
            auto vs = ctx.create_scoped_shader_module(shaders::kWeatherVertSpv);
            auto fs = ctx.create_scoped_shader_module(shaders::kWeatherFragSpv);
            if (vs && fs) {
                VkPipelineShaderStageCreateInfo stages[2]{};
                stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
                stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};
                VkPipelineVertexInputStateCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                VkPipelineViewportStateCreateInfo vp{}; vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                vp.viewportCount = 1;
                vp.scissorCount = 1;
                VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_NONE;
                rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkPipelineColorBlendAttachmentState cba{};
                cba.blendEnable = VK_TRUE;
                cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                cba.colorBlendOp = VK_BLEND_OP_ADD;
                cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                cba.alphaBlendOp = VK_BLEND_OP_ADD;
                cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
                VkPipelineColorBlendStateCreateInfo cb{}; cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                cb.attachmentCount = 1;
                cb.pAttachments = &cba;
                const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                VkPipelineDynamicStateCreateInfo dyn{}; dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                dyn.dynamicStateCount = 2;
                dyn.pDynamicStates = dyn_states;
                const VkFormat color_fmt = VK_FORMAT_R8G8B8A8_UNORM;
                VkPipelineRenderingCreateInfo rci{}; rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
                rci.colorAttachmentCount = 1;
                rci.pColorAttachmentFormats = &color_fmt;
                VkGraphicsPipelineCreateInfo gpci{}; gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                gpci.pNext = &rci;
                gpci.stageCount = 2;
                gpci.pStages = stages;
                gpci.pVertexInputState = &vi;
                gpci.pInputAssemblyState = &ia;
                gpci.pViewportState = &vp;
                gpci.pRasterizationState = &rs;
                gpci.pMultisampleState = &ms;
                gpci.pColorBlendState = &cb;
                gpci.pDynamicState = &dyn;
                gpci.layout = weather_layout_;
                make_overlay_variants(gpci, rci, weather_pipe_, weather_reactive_pipe_);
            }
            // Alpha-blended particles without vertex buffers (they reuse weather_layout_).
            const auto make_particles = [&](const auto &vert, const auto &frag, std::array<VkPipeline, 2> &pipes,
                                            std::array<VkPipeline, 2> &reactive_pipes) {
                auto cvs = ctx.create_scoped_shader_module(vert);
                auto cfs = ctx.create_scoped_shader_module(frag);
                if (!cvs || !cfs) return;
                VkPipelineShaderStageCreateInfo stages[2]{};
                stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, cvs, "main", nullptr};
                stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, cfs, "main", nullptr};
                VkPipelineVertexInputStateCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                VkPipelineViewportStateCreateInfo vp{}; vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                vp.viewportCount = 1;
                vp.scissorCount = 1;
                VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_NONE;
                rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkPipelineColorBlendAttachmentState cba{};
                cba.blendEnable = VK_TRUE;
                cba.srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
                cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                cba.colorBlendOp = VK_BLEND_OP_ADD;
                cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                cba.alphaBlendOp = VK_BLEND_OP_ADD;
                cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
                VkPipelineColorBlendStateCreateInfo cb{}; cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                cb.attachmentCount = 1;
                cb.pAttachments = &cba;
                const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                VkPipelineDynamicStateCreateInfo dyn{}; dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                dyn.dynamicStateCount = 2;
                dyn.pDynamicStates = dyn_states;
                const VkFormat color_fmt = VK_FORMAT_R8G8B8A8_UNORM;
                VkPipelineRenderingCreateInfo rci{}; rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
                rci.colorAttachmentCount = 1;
                rci.pColorAttachmentFormats = &color_fmt;
                VkGraphicsPipelineCreateInfo gpci{}; gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                gpci.pNext = &rci;
                gpci.stageCount = 2;
                gpci.pStages = stages;
                gpci.pVertexInputState = &vi;
                gpci.pInputAssemblyState = &ia;
                gpci.pViewportState = &vp;
                gpci.pRasterizationState = &rs;
                gpci.pMultisampleState = &ms;
                gpci.pColorBlendState = &cb;
                gpci.pDynamicState = &dyn;
                gpci.layout = weather_layout_;
                make_overlay_variants(gpci, rci, pipes, reactive_pipes);
            };
            // Step 5B: 120 Hz Analytic Ballistic Combat Hit VFX.
            make_particles(shaders::kCombatVfxVertSpv, shaders::kCombatVfxFragSpv, combat_vfx_pipe_,
                           combat_vfx_reactive_pipe_);
            make_particles(shaders::kGatheringCueVertSpv, shaders::kGatheringCueFragSpv, gathering_cue_pipe_,
                           gathering_cue_reactive_pipe_);
            // True 3D World-Space Volumetric Raymarched Fire pipeline (back-face culled cube, premultiplied alpha).
            auto fvs = ctx.create_scoped_shader_module(shaders::kVolFireVertSpv);
            auto ffs = ctx.create_scoped_shader_module(shaders::kVolFireFragSpv);
            if (fvs && ffs) {
                VkPipelineShaderStageCreateInfo stages[2]{};
                stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, fvs, "main", nullptr};
                stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, ffs, "main", nullptr};
                VkPipelineVertexInputStateCreateInfo vi{}; vi.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
                VkPipelineInputAssemblyStateCreateInfo ia{}; ia.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
                ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
                VkPipelineViewportStateCreateInfo vp{}; vp.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
                vp.viewportCount = 1;
                vp.scissorCount = 1;
                VkPipelineRasterizationStateCreateInfo rs{}; rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
                rs.polygonMode = VK_POLYGON_MODE_FILL;
                rs.cullMode = VK_CULL_MODE_FRONT_BIT; // Draw back faces so each pixel is shaded once even inside box!
                rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
                rs.lineWidth = 1.0f;
                VkPipelineMultisampleStateCreateInfo ms{}; ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
                ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
                VkPipelineColorBlendAttachmentState cba{};
                cba.blendEnable = VK_TRUE;
                cba.srcColorBlendFactor = VK_BLEND_FACTOR_ONE; // premultiplied emission-absorption
                cba.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                cba.colorBlendOp = VK_BLEND_OP_ADD;
                // Accumulate premultiplied coverage too: the half-res result is composited with the same "over".
                cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                cba.alphaBlendOp = VK_BLEND_OP_ADD;
                cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
                VkPipelineColorBlendStateCreateInfo cb{}; cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
                cb.attachmentCount = 1;
                cb.pAttachments = &cba;
                const VkDynamicState dyn_states[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
                VkPipelineDynamicStateCreateInfo dyn{}; dyn.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
                dyn.dynamicStateCount = 2;
                dyn.pDynamicStates = dyn_states;
                const VkFormat color_fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
                VkPipelineRenderingCreateInfo rci{}; rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
                rci.colorAttachmentCount = 1;
                rci.pColorAttachmentFormats = &color_fmt;
                VkGraphicsPipelineCreateInfo gpci{}; gpci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
                gpci.pNext = &rci;
                gpci.stageCount = 2;
                gpci.pStages = stages;
                gpci.pVertexInputState = &vi;
                gpci.pInputAssemblyState = &ia;
                gpci.pViewportState = &vp;
                gpci.pRasterizationState = &rs;
                gpci.pMultisampleState = &ms;
                gpci.pColorBlendState = &cb;
                gpci.pDynamicState = &dyn;
                gpci.layout = weather_layout_;
                vkCreateGraphicsPipelines(ctx.device, ctx.pipeline_cache, 1, &gpci, nullptr, &vol_fire_pipe_);

                // Upsampling composite of the half-res fire over the full-res target (old direct-draw blend).
                auto cvs_full = ctx.create_scoped_shader_module(shaders::kVolFireCompositeVertSpv);
                auto cfs_full = ctx.create_scoped_shader_module(shaders::kVolFireCompositeFragSpv);
                if (cvs_full && cfs_full) {
                    stages[0].module = cvs_full;
                    stages[1].module = cfs_full;
                    rs.cullMode = VK_CULL_MODE_NONE;
                    cba.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                    cba.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                    cba.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT;
                    make_overlay_variants(gpci, rci, vol_fire_composite_pipe_, vol_fire_composite_reactive_pipe_);
                }
            }
        }
    }

    // Build fast zone & biome lookup tables from LiveSettings (supports MHFU zones + graceful MHF1 fallback).
    if (live && !live->shadow_zone_names.empty()) {
        std::unordered_set<std::string> caves(live->shadow_cave_zones.begin(), live->shadow_cave_zones.end());
        std::unordered_map<std::string, std::array<float, 3>> suns;
        for (const auto &[zname, s] : live->shadow_zone_suns) {
            suns[zname] = s;
        }
        zones_.resize(live->shadow_zone_names.size());
        for (std::size_t i = 0; i < zones_.size(); ++i) {
            const std::string &zname = live->shadow_zone_names[i];
            if (i < live->shadow_zone_biomes.size()) {
                const auto [biome_id, cave] = live->shadow_zone_biomes[i];
                zones_[i].biome = biome_id <= static_cast<std::uint8_t>(BiomeKind::Arena)
                                      ? static_cast<BiomeKind>(biome_id)
                                      : BiomeKind::DefaultOutdoor;
                zones_[i].is_cave = cave;
            } else {
                const bool is_cave = caves.count(zname) > 0;
                zones_[i].biome = is_cave ? BiomeKind::DarkCave : BiomeKind::DefaultOutdoor;
                zones_[i].is_cave = is_cave;
            }
            if (auto it = suns.find(zname); it != suns.end()) {
                zones_[i].sun = {it->second[0], it->second[1], it->second[2]};
            }
            if (auto it = suns.find("night:" + zname); it != suns.end()) {
                zones_[i].night_sun = {it->second[0], it->second[1], it->second[2]};
                zones_[i].has_night_sun = true;
            }
            if (i < live->shadow_zone_mist_profiles.size()) {
                zones_[i].mist = live->shadow_zone_mist_profiles[i];
            }
        }
    }
    if (classify_textures && !zones_.empty()) {
        zone_votes_.assign(zones_.size(), 0u);
        tex_to_zone_.reserve(live->shadow_zone_textures.size());
        for (const auto &[h32, zidx] : live->shadow_zone_textures) {
            if (zidx >= 0 && static_cast<std::size_t>(zidx) < zones_.size()) {
                tex_to_zone_[h32] = zidx;
            }
        }
        tex_to_mat_.reserve(live->material_registry.size());
        for (const auto &e : live->material_registry) {
            if (e.mat == MaterialClass::Unknown) continue;
            tex_to_mat_[MatKey{e.data_hash, e.clut_hash}].push_back(MatEntry{e.zone_hint, e.mat});
        }
        const char *dump_env = std::getenv("MHF_VK_DUMP_MAT_KEYS");
        const bool want_dump = (dump_env != nullptr && dump_env[0] == '1');
        if (!tex_to_zone_.empty() || !tex_to_mat_.empty() || want_dump) {
            zone_keys_ = textures::Pack::keys_only();
        }
    }

    live_ = live;
    return ready();
}

void LightingPipeline::shutdown(const Context &ctx, BindlessDescriptors &desc) {
    gtao_tex_.destroy_now(ctx, &desc);
    gtao_blur_tex_.destroy_now(ctx, &desc);
    bloom_tex_.destroy_now(ctx, &desc);
    bloom_blur_tex_.destroy_now(ctx, &desc);
    ssgi_tex_.destroy_now(ctx, &desc);
    ssgi_blur_tex_.destroy_now(ctx, &desc);
    ssgi_source_tex_.destroy_now(ctx, &desc);
    mist_tex_.destroy_now(ctx, &desc);
    lit_tmp_tex_.destroy_now(ctx, &desc);
    ao_hist_.destroy(ctx, desc);
    ssgi_hist_.destroy(ctx, desc);
    shadow_hist_.destroy(ctx, desc);
    gi_hist_.destroy(ctx, desc);
    exposure_tex_.destroy_now(ctx, &desc);
    noise3d_tex_.destroy_now(ctx, &desc);
    grade_lut_tex_.destroy_now(ctx, &desc);
    fire_noise_tex_.destroy_now(ctx, &desc);
    fire_half_tex_.destroy_now(ctx, &desc);
    exposure_initialized_ = false;
    exposure_reset_ = true;
    smaa_edges_tex_.destroy_now(ctx, &desc);
    smaa_weights_tex_.destroy_now(ctx, &desc);
    smaa_area_tex_.destroy_now(ctx, &desc);
    smaa_search_tex_.destroy_now(ctx, &desc);
    snow_tex_[0].destroy_now(ctx, &desc);
    snow_tex_[1].destroy_now(ctx, &desc);
    snow_valid_ = false;
    auto kill_pipe = [&](VkPipeline &p) {
        if (p != VK_NULL_HANDLE) {
            vkDestroyPipeline(ctx.device, p, nullptr);
            p = VK_NULL_HANDLE;
        }
    };
    kill_pipe(gtao_pipe_);
    kill_pipe(gtao_denoise_pipe_);
    kill_pipe(temporal_resolve_pipe_);
    kill_pipe(temporal_ssgi_pipe_);
    kill_pipe(temporal_shadow_pipe_);
    kill_pipe(temporal_gi_pipe_);
    kill_pipe(bloom_pipe_);
    kill_pipe(bloom_ssgi_pipe_);
    kill_pipe(ssgi_pipe_);
    kill_pipe(ssgi_source_pipe_);
    kill_pipe(mist_pipe_);
    kill_pipe(glow_blur_pipe_);
    kill_pipe(comp_pipe_);
    kill_pipe(comp_inplace_pipe_);
    kill_pipe(comp_pipe_rt_);
    kill_pipe(comp_inplace_pipe_rt_);
    kill_pipe(exposure_pipe_);
    kill_pipe(fxaa_pipe_);
    kill_pipe(smaa_edges_pipe_);
    kill_pipe(smaa_weights_pipe_);
    kill_pipe(smaa_blend_pipe_);
    kill_pipe(snow_deform_pipe_);
    for (auto &p : weather_reactive_pipe_) kill_pipe(p);
    for (auto &p : weather_pipe_) kill_pipe(p);
    for (auto &p : combat_vfx_reactive_pipe_) kill_pipe(p);
    for (auto &p : combat_vfx_pipe_) kill_pipe(p);
    for (auto &p : gathering_cue_reactive_pipe_) kill_pipe(p);
    for (auto &p : gathering_cue_pipe_) kill_pipe(p);
    kill_pipe(vol_fire_pipe_);
    for (auto &p : vol_fire_composite_reactive_pipe_) kill_pipe(p);
    for (auto &p : vol_fire_composite_pipe_) kill_pipe(p);
    scene_set_views_.fill(VK_NULL_HANDLE);
    if (weather_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, weather_layout_, nullptr);
        weather_layout_ = VK_NULL_HANDLE;
    }
    if (comp_pipe_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, comp_pipe_layout_, nullptr);
        comp_pipe_layout_ = VK_NULL_HANDLE;
    }
    froxel_.shutdown(ctx);
    if (dual_pipe_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, dual_pipe_layout_, nullptr);
        dual_pipe_layout_ = VK_NULL_HANDLE;
    }
    if (pipe_layout_ != VK_NULL_HANDLE) {
        vkDestroyPipelineLayout(ctx.device, pipe_layout_, nullptr);
        pipe_layout_ = VK_NULL_HANDLE;
    }
    if (storage_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(ctx.device, storage_pool_, nullptr);
        storage_pool_ = VK_NULL_HANDLE;
    }
    fallback_mat_tex_.destroy_now(ctx, &desc);
    fallback_mat_cleared_ = false;
    mat_set_views_.fill(VK_NULL_HANDLE);
    if (mat_pool_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorPool(ctx.device, mat_pool_, nullptr);
        mat_pool_ = VK_NULL_HANDLE;
    }
    if (mat_set_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(ctx.device, mat_set_layout_, nullptr);
        mat_set_layout_ = VK_NULL_HANDLE;
    }
    if (dual_storage_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(ctx.device, dual_storage_layout_, nullptr);
        dual_storage_layout_ = VK_NULL_HANDLE;
    }
    if (storage_layout_ != VK_NULL_HANDLE) {
        vkDestroyDescriptorSetLayout(ctx.device, storage_layout_, nullptr);
        storage_layout_ = VK_NULL_HANDLE;
    }
}

void LightingPipeline::ensure_fallback_mat(VkCommandBuffer cmd) {
    if (fallback_mat_cleared_ || fallback_mat_tex_.image == VK_NULL_HANDLE) return;
    VkImageSubresourceRange rng{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    Context::cmd_transition_image(cmd, fallback_mat_tex_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkClearColorValue ccv{};
    ccv.uint32[0] = 0u;
    vkCmdClearColorImage(cmd, fallback_mat_tex_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, &ccv, 1, &rng);
    Context::cmd_transition_image(cmd, fallback_mat_tex_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    fallback_mat_cleared_ = true;
}

VkDescriptorSet LightingPipeline::get_or_bind_mat_set(const Context &ctx, VkImageView mat_id_view) {
    VkImageView v = (mat_id_view != VK_NULL_HANDLE) ? mat_id_view : fallback_mat_tex_.view;
    for (std::size_t i = 0; i < kMatSetCount; ++i) {
        if (mat_set_views_[i] == v) return mat_sets_[i];
    }
    const std::size_t idx = mat_set_cursor_;
    mat_set_cursor_ = (mat_set_cursor_ + 1u) % kMatSetCount;
    mat_set_views_[idx] = v;
    VkDescriptorImageInfo ii{VK_NULL_HANDLE, v, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
    VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, mat_sets_[idx], 0, 0, 1,
                           VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE, &ii, nullptr, nullptr};
    vkUpdateDescriptorSets(ctx.device, 1, &w, 0, nullptr);
    return mat_sets_[idx];
}

namespace {

// Poison purple: red and blue both above green (clear water is green, brown or blue: green leads, or blue alone).
bool is_poison_purple(const float rgb[3]) noexcept {
    return rgb[2] > rgb[1] + 0.03f && rgb[0] > rgb[1] + 0.01f;
}

} // namespace

// The average colour (0..1) of a texture as the game uploaded it: palette textures weigh each palette entry by how
// many texels use it (so the swizzled layout does not matter), direct-colour ones average their texels.
bool texture_mean_rgb(const textures::TextureFacts &f, const textures::MemoryReader &reader, float out[3]) {
    const auto unpack = [](std::uint32_t fmt, const std::uint8_t *p, float rgb[3]) {
        switch (fmt) {
        case 0: { // 5650
            const std::uint32_t v = p[0] | (p[1] << 8u);
            rgb[0] = float(v & 31u) / 31.0f; rgb[1] = float((v >> 5u) & 63u) / 63.0f; rgb[2] = float(v >> 11u) / 31.0f;
            break;
        }
        case 1: { // 5551
            const std::uint32_t v = p[0] | (p[1] << 8u);
            rgb[0] = float(v & 31u) / 31.0f; rgb[1] = float((v >> 5u) & 31u) / 31.0f;
            rgb[2] = float((v >> 10u) & 31u) / 31.0f;
            break;
        }
        case 2: { // 4444
            const std::uint32_t v = p[0] | (p[1] << 8u);
            rgb[0] = float(v & 15u) / 15.0f; rgb[1] = float((v >> 4u) & 15u) / 15.0f;
            rgb[2] = float((v >> 8u) & 15u) / 15.0f;
            break;
        }
        default: // 8888
            rgb[0] = float(p[0]) / 255.0f; rgb[1] = float(p[1]) / 255.0f; rgb[2] = float(p[2]) / 255.0f;
            break;
        }
    };
    const std::uint32_t texels = std::max(f.buffer_width, f.width) * f.height;
    if (texels == 0u || texels > 512u * 512u) return false;
    double sum[3]{};
    double weight = 0.0;
    if (f.format == 4u || f.format == 5u) { // CLUT4 / CLUT8
        if (f.clut == nullptr) return false;
        const std::uint32_t cfmt = f.clut_format_word & 3u;
        const std::uint32_t shift = (f.clut_format_word >> 2u) & 31u;
        const std::uint32_t mask = (f.clut_format_word >> 8u) & 0xFFu;
        const std::uint32_t start = ((f.clut_format_word >> 16u) & 31u) << 4u;
        const std::uint32_t entry = cfmt == 3u ? 4u : 2u;
        const std::uint32_t bytes = f.format == 4u ? texels / 2u : texels;
        const std::uint8_t *data = reader(f.address, bytes);
        if (data == nullptr) return false;
        std::uint32_t hist[256]{};
        for (std::uint32_t i = 0; i < bytes; ++i) {
            if (f.format == 4u) { ++hist[data[i] & 15u]; ++hist[data[i] >> 4u]; }
            else ++hist[data[i]];
        }
        const std::uint32_t pal_bytes = std::max(f.clut_last_bytes, f.clut_max_bytes);
        for (std::uint32_t raw = 0; raw < 256u; ++raw) {
            if (hist[raw] == 0u) continue;
            const std::uint32_t idx = (((raw >> shift) & mask) | start) & 0xFFu;
            if ((idx + 1u) * entry > pal_bytes) continue;
            float rgb[3];
            unpack(cfmt, f.clut + idx * entry, rgb);
            for (int c = 0; c < 3; ++c) sum[c] += double(rgb[c]) * hist[raw];
            weight += hist[raw];
        }
    } else if (f.format <= 3u) {
        const std::uint32_t bpp = f.format == 3u ? 4u : 2u;
        const std::uint8_t *data = reader(f.address, texels * bpp);
        if (data == nullptr) return false;
        for (std::uint32_t i = 0; i < texels; i += 4u) { // every 4th texel is plenty for an average
            float rgb[3];
            unpack(f.format, data + i * bpp, rgb);
            for (int c = 0; c < 3; ++c) sum[c] += rgb[c];
            weight += 1.0;
        }
    }
    if (weight <= 0.0) return false;
    for (int c = 0; c < 3; ++c) out[c] = static_cast<float>(sum[c] / weight);
    return true;
}

MaterialClass LightingPipeline::note_texture(std::uint64_t content_hash, const textures::TextureFacts &facts,
                                             const textures::MemoryReader &reader,
                                             std::uint32_t *out_data_hash, std::uint32_t *out_clut_hash) {
    if (!zone_keys_) return MaterialClass::Unknown;
    CachedTexSem sem{};
    if (const auto cit = content_hash_sem_.find(content_hash); cit != content_hash_sem_.end()) {
        sem = cit->second;
    } else {
        textures::Key key{};
        std::uint32_t cw = facts.width, ch = facts.height;
        if (zone_keys_->key_of(facts, reader, key, cw, ch)) {
            sem.has_key = true;
            sem.data_hash = key.data;
            sem.clut_hash = static_cast<std::uint32_t>(key.cache & 0xFFFFFFFFull);
            if (const auto zit = tex_to_zone_.find(key.data); zit != tex_to_zone_.end()) {
                sem.zone = zit->second;
            }
        }
        if (content_hash_sem_.size() > 16384u) content_hash_sem_.clear();
        content_hash_sem_.emplace(content_hash, sem);
    }
    if (sem.has_key) {
        if (out_data_hash) *out_data_hash = sem.data_hash;
        if (out_clut_hash) *out_clut_hash = sem.clut_hash;
    }
    if (sem.zone >= 0 && static_cast<std::size_t>(sem.zone) < zone_votes_.size()) {
        ++zone_votes_[static_cast<std::size_t>(sem.zone)];
    }

    MaterialClass mat = MaterialClass::Unknown;
    if (sem.has_key && !tex_to_mat_.empty()) {
        auto resolve_bucket = [&](const std::vector<MatEntry> &entries) -> MaterialClass {
            MaterialClass fallback = MaterialClass::Unknown;
            for (const auto &e : entries) {
                if (e.zone_hint >= 0 && e.zone_hint == active_zone_) return e.mat;
                if (e.zone_hint < 0) fallback = e.mat;
            }
            return fallback;
        };
        if (sem.clut_hash != 0u) {
            if (const auto it = tex_to_mat_.find(MatKey{sem.data_hash, sem.clut_hash}); it != tex_to_mat_.end()) {
                mat = resolve_bucket(it->second);
            }
        }
        if (mat == MaterialClass::Unknown) {
            if (const auto it = tex_to_mat_.find(MatKey{sem.data_hash, 0u}); it != tex_to_mat_.end()) {
                mat = resolve_bucket(it->second);
            }
        }
    }

    static const bool s_dump_mat = [] {
        const char *v = std::getenv("MHF_VK_DUMP_MAT_KEYS");
        return v != nullptr && v[0] == '1';
    }();
    // Poison water, anywhere in the game: water whose own texture is poison purple. Looked at once per texture.
    if (sem.has_key && (mat == MaterialClass::Water || mat == MaterialClass::ShallowWater)) {
        auto &cached = content_hash_sem_[content_hash];
        if (cached.poison < 0) {
            float rgb[3]{};
            const bool ok = texture_mean_rgb(facts, reader, rgb);
            cached.poison = (ok && is_poison_purple(rgb)) ? 1 : 0;
            if (s_dump_mat)
                std::fprintf(stderr,
                             "[vk][water-colour] data=0x%08x clut=0x%08x fmt=%u ok=%d rgb=%.3f,%.3f,%.3f poison=%d\n",
                             sem.data_hash, sem.clut_hash, facts.format, ok ? 1 : 0, rgb[0], rgb[1], rgb[2],
                             int(cached.poison));
        }
        if (cached.poison > 0) mat = MaterialClass::PoisonWater;
    }
    return mat;
}

void LightingPipeline::end_frame_zone_vote() noexcept {
    if (zone_votes_.empty()) return;
    std::uint32_t best_votes = 0;
    int best_zone = -1;
    for (std::size_t i = 0; i < zone_votes_.size(); ++i) {
        if (zone_votes_[i] > best_votes) {
            best_votes = zone_votes_[i];
            best_zone = static_cast<int>(i);
        }
        zone_votes_[i] = 0u;
    }
    const auto location = live_->lighting_location.load(std::memory_order_relaxed);
    const int stage = static_cast<int>(location >> 16);
    const int mapped = static_cast<int>(location & 0xffffu) - 1;
    const int zone = zone_selector_.select(stage, mapped, best_votes >= 2u ? best_zone : -1, active_zone_);
    if (zone >= 0 && static_cast<std::size_t>(zone) < zones_.size()) {
        active_zone_ = zone;
        active_biome_ = zones_[zone].biome;
        active_is_cave_ = zones_[zone].is_cave;
    }
}

void LightingPipeline::set_scene_environment(int zone, const LightingFrameInput &in) noexcept {
    const bool known = zone >= 0 && static_cast<std::size_t>(zone) < zones_.size();
    active_zone_ = known ? zone : -1;
    active_biome_ = known ? zones_[zone].biome : BiomeKind::DefaultOutdoor;
    active_is_cave_ = known && zones_[zone].is_cave;
    WeatherKind weather{};
    float intensity = 0.0f, flash = 0.0f;
    resolve_active_weather(in, weather, intensity, flash);
    active_weather_is_rain_ = weather == WeatherKind::Rain && intensity > 0.01f;
}

bool LightingPipeline::ensure_targets(const Context &ctx, BindlessDescriptors &desc,
                                      std::uint32_t full_w, std::uint32_t full_h) {
    const std::uint32_t hw = std::max(full_w / 2u, 1u);
    const std::uint32_t hh = std::max(full_h / 2u, 1u);
    const std::uint32_t qw = std::max(full_w / 4u, 1u);
    const std::uint32_t qh = std::max(full_h / 4u, 1u);

    auto needs_recreate = [](const Image &t, std::uint32_t w, std::uint32_t h) {
        return t.image == VK_NULL_HANDLE || t.width != w || t.height != h;
    };
    const bool any_recreate =
        needs_recreate(gtao_tex_, hw, hh) || needs_recreate(gtao_blur_tex_, hw, hh) ||
        needs_recreate(bloom_tex_, qw, qh) ||
        needs_recreate(bloom_blur_tex_, qw, qh) || needs_recreate(ssgi_tex_, qw, qh) ||
        needs_recreate(ssgi_blur_tex_, qw, qh) || needs_recreate(ssgi_source_tex_, qw, qh) ||
        needs_recreate(exposure_tex_, 1u, 1u);
    if (!any_recreate) return true;
    ssgi_valid_ = false;

    // A resolution change rewrites the storage sets below in place, so no submitted frame may still use them.
    const std::array existing{gtao_tex_.image, gtao_blur_tex_.image, bloom_tex_.image,
                              bloom_blur_tex_.image, ssgi_tex_.image, ssgi_blur_tex_.image, ssgi_source_tex_.image,
                              exposure_tex_.image};
    if (std::ranges::any_of(existing, [](VkImage image) { return image != VK_NULL_HANDLE; }) &&
        ctx.wait_idle() != VK_SUCCESS)
        return false;
    scene_set_views_.fill(VK_NULL_HANDLE);
    if (needs_recreate(exposure_tex_, 1u, 1u)) {
        exposure_initialized_ = false;
        exposure_reset_ = true;
    }

    auto make_target = [&](Image &t, const char *name, std::uint32_t w, std::uint32_t h, VkFormat fmt,
                           VkDescriptorSet dset) -> bool {
        if (!needs_recreate(t, w, h)) return true;
        t.destroy_now(ctx, &desc); // the GPU is idle (above)
        if (!t.create(ctx, &desc, name, w, h, fmt, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                      VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
        write_storage_image(ctx, dset, t.view);
        return t.bindless_slot != 0;
    };

    const bool ok = make_target(gtao_tex_, "lighting gtao", hw, hh, VK_FORMAT_R8G8B8A8_UNORM, gtao_set_) &&
                    make_target(gtao_blur_tex_, "lighting gtao blur", hw, hh, VK_FORMAT_R8G8B8A8_UNORM, gtao_blur_set_) &&
                    make_target(bloom_tex_, "lighting bloom", qw, qh, VK_FORMAT_R16G16B16A16_SFLOAT, bloom_set_) &&
                    make_target(bloom_blur_tex_, "lighting bloom blur", qw, qh, VK_FORMAT_R16G16B16A16_SFLOAT,
                                bloom_blur_set_) &&
                    make_target(ssgi_tex_, "lighting ssgi", qw, qh, VK_FORMAT_R16G16B16A16_SFLOAT, ssgi_set_) &&
                    make_target(ssgi_blur_tex_, "lighting ssgi blur", qw, qh, VK_FORMAT_R16G16B16A16_SFLOAT, ssgi_blur_set_) &&
                    make_target(ssgi_source_tex_, "lighting ssgi source", qw, qh, VK_FORMAT_R16G16B16A16_SFLOAT,
                                ssgi_source_set_) &&
                    make_target(exposure_tex_, "lighting exposure", 1u, 1u, VK_FORMAT_R16_SFLOAT, exposure_set_);
    if (ok && bloom_ssgi_set_ != VK_NULL_HANDLE) {
        VkDescriptorImageInfo imgs[2] = {
            {VK_NULL_HANDLE, bloom_tex_.view, VK_IMAGE_LAYOUT_GENERAL},
            {VK_NULL_HANDLE, ssgi_source_tex_.view, VK_IMAGE_LAYOUT_GENERAL},
        };
        VkWriteDescriptorSet writes[2]{};
        for (std::uint32_t i = 0; i < 2u; ++i) {
            writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[i].dstSet = bloom_ssgi_set_;
            writes[i].dstBinding = i;
            writes[i].descriptorCount = 1;
            writes[i].descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
            writes[i].pImageInfo = &imgs[i];
        }
        vkUpdateDescriptorSets(ctx.device, 2, writes, 0, nullptr);
    }
    return ok;
}

bool LightingPipeline::ensure_mist_target(const Context &ctx, BindlessDescriptors &desc,
                                          std::uint32_t hw, std::uint32_t hh) {
    if (!mist_tex_.empty() && mist_tex_.width == hw && mist_tex_.height == hh) return true;
    if (!mist_tex_.empty() && ctx.wait_timeline(ctx.graphics_timeline, ctx.graphics_timeline_value) != VK_SUCCESS)
        return false;
    mist_tex_.destroy_now(ctx, &desc);
    if (!mist_tex_.create(ctx, &desc, "lighting ground mist", hw, hh, VK_FORMAT_R16G16B16A16_SFLOAT,
                          VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
        return false;
    }
    write_storage_image(ctx, mist_set_, mist_tex_.view);
    return mist_tex_.bindless_slot != 0u;
}

bool LightingPipeline::ensure_lit_tmp(const Context &ctx, BindlessDescriptors &desc,
                                      std::uint32_t full_w, std::uint32_t full_h, VkFormat format) {
    if (lit_tmp_tex_.image != VK_NULL_HANDLE && lit_tmp_tex_.width == full_w && lit_tmp_tex_.height == full_h &&
        lit_tmp_tex_.format == format) {
        return true;
    }
    // lit_tmp_set_ is rewritten in place (resolution/format change only), so no submitted frame may still use it.
    if (lit_tmp_tex_.image != VK_NULL_HANDLE && ctx.wait_idle() != VK_SUCCESS) return false;
    lit_tmp_tex_.destroy_now(ctx, &desc);
    if (!lit_tmp_tex_.create(ctx, &desc, "lighting composite", full_w, full_h, format,
                             VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                 VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                             VK_IMAGE_ASPECT_COLOR_BIT)) {
        return false;
    }
    write_storage_image(ctx, lit_tmp_set_, lit_tmp_tex_.view);
    return lit_tmp_tex_.bindless_slot != 0;
}

bool TemporalHistory::ensure(const Context &ctx, BindlessDescriptors &desc, const char *name, std::uint32_t w,
                             std::uint32_t h, VkFormat format) {
    if (images[0].image != VK_NULL_HANDLE && images[0].width == w && images[0].height == h) return true;
    // The storage sets are rewritten in place (size change only), so no submitted frame may still use them.
    if (images[0].image != VK_NULL_HANDLE && ctx.wait_idle() != VK_SUCCESS) return false;
    valid = false;
    for (std::size_t i = 0; i < images.size(); ++i) {
        Image &img = images[i];
        img.destroy_now(ctx, &desc);
        if (!img.create(ctx, &desc, name, w, h, format, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                        VK_IMAGE_ASPECT_COLOR_BIT) ||
            img.bindless_slot == 0) {
            // A partial pair must not pass the size check on the next frame.
            destroy(ctx, desc);
            return false;
        }
        write_storage_image(ctx, sets[i], img.view);
    }
    return true;
}

void TemporalHistory::destroy(const Context &ctx, BindlessDescriptors &desc) {
    for (Image &img : images) img.destroy_now(ctx, &desc);
    valid = false;
}

bool LightingPipeline::ensure_fire_half(const Context &ctx, BindlessDescriptors &desc,
                                        std::uint32_t w, std::uint32_t h) {
    if (fire_half_tex_.image != VK_NULL_HANDLE && fire_half_tex_.width == w && fire_half_tex_.height == h) return true;
    // Only its bindless slot refers to it, so the old image can stay alive for frames still in flight.
    retirer_->retire(fire_half_tex_, &desc, after_retained_scenes(ctx));
    if (!fire_half_tex_.create(ctx, &desc, "lighting fire", w, h, VK_FORMAT_R16G16B16A16_SFLOAT,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
        return false;
    }
    if (fire_half_tex_.bindless_slot == 0u) {
        fire_half_tex_.destroy_now(ctx, &desc);
        return false;
    }
    return true;
}

bool LightingPipeline::ensure_smaa_targets(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                           std::uint32_t full_w, std::uint32_t full_h) {
    if (smaa_area_tex_.image == VK_NULL_HANDLE &&
        !upload_static_texture(cmd, ctx, desc, smaa_area_tex_, "smaa area lookup", VK_FORMAT_R8G8_UNORM, AREATEX_WIDTH, AREATEX_HEIGHT,
                               std::vector<std::uint8_t>(std::begin(areaTexBytes), std::end(areaTexBytes)))) {
        return false;
    }
    if (smaa_search_tex_.image == VK_NULL_HANDLE &&
        !upload_static_texture(cmd, ctx, desc, smaa_search_tex_, "smaa search lookup", VK_FORMAT_R8_UNORM, SEARCHTEX_WIDTH, SEARCHTEX_HEIGHT,
                               std::vector<std::uint8_t>(std::begin(searchTexBytes), std::end(searchTexBytes)))) {
        return false;
    }
    if (smaa_edges_tex_.image != VK_NULL_HANDLE && smaa_edges_tex_.width == full_w &&
        smaa_edges_tex_.height == full_h && smaa_weights_tex_.image != VK_NULL_HANDLE &&
        smaa_weights_tex_.width == full_w && smaa_weights_tex_.height == full_h) {
        return true;
    }
    // The SMAA storage sets are rewritten in place (resolution change only), so no submitted frame may still use them.
    if ((smaa_edges_tex_.image != VK_NULL_HANDLE || smaa_weights_tex_.image != VK_NULL_HANDLE) &&
        ctx.wait_idle() != VK_SUCCESS)
        return false;
    for (auto [t, set, name, fmt] : {std::tuple{&smaa_edges_tex_, smaa_edges_set_, "smaa edges", VK_FORMAT_R8G8_UNORM},
                                     std::tuple{&smaa_weights_tex_, smaa_weights_set_, "smaa weights", VK_FORMAT_R8G8B8A8_UNORM}}) {
        t->destroy_now(ctx, &desc);
        if (!t->create(ctx, &desc, name, full_w, full_h, fmt,
                       VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
        write_storage_image(ctx, set, t->view);
        if (t->bindless_slot == 0) return false;
    }
    return true;
}

void LightingPipeline::run_smaa(VkCommandBuffer cmd, BindlessDescriptors &desc, std::uint32_t color_slot,
                                VkDescriptorSet out_set, std::uint32_t w, std::uint32_t h,
                                void *params_cpu_ptr, VkDeviceAddress params_bda) {
    SmaaComputeParams sp{};
    sp.slots[0] = color_slot;
    sp.slots[1] = smaa_edges_tex_.bindless_slot;
    sp.slots[2] = smaa_weights_tex_.bindless_slot;
    sp.slots[3] = smaa_area_tex_.bindless_slot;
    sp.samplers[0] = smaa_search_tex_.bindless_slot;
    sp.samplers[1] = BindlessDescriptors::sampler_index(true, false, true, true, 1);
    sp.samplers[2] = BindlessDescriptors::sampler_index(false, false, true, true, 1);
    sp.size[0] = w;
    sp.size[1] = h;
    std::memcpy(params_cpu_ptr, &sp, sizeof(sp));

    const VkDescriptorSet bindless_set = desc.set();
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &bindless_set, 0, nullptr);
    vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params_bda), &params_bda);
    const auto run = [&](VkPipeline pipe, VkDescriptorSet set) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 1, 1, &set, 0, nullptr);
        vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1u);
    };
    // Every pass writes all its pixels, so the previous contents are discarded; the last frame's reads are
    // compute-stage sampled reads.
    std::array<VkImageMemoryBarrier2, 2> b{};
    for (std::size_t i = 0; i < b.size(); ++i) {
        b[i].sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b[i].srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b[i].dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b[i].dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
        b[i].oldLayout = VK_IMAGE_LAYOUT_UNDEFINED;
        b[i].newLayout = VK_IMAGE_LAYOUT_GENERAL;
        b[i].srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b[i].image = i == 0 ? smaa_edges_tex_.image : smaa_weights_tex_.image;
        b[i].subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    }
    VkDependencyInfo di{};
    di.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
    di.imageMemoryBarrierCount = static_cast<std::uint32_t>(b.size());
    di.pImageMemoryBarriers = b.data();
    vkCmdPipelineBarrier2(cmd, &di);

    const auto to_read = [&](VkImage img) {
        Context::cmd_transition_image(cmd, img, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    run(smaa_edges_pipe_, smaa_edges_set_);
    to_read(smaa_edges_tex_.image);
    run(smaa_weights_pipe_, smaa_weights_set_);
    to_read(smaa_weights_tex_.image);
    run(smaa_blend_pipe_, out_set);
}

bool LightingPipeline::ensure_snow_targets(const Context &ctx, BindlessDescriptors &desc) {
    if (snow_tex_[0].image != VK_NULL_HANDLE && snow_tex_[1].image != VK_NULL_HANDLE) return true;
    // One half survived a failed creation; its storage set is rewritten in place below.
    if ((snow_tex_[0].image != VK_NULL_HANDLE || snow_tex_[1].image != VK_NULL_HANDLE) &&
        ctx.wait_idle() != VK_SUCCESS)
        return false;
    snow_valid_ = false;
    snow_idx_ = 0;
    for (std::size_t i = 0; i < snow_tex_.size(); ++i) {
        Image &t = snow_tex_[i];
        t.destroy_now(ctx, &desc);
        if (!t.create(ctx, &desc, "lighting snow", kSnowGridSize, kSnowGridSize, VK_FORMAT_R16_SFLOAT,
                      VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
        write_storage_image(ctx, snow_sets_[i], t.view);
        if (t.bindless_slot == 0) return false;
    }
    return true;
}

VkDescriptorSet LightingPipeline::get_or_bind_scene_set(const Context &ctx, VkImageView scene_color_view) {
    for (std::size_t i = 0; i < kSceneSetCount; ++i) {
        if (scene_set_views_[i] == scene_color_view) {
            return scene_sets_[i];
        }
    }
    const std::size_t slot = scene_set_cursor_;
    scene_set_cursor_ = (scene_set_cursor_ + 1u) % kSceneSetCount;
    VkDescriptorSet scene_set = scene_sets_[slot];
    scene_set_views_[slot] = scene_color_view;
    VkDescriptorImageInfo sii{VK_NULL_HANDLE, scene_color_view, VK_IMAGE_LAYOUT_GENERAL};
    VkWriteDescriptorSet swds{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, scene_set, 0, 0, 1,
                              VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &sii, nullptr, nullptr};
    vkUpdateDescriptorSets(ctx.device, 1, &swds, 0, nullptr);
    return scene_set;
}

void LightingPipeline::fill_water_frame_params(WaterFrameParams &out, const LightingFrameInput &in,
                                               const float *view_mat, float vp_w, float vp_h, float elapsed_sec,
                                               std::uint32_t bg_color_slot, std::uint32_t bg_depth_slot) const noexcept {
    out = WaterFrameParams{};
    out.proj_info[0] = 1.0f / std::max(std::fabs(in.proj[0]), 1e-4f);
    out.proj_info[1] = 1.0f / std::max(std::fabs(in.proj[5]), 1e-4f);
    out.proj_info[2] = in.proj[10];
    out.proj_info[3] = in.proj[14];
    out.vz_and_size[0] = in.vz_scale;
    out.vz_and_size[1] = in.vz_center;
    out.vz_and_size[2] = std::max(vp_w, 1.0f);
    out.vz_and_size[3] = std::max(vp_h, 1.0f);

    // Prefer exact area-space camera from game host (world-locked across camera movement!), falling back to view_mat.
    const float *vm = in.fog_camera.valid ? in.fog_camera.world_to_eye.data() : view_mat;
    if (vm != nullptr) {
        out.inv_view[0]  = vm[0]; out.inv_view[1]  = vm[4]; out.inv_view[2]  = vm[8];  out.inv_view[3]  = 0.0f;
        out.inv_view[4]  = vm[1]; out.inv_view[5]  = vm[5]; out.inv_view[6]  = vm[9];  out.inv_view[7]  = 0.0f;
        out.inv_view[8]  = vm[2]; out.inv_view[9]  = vm[6]; out.inv_view[10] = vm[10]; out.inv_view[11] = 0.0f;
        const float tx = vm[12], ty = vm[13], tz = vm[14];
        out.inv_view[12] = -(vm[0] * tx + vm[1] * ty + vm[2] * tz);
        out.inv_view[13] = -(vm[4] * tx + vm[5] * ty + vm[6] * tz);
        out.inv_view[14] = -(vm[8] * tx + vm[9] * ty + vm[10] * tz);
        out.inv_view[15] = 1.0f;
        // World-up (0, 1, 0) in screen view space (+Y down).
        const float ux = vm[4], uy = -vm[5], uz = vm[6];
        const float ulen = std::sqrt(ux * ux + uy * uy + uz * uz);
        if (ulen > 1e-4f) {
            out.world_up_view[0] = ux / ulen;
            out.world_up_view[1] = uy / ulen;
            out.world_up_view[2] = uz / ulen;
        }
        out.world_up_view[3] = 1.0f;
    } else if (in.has_view_rot) {
        const float *r = in.view_rot;
        const float ux = r[1], uy = -r[4], uz = r[7];
        const float ulen = std::sqrt(ux * ux + uy * uy + uz * uz);
        if (ulen > 1e-4f) {
            out.world_up_view[0] = ux / ulen;
            out.world_up_view[1] = uy / ulen;
            out.world_up_view[2] = uz / ulen;
        }
        out.world_up_view[3] = 0.0f;
    }

    float sw[3]{0.34f, 0.78f, 0.52f};
    resolve_sun_dir_world(in, sw);
    if (vm != nullptr) {
        const float sx = vm[0] * sw[0] + vm[4] * sw[1] + vm[8] * sw[2];
        const float sy = -(vm[1] * sw[0] + vm[5] * sw[1] + vm[9] * sw[2]);
        const float sz = vm[2] * sw[0] + vm[6] * sw[1] + vm[10] * sw[2];
        const float sl = std::sqrt(sx * sx + sy * sy + sz * sz);
        if (sl > 1e-4f) {
            out.sun_dir_view[0] = sx / sl;
            out.sun_dir_view[1] = sy / sl;
            out.sun_dir_view[2] = sz / sl;
        }
    } else if (in.has_view_rot) {
        const float *r = in.view_rot;
        const float sx = r[0] * sw[0] + r[1] * sw[1] + r[2] * sw[2];
        const float sy = -(r[3] * sw[0] + r[4] * sw[1] + r[5] * sw[2]);
        const float sz = r[6] * sw[0] + r[7] * sw[1] + r[8] * sw[2];
        const float sl = std::sqrt(sx * sx + sy * sy + sz * sz);
        if (sl > 1e-4f) {
            out.sun_dir_view[0] = sx / sl;
            out.sun_dir_view[1] = sy / sl;
            out.sun_dir_view[2] = sz / sl;
        }
    }
    out.sun_dir_view[3] = active_is_cave_ ? 1.0f : 0.0f;

    // Area-aware / biome-calibrated linear SDR water optics (respecting MHFU's authentic per-map art style):
    //   sky_zenith.rgb  = subtle zenith sky reflection tint      | sky_zenith.w  = elapsed_sec
    //   sky_horizon.rgb = subtle horizon reflection tint         | sky_horizon.w = max_fresnel (restrained!)
    //   deep_col.rgb    = deep-water scatter accent (blended w/ orig) | deep_col.w = wave_chop (0.3..0.9)
    //   sigma_abs.rgb   = Beer-Lambert extinction (1/cm)         | sigma_abs.w   = caustic_foam_pack (caustic_str)
    auto set_biome = [&](float zr, float zg, float zb,
                         float hr, float hg, float hb, float max_fresnel,
                         float dr, float dg, float db, float wave_chop,
                         float sr, float sg, float sb, float caustic_str) {
        out.sky_zenith[0] = zr;  out.sky_zenith[1] = zg;  out.sky_zenith[2] = zb;
        out.sky_horizon[0] = hr; out.sky_horizon[1] = hg; out.sky_horizon[2] = hb;
        out.sky_horizon[3] = max_fresnel;
        out.deep_col[0] = dr;    out.deep_col[1] = dg;    out.deep_col[2] = db;
        out.deep_col[3] = wave_chop;
        out.sigma_abs[0] = sr;   out.sigma_abs[1] = sg;   out.sigma_abs[2] = sb;
        out.sigma_abs[3] = caustic_str;
    };
    switch (active_biome_) {
    case BiomeKind::Jungle:
        // Jungle: vibrant tropical emerald-turquoise ocean, lively coastal swell, crisp shallow sand caustics.
        set_biome(0.14f, 0.38f, 0.56f,  0.34f, 0.52f, 0.56f, 0.44f,
                  0.015f, 0.14f, 0.14f, 0.82f,
                  0.014f, 0.0045f, 0.0048f, 0.34f);
        break;
    case BiomeKind::Swamp:
        // Swamp: eerie dark murky marsh-olive water, calm still ripples, high turbidity, muted overcast reflection, zero caustics.
        set_biome(0.16f, 0.19f, 0.18f,  0.24f, 0.27f, 0.25f, 0.38f,
                  0.032f, 0.048f, 0.032f, 0.32f,
                  0.024f, 0.018f, 0.026f, 0.00f);
        break;
    case BiomeKind::SnowyPeak:
    case BiomeKind::PokkeVillage:
        // Pokke Farm / Pokke Village / Snowy Mtns: crisp alpine lake & mossy stream, glassy mountain/pier reflections.
        set_biome(0.18f, 0.34f, 0.52f,  0.40f, 0.48f, 0.56f, 0.48f,
                  0.025f, 0.095f, 0.125f, 0.52f,
                  0.014f, 0.0075f, 0.0060f, 0.20f);
        break;
    case BiomeKind::ForestHills:
    case BiomeKind::GreatForest:
        // Forest & Hills / Great Forest: clear woodland river, mossy-teal shadows, dappled canopy reflection.
        set_biome(0.16f, 0.32f, 0.44f,  0.32f, 0.44f, 0.46f, 0.44f,
                  0.020f, 0.095f, 0.090f, 0.62f,
                  0.014f, 0.0065f, 0.0070f, 0.24f);
        break;
    case BiomeKind::Desert:
    case BiomeKind::DesertSandstorm:
        // Desert Oasis: warm sunlit turquoise-amber shallows, bright sky reflection.
        set_biome(0.20f, 0.38f, 0.56f,  0.48f, 0.50f, 0.48f, 0.46f,
                  0.030f, 0.120f, 0.130f, 0.58f,
                  0.012f, 0.0060f, 0.0055f, 0.30f);
        break;
    case BiomeKind::DarkCave:
    case BiomeKind::IceCave:
    case BiomeKind::Volcano:
        // Subterranean cave pools: dark still glossy water, minimal reflection, zero sun glints.
        set_biome(0.04f, 0.06f, 0.08f,  0.07f, 0.09f, 0.11f, 0.28f,
                  0.015f, 0.032f, 0.042f, 0.26f,
                  0.020f, 0.014f, 0.012f, 0.00f);
        break;
    default:
        set_biome(0.18f, 0.34f, 0.52f,  0.38f, 0.48f, 0.54f, 0.44f,
                  0.025f, 0.100f, 0.125f, 0.60f,
                  0.013f, 0.0065f, 0.0055f, 0.22f);
        break;
    }
    out.sky_zenith[3] = elapsed_sec;

    out.slots[0] = bg_color_slot;
    out.slots[1] = bg_depth_slot;
    out.slots[2] = noise3d_tex_.bindless_slot;
    out.slots[3] = BindlessDescriptors::sampler_index(true, false, true, true, 1);

    out.ripple_count = static_cast<std::uint32_t>(kMaxRipples);
    WeatherKind wk = WeatherKind::None;
    float w_int = 0.0f, w_flash = 0.0f;
    resolve_active_weather(in, wk, w_int, w_flash);
    out.rain_intensity = (wk == WeatherKind::Rain) ? w_int : 0.0f;

    // Night & storm water mood adaptation: desaturate & darken bright tropical daytime water (e.g. Jungle Night/Rain)
    // into moody stormy slate-grey/muddy coastal tones matching the overcast sky.
    float night_factor = 0.0f;
    if (in.has_psp_fog && !active_is_cave_) {
        const float psp_luma = in.psp_fog_rgb[0] * 0.2126f + in.psp_fog_rgb[1] * 0.7152f + in.psp_fog_rgb[2] * 0.0722f;
        night_factor = std::clamp((0.32f - psp_luma) / 0.22f, 0.0f, 1.0f);
    }
    const float mood = std::clamp(std::max(night_factor * 0.95f, out.rain_intensity * 0.92f), 0.0f, 1.0f);
    out.storm_night_mood = mood;
    if (mood > 0.01f && !active_is_cave_) {
        auto mute_rgb = [&](float rgb[4], float target_r, float target_g, float target_b, float amt) {
            rgb[0] += (target_r - rgb[0]) * amt;
            rgb[1] += (target_g - rgb[1]) * amt;
            rgb[2] += (target_b - rgb[2]) * amt;
        };
        mute_rgb(out.sky_zenith,  0.06f, 0.07f, 0.08f, mood * 0.88f);
        mute_rgb(out.sky_horizon, 0.13f, 0.14f, 0.15f, mood * 0.86f);
        mute_rgb(out.deep_col,    0.022f, 0.028f, 0.028f, mood * 0.88f);
    }
    for (std::size_t i = 0; i < kMaxRipples; ++i) {
        out.ripples[i][0] = ripples_[i].x;
        out.ripples[i][1] = ripples_[i].z;
        out.ripples[i][2] = elapsed_sec - ripples_[i].birth_sec;
        out.ripples[i][3] = ripples_[i].radius;
    }
}

namespace {
// Night: the quest's own time of day (host, quest record) when a quest is running; otherwise the game's live fog
// colour, which is dark on night maps.
bool is_night(const LightingFrameInput &in) noexcept {
    if (in.fog_camera.quest_night >= 0) return in.fog_camera.quest_night == 1;
    if (!in.has_psp_fog) return false;
    return in.psp_fog_rgb[0] * 0.2126f + in.psp_fog_rgb[1] * 0.7152f + in.psp_fog_rgb[2] * 0.0722f < 0.22f;
}
} // namespace

void LightingPipeline::resolve_active_weather(const LightingFrameInput &in, WeatherKind &out_kind,
                                              float &out_intensity, float &out_flash) const noexcept {
    out_kind = WeatherKind::None;
    out_intensity = 0.0f;
    out_flash = 0.0f;
    const std::uint32_t mask = live_ ? live_->vulkan_effects_mask.load(std::memory_order_relaxed) : LiveSettings::kVkEffectAll;
    if ((mask & LiveSettings::kVkEffectWeather) == 0u) return;
    if (active_is_cave_ && active_biome_ != BiomeKind::Volcano) return;

    out_flash = std::clamp(in.fog_camera.weather_flash, 0.0f, 1.0f);
    // MHFU's Swamp rains only by day; at night it is dry and foggy (fill_biome_params thickens the fog instead).
    if (active_biome_ == BiomeKind::Swamp && is_night(in)) return;
    if (in.fog_camera.weather_kind != WeatherKind::None && in.fog_camera.weather_intensity > 0.01f) {
        out_kind = in.fog_camera.weather_kind;
        out_intensity = std::clamp(in.fog_camera.weather_intensity, 0.0f, 1.0f);
        return;
    }

    switch (active_biome_) {
    case BiomeKind::Jungle:
    case BiomeKind::Swamp:
    case BiomeKind::ForestHills:
    case BiomeKind::GreatForest:
    case BiomeKind::FortressSiege:
    case BiomeKind::Tower:
        // Deterministic MHFU stage rain trigger: StageBase::effect_mode == 1u ramps weather intensity via effect13.
        if (in.fog_camera.stage_effect_mode == 1u) {
            out_kind = WeatherKind::Rain;
            const float w = std::max(0.0f, in.fog_camera.ground_mist_weather);
            out_intensity = std::clamp(0.68f + w * 0.55f, 0.68f, 1.00f);
        }
        break;
    case BiomeKind::SnowyPeak:
        out_kind = WeatherKind::Blizzard;
        out_intensity = 0.78f;
        break;
    case BiomeKind::PokkeVillage:
        out_kind = WeatherKind::Snow;
        out_intensity = 0.42f;
        break;
    case BiomeKind::DesertSandstorm:
        out_kind = WeatherKind::Sandstorm;
        out_intensity = 0.82f;
        break;
    case BiomeKind::Volcano:
        out_kind = WeatherKind::Embers;
        out_intensity = 0.68f;
        break;
    default:
        break;
    }
}

const LightingPipeline::ZoneInfo::Sun *LightingPipeline::active_zone_sun(const LightingFrameInput &in) const noexcept {
    if (active_zone_ < 0 || static_cast<std::size_t>(active_zone_) >= zones_.size()) return nullptr;
    const ZoneInfo &z = zones_[static_cast<std::size_t>(active_zone_)];
    return (z.has_night_sun && is_night(in)) ? &z.night_sun : &z.sun;
}

void LightingPipeline::gi_light(float sun_rgb[3], float sky_rgb[3]) const noexcept {
    // Unified atmosphere: match probe miss sky/sun to the composite's biome, moonlit, and overcast rain state.
    // Transient lightning flashes are deliberately excluded so one-frame flashes never bake into slow probe history.
    const float sky[3]{mood_.valid ? mood_.shadow_tint[0] : 0.55f, mood_.valid ? mood_.shadow_tint[1] : 0.62f,
                       mood_.valid ? mood_.shadow_tint[2] : 0.75f};
    const float sun[3]{mood_.valid ? mood_.scatter_color[0] : 1.0f, mood_.valid ? mood_.scatter_color[1] : 0.95f,
                       mood_.valid ? mood_.scatter_color[2] : 0.85f};
    const float sky_scale = moonlit_ ? 0.72f : 1.0f;
    const float sun_scale = (moonlit_ ? 0.65f : 1.0f) * (active_weather_is_rain_ ? 0.60f : 1.0f) * 2.5f;
    for (int c = 0; c < 3; ++c) {
        sky_rgb[c] = std::pow(std::clamp(sky[c], 0.0f, 1.0f), 2.2f) * sky_scale;
        sun_rgb[c] = std::pow(std::clamp(sun[c], 0.0f, 1.0f), 2.2f) * sun_scale;
    }
}

void LightingPipeline::resolve_sun_dir_world(const LightingFrameInput &in, float out[3]) const noexcept {
    float wx = 0.34f, wy = 0.78f, wz = 0.52f;
    if (active_is_cave_) {
        wx = 0.14f; wy = 0.95f; wz = 0.28f;
    } else if (const ZoneInfo::Sun *zs = active_zone_sun(in); zs != nullptr && zs->height_deg > 0.0f) {
        // Prefer deterministic per-zone sun angle so shadows never swing when per-object GE light0 changes!
        const float elev = std::clamp(zs->height_deg, 18.0f, 75.0f) * (3.14159265f / 180.0f);
        const float azim = zs->turn * (3.14159265f / 180.0f);
        const float ce = std::cos(elev);
        wx = ce * std::sin(azim);
        wy = std::sin(elev);
        wz = ce * std::cos(azim);
    } else if (in.has_light0) {
        LightingFrameInput world = in;
        to_world_light0(world);
        wx = world.light0_dir[0];
        wy = world.light0_dir[1];
        wz = world.light0_dir[2];
    }
    const float wlen = std::sqrt(wx * wx + wy * wy + wz * wz);
    if (wlen > 1e-4f) { wx /= wlen; wy /= wlen; wz /= wlen; }
    // Light 0 is taken from whichever draw sets it and comes back from camera space slightly off, so it changes from
    // frame to frame (by 1e-4, sometimes by a degree or two) though the sun of an area never moves. Each change turns
    // the sun shadow map's basis and its texel grid, and shadow edges flicker. Hold one direction per zone; take a new
    // one in another zone or when the light really turns (> 10 deg: a cutscene's own lighting).
    const bool night = is_night(in);
    if (!has_held_sun_ || held_sun_zone_ != active_zone_ || held_sun_night_ != night ||
        wx * held_sun_[0] + wy * held_sun_[1] + wz * held_sun_[2] < 0.98481f) {
        held_sun_[0] = wx; held_sun_[1] = wy; held_sun_[2] = wz;
        held_sun_zone_ = active_zone_;
        held_sun_night_ = night;
        has_held_sun_ = true;
    }
    out[0] = held_sun_[0]; out[1] = held_sun_[1]; out[2] = held_sun_[2];
}

void LightingPipeline::fill_biome_params(LightingComputeParams &p, const LightingFrameInput &in) noexcept {
    moonlit_ = false;
    // Projection info for view-space reconstruction.
    const float p00 = std::fabs(in.proj[0]) > 1e-4f ? in.proj[0] : 1.0f;
    const float p11 = std::fabs(in.proj[5]) > 1e-4f ? in.proj[5] : 1.76f;
    p.proj_info[0] = 1.0f / p00;
    p.proj_info[1] = 1.0f / p11;
    p.proj_info[2] = in.proj[10];
    p.proj_info[3] = std::fabs(in.proj[14]) > 1e-4f ? in.proj[14] : -10.0f;
    p.vz_and_size[0] = in.vz_scale;
    p.vz_and_size[1] = in.vz_center;

    // World-space light direction: deterministic per-zone sun angle (prevents shadow direction jumps!),
    // with overhead cave fill indoors and first-static-draw GE light0 fallback for unknown zones.
    float sun_w[3]{};
    resolve_sun_dir_world(in, sun_w);
    float wx = sun_w[0], wy = sun_w[1], wz = sun_w[2];
    // Ensure outdoor sun points upward so contact shadows & key light always come from the sky.
    if (wy < 0.15f) {
        wy = std::fabs(wy) + 0.25f;
        const float l2 = std::sqrt(wx * wx + wy * wy + wz * wz);
        wx /= l2; wy /= l2; wz /= l2;
    }

    // Transform world sun & world up (0,1,0) into view space using active camera rotation so sun shafts,
    // contact shadows, key light, rim light, and hemisphere bounce stay 100% world-locked as camera rotates!
    float lx = wx, ly = wy, lz = wz;
    float ux = 0.0f, uy = 1.0f, uz = 0.0f;
    if (in.has_view_rot) {
        const float *R = in.view_rot;
        lx = R[0] * wx + R[1] * wy + R[2] * wz;
        ly = R[3] * wx + R[4] * wy + R[5] * wz;
        lz = R[6] * wx + R[7] * wy + R[8] * wz;
        ux = R[1];
        uy = R[4];
        uz = R[7];
    }
    const float llen = std::sqrt(lx * lx + ly * ly + lz * lz);
    if (llen > 1e-4f) { lx /= llen; ly /= llen; lz /= llen; }
    const float ulen = std::sqrt(ux * ux + uy * uy + uz * uz);
    if (ulen > 1e-4f) { ux /= ulen; uy /= ulen; uz /= ulen; }

    // Compute passes reconstruct view positions and normals in screen-aligned +Y down view space
    // (matching fill_water_frame_params and froxel_inject.comp); negate Y from PSP +Y up view_rot.
    p.sun_dir_view[0] = lx;
    p.sun_dir_view[1] = -ly;
    p.sun_dir_view[2] = lz;
    p.sun_dir_view[3] = active_is_cave_ ? 1.0f : 0.0f;
    p.world_up_view[0] = ux;
    p.world_up_view[1] = -uy;
    p.world_up_view[2] = uz;

    // Project sun direction onto screen UV for volumetric god-rays (smoothly fades when sun is behind camera).
    const float sun_facing = std::clamp((-lz + 0.25f) / 1.15f, 0.0f, 1.0f);
    const float inv_z = 1.0f / std::max(-lz, 0.25f);
    p.sun_screen[0] = std::clamp(0.5f + 0.5f * (lx * p00 * inv_z), -0.35f, 1.35f);
    p.sun_screen[1] = std::clamp(0.5f - 0.5f * (ly * p11 * inv_z), -0.35f, 1.35f);
    p.sun_screen[2] = active_is_cave_ ? 0.0f : sun_facing;
    p.sun_screen[3] = static_cast<float>(in.frame_index & 63u);

    // Sun penumbra scale for the soft shadows: hard under a clear desert or volcano sky, wider under the overcast
    // swamp and forest, widest in a full storm.
    {
        float penumbra = 1.0f;
        switch (active_biome_) {
        case BiomeKind::Desert: case BiomeKind::DesertSandstorm: case BiomeKind::Volcano: penumbra = 0.6f; break;
        case BiomeKind::SnowyPeak: case BiomeKind::PokkeVillage: penumbra = 0.8f; break;
        case BiomeKind::Swamp: case BiomeKind::ForestHills: case BiomeKind::GreatForest: penumbra = 1.6f; break;
        default: break;
        }
        WeatherKind wk = WeatherKind::None;
        float w_int = 0.0f, w_flash = 0.0f;
        resolve_active_weather(in, wk, w_int, w_flash);
        if (wk == WeatherKind::Rain) penumbra += (2.2f - penumbra) * std::clamp(w_int, 0.0f, 1.0f);
        p.mist_motion[3] = penumbra;
    }

    // Load biome-tuned lighting, AO, contact shadows, hemisphere bounce, specular, SSGI, fog & bloom preset.
    const std::size_t bidx = std::min(static_cast<std::size_t>(active_biome_), std::size(kBiomePresets) - 1u);
    BiomePreset m = kBiomePresets[bidx];
    if (active_biome_ == BiomeKind::Volcano && active_is_cave_) {
        m.scat_str = 0.0f;
        m.contact_str = 0.38f;
    }

    // Modulate contact shadow & AO contrast gently using MHFU's hand-tuned per-zone sun darkness (when present).
    if (const ZoneInfo::Sun *zs = active_zone_sun(in); zs != nullptr) {
        const float zd = zs->darkness;
        if (zd > 0.05f) {
            const float scale = std::clamp(0.65f + zd * 0.85f, 0.75f, 1.20f);
            m.contact_str = std::clamp(m.contact_str * scale, 0.0f, 0.72f);
            m.ao_str = std::clamp(m.ao_str * (0.88f + zd * 0.28f), 0.45f, 0.78f);
        }
    }

    // Blend with the game's live PSP kFogColor so day vs. night quests adapt automatically.
    if (in.has_psp_fog) {
        const float psp_luma = in.psp_fog_rgb[0] * 0.2126f + in.psp_fog_rgb[1] * 0.7152f + in.psp_fog_rgb[2] * 0.0722f;
        // Night fog keeps the biome's day colour: the game's dark night fog colour only blended the scene toward
        // black, so the fog couldn't be seen.
        const bool night_fog = is_night(in) && active_biome_ != BiomeKind::Volcano && !active_is_cave_;
        const ZoneInfo::Sun *moon = active_zone_sun(in);
        moonlit_ = night_fog && moon != nullptr && moon == &zones_[static_cast<std::size_t>(active_zone_)].night_sun;
        if (!night_fog) {
            for (int c = 0; c < 3; ++c) {
                m.fog_rgb[c] = m.fog_rgb[c] * 0.45f + in.psp_fog_rgb[c] * 0.55f;
            }
        }
        // Dark night sky/fog: tone down sun shafts gently and cool down scatter into moonlight.
        if (night_fog) {
            // A moonlit area dims the day hue to between the day's brightness and the game's own night fog (their
            // geometric mean), so a light haze doesn't lift its blacks. Other night areas keep the full day-hue fog.
            if (moonlit_) {
                const float day_luma = m.fog_rgb[0] * 0.2126f + m.fog_rgb[1] * 0.7152f + m.fog_rgb[2] * 0.0722f;
                const float dim =
                    std::clamp(std::sqrt(std::max(psp_luma, 0.02f) / std::max(day_luma, 0.05f)), 0.35f, 1.0f);
                for (float &c : m.fog_rgb) c *= dim;
            }
            m.scat_str *= 0.55f;
            m.scat_rgb[0] = 0.72f;
            m.scat_rgb[1] = 0.82f;
            m.scat_rgb[2] = 1.00f;
            m.contact_str *= 0.75f;
            m.ssgi_str = std::max(m.ssgi_str, 0.30f);
            // Swamp nights are dry: the stage's weather state that rains by day thickens the fog instead.
            if (active_biome_ == BiomeKind::Swamp && in.fog_camera.stage_effect_mode == 1u) m.fog_dens *= 1.45f;
            // An area with its own moon (a night: zone sun) is moonlit, not sunlit: a softer key, rim and sky fill,
            // and deeper shadow, so the moonlit side reads against the dark instead of the whole area lifting.
            if (moonlit_) {
                m.key_str *= 0.6f;
                m.rim_str *= 0.6f;
                m.hemi_str *= 0.6f;
                for (float &c : m.shadow_rgb) c *= 0.75f;
            }
        }
    }

    // Thicker, whiter-grey fog: a little denser everywhere and less tinted; fog that is already light is lifted
    // toward white, while dark night and cave fog keep their colour.
    {
        const float luma = m.fog_rgb[0] * 0.2126f + m.fog_rgb[1] * 0.7152f + m.fog_rgb[2] * 0.0722f;
        const float lift = std::clamp((luma - 0.30f) / 0.40f, 0.0f, 1.0f) * 0.25f;
        for (float &c : m.fog_rgb) {
            c += (luma - c) * 0.40f;
            c += (0.92f - c) * lift;
        }
        m.fog_dens *= 1.20f;
    }

    // Smooth temporal mood blending (~0.3s transition on outdoor <-> cave / biome changes,
    // advancing once per 30 Hz game frame so every native frame of a tick uses the same one).
    const float tgt_shadow[4]{m.shadow_rgb[0], m.shadow_rgb[1], m.shadow_rgb[2], m.ao_str};
    const float tgt_fog[4]{m.fog_rgb[0], m.fog_rgb[1], m.fog_rgb[2], m.fog_dens};
    const float tgt_scat[4]{m.scat_rgb[0], m.scat_rgb[1], m.scat_rgb[2], m.scat_str};
    const float tgt_bloom[4]{m.bloom_th, m.bloom_str, m.rim_str, m.key_str};
    const float tgt_ground[4]{m.ground_rgb[0], m.ground_rgb[1], m.ground_rgb[2], m.hemi_str};
    const float tgt_spec[4]{m.spec_str, m.spec_gloss, m.contact_str, m.vibrance};

    if (!mood_.valid) {
        std::memcpy(mood_.shadow_tint, tgt_shadow, sizeof(tgt_shadow));
        std::memcpy(mood_.fog_color, tgt_fog, sizeof(tgt_fog));
        std::memcpy(mood_.scatter_color, tgt_scat, sizeof(tgt_scat));
        std::memcpy(mood_.bloom_rim, tgt_bloom, sizeof(tgt_bloom));
        std::memcpy(mood_.ground_bounce, tgt_ground, sizeof(tgt_ground));
        std::memcpy(mood_.spec_contact, tgt_spec, sizeof(tgt_spec));
        mood_.ssgi_str = m.ssgi_str;
        mood_.last_frame = in.frame_index;
        mood_.valid = true;
    } else if (in.frame_index != mood_.last_frame) {
        constexpr float kAlpha = 0.16f;
        auto blend4 = [&](float cur[4], const float tgt[4]) {
            for (int c = 0; c < 4; ++c) cur[c] += (tgt[c] - cur[c]) * kAlpha;
        };
        blend4(mood_.shadow_tint, tgt_shadow);
        blend4(mood_.fog_color, tgt_fog);
        blend4(mood_.scatter_color, tgt_scat);
        blend4(mood_.bloom_rim, tgt_bloom);
        blend4(mood_.ground_bounce, tgt_ground);
        blend4(mood_.spec_contact, tgt_spec);
        mood_.ssgi_str += (m.ssgi_str - mood_.ssgi_str) * kAlpha;
        mood_.last_frame = in.frame_index;
    }

    std::memcpy(p.shadow_tint, mood_.shadow_tint, sizeof(p.shadow_tint));
    std::memcpy(p.fog_color, mood_.fog_color, sizeof(p.fog_color));
    std::memcpy(p.scatter_color, mood_.scatter_color, sizeof(p.scatter_color));
    std::memcpy(p.bloom_rim, mood_.bloom_rim, sizeof(p.bloom_rim));
    p.world_up_view[3] = mood_.ssgi_str;
    std::memcpy(p.ground_bounce, mood_.ground_bounce, sizeof(p.ground_bounce));
    std::memcpy(p.spec_contact, mood_.spec_contact, sizeof(p.spec_contact));
    p.ext_slots[2] = static_cast<std::uint32_t>(active_biome_);
}

bool LightingPipeline::ensure_noise3d(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc) {
    if (noise3d_tex_.image != VK_NULL_HANDLE && noise3d_tex_.bindless_slot != 0u) return true;
    // Generate a tileable 32x32x32 3D Perlin-Worley vapor noise volume packed into a 256x128 (8x4) R8_UNORM atlas (32 KB).
    constexpr std::uint32_t kN = 32u;
    constexpr std::uint32_t kCols = 8u;
    constexpr std::uint32_t kRows = 4u;
    constexpr std::uint32_t kAtlasW = kN * kCols;
    constexpr std::uint32_t kAtlasH = kN * kRows;
    constexpr VkDeviceSize kBytes = kAtlasW * kAtlasH;

    auto hash3 = [](int x, int y, int z, int period) noexcept -> float {
        const int px = ((x % period) + period) % period;
        const int py = ((y % period) + period) % period;
        const int pz = ((z % period) + period) % period;
        std::uint32_t h = static_cast<std::uint32_t>(px * 374761393 + py * 668265263 + pz * 2147483647);
        h = (h ^ (h >> 13u)) * 1274126177u;
        return static_cast<float>((h ^ (h >> 16u)) & 0xFFFFu) / 65535.0f;
    };
    auto smooth_vnoise = [&](float fx, float fy, float fz, int period) noexcept -> float {
        const float sx = fx * static_cast<float>(period);
        const float sy = fy * static_cast<float>(period);
        const float sz = fz * static_cast<float>(period);
        const int x0 = static_cast<int>(std::floor(sx));
        const int y0 = static_cast<int>(std::floor(sy));
        const int z0 = static_cast<int>(std::floor(sz));
        float tx = sx - static_cast<float>(x0); tx = tx * tx * (3.0f - 2.0f * tx);
        float ty = sy - static_cast<float>(y0); ty = ty * ty * (3.0f - 2.0f * ty);
        float tz = sz - static_cast<float>(z0); tz = tz * tz * (3.0f - 2.0f * tz);
        auto mixf = [](float a, float b, float t) noexcept { return a + (b - a) * t; };
        const float c000 = hash3(x0, y0, z0, period),     c100 = hash3(x0 + 1, y0, z0, period);
        const float c010 = hash3(x0, y0 + 1, z0, period), c110 = hash3(x0 + 1, y0 + 1, z0, period);
        const float c001 = hash3(x0, y0, z0 + 1, period), c101 = hash3(x0 + 1, y0, z0 + 1, period);
        const float c011 = hash3(x0, y0 + 1, z0 + 1, period), c111 = hash3(x0 + 1, y0 + 1, z0 + 1, period);
        const float c00 = mixf(c000, c100, tx), c10 = mixf(c010, c110, tx);
        const float c01 = mixf(c001, c101, tx), c11 = mixf(c011, c111, tx);
        return mixf(mixf(c00, c10, ty), mixf(c01, c11, ty), tz);
    };

    std::vector<std::uint8_t> dst(kBytes);
    for (std::uint32_t z = 0u; z < kN; ++z) {
        const std::uint32_t tx = (z % kCols) * kN;
        const std::uint32_t ty = (z / kCols) * kN;
        const float fz = (static_cast<float>(z) + 0.5f) / static_cast<float>(kN);
        for (std::uint32_t y = 0u; y < kN; ++y) {
            const float fy = (static_cast<float>(y) + 0.5f) / static_cast<float>(kN);
            for (std::uint32_t x = 0u; x < kN; ++x) {
                const float fx = (static_cast<float>(x) + 0.5f) / static_cast<float>(kN);
                // 3-octave tileable FBM cloud/vapor density.
                const float n = smooth_vnoise(fx, fy, fz, 4) * 0.55f +
                                smooth_vnoise(fx, fy, fz, 8) * 0.30f +
                                smooth_vnoise(fx, fy, fz, 16) * 0.15f;
                const float shaped = std::clamp((n - 0.18f) * 1.45f, 0.0f, 1.0f);
                dst[(ty + y) * kAtlasW + (tx + x)] = static_cast<std::uint8_t>(std::lround(shaped * 255.0f));
            }
        }
    }

    return upload_static_texture(cmd, ctx, desc, noise3d_tex_, "lighting vapor noise", VK_FORMAT_R8_UNORM, kAtlasW, kAtlasH, dst);
}

bool LightingPipeline::ensure_grade_lut(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc) {
    if (shared_grade_lut_slot_ != 0u) return true;
    if (grade_lut_tex_.image != VK_NULL_HANDLE && grade_lut_tex_.bindless_slot != 0u) return true;
    const auto &table = grade_table();
    return upload_static_texture(cmd, ctx, desc, grade_lut_tex_, "colour grade LUTs", VK_FORMAT_R16G16B16A16_SFLOAT,
                                 kGradeAtlasWidth, kGradeLutSize * static_cast<std::uint32_t>(table.size()),
                                 bake_grade_atlas(table, load_user_grade_luts(user_grade_dir())));
}

void LightingPipeline::fill_grade(LightingComputeParams &p, std::uint32_t mask, std::uint64_t frame_index,
                                  WeatherKind weather, float weather_intensity, float fog_surge) noexcept {
    const std::uint32_t lut_slot = grade_lut_slot();
    if ((mask & LiveSettings::kVkEffectColorGrading) == 0u || lut_slot == 0u) {
        grade_blend_.valid = false; // turning it back on starts from the current area, not a fade
        return;
    }
    if (frame_index != grade_frame_) {
        // The emulator-path pipeline renders only now and then: after a gap, take the target as it is instead of
        // resuming a fade that the other pipeline has long finished.
        if (grade_frame_ == UINT64_MAX || frame_index < grade_frame_ || frame_index - grade_frame_ > 2u) {
            grade_blend_.valid = false;
        }
        std::uint8_t overlay = 0u;
        float overlay_weight = 0.0f;
        switch (weather) {
        case WeatherKind::Rain: overlay = kGradeRowRain; break;
        case WeatherKind::Blizzard: overlay = kGradeRowBlizzard; break;
        case WeatherKind::Sandstorm: overlay = kGradeRowSandstorm; break;
        default: break;
        }
        if (overlay != 0u) overlay_weight = weather_intensity;
        if (fog_surge > overlay_weight) {
            overlay = kGradeRowFogSurge;
            overlay_weight = fog_surge;
        }
        grade_blend_.step(static_cast<std::uint8_t>(active_biome_), overlay, overlay_weight);
        grade_frame_ = frame_index;
    }
    const auto weight16 = [](float w) { return static_cast<std::uint32_t>(std::lround(w * 65535.0f)); };
    p.grade_info[0] = lut_slot;
    p.grade_info[1] = grade_blend_.row_a | (static_cast<std::uint32_t>(grade_blend_.row_b) << 8u) |
                      (static_cast<std::uint32_t>(grade_table().size()) << 16u);
    p.grade_info[2] = weight16(grade_blend_.weight_b);
    p.grade_info[3] = grade_blend_.overlay_row | (weight16(grade_blend_.overlay_weight) << 16u);
}

bool LightingPipeline::ensure_fire_noise(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc) {
    if (fire_noise_tex_.image != VK_NULL_HANDLE && fire_noise_tex_.bindless_slot != 0u) return true;
    // Lattice values for vol_fire.frag's smooth value noise: one bilinear fetch returns the
    // x/y-interpolated values of slices z and z+1, so the shader only mixes the two by f.z.
    constexpr std::uint32_t kN = 32u;
    constexpr std::uint32_t kTile = kN + 1u;
    constexpr std::uint32_t kCols = 8u;
    constexpr std::uint32_t kAtlasW = kTile * kCols;
    constexpr std::uint32_t kAtlasH = kTile * (kN / kCols);
    auto lattice = [](std::uint32_t x, std::uint32_t y, std::uint32_t z) noexcept -> std::uint8_t {
        std::uint32_t h = (x % kN) * 73856093u ^ (y % kN) * 19349663u ^ (z % kN) * 83492791u;
        h = (h ^ (h >> 16u)) * 0x7feb352du;
        h = (h ^ (h >> 15u)) * 0x846ca68bu;
        return static_cast<std::uint8_t>((h ^ (h >> 16u)) & 0xFFu);
    };
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(kAtlasW) * kAtlasH * 2u);
    for (std::uint32_t z = 0u; z < kN; ++z) {
        const std::uint32_t ox = (z % kCols) * kTile;
        const std::uint32_t oy = (z / kCols) * kTile;
        for (std::uint32_t y = 0u; y < kTile; ++y) {
            for (std::uint32_t x = 0u; x < kTile; ++x) {
                const std::size_t i = (static_cast<std::size_t>(oy + y) * kAtlasW + ox + x) * 2u;
                bytes[i] = lattice(x, y, z);
                bytes[i + 1u] = lattice(x, y, z + 1u);
            }
        }
    }
    return upload_static_texture(cmd, ctx, desc, fire_noise_tex_, "lighting fire noise", VK_FORMAT_R8G8_UNORM, kAtlasW, kAtlasH, bytes);
}

bool LightingPipeline::upload_static_texture(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                             Image &tex, const char *name, VkFormat format, std::uint32_t w,
                                             std::uint32_t h, const std::vector<std::uint8_t> &bytes) {
    Buffer stage;
    if (!stage.create(ctx, "lighting upload staging", bytes.size(), VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                      upload_memory())) {
        return false;
    }
    if (!tex.create(ctx, &desc, name, w, h, format, VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                    VK_IMAGE_ASPECT_COLOR_BIT) ||
        tex.bindless_slot == 0u) {
        tex.destroy_now(ctx, &desc);
        stage.destroy_now(ctx);
        return false;
    }
    std::memcpy(stage.mapped, bytes.data(), bytes.size());

    Context::cmd_transition_image(cmd, tex.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, 0,
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(cmd, stage.buffer, tex.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);
    Context::cmd_transition_image(cmd, tex.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    retirer_->retire(stage, after_recording(ctx));
    return true;
}

bool LightingPipeline::active_mist_enabled(const LightingFrameInput &in) const noexcept {
    if (active_zone_ >= 0 && static_cast<std::size_t>(active_zone_) < zones_.size()) {
        return zones_[active_zone_].mist.enabled;
    }
    if (active_biome_ == BiomeKind::Swamp) {
        const float live_fog = in.has_psp_fog ? in.psp_fog_intensity : 0.0f;
        return live_fog > 0.08f || in.translucent_fog_signal > 0.15f;
    }
    return false;
}

void LightingPipeline::dispatch_snow_heightfield(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                                 const LightingFrameInput &in, LightingComputeParams *slots,
                                                 VkDeviceAddress params_bda, LightingComputeParams &comp_params) {
    // Interactive Deformable Snow Heightfield (512x512 R16F, 24m x 24m, stepped once per 30 Hz game frame):
    const bool snow_biome = (active_biome_ == BiomeKind::PokkeVillage || active_biome_ == BiomeKind::SnowyPeak);
    if (snow_biome && snow_deform_pipe_ != VK_NULL_HANDLE &&
        in.fog_camera.wake_actor_count > 0u && ensure_snow_targets(ctx, desc)) {
        const auto &hunter = in.fog_camera.wake_actors[0];
        const bool area_changed = (!snow_valid_ || in.fog_camera.ground_area != snow_area_);
        const bool new_game_frame = (in.frame_index != snow_last_frame_);
        if (area_changed || new_game_frame) {
            constexpr float kCellCm = kSnowWorldSize / static_cast<float>(kSnowGridSize);
            const float want_ox = std::floor((hunter.x - kSnowWorldSize * 0.5f) / kCellCm) * kCellCm;
            const float want_oz = std::floor((hunter.z - kSnowWorldSize * 0.5f) / kCellCm) * kCellCm;
            std::int32_t shift_tx = 0, shift_tz = 0;
            bool do_reset = area_changed;
            if (!do_reset) {
                shift_tx = static_cast<std::int32_t>(std::lround((want_ox - snow_origin_x_) / kCellCm));
                shift_tz = static_cast<std::int32_t>(std::lround((want_oz - snow_origin_z_) / kCellCm));
                if (std::abs(shift_tx) >= static_cast<std::int32_t>(kSnowGridSize) ||
                    std::abs(shift_tz) >= static_cast<std::int32_t>(kSnowGridSize)) {
                    do_reset = true;
                }
            }
            if (do_reset) {
                snow_area_ = in.fog_camera.ground_area;
                snow_stride_accum_ = 0.0f;
                for (auto &pa : snow_prev_actors_) pa.valid = false;
            }
            snow_origin_x_ = want_ox;
            snow_origin_z_ = want_oz;

            SnowDeformParams sp{};
            sp.grid_info[0] = snow_origin_x_;
            sp.grid_info[1] = snow_origin_z_;
            sp.grid_info[2] = kSnowWorldSize;
            sp.grid_info[3] = 0.9992f; // ~40s gentle wind-fill healing at 30 Hz
            sp.shift_and_flags[0] = shift_tx;
            sp.shift_and_flags[1] = shift_tz;
            sp.shift_and_flags[2] = static_cast<std::int32_t>(snow_tex_[static_cast<std::size_t>(snow_idx_)].bindless_slot);
            sp.shift_and_flags[3] = do_reset ? 1 : 0;
            sp.counts[1] = kSnowGridSize;

            std::uint32_t n_stamps = 0u;
            auto push_stamp = [&](float wx, float wz, float rad, float depth, float dx, float dz, float len, bool boot) {
                if (n_stamps >= 16u) return;
                sp.stamp_pos_rad[n_stamps][0] = wx;
                sp.stamp_pos_rad[n_stamps][1] = wz;
                sp.stamp_pos_rad[n_stamps][2] = rad;
                sp.stamp_pos_rad[n_stamps][3] = depth;
                sp.stamp_dir_kind[n_stamps][0] = dx;
                sp.stamp_dir_kind[n_stamps][1] = dz;
                sp.stamp_dir_kind[n_stamps][2] = len;
                sp.stamp_dir_kind[n_stamps][3] = boot ? 1.0f : 0.0f;
                ++n_stamps;
            };

            // Explicit heavy ground impacts (weapon slams, melee hits, monster landings).
            const std::uint32_t n_imp = std::min<std::uint32_t>(
                in.fog_camera.snow_impact_count, static_cast<std::uint32_t>(SceneCamera::kMaxSnowImpacts));
            for (std::uint32_t k = 0u; k < n_imp; ++k) {
                const auto &imp = in.fog_camera.snow_impacts[k];
                push_stamp(imp.x, imp.z, std::clamp(imp.radius, 24.0f, 110.0f),
                           std::clamp(imp.depth, 0.5f, 1.0f), 0.0f, 1.0f, imp.radius, false);
            }

            const std::uint32_t n_act = std::min<std::uint32_t>(in.fog_camera.wake_actor_count,
                                                                static_cast<std::uint32_t>(SceneCamera::kMaxWakeActors));
            for (std::uint32_t i = 0u; i < n_act; ++i) {
                const auto &wa = in.fog_camera.wake_actors[i];
                auto &pa = snow_prev_actors_[i];
                if (!pa.valid) {
                    pa = {wa.x, wa.z, true};
                    if (i == 0u) {
                        // Stamp standing pair of boots right under hunter on entry.
                        push_stamp(wa.x - 14.0f, wa.z, 13.5f, 0.90f, 0.0f, 1.0f, 28.0f, true);
                        push_stamp(wa.x + 14.0f, wa.z, 13.5f, 0.90f, 0.0f, 1.0f, 28.0f, true);
                    }
                    continue;
                }
                const float ddx = wa.x - pa.x;
                const float ddz = wa.z - pa.z;
                const float dist = std::sqrt(ddx * ddx + ddz * ddz);
                if (dist > 450.0f) {
                    pa = {wa.x, wa.z, true};
                    continue;
                }
                if (i == 0u) {
                    const bool is_rolling = in.fog_camera.hunter_rolling || (dist >= 19.5f);
                    if (is_rolling && dist >= 4.0f) {
                        // Evade roll / superman dive: carve a wide, deep plowed body-roll snow trough!
                        const float mx = 0.5f * (pa.x + wa.x);
                        const float mz = 0.5f * (pa.z + wa.z);
                        push_stamp(mx, mz, 38.0f, 0.98f, 0.0f, 1.0f, 38.0f, false);
                        push_stamp(wa.x, wa.z, 40.0f, 1.00f, 0.0f, 1.0f, 40.0f, false);
                        snow_stride_accum_ = 0.0f;
                        pa = {wa.x, wa.z, true};
                    } else if (dist >= 4.0f) {
                        // Hunter walking/running: alternating left/right oriented boot prints + continuous trail.
                        const float fx = ddx / dist;
                        const float fz = ddz / dist;
                        const float rx = -fz;
                        const float rz = fx;
                        snow_stride_accum_ += dist;
                        if (snow_stride_accum_ >= 44.0f) {
                            snow_stride_accum_ = std::fmod(snow_stride_accum_, 44.0f);
                            snow_boot_left_ = !snow_boot_left_;
                            const float side = snow_boot_left_ ? -14.0f : 14.0f;
                            push_stamp(wa.x + rx * side, wa.z + rz * side, 14.5f, 0.96f, fx, fz, 30.0f, true);
                        } else {
                            push_stamp(wa.x, wa.z, 21.0f, 0.66f, fx, fz, 22.0f, false);
                        }
                        pa = {wa.x, wa.z, true};
                    }
                } else if (dist >= 6.0f) {
                    // Small & large monsters: snow tracks / plowed boss trenches scaled by actor radius.
                    const float mrad = std::clamp(wa.radius * 0.45f, 18.0f, 92.0f);
                    const float mdep = (wa.radius >= 120.0f) ? 1.00f : 0.88f;
                    const float mx = 0.5f * (pa.x + wa.x);
                    const float mz = 0.5f * (pa.z + wa.z);
                    push_stamp(mx, mz, mrad, mdep * 0.92f, 0.0f, 1.0f, mrad, false);
                    push_stamp(wa.x, wa.z, mrad, mdep, 0.0f, 1.0f, mrad, false);
                    pa = {wa.x, wa.z, true};
                }
            }
            sp.counts[0] = n_stamps;

            const int dst = 1 - snow_idx_;
            Context::cmd_transition_image(
                cmd, snow_tex_[static_cast<std::size_t>(dst)].image, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

            static_assert(sizeof(SnowDeformParams) <= 2u * sizeof(LightingComputeParams));
            std::memcpy(&slots[14], &sp, sizeof(sp));
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, snow_deform_pipe_);
            const std::array<VkDescriptorSet, 2> ssets = {desc.set(), snow_sets_[static_cast<std::size_t>(dst)]};
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 2, ssets.data(), 0, nullptr);
            const VkDeviceAddress saddr = params_bda + 14u * sizeof(LightingComputeParams);
            vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(saddr), &saddr);
            vkCmdDispatch(cmd, (kSnowGridSize + 7u) / 8u, (kSnowGridSize + 7u) / 8u, 1u);
            Context::cmd_transition_image(
                cmd, snow_tex_[static_cast<std::size_t>(dst)].image, VK_IMAGE_ASPECT_COLOR_BIT,
                VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

            snow_idx_ = dst;
            snow_valid_ = true;
            snow_last_frame_ = in.frame_index;
        }
        if (snow_valid_) {
            comp_params.lights_pad = snow_tex_[static_cast<std::size_t>(snow_idx_)].bindless_slot;
            comp_params.snow_grid_info[0] = snow_origin_x_;
            comp_params.snow_grid_info[1] = snow_origin_z_;
            comp_params.snow_grid_info[2] = kSnowWorldSize;
            comp_params.snow_grid_info[3] = 1.0f;
        }
    }

}

bool LightingPipeline::dispatch(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                VkImage scene_color, VkImageView scene_color_view, std::uint32_t scene_color_slot,
                                std::uint32_t scene_depth_slot, std::uint32_t scene_w, std::uint32_t scene_h,
                                const LightingFrameInput &in, void *params_cpu_ptr, VkDeviceAddress params_bda,
                                AaPass aa, std::uint32_t hdr_input_slot,
                                VkDeviceAddress lights_bda, std::uint32_t light_count,
                                std::uint32_t shadow_map_slot, const float *shadow_from_view,
                                std::uint32_t rt_shadow_slot, const float *view_mat, float elapsed_sec,
                                VkImageView mat_id_view, std::uint32_t soft_depth_slot, bool has_water_draws,
                                LightingGpuTiming timing, bool has_poison_water, VkFormat scene_color_format) {
    if (!ready() || !params_cpu_ptr || params_bda == 0 || scene_depth_slot == 0 || scene_color_slot == 0) return false;
    if (!ensure_targets(ctx, desc, scene_w, scene_h)) return false;
    ensure_noise3d(cmd, ctx, desc);
    ensure_grade_lut(cmd, ctx, desc);
    ensure_fire_noise(cmd, ctx, desc);
    ensure_fallback_mat(cmd);
    froxel_.ensure_fallback(cmd);
    if (exposure_reset_) froxel_.reset_history();

    VkDescriptorSet scene_set = get_or_bind_scene_set(ctx, scene_color_view);
    VkDescriptorSet mat_set = get_or_bind_mat_set(ctx, mat_id_view);

    const std::uint32_t mask = live_ ? live_->vulkan_effects_mask.load(std::memory_order_relaxed) : LiveSettings::kVkEffectAll;
    const bool want_ao      = (mask & LiveSettings::kVkEffectAo) != 0u;
    const bool want_contact = (mask & LiveSettings::kVkEffectContactShadows) != 0u;
    const bool want_vol     = (mask & LiveSettings::kVkEffectVolumetricFog) != 0u;
    const bool want_bloom   = (mask & LiveSettings::kVkEffectBloom) != 0u;
    // RT probe GI already provides 3D diffuse bounce; skip redundant 4-pass quarter-res SSGI + history
    // whenever probe GI is active so bounce lighting is never applied twice.
    const bool rt_gi_replaces_ssgi = (in.rt_gi_slot != 0u);
    const bool want_ssgi    = ((mask & LiveSettings::kVkEffectSsgi) != 0u) && !rt_gi_replaces_ssgi;
    // On skipped dispatches ssgi_blur_tex_ keeps the previous result in SHADER_READ_ONLY layout.
    if (!want_ssgi) ssgi_valid_ = false;
    const bool want_temporal = (mask & LiveSettings::kVkEffectTemporalFilter) != 0u;
    // With the temporal filter, SSGI runs on every dispatch: its history replaces the every-other-frame hold.
    const bool run_ssgi = want_ssgi && (!ssgi_alternate_ || want_temporal || !ssgi_valid_ ||
                                        (ssgi_parity_ = !ssgi_parity_));
    const bool want_spec    = (mask & LiveSettings::kVkEffectSpecular) != 0u;
    const bool want_aa      = aa != AaPass::None;
    const bool want_vig     = (mask & LiveSettings::kVkEffectVignette) != 0u;
    const bool want_froxel  = (mask & LiveSettings::kVkEffectFroxelFog) != 0u;
    const bool want_water   = (mask & LiveSettings::kVkEffectWaterReflections) != 0u;

    const bool need_gtao_pass  = want_ao || want_contact || want_spec || want_ssgi ||
                                 (mask & LiveSettings::kVkEffectSunShadows) != 0u ||
                                 (mask & LiveSettings::kVkEffectDynamicLights) != 0u ||
                                 (mask & LiveSettings::kVkEffectRayTracing) != 0u;
    const bool need_bloom_src  = want_bloom;
    const bool use_hdr_src     = (hdr_input_slot != 0u);
    (void)want_water;
    (void)has_water_draws;
    (void)soft_depth_slot;
    const std::size_t fmt_idx = (scene_color_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32) ? 1u : 0u;
    if (want_aa && !ensure_lit_tmp(ctx, desc, scene_w, scene_h, scene_color_format)) return false;
    // Temporal filter on AO/contact and SSGI. Only allocate/run on native frames that carry reprojection (guest
    // frames never reproject, so allocating history on guest lighting_ wastes ~31 MB VRAM).
    const bool has_reproj = temporal_reproj_.has_value();
    const bool history_reprojectable = has_reproj && !exposure_reset_;
    const bool run_temporal_ao = has_reproj && want_temporal && need_gtao_pass && (want_ao || want_contact) &&
                                 temporal_resolve_pipe_ != VK_NULL_HANDLE &&
                                 ao_hist_.ensure(ctx, desc, "lighting ao history", std::max(scene_w / 2u, 1u),
                                                 std::max(scene_h / 2u, 1u), VK_FORMAT_R16G16B16A16_SFLOAT);
    const bool run_temporal_ssgi = has_reproj && want_temporal && run_ssgi && temporal_ssgi_pipe_ != VK_NULL_HANDLE &&
                                   ssgi_hist_.ensure(ctx, desc, "lighting ssgi history", std::max(scene_w / 4u, 1u),
                                                     std::max(scene_h / 4u, 1u), VK_FORMAT_R32G32B32A32_SFLOAT);
    // The per-pixel GI rays (rt_shadows.comp, half res) average into gi_hist_, which the composite reads instead.
    const bool run_temporal_gi = has_reproj && want_temporal && in.rt_gi_slot != 0u && in.rt_gi_rays &&
                                 temporal_gi_pipe_ != VK_NULL_HANDLE &&
                                 gi_hist_.ensure(ctx, desc, "lighting rt gi history", std::max(in.rt_gi_w, 1u),
                                                 std::max(in.rt_gi_h, 1u), VK_FORMAT_R32G32B32A32_SFLOAT);
    if (!run_temporal_ao) ao_hist_.valid = false;
    if (!run_temporal_ssgi) ssgi_hist_.valid = false;
    if (!run_temporal_gi) gi_hist_.valid = false;
    const bool ao_hist_usable = run_temporal_ao && ao_hist_.valid && history_reprojectable;
    const bool ssgi_hist_usable = run_temporal_ssgi && ssgi_hist_.valid && history_reprojectable;
    const bool gi_hist_usable = run_temporal_gi && gi_hist_.valid && history_reprojectable;
    if (aa == AaPass::Smaa && !ensure_smaa_targets(cmd, ctx, desc, scene_w, scene_h)) return false;
    const std::uint32_t src_color_slot = use_hdr_src ? hdr_input_slot : scene_color_slot;

    // Update analytic interactive water ripple ring buffer from area-space wake actors (0 VRAM, continuous on native frames).
    if (in.fog_camera.ground_area != ripple_area_) {
        ripple_area_ = in.fog_camera.ground_area;
        for (auto &r : ripples_) r.birth_sec = -100.0f;
        for (auto &pa : prev_ripple_actors_) pa.valid = false;
    }
    if (in.fog_camera.wake_actor_count > 0u) {
        const std::uint32_t n_act = std::min<std::uint32_t>(in.fog_camera.wake_actor_count,
                                                            static_cast<std::uint32_t>(SceneCamera::kMaxWakeActors));
        for (std::uint32_t i = 0u; i < n_act; ++i) {
            const auto &wa = in.fog_camera.wake_actors[i];
            auto &pa = prev_ripple_actors_[i];
            if (!pa.valid) {
                pa = {wa.x, wa.z, true};
            } else {
                const float dx = wa.x - pa.x;
                const float dz = wa.z - pa.z;
                if (dx * dx + dz * dz >= 26.0f * 26.0f) {
                    ripples_[ripple_cursor_] = RippleRing{wa.x, wa.z, elapsed_sec, wa.radius};
                    ripple_cursor_ = (ripple_cursor_ + 1u) % kMaxRipples;
                    pa = {wa.x, wa.z, true};
                }
            }
        }
    }

    LightingComputeParams base{};
    fill_biome_params(base, in);
    if (!want_ao)      base.shadow_tint[3] = 0.0f;
    if (!want_contact) base.spec_contact[2] = 0.0f;
    if (!want_bloom)   base.bloom_rim[1] = 0.0f;
    if (!want_ssgi)    base.world_up_view[3] = 0.0f;
    if (!want_spec) {
        base.ground_bounce[3] = 0.0f;
        base.bloom_rim[2] = 0.0f;
        base.bloom_rim[3] = 0.0f;
        base.spec_contact[0] = 0.0f;
        base.spec_contact[3] = 0.0f;
    }
    static const bool s_debug_mat = [] {
        const char *v = std::getenv("MHF_VK_DEBUG_MAT");
        return v != nullptr && v[0] == '1';
    }();
    // The RT pass's debug views (MHF_VK_DEBUG_RTALBEDO, MHF_VK_DEBUG_RTGI) replace its output; show it.
    static const bool s_debug_rt_albedo = [] {
        const char *a = std::getenv("MHF_VK_DEBUG_RTALBEDO");
        const int gi_view = RayTracedShadows::gi_debug_view();
        return (a != nullptr && a[0] == '1') || (gi_view >= 1 && gi_view <= 3);
    }();
    // The RT shadow and GI images always share the trace dimensions, even with GI disabled.
    const bool run_temporal_shadow = has_reproj && want_temporal && in.temporal_shadows && rt_shadow_slot != 0u &&
                                     !s_debug_rt_albedo && temporal_shadow_pipe_ != VK_NULL_HANDLE &&
                                     shadow_hist_.ensure(ctx, desc, "lighting rt shadow history",
                                                         std::max(in.rt_gi_w, 1u), std::max(in.rt_gi_h, 1u),
                                                         VK_FORMAT_R16G16B16A16_SFLOAT);
    if (!run_temporal_shadow) shadow_hist_.valid = false;
    static const bool s_debug_temporal = [] {
        const char *v = std::getenv("MHF_VK_DEBUG_TEMPORAL");
        return v != nullptr && v[0] == '1';
    }();
    static const std::uint32_t s_debug_lighting = []() -> std::uint32_t {
        const char *v = std::getenv("MHF_VK_DEBUG_LIGHTING");
        if (!v || !v[0]) return 0u;
        const std::string_view s{v};
        if (s == "1" || s == "scene") return 1u;
        if (s == "2" || s == "ao") return 2u;
        if (s == "3" || s == "contact") return 3u;
        if (s == "4" || s == "sun") return 4u;
        if (s == "5" || s == "probe") return 5u;
        if (s == "6" || s == "ssgi") return 6u;
        if (s == "7" || s == "linear") return 7u;
        if (s == "8" || s == "basecolor" || s == "albedo") return 8u;
        if (s == "9" || s == "normal") return 9u;
        if (s == "10" || s == "fallback") return 10u;
        if (s == "11" || s == "local") return 11u;
        if (s == "12" || s == "emission") return 12u;
        if (s == "13" || s == "refl") return 13u;
        return 0u;
    }();
    base.ext_slots[3] = (active_is_cave_ ? 1u : 0u) | (want_vig ? 2u : 0u) |
                        (want_froxel ? 8u : 0u) | (in.has_psp_fog ? 16u : 0u) |
                        (s_debug_mat ? 64u : 0u) | (want_water ? 128u : 0u) |
                        (s_debug_temporal ? 512u : 0u) | (s_debug_rt_albedo ? 4096u : 0u) |
                        ((mask & LiveSettings::kVkEffectSoftShadows) != 0u ? 1024u : 0u) |
                        (has_poison_water ? 8192u : 0u) | (s_debug_lighting << 16u) |
                        (fmt_idx != 0u ? 0x100000u : 0u);
    base.vz_and_size[2] = static_cast<float>(scene_w);
    base.vz_and_size[3] = static_cast<float>(scene_h);
    base.tex_slots[0] = src_color_slot;
    base.tex_slots[1] = scene_depth_slot;
    base.tex_slots[2] = need_gtao_pass ? gtao_blur_tex_.bindless_slot : 0u;
    base.tex_slots[3] = moonlit_ ? 1u : 0u; // 1 = the moonlit grade (was the 2D fog's volume)
    float grade_fog_surge = 0.0f; // Swamp's white fog rolling in (0..1), for the grade overlay
    base.aux_slots[0] = want_bloom ? bloom_blur_tex_.bindless_slot : 0u;
    base.aux_slots[1] = BindlessDescriptors::sampler_index(true, false, true, true, 1);
    base.ext_slots[0] = want_ssgi ? ssgi_blur_tex_.bindless_slot : 0u;
    base.ext_slots[1] = need_gtao_pass ? gtao_tex_.bindless_slot : 0u;
    base.phase1_slots[0] = 0u;
    base.phase1_slots[1] = exposure_tex_.bindless_slot;
    base.phase1_slots[2] = (use_hdr_src ? 1u : 0u) | ((exposure_reset_ || !exposure_initialized_) ? 2u : 0u);
    base.phase1_slots[3] = 0u;
    base.lights_bda = lights_bda;
    base.light_count = std::min<std::uint32_t>(light_count, static_cast<std::uint32_t>(LightingFrameInput::kMaxViewLights));
    base.lights_pad = 0u;
    if (shadow_map_slot != 0u && shadow_from_view != nullptr && !active_is_cave_) {
        std::memcpy(base.shadow_from_view, shadow_from_view, sizeof(base.shadow_from_view));
        base.shadow_info[0] = shadow_map_slot;
        // Low byte: nearest sampler. Above it: the far cascade's slot (0 = none).
        base.shadow_info[1] = BindlessDescriptors::sampler_index(false, false, true, true, 1) | (far_shadow_slot_ << 8u);
    } else {
        base.shadow_info[0] = 0u;
        base.shadow_info[1] = 0u;
    }
    base.shadow_info[2] = rt_shadow_slot;
    base.shadow_info[3] = noise3d_tex_.bindless_slot;
    const float *fog_view = in.fog_camera.valid ? in.fog_camera.world_to_eye.data() : view_mat;
    if (fog_view != nullptr) {
        // Rigid column-major inverse: [R | t; 0 1] -> [R^T | -R^T t; 0 1]
        base.inv_view[0] = fog_view[0]; base.inv_view[1] = fog_view[4]; base.inv_view[2]  = fog_view[8];  base.inv_view[3]  = 0.0f;
        base.inv_view[4] = fog_view[1]; base.inv_view[5] = fog_view[5]; base.inv_view[6]  = fog_view[9];  base.inv_view[7]  = 0.0f;
        base.inv_view[8] = fog_view[2]; base.inv_view[9] = fog_view[6]; base.inv_view[10] = fog_view[10]; base.inv_view[11] = 0.0f;
        const float tx = fog_view[12], ty = fog_view[13], tz = fog_view[14];
        base.inv_view[12] = -(fog_view[0] * tx + fog_view[1] * ty + fog_view[2] * tz);
        base.inv_view[13] = -(fog_view[4] * tx + fog_view[5] * ty + fog_view[6] * tz);
        base.inv_view[14] = -(fog_view[8] * tx + fog_view[9] * ty + fog_view[10] * tz);
        base.inv_view[15] = 1.0f;
        base.env_time[0] = elapsed_sec;
        base.env_time[1] = base.inv_view[13]; // camera world Y (cm)
        // Per-biome + live PSP fog intensity modulation:
        // Clear areas (e.g. Base Camp, Pokke, dry Desert) stay clean (vstr < 0.12 -> no ground mist);
        // Misty Swamp/Forest numbers get thin static ground mist across the whole basin;
        // when the area's live PSP fog surges (closer kFogEnd / whiter kFogColor), it smoothly intensifies!
        const float live_fog = in.has_psp_fog ? in.psp_fog_intensity : 0.0f;
        const float psp_luma = in.has_psp_fog
            ? (in.psp_fog_rgb[0] * 0.2126f + in.psp_fog_rgb[1] * 0.7152f + in.psp_fog_rgb[2] * 0.0722f)
            : 0.35f;
        // Detect white/bright fog surges (e.g. Swamp Area 6/8 mist rolling in).
        const float white_surge = std::clamp((psp_luma - 0.24f) * 1.85f, 0.0f, 1.0f);
        float vstr = 0.0f;
        if (active_biome_ == BiomeKind::Swamp) {
            // Swamp: thin wispy ground mist in marsh areas (~0.38), surging denser/whiter/taller (~1.30) during fog events!
            vstr = (live_fog > 0.08f)
                ? std::clamp(0.32f + live_fog * 0.72f + white_surge * 0.45f, 0.0f, 1.40f)
                : 0.0f;
        } else if (active_biome_ == BiomeKind::DesertSandstorm) {
            vstr = std::clamp(0.40f + live_fog * 0.75f, 0.0f, 1.25f);
        } else if (active_biome_ == BiomeKind::GreatForest || active_biome_ == BiomeKind::Jungle) {
            vstr = (live_fog > 0.14f)
                ? std::clamp(live_fog * 0.75f + white_surge * live_fog * 0.25f, 0.0f, 1.10f)
                : 0.0f;
        } else if (active_biome_ == BiomeKind::SnowyPeak || active_biome_ == BiomeKind::IceCave) {
            vstr = (live_fog > 0.18f)
                ? std::clamp(live_fog * 0.65f + white_surge * live_fog * 0.25f, 0.0f, 1.00f)
                : 0.0f;
        } else if (active_biome_ == BiomeKind::DarkCave) {
            vstr = (live_fog > 0.20f) ? std::clamp(live_fog * 0.48f, 0.0f, 0.65f) : 0.0f;
        } else {
            vstr = (live_fog > 0.38f) ? std::clamp((live_fog - 0.38f) * 0.65f, 0.0f, 0.55f) : 0.0f;
        }
        if (active_biome_ == BiomeKind::Swamp) {
            const float weather = std::max(white_surge * live_fog, in.translucent_fog_signal);
            const float response = std::clamp((weather - 0.15f) / 0.55f, 0.0f, 1.0f);
            vstr = std::max(vstr, 1.10f * response);
            grade_fog_surge = response;
        }
        const float weather = in.fog_camera.ground_mist_weather;
        if (weather >= 0.0f) {
            base.phase1_slots[3] = 1u + static_cast<std::uint32_t>(std::round(weather * 1024.0f));
        }
        base.env_time[2] = vstr;
        base.env_time[3] = 1.0f;
    } else {
        base.env_time[0] = elapsed_sec;
        base.env_time[3] = 0.0f;
    }

    // Per-zone GroundMistProfile (populated from host shadow_zone_mist_profiles table; game-agnostic).
    GroundMistProfile active_mist{};
    if (active_zone_ >= 0 && static_cast<std::size_t>(active_zone_) < zones_.size()) {
        active_mist = zones_[active_zone_].mist;
    } else if (active_biome_ == BiomeKind::Swamp && base.env_time[2] > 0.14f) {
        active_mist.enabled = true;
        active_mist.ground_mist_only = true;
    }
    base.mist_shape[0] = active_mist.base_height_cm;
    base.mist_shape[1] = active_mist.surge_height_cm;
    // Swamp nights are dry and foggy: the resting mist stands about halfway to its surge height (~40 -> ~90 cm);
    // the surge itself still rises to the same top.
    if (active_biome_ == BiomeKind::Swamp && is_night(in) && in.fog_camera.stage_effect_mode == 1u) {
        base.mist_shape[0] += (active_mist.surge_height_cm - active_mist.base_height_cm) * 0.5f;
    }
    base.mist_shape[2] = active_mist.base_density;
    base.mist_shape[3] = active_mist.surge_density;
    base.mist_tint[0]  = active_mist.tint[0];
    base.mist_tint[1]  = active_mist.tint[1];
    base.mist_tint[2]  = active_mist.tint[2];
    base.mist_tint[3]  = active_mist.enabled ? 1.0f : 0.0f;

    // Volumetric fog on: the fog sim runs (ground mist fluid) and the composite draws the base air. High quality
    // (kVkEffectFroxelFog) adds the 3D froxel volume (banks, shafts, light glow) out to 60 m; Low draws the air
    // as the analytic height fog over the whole view.
    const bool run_fog_sim   = want_vol && froxel_.ready() && (fog_view != nullptr);
    const bool use_3d_froxel = run_fog_sim && want_froxel;
    if (run_fog_sim) base.ext_slots[3] |= 2048u;
    if (use_3d_froxel) base.ext_slots[3] |= 32u;

    auto *slots = reinterpret_cast<LightingComputeParams *>(params_cpu_ptr);
    slots[kPassGtao]        = base; slots[kPassGtao].aux_slots[2]        = gtao_tex_.width;       slots[kPassGtao].aux_slots[3]        = gtao_tex_.height;
    // The GTAO and SSGI noise offsets. With the temporal filter they move on every dispatch by the golden-ratio
    // IGN step (Jimenez 2014), so each native frame adds new samples. Without it GTAO follows the 30 Hz game
    // frame and SSGI stays still, as before.
    const float temporal_seed = want_temporal ? static_cast<float>(native_frame_counter_++ & 63u) * 5.588238f : 0.0f;
    slots[kPassGtao].sun_screen[3] = want_temporal ? temporal_seed : static_cast<float>(in.frame_index & 63u) * 7.31f;
    slots[kPassBloom]       = base; slots[kPassBloom].aux_slots[2]       = bloom_tex_.width;      slots[kPassBloom].aux_slots[3]       = bloom_tex_.height;
    slots[kPassSsgi]        = base; slots[kPassSsgi].aux_slots[2]        = ssgi_tex_.width;       slots[kPassSsgi].aux_slots[3]        = ssgi_tex_.height;
    slots[kPassSsgi].tex_slots[0] = ssgi_source_tex_.bindless_slot; // the taps read the quarter-res copy
    slots[kPassSsgi].sun_screen[3] = temporal_seed;
    slots[kPassSsgiSource]  = base; slots[kPassSsgiSource].aux_slots[2]  = ssgi_source_tex_.width; slots[kPassSsgiSource].aux_slots[3] = ssgi_source_tex_.height;
    slots[kPassGtaoDenoise] = base; slots[kPassGtaoDenoise].ext_slots[0] = 0u;
    slots[kPassGtaoDenoise].aux_slots[2] = gtao_blur_tex_.width; slots[kPassGtaoDenoise].aux_slots[3] = gtao_blur_tex_.height;
    slots[kPassBloomBlur]   = base; slots[kPassBloomBlur].aux_slots[0]   = bloom_tex_.bindless_slot;   slots[kPassBloomBlur].aux_slots[2]   = bloom_blur_tex_.width; slots[kPassBloomBlur].aux_slots[3] = bloom_blur_tex_.height;
    slots[kPassSsgiBlur]    = base; slots[kPassSsgiBlur].aux_slots[0]    = ssgi_tex_.bindless_slot;    slots[kPassSsgiBlur].aux_slots[2]    = ssgi_blur_tex_.width;  slots[kPassSsgiBlur].aux_slots[3]  = ssgi_blur_tex_.height;
    slots[kPassComposite]   = base; slots[kPassComposite].ext_slots[1]   = 0u; slots[kPassComposite].aux_slots[2] = scene_w; slots[kPassComposite].aux_slots[3] = scene_h;
    // Mist needs the raw trace's alpha (sun visibility). The temporal shadow
    // resolve below replaces shadow_info.z with history whose alpha is eye depth.
    slots[kPassComposite].rt_gi[3] = rt_shadow_slot;
    slots[kPassComposite].rt_gi[0] = in.rt_gi_slot;
    slots[kPassComposite].phase1_slots[0] = in.rt_refl_slot;
    slots[kPassComposite].rt_gi[2] = RayTracedShadows::gi_debug_view() >= 4 ? 1u : 0u; // 4: resolved GI, 5: full coverage
    // A resolve's own slot: raw input and size, shadow_from_view the reprojection, shadow_info the previous history.
    const auto fill_resolve_slot = [&](std::size_t idx, const TemporalHistory &h, bool usable, std::uint32_t raw_slot,
                                       std::uint32_t raw_w, std::uint32_t raw_h) {
        LightingComputeParams &t = slots[idx];
        t = base;
        t.aux_slots[2] = raw_w;
        t.aux_slots[3] = raw_h;
        t.ext_slots[1] = raw_slot;
        if (usable) {
            std::memcpy(t.shadow_from_view, temporal_reproj_->rows, sizeof(temporal_reproj_->rows));
            t.shadow_from_view[12] = temporal_reproj_->prev_p00;
            t.shadow_from_view[13] = temporal_reproj_->prev_p11;
        }
        t.shadow_info[0] = h.in().bindless_slot;
        t.shadow_info[1] = usable ? 1u : 0u;
        t.shadow_info[2] = usable ? temporal_reproj_->obj_motion_slot : 0u;
    };
    const auto fill_resolve = [&](std::size_t idx, const TemporalHistory &h, bool usable, const Image &raw) {
        fill_resolve_slot(idx, h, usable, raw.bindless_slot, raw.width, raw.height);
    };
    if (run_temporal_ao) {
        fill_resolve(kPassTemporalAo, ao_hist_, ao_hist_usable, gtao_tex_);
        slots[kPassGtaoDenoise].ext_slots[0] = ao_hist_.out().bindless_slot;
        if (s_debug_temporal) slots[kPassComposite].mist_motion[2] = static_cast<float>(ao_hist_.out().bindless_slot);
    }
    if (run_temporal_ssgi) {
        fill_resolve(kPassTemporalSsgi, ssgi_hist_, ssgi_hist_usable, ssgi_tex_);
        slots[kPassSsgiBlur].aux_slots[0] = ssgi_hist_.out().bindless_slot; // the blur reads the accumulated bounce
    }
    if (run_temporal_shadow) {
        fill_resolve_slot(kPassTemporalShadow, shadow_hist_, shadow_hist_.valid && history_reprojectable,
                          rt_shadow_slot, in.rt_gi_w, in.rt_gi_h);
        slots[kPassComposite].shadow_info[2] = shadow_hist_.out().bindless_slot;
    }
    if (run_temporal_gi) {
        fill_resolve_slot(kPassTemporalGi, gi_hist_, gi_hist_usable, in.rt_gi_slot, in.rt_gi_w, in.rt_gi_h);
        // Raw GTAO already holds half-resolution view normals in GB at the GI sample positions.
        slots[kPassTemporalGi].aux_slots[0] = base.ext_slots[1];
        slots[kPassComposite].rt_gi[0] = gi_hist_.out().bindless_slot;
        slots[kPassComposite].rt_gi[1] = 1u; // rgb = the accumulated factor itself
        // The checkerboard rt_shadows.comp traced this frame (its out_slots.w parity).
        const std::uint64_t seq = in.render_seq != 0u ? in.render_seq : in.frame_index;
        slots[kPassTemporalGi].shadow_info[3] = RayTracedShadows::gi_debug_view() == 5
                                                   ? 2u : static_cast<std::uint32_t>(seq & 1u);
    }
    if (aa == AaPass::Fxaa) {
        slots[kPassAa] = base; slots[kPassAa].aux_slots[0] = lit_tmp_tex_.bindless_slot; slots[kPassAa].aux_slots[2] = scene_w; slots[kPassAa].aux_slots[3] = scene_h;
    }
    slots[kPassExposure]    = base; slots[kPassExposure].aux_slots[2]    = 1u;                slots[kPassExposure].aux_slots[3]    = 1u;

    // Batch image layout transitions into one vkCmdPipelineBarrier2 per stage boundary.
    std::array<VkImageMemoryBarrier2, 16> barriers{};
    std::uint32_t barrier_count = 0;
    auto push_barrier = [&](VkImage img, VkImageLayout old_l, VkImageLayout new_l,
                            VkAccessFlags2 src_access, VkAccessFlags2 dst_access) {
        VkImageMemoryBarrier2 &b = barriers[barrier_count++];
        b = {};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b.srcAccessMask = src_access;
        b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b.dstAccessMask = dst_access;
        b.oldLayout = old_l;
        b.newLayout = new_l;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = img;
        b.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    };
    auto queue_to_general = [&](VkImage img) {
        push_barrier(img, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     0, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    };
    auto queue_to_read = [&](VkImage img) {
        push_barrier(img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    auto flush_barriers = [&]() {
        if (barrier_count == 0) return;
        VkDependencyInfo dep{};
        dep.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO;
        dep.imageMemoryBarrierCount = barrier_count;
        dep.pImageMemoryBarriers = barriers.data();
        vkCmdPipelineBarrier2(cmd, &dep);
        barrier_count = 0;
    };

    if (need_gtao_pass) {
        queue_to_general(gtao_tex_.image);
        queue_to_general(gtao_blur_tex_.image);
    }
    if (run_temporal_ao) queue_to_general(ao_hist_.out().image);
    if (run_temporal_ssgi) queue_to_general(ssgi_hist_.out().image);
    if (run_temporal_shadow) queue_to_general(shadow_hist_.out().image);
    if (run_temporal_gi) queue_to_general(gi_hist_.out().image);
    if (need_bloom_src) queue_to_general(bloom_tex_.image);
    if (want_bloom)     queue_to_general(bloom_blur_tex_.image);
    if (run_ssgi) {
        queue_to_general(ssgi_tex_.image);
        queue_to_general(ssgi_blur_tex_.image);
        queue_to_general(ssgi_source_tex_.image);
    }
    if (want_aa) queue_to_general(lit_tmp_tex_.image);
    // Step adaptive eye exposure once per 30 Hz game frame (the same adaptation speed at any native frame rate).
    const bool run_exposure = !exposure_initialized_ || exposure_reset_ || (in.frame_index != exposure_last_frame_);
    if (run_exposure) {
        push_barrier(exposure_tex_.image,
                     exposure_initialized_ ? VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_UNDEFINED,
                     VK_IMAGE_LAYOUT_GENERAL,
                     exposure_initialized_ ? VK_ACCESS_2_SHADER_SAMPLED_READ_BIT : 0,
                     VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    }
    flush_barriers();

    // True 3D Froxel Volumetric Fog (160x90x64 RGBA16F): world-locked vapor + directional self-shadowing +
    // temporal reprojection + Frostbite analytical integration.
    const VkDescriptorSet bindless_set = desc.set();
    bool froxel_dispatched = false;
    if (run_fog_sim) {
        auto srgb_to_lin = [](float v) { return std::pow(std::clamp(v, 0.0f, 1.0f), 2.2f); };
        const float fog_lin[4] = {
            srgb_to_lin(base.fog_color[0]), srgb_to_lin(base.fog_color[1]), srgb_to_lin(base.fog_color[2]),
            base.fog_color[3]
        };
        const float scat_lin[4] = {
            srgb_to_lin(base.scatter_color[0]), srgb_to_lin(base.scatter_color[1]), srgb_to_lin(base.scatter_color[2]),
            base.scatter_color[3]
        };
        constexpr std::size_t kSlotFroxelInject = 11u;
        constexpr std::size_t kSlotFroxelInteg  = 12u;
        constexpr std::size_t kSlotFroxelFluid  = 13u;
        float ground_info[4]{};
        float hf_info[4]{};
        std::array<FogActor, FroxelFog::kMaxActors> wake_buf{};
        std::uint32_t wake_count = 0u;
        if (in.fog_camera.wake_actor_count > 0u) {
            const std::uint32_t n = std::min<std::uint32_t>(in.fog_camera.wake_actor_count,
                                                            static_cast<std::uint32_t>(FroxelFog::kMaxActors));
            for (std::uint32_t i = 0u; i < n; ++i) {
                const auto &wa = in.fog_camera.wake_actors[i];
                wake_buf[wake_count++] = FogActor{wa.x, wa.foot_y, wa.z, wa.radius};
            }
        } else if (in.fog_camera.has_hunter_feet) {
            const auto &feet = in.fog_camera.hunter_feet;
            wake_buf[wake_count++] = FogActor{feet[0], feet[1], feet[2], 68.0f};
        }
        const bool use_host_actors = (wake_count > 0u);
        const bool active_3d_froxel = use_3d_froxel && (base.env_time[2] > 0.0001f || base.light_count > 0u);
        // Step the 160x90x80 3D froxel volume on every other native frame and sample it on every one:
        // froxel_inject.comp already temporally reprojects across 7 frames -> 2x lower 3D compute cost, zero visual loss!
        const bool step_froxel = !froxel_has_valid_ || (active_3d_froxel && !froxel_volume_valid_) ||
                                 ((froxel_subframe_idx_ & 1u) == 0u);
        ++froxel_subframe_idx_;
        if (step_froxel) {
            // Compute rigid inverse of GE view_mat so froxel_inject samples RT GI probes in exact probe world space.
            float gi_inv_view[16]{};
            const float *gi_inv_ptr = nullptr;
            if (in.rt_gi_params_bda != 0u && view_mat != nullptr) {
                if (view_mat == fog_view) {
                    gi_inv_ptr = base.inv_view;
                } else {
                    gi_inv_view[0] = view_mat[0]; gi_inv_view[1] = view_mat[4]; gi_inv_view[2]  = view_mat[8];  gi_inv_view[3]  = 0.0f;
                    gi_inv_view[4] = view_mat[1]; gi_inv_view[5] = view_mat[5]; gi_inv_view[6]  = view_mat[9];  gi_inv_view[7]  = 0.0f;
                    gi_inv_view[8] = view_mat[2]; gi_inv_view[9] = view_mat[6]; gi_inv_view[10] = view_mat[10]; gi_inv_view[11] = 0.0f;
                    const float tx = view_mat[12], ty = view_mat[13], tz = view_mat[14];
                    gi_inv_view[12] = -(view_mat[0] * tx + view_mat[1] * ty + view_mat[2] * tz);
                    gi_inv_view[13] = -(view_mat[4] * tx + view_mat[5] * ty + view_mat[6] * tz);
                    gi_inv_view[14] = -(view_mat[8] * tx + view_mat[9] * ty + view_mat[10] * tz);
                    gi_inv_view[15] = 1.0f;
                    gi_inv_ptr = gi_inv_view;
                }
            }
            // The fluid's breeze gusts with the fog layers and the weather particles.
            const float breeze_gust = 1.0f + kFogGustAmp * wind_gust(elapsed_sec);
            timing.mark(cmd, LightingGpuTiming::Froxel, false);
            froxel_dispatched = froxel_.dispatch(
                cmd, ctx, bindless_set, fog_view, base.inv_view, in.proj, base.sun_dir_view,
                fog_lin, scat_lin, elapsed_sec, base.env_time[2], in.frame_index,
                active_mist.enabled && active_mist.ground_mist_only,
                in.fog_camera.valid ? in.fog_camera.ground_area : 0u,
                active_mist.wind_x * breeze_gust, active_mist.wind_z * breeze_gust,
                in.fog_camera.heightfield.valid ? &in.fog_camera.heightfield : nullptr,
                noise3d_tex_.bindless_slot, base.aux_slots[1], base.shadow_info[0], base.shadow_info[1],
                (base.shadow_info[0] != 0u ? shadow_from_view : nullptr), rt_shadow_slot,
                lights_bda, base.light_count,
                use_host_actors ? wake_buf.data() : in.fog_actors,
                use_host_actors ? wake_count : in.fog_actor_count,
                &slots[kSlotFroxelInject], params_bda + kSlotFroxelInject * sizeof(LightingComputeParams),
                &slots[kSlotFroxelInteg],  params_bda + kSlotFroxelInteg  * sizeof(LightingComputeParams),
                &slots[kSlotFroxelFluid],  params_bda + kSlotFroxelFluid  * sizeof(LightingComputeParams),
                ground_info, hf_info, active_3d_froxel, active_mist.enabled,
                in.rt_gi_params_bda, gi_inv_ptr);
            timing.mark(cmd, LightingGpuTiming::Froxel, true);
            if (froxel_dispatched) {
                froxel_has_valid_ = true;
                froxel_volume_valid_ = active_3d_froxel;
                std::memcpy(froxel_last_ground_info_, ground_info, sizeof(ground_info));
                std::memcpy(froxel_last_hf_info_, hf_info, sizeof(hf_info));
            }
        } else {
            froxel_dispatched = true;
            std::memcpy(ground_info, froxel_last_ground_info_, sizeof(ground_info));
            std::memcpy(hf_info, froxel_last_hf_info_, sizeof(hf_info));
        }
        if (froxel_dispatched) {
            std::memcpy(slots[kPassComposite].ground_fog_info, ground_info, sizeof(ground_info));
            if (!active_3d_froxel) slots[kPassComposite].ext_slots[3] &= ~32u;
            std::memcpy(slots[kPassComposite].ground_hf_info, hf_info, sizeof(hf_info));
            slots[kPassComposite].mist_motion[0] = std::clamp(elapsed_sec - froxel_.fluid_step_sec(), 0.0f, 0.1f);
        }
    }

    // Ground mist runs at half res in its own pass when the composite would draw it (the shader's own test).
    // Determine it here so mist_pipe_ can overlap with Stage 2 denoise/blur instead of serializing before composite.
    const LightingComputeParams &cp_mist = slots[kPassComposite];
    const bool run_mist = (cp_mist.ext_slots[3] & 2048u) != 0u && cp_mist.env_time[3] > 0.5f &&
                          cp_mist.ground_fog_info[3] > 1.0f && cp_mist.mist_tint[3] > 0.5f &&
                          ensure_mist_target(ctx, desc, std::max(scene_w / 2u, 1u), std::max(scene_h / 2u, 1u));
    slots[kPassComposite].mist_motion[1] = run_mist ? static_cast<float>(mist_tex_.bindless_slot) : 0.0f;

    // Bind global bindless Set 0 once; individual passes only rebind Set 1.
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &bindless_set, 0, nullptr);

    // Stage 1 (Wave 1): All independent half/quarter-res gathers + RT temporal resolves + 1-WG exposure overlap.
    auto run_pass = [&](VkPipeline pipe, VkDescriptorSet out_set, std::uint32_t w, std::uint32_t h, std::size_t idx) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 1, 1, &out_set, 0, nullptr);
        const VkDeviceAddress addr = params_bda + idx * sizeof(LightingComputeParams);
        vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(addr), &addr);
        vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, 1u);
    };
    const auto run_resolve = [&](VkPipeline pipe, TemporalHistory &h, std::size_t idx) {
        run_pass(pipe, h.out_set(), h.out().width, h.out().height, idx);
        queue_to_read(h.out().image);
    };
    const auto run_timed_gather = [&](LightingGpuTiming::Pass pass, VkPipeline pipe, VkDescriptorSet set,
                                      std::uint32_t w, std::uint32_t h, std::size_t idx) {
        timing.mark(cmd, pass, false);
        run_pass(pipe, set, w, h, idx);
        timing.mark(cmd, pass, true);
    };

    const bool run_gather = need_gtao_pass || need_bloom_src || run_ssgi;
    if (run_gather) timing.mark(cmd, LightingGpuTiming::Gather, false);
    if (need_gtao_pass)
        run_timed_gather(LightingGpuTiming::Gtao, gtao_pipe_, gtao_set_, gtao_tex_.width, gtao_tex_.height, kPassGtao);
    if (need_bloom_src && run_ssgi && bloom_ssgi_pipe_ != VK_NULL_HANDLE) {
        // Fused quarter-res HDR downsample: single full-res HDR read writes both bloom_tex_ and ssgi_source_tex_.
        timing.mark(cmd, LightingGpuTiming::BloomExtract, false);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, bloom_ssgi_pipe_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dual_pipe_layout_, 1, 1, &bloom_ssgi_set_, 0, nullptr);
        const VkDeviceAddress addr = params_bda + kPassBloom * sizeof(LightingComputeParams);
        vkCmdPushConstants(cmd, dual_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(addr), &addr);
        vkCmdDispatch(cmd, (bloom_tex_.width + 7u) / 8u, (bloom_tex_.height + 7u) / 8u, 1u);
        timing.mark(cmd, LightingGpuTiming::BloomExtract, true);
    } else {
        if (run_ssgi)
            run_pass(ssgi_source_pipe_, ssgi_source_set_, ssgi_source_tex_.width, ssgi_source_tex_.height, kPassSsgiSource);
        if (need_bloom_src)
            run_timed_gather(LightingGpuTiming::BloomExtract, bloom_pipe_, bloom_set_, bloom_tex_.width, bloom_tex_.height, kPassBloom);
    }
    if (run_exposure) {
        timing.mark(cmd, LightingGpuTiming::Exposure, false);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, exposure_pipe_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 1, 1, &exposure_set_, 0, nullptr);
        const VkDeviceAddress addr = params_bda + kPassExposure * sizeof(LightingComputeParams);
        vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(addr), &addr);
        vkCmdDispatch(cmd, 1u, 1u, 1u);
        timing.mark(cmd, LightingGpuTiming::Exposure, true);
        exposure_initialized_ = true;
        exposure_reset_ = false;
        exposure_last_frame_ = in.frame_index;
    }
    // Barrier 1: transition Wave 1 outputs AND deferred RT trace outputs -> SHADER_READ_ONLY (plus mist -> GENERAL).
    // Because rt_shadows.trace() defers its post-barrier here, its BVH traversal overlaps Wave 1 on GPU CUs!
    if (run_ssgi)       queue_to_read(ssgi_source_tex_.image);
    if (need_gtao_pass) queue_to_read(gtao_tex_.image);
    if (need_bloom_src) queue_to_read(bloom_tex_.image);
    if (run_exposure)   queue_to_read(exposure_tex_.image);
    if (in.rt_shadow_defer_img != VK_NULL_HANDLE) queue_to_read(in.rt_shadow_defer_img);
    if (in.rt_gi_defer_img != VK_NULL_HANDLE)     queue_to_read(in.rt_gi_defer_img);
    if (in.rt_refl_defer_img != VK_NULL_HANDLE)   queue_to_read(in.rt_refl_defer_img);
    if (run_mist)       queue_to_general(mist_tex_.image);
    flush_barriers();

    // Stage 2 (Wave 2): SSGI bounce + AO/RT shadow/RT GI temporal resolves + Bloom blur + Ground Mist overlap on GPU CUs.
    const bool run_denoise = need_gtao_pass || want_bloom || run_ssgi || run_temporal_shadow || run_temporal_gi;
    if (run_denoise) ctx.checkpoint(cmd, Context::Pass::Denoise);
    if (run_denoise) timing.mark(cmd, LightingGpuTiming::Denoise, false);
    if (run_temporal_shadow) {
        run_resolve(temporal_shadow_pipe_, shadow_hist_, kPassTemporalShadow);
        shadow_hist_.advance();
    }
    if (run_temporal_gi) {
        run_resolve(temporal_gi_pipe_, gi_hist_, kPassTemporalGi);
        gi_hist_.advance();
    }
    if (run_ssgi) {
        run_timed_gather(LightingGpuTiming::Ssgi, ssgi_pipe_, ssgi_set_, ssgi_tex_.width, ssgi_tex_.height, kPassSsgi);
        queue_to_read(ssgi_tex_.image);
    }
    if (run_gather) timing.mark(cmd, LightingGpuTiming::Gather, true);
    if (run_temporal_ao) {
        run_resolve(temporal_resolve_pipe_, ao_hist_, kPassTemporalAo);
        ao_hist_.advance();
    } else if (need_gtao_pass) {
        run_pass(gtao_denoise_pipe_, gtao_blur_set_, gtao_blur_tex_.width, gtao_blur_tex_.height, kPassGtaoDenoise);
        queue_to_read(gtao_blur_tex_.image);
    }
    if (want_bloom) {
        run_pass(glow_blur_pipe_, bloom_blur_set_, bloom_blur_tex_.width, bloom_blur_tex_.height, kPassBloomBlur);
        queue_to_read(bloom_blur_tex_.image);
    }
    if (run_mist) {
        ctx.checkpoint(cmd, Context::Pass::Mist);
        const VkDescriptorSet froxel_set = froxel_dispatched ? froxel_.sample_set() : froxel_.fallback_sample_set();
        const std::array<VkDescriptorSet, 4> mist_sets = {bindless_set, mist_set_, froxel_set, mat_set};
        const VkDeviceAddress mist_addr = params_bda + kPassComposite * sizeof(LightingComputeParams);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, mist_pipe_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipe_layout_, 0, 4, mist_sets.data(), 0, nullptr);
        vkCmdPushConstants(cmd, comp_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(mist_addr), &mist_addr);
        vkCmdDispatch(cmd, (mist_tex_.width + 7u) / 8u, (mist_tex_.height + 7u) / 8u, 1u);
        queue_to_read(mist_tex_.image);
        // Rebind Set 0 for pipe_layout_ before Wave 3 passes.
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &bindless_set, 0, nullptr);
    }

    // Barrier 2: only needed when Wave 3 reads ssgi_tex_ or ao_hist_.out().
    if (run_ssgi || run_temporal_ao) flush_barriers();

    // Stage 3 (Wave 3): GTAO denoise (after temporal AO) + SSGI temporal/blur.
    if (run_temporal_ao && need_gtao_pass) {
        run_pass(gtao_denoise_pipe_, gtao_blur_set_, gtao_blur_tex_.width, gtao_blur_tex_.height, kPassGtaoDenoise);
        queue_to_read(gtao_blur_tex_.image);
    }
    if (run_ssgi) {
        if (run_temporal_ssgi) {
            run_resolve(temporal_ssgi_pipe_, ssgi_hist_, kPassTemporalSsgi);
            ssgi_hist_.advance();
            flush_barriers();
        }
        run_pass(glow_blur_pipe_, ssgi_blur_set_, ssgi_blur_tex_.width, ssgi_blur_tex_.height, kPassSsgiBlur);
        queue_to_read(ssgi_blur_tex_.image);
        ssgi_valid_ = true;
    }

    if (run_denoise) timing.mark(cmd, LightingGpuTiming::Denoise, true);

    dispatch_snow_heightfield(cmd, ctx, desc, in, slots, params_bda, slots[kPassComposite]);

    WeatherKind active_weather = WeatherKind::None;
    float weather_intensity = 0.0f;
    float weather_flash = 0.0f;
    resolve_active_weather(in, active_weather, weather_intensity, weather_flash);
    active_weather_is_rain_ = (active_weather == WeatherKind::Rain && weather_intensity > 0.01f);
    const float target_wetness = (!active_is_cave_ && active_weather == WeatherKind::Rain) ? weather_intensity : 0.0f;
    const std::uint16_t cur_area = in.fog_camera.valid ? in.fog_camera.ground_area : 0u;
    if (wetness_last_sec_ < 0.0f || cur_area != wetness_area_) {
        // Snap on first frame or zone change so sheltered caves and new areas never inherit stale wetness.
        smoothed_wetness_ = target_wetness;
        wetness_area_ = cur_area;
    } else {
        const float dt = std::clamp(elapsed_sec - wetness_last_sec_, 0.0f, 0.25f);
        const float rate = (target_wetness > smoothed_wetness_) ? 0.25f : 0.125f; // ~4s wet-in, ~8s dry-out
        const float max_step = rate * dt;
        smoothed_wetness_ += std::clamp(target_wetness - smoothed_wetness_, -max_step, max_step);
    }
    wetness_last_sec_ = elapsed_sec;
    const float rain_wetness = smoothed_wetness_;
    float night_water_factor = 0.0f;
    if (in.has_psp_fog && !active_is_cave_) {
        const float psp_luma = in.psp_fog_rgb[0] * 0.2126f + in.psp_fog_rgb[1] * 0.7152f + in.psp_fog_rgb[2] * 0.0722f;
        night_water_factor = std::clamp((0.32f - psp_luma) / 0.22f, 0.0f, 1.0f);
    }
    const float storm_water_mood =
        std::clamp(std::max(night_water_factor * 0.95f, rain_wetness * 0.92f), 0.0f, 1.0f);
    const std::uint32_t weather_pack =
        (static_cast<std::uint32_t>(std::lround(std::clamp(rain_wetness, 0.0f, 1.0f) * 255.0f)) & 0xFFu) |
        ((static_cast<std::uint32_t>(std::lround(std::clamp(weather_flash, 0.0f, 1.0f) * 255.0f)) & 0xFFu) << 8u) |
        ((static_cast<std::uint32_t>(std::lround(storm_water_mood * 255.0f)) & 0xFFu) << 16u);
    slots[kPassComposite].ext_slots[1] = weather_pack;
    fill_grade(slots[kPassComposite], mask, in.frame_index, active_weather, weather_intensity, grade_fog_surge);

    const bool run_weather_pass = (active_weather != WeatherKind::None) && (weather_intensity > 0.01f) &&
                                  (fog_view != nullptr) && (weather_pipe_[fmt_idx] != VK_NULL_HANDLE);
    // Ingest new semantic combat hit events once per 30 Hz game frame (animates at full 120 Hz over 0.45s!).
    const bool want_combat_vfx = (mask & LiveSettings::kVkEffectCombatVfx) != 0u;
    if (in.fog_camera.ground_area != combat_hit_area_) {
        combat_hit_area_ = in.fog_camera.ground_area;
        for (auto &ch : combat_hits_) ch.birth_sec = -100.0f;
    }
    const std::uint32_t n_hits = std::min<std::uint32_t>(
        in.fog_camera.combat_hit_count, static_cast<std::uint32_t>(SceneCamera::kMaxCombatHits));
    if (n_hits > 0u) {
        for (std::uint32_t i = 0u; i < n_hits; ++i) {
            const auto &h = in.fog_camera.combat_hits[i];
            if (h.seq == 0u || h.seq <= combat_hit_last_seq_) continue;
            combat_hit_last_seq_ = h.seq;
            combat_hits_[combat_hit_cursor_] = ActiveCombatHit{h, elapsed_sec};
            combat_hit_cursor_ = (combat_hit_cursor_ + 1u) % combat_hits_.size();
        }
    }
    CombatVfxParams cvp{};
    std::uint32_t active_hit_count = 0u;
    if (want_combat_vfx && fog_view != nullptr && combat_vfx_pipe_[fmt_idx] != VK_NULL_HANDLE) {
        for (const auto &ch : combat_hits_) {
            const float age = elapsed_sec - ch.birth_sec;
            if (age < 0.0f || age > 0.45f) continue;
            if (active_hit_count >= 8u) break;
            cvp.hit_pos_age[active_hit_count][0] = ch.hit.x;
            cvp.hit_pos_age[active_hit_count][1] = ch.hit.y;
            cvp.hit_pos_age[active_hit_count][2] = ch.hit.z;
            cvp.hit_pos_age[active_hit_count][3] = age;
            cvp.hit_dir_str[active_hit_count][0] = ch.hit.dir_x;
            cvp.hit_dir_str[active_hit_count][1] = ch.hit.dir_y;
            cvp.hit_dir_str[active_hit_count][2] = ch.hit.dir_z;
            cvp.hit_dir_str[active_hit_count][3] = ch.hit.strength;
            cvp.hit_col_kind[active_hit_count][0] = ch.hit.color[0];
            cvp.hit_col_kind[active_hit_count][1] = ch.hit.color[1];
            cvp.hit_col_kind[active_hit_count][2] = ch.hit.color[2];
            cvp.hit_col_kind[active_hit_count][3] =
                static_cast<float>(static_cast<std::uint32_t>(ch.hit.kind)) + (ch.hit.heavy_crit ? 16.0f : 0.0f);
            ++active_hit_count;
        }
    }
    const bool run_combat_pass = (active_hit_count > 0u);
    const std::uint32_t cue_spots =
        gathering_cue_pipe_[fmt_idx] != VK_NULL_HANDLE ? gathering_cue_spots(in) : 0u;
    const std::uint32_t fire_w = std::max((scene_w + 1u) / 2u, 1u);
    const std::uint32_t fire_h = std::max((scene_h + 1u) / 2u, 1u);
    const std::uint32_t vol_fire_count =
        (fog_view != nullptr && in.fire_volume_count > 0u && vol_fire_pipe_ != VK_NULL_HANDLE &&
         vol_fire_composite_pipe_[fmt_idx] != VK_NULL_HANDLE && fire_noise_tex_.bindless_slot != 0u &&
         ensure_fire_half(ctx, desc, fire_w, fire_h))
            ? std::min<std::uint32_t>(in.fire_volume_count, static_cast<std::uint32_t>(LightingFrameInput::kMaxFireVolumes))
            : 0u;
    const bool run_vol_fire_pass = (vol_fire_count > 0u);
    const bool run_overlay_vfx = run_vol_fire_pass || run_weather_pass || run_combat_pass || cue_spots != 0u;

    auto run_weather = [&](VkImage target_img, VkImageView target_view, VkImageLayout post_layout,
                           VkPipelineStageFlags2 post_stage, VkAccessFlags2 post_access) {
        std::uint32_t inst_count = 0u;
        constexpr std::size_t kSlotWeather = 17u;
        constexpr std::size_t kSlotCombatVfx = 18u;
        constexpr std::size_t kSlotGatheringCue = 27u; // takes five slots after the passes
        constexpr std::size_t kSlotVolFire = 20u;
        if (run_vol_fire_pass) {
            VolFireParams vfp{};
            std::memcpy(vfp.inv_view, base.inv_view, sizeof(vfp.inv_view));
            std::memcpy(vfp.view, fog_view, sizeof(vfp.view));
            std::memcpy(vfp.proj_info, base.proj_info, sizeof(vfp.proj_info));
            std::memcpy(vfp.vz_and_size, base.vz_and_size, sizeof(vfp.vz_and_size));
            vfp.time_and_count[0] = elapsed_sec;
            vfp.time_and_count[1] = static_cast<float>(vol_fire_count);
            vfp.time_and_count[2] = static_cast<float>(fire_w);
            vfp.time_and_count[3] = static_cast<float>(fire_h);
            vfp.slots[0] = scene_depth_slot;
            vfp.slots[1] = fire_noise_tex_.bindless_slot;
            vfp.slots[2] = base.aux_slots[1];
            vfp.slots[3] = fire_half_tex_.bindless_slot;
            for (std::uint32_t fi = 0u; fi < vol_fire_count; ++fi) {
                const auto &fv = in.fire_volumes[fi];
                vfp.fire_pos_rad[fi][0] = fv.x;
                vfp.fire_pos_rad[fi][1] = fv.base_y;
                vfp.fire_pos_rad[fi][2] = fv.z;
                vfp.fire_pos_rad[fi][3] = fv.radius;
                vfp.fire_heights[fi >> 2u][fi & 3u] = fv.height;
            }
            static_assert(sizeof(VolFireParams) <= 2 * sizeof(LightingComputeParams));
            std::memcpy(&slots[kSlotVolFire], &vfp, sizeof(vfp));
        }
        if (run_weather_pass) {
            WeatherParams wp{};
            std::memcpy(wp.view, fog_view, sizeof(wp.view));
            wp.cam_pos_time[0] = base.inv_view[12];
            wp.cam_pos_time[1] = base.inv_view[13];
            wp.cam_pos_time[2] = base.inv_view[14];
            wp.cam_pos_time[3] = elapsed_sec;
            wp.cam_right_kind[0] = base.inv_view[0];
            wp.cam_right_kind[1] = base.inv_view[1];
            wp.cam_right_kind[2] = base.inv_view[2];
            wp.cam_right_kind[3] = static_cast<float>(static_cast<std::uint32_t>(active_weather));
            wp.cam_up_intensity[0] = base.inv_view[4];
            wp.cam_up_intensity[1] = base.inv_view[5];
            wp.cam_up_intensity[2] = base.inv_view[6];
            wp.cam_up_intensity[3] = weather_intensity;
            inst_count = 2048u;
            float wind_speed = 0.0f, gust_amp = 0.0f; // per kind: the old fixed speeds, now gusting
            switch (active_weather) {
            case WeatherKind::Rain:
                wind_speed = 367.0f; gust_amp = 0.35f;
                wp.tint_and_floor[0] = 0.80f; wp.tint_and_floor[1] = 0.88f; wp.tint_and_floor[2] = 0.98f;
                inst_count = 2560u;
                break;
            case WeatherKind::Snow:
                wind_speed = 54.0f; gust_amp = 0.25f;
                wp.tint_and_floor[0] = 0.94f; wp.tint_and_floor[1] = 0.97f; wp.tint_and_floor[2] = 1.00f;
                inst_count = 2048u;
                break;
            case WeatherKind::Blizzard:
                wind_speed = 391.0f; gust_amp = 0.45f;
                wp.tint_and_floor[0] = 0.92f; wp.tint_and_floor[1] = 0.96f; wp.tint_and_floor[2] = 1.00f;
                inst_count = 3200u;
                break;
            case WeatherKind::Sandstorm:
                wind_speed = 581.0f; gust_amp = 0.40f;
                wp.tint_and_floor[0] = 0.86f; wp.tint_and_floor[1] = 0.72f; wp.tint_and_floor[2] = 0.48f;
                inst_count = 2400u;
                break;
            case WeatherKind::Embers:
                wind_speed = 57.0f; gust_amp = 0.20f;
                wp.tint_and_floor[0] = 1.00f; wp.tint_and_floor[1] = 0.58f; wp.tint_and_floor[2] = 0.20f;
                inst_count = 1024u;
                break;
            default:
                inst_count = 0u;
                break;
            }
            // Every kind blows along the world wind; the particles move by its integrated drift.
            const float gusted = weather_wind_.step(elapsed_sec, wind_speed, gust_amp);
            wp.wind_flash[0] = kWindDirXZ[0] * gusted;
            wp.wind_flash[2] = kWindDirXZ[1] * gusted;
            wp.wind_flash[3] = weather_flash;
            wp.wind_offset[0] = static_cast<float>(weather_wind_.offset[0]);
            wp.wind_offset[2] = static_cast<float>(weather_wind_.offset[1]);
            std::memcpy(wp.proj_info, base.proj_info, sizeof(wp.proj_info));
            std::memcpy(wp.vz_and_size, base.vz_and_size, sizeof(wp.vz_and_size));
            wp.tint_and_floor[3] = in.fog_camera.has_hunter_feet
                ? (in.fog_camera.hunter_feet[1] - 80.0f)
                : (base.inv_view[13] - 650.0f);
            wp.slots[0] = scene_depth_slot;
            wp.slots[1] = noise3d_tex_.bindless_slot;
            wp.slots[2] = base.aux_slots[1];
            wp.slots[3] = inst_count;

            static_assert(sizeof(WeatherParams) <= sizeof(LightingComputeParams));
            std::memcpy(&slots[kSlotWeather], &wp, sizeof(wp));
        }
        if (run_combat_pass) {
            std::memcpy(cvp.view, fog_view, sizeof(cvp.view));
            std::memcpy(cvp.proj_info, base.proj_info, sizeof(cvp.proj_info));
            std::memcpy(cvp.vz_and_size, base.vz_and_size, sizeof(cvp.vz_and_size));
            cvp.time_and_count[0] = elapsed_sec;
            cvp.time_and_count[1] = static_cast<float>(active_hit_count);
            cvp.slots[0] = scene_depth_slot;
            cvp.slots[1] = noise3d_tex_.bindless_slot;
            cvp.slots[2] = base.aux_slots[1];
            static_assert(sizeof(CombatVfxParams) <= 2u * sizeof(LightingComputeParams));
            std::memcpy(&slots[kSlotCombatVfx], &cvp, sizeof(cvp));
        }
        std::uint32_t cue_instances = 0u;
        if (cue_spots != 0u) {
            const GatheringCueParams gp =
                gathering_cue_params(in, scene_depth_slot, scene_w, scene_h, elapsed_sec, mat_id_view != VK_NULL_HANDLE);
            static_assert(sizeof(GatheringCueParams) <= 5u * sizeof(LightingComputeParams) &&
                          kSlotGatheringCue + 5u <= kParamSlotsPerDispatch);
            std::memcpy(&slots[kSlotGatheringCue], &gp, sizeof(gp));
            cue_instances = gp.slots[2];
        }

        timing.mark(cmd, LightingGpuTiming::Weather, false, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
        const VkDeviceAddress fire_addr = params_bda + kSlotVolFire * sizeof(LightingComputeParams);
        if (run_vol_fire_pass) {
            ctx.checkpoint(cmd, Context::Pass::Fire);
            // Ray-march the fire at half resolution; the overlay pass below composites it.
            timing.mark(cmd, LightingGpuTiming::Fire, false, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
            Context::cmd_transition_image(cmd, fire_half_tex_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                          VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0,
                                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                          VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            VkRenderingAttachmentInfo fire_att{}; fire_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            fire_att.imageView = fire_half_tex_.view;
            fire_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
            fire_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
            fire_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            VkRenderingInfo fri{}; fri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
            fri.renderArea = {{0, 0}, {fire_w, fire_h}};
            fri.layerCount = 1;
            fri.colorAttachmentCount = 1;
            fri.pColorAttachments = &fire_att;
            vkCmdBeginRendering(cmd, &fri);
            vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, weather_layout_, 0, 1, &bindless_set, 0, nullptr);
            const VkViewport fvp{0.0f, 0.0f, static_cast<float>(fire_w), static_cast<float>(fire_h), 0.0f, 1.0f};
            const VkRect2D fsc{{0, 0}, {fire_w, fire_h}};
            vkCmdSetViewport(cmd, 0, 1, &fvp);
            vkCmdSetScissor(cmd, 0, 1, &fsc);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, vol_fire_pipe_);
            vkCmdPushConstants(cmd, weather_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(fire_addr), &fire_addr);
            vkCmdDraw(cmd, 36u, vol_fire_count, 0u, 0u);
            vkCmdEndRendering(cmd);
            Context::cmd_transition_image(cmd, fire_half_tex_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                          VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        Context::cmd_transition_image(cmd, target_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

        VkRenderingAttachmentInfo color_att{}; color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        color_att.imageView = target_view;
        color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        color_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{}; ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
        ri.renderArea = {{0, 0}, {scene_w, scene_h}};
        ri.layerCount = 1;
        const bool reactive = temporal_reproj_ && temporal_reproj_->motion_view &&
                              (!run_weather_pass || weather_reactive_pipe_[fmt_idx]) &&
                              (!run_vol_fire_pass || vol_fire_composite_reactive_pipe_[fmt_idx]) &&
                              (!run_combat_pass || combat_vfx_reactive_pipe_[fmt_idx]) &&
                              (cue_spots == 0u || gathering_cue_reactive_pipe_[fmt_idx]);
        VkRenderingAttachmentInfo attachments[] = {color_att, color_att};
        if (reactive) {
            attachments[1].imageView = temporal_reproj_->motion_view;
            Context::cmd_transition_image(cmd, temporal_reproj_->motion_image, VK_IMAGE_ASPECT_COLOR_BIT,
                                          VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                          VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        ri.colorAttachmentCount = reactive ? 2u : 1u;
        ri.pColorAttachments = attachments;
        vkCmdBeginRendering(cmd, &ri);
        const VkDescriptorSet overlay_sets[2] = {bindless_set, mat_set};
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, weather_layout_, 0, 2, overlay_sets, 0, nullptr);
        VkViewport vp{0.0f, 0.0f, static_cast<float>(scene_w), static_cast<float>(scene_h), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {scene_w, scene_h}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        if (run_vol_fire_pass) {
            ctx.checkpoint(cmd, Context::Pass::FireBlend);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              reactive ? vol_fire_composite_reactive_pipe_[fmt_idx] : vol_fire_composite_pipe_[fmt_idx]);
            vkCmdPushConstants(cmd, weather_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(fire_addr), &fire_addr);
            vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
            timing.mark(cmd, LightingGpuTiming::Fire, true, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
        }
        if (run_weather_pass && inst_count > 0u) {
            ctx.checkpoint(cmd, Context::Pass::Weather);
            timing.mark(cmd, LightingGpuTiming::WeatherParticles, false, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              reactive ? weather_reactive_pipe_[fmt_idx] : weather_pipe_[fmt_idx]);
            const VkDeviceAddress waddr = params_bda + kSlotWeather * sizeof(LightingComputeParams);
            vkCmdPushConstants(cmd, weather_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(waddr), &waddr);
            vkCmdDraw(cmd, 6u, inst_count, 0u, 0u);
            timing.mark(cmd, LightingGpuTiming::WeatherParticles, true, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
        }
        if (cue_instances != 0u) {
            ctx.checkpoint(cmd, Context::Pass::Gathering);
            timing.mark(cmd, LightingGpuTiming::GatheringCues, false, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
            draw_gathering_cues(cmd, reactive ? gathering_cue_reactive_pipe_[fmt_idx] : gathering_cue_pipe_[fmt_idx],
                                params_bda + kSlotGatheringCue * sizeof(LightingComputeParams), cue_instances);
            timing.mark(cmd, LightingGpuTiming::GatheringCues, true, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
        }
        if (run_combat_pass) {
            ctx.checkpoint(cmd, Context::Pass::Combat);
            timing.mark(cmd, LightingGpuTiming::CombatVfx, false, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS,
                              reactive ? combat_vfx_reactive_pipe_[fmt_idx] : combat_vfx_pipe_[fmt_idx]);
            const VkDeviceAddress caddr = params_bda + kSlotCombatVfx * sizeof(LightingComputeParams);
            vkCmdPushConstants(cmd, weather_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                               0, sizeof(caddr), &caddr);
            vkCmdDraw(cmd, 6u, active_hit_count * 48u, 0u, 0u);
            timing.mark(cmd, LightingGpuTiming::CombatVfx, true, VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT);
        }
        vkCmdEndRendering(cmd);
        if (reactive) {
            Context::cmd_transition_image(cmd, temporal_reproj_->motion_image, VK_IMAGE_ASPECT_COLOR_BIT,
                                          VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                          VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                          VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }

        Context::cmd_transition_image(cmd, target_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, post_layout,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                      post_stage, post_access);
        ctx.checkpoint(cmd, Context::Pass::OverlayEnd);
        timing.mark(cmd, LightingGpuTiming::Weather, true, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT);
    };

    auto run_comp = [&](VkPipeline pipe, VkDescriptorSet out_set) {
        timing.mark(cmd, LightingGpuTiming::Composite, false);
        const VkDescriptorSet froxel_set = froxel_dispatched ? froxel_.sample_set() : froxel_.fallback_sample_set();
        const std::array<VkDescriptorSet, 4> sets = {bindless_set, out_set, froxel_set, mat_set};
        const VkDeviceAddress addr = params_bda + kPassComposite * sizeof(LightingComputeParams);
        ctx.checkpoint(cmd, Context::Pass::Composite);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, comp_pipe_layout_, 0, 4, sets.data(), 0, nullptr);
        vkCmdPushConstants(cmd, comp_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(addr), &addr);
        vkCmdDispatch(cmd, (scene_w + 7u) / 8u, (scene_h + 7u) / 8u, 1u);
        timing.mark(cmd, LightingGpuTiming::Composite, true);
    };

    const bool comp_has_rt = (slots[kPassComposite].shadow_info[2] != 0u || slots[kPassComposite].rt_gi[0] != 0u);
    const VkPipeline active_comp_pipe = comp_has_rt ? comp_pipe_rt_ : comp_pipe_;
    const VkPipeline active_comp_inplace_pipe = comp_has_rt ? comp_inplace_pipe_rt_ : comp_inplace_pipe_;

    if (want_aa) {
        flush_barriers();
        // Stage 3: Unified full-res composite reading src_color_slot + 3D froxel volume -> writing lit_tmp_tex_.
        run_comp(active_comp_pipe, lit_tmp_set_);

        // Stage 3b: Toroidal 3D Weather Volume & 120 Hz Combat Hit VFX (pre-AA).
        if (run_overlay_vfx) {
            run_weather(lit_tmp_tex_.image, lit_tmp_tex_.view, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        } else {
            queue_to_read(lit_tmp_tex_.image);
        }

        // Stage 4: Pre-HUD anti-aliasing (FXAA 3.11 or SMAA 1x) lit_tmp_tex_ -> scene_color.
        push_barrier(scene_color,
                     use_hdr_src ? VK_IMAGE_LAYOUT_UNDEFINED : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_IMAGE_LAYOUT_GENERAL,
                     use_hdr_src ? 0 : VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                     VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        flush_barriers();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &bindless_set, 0, nullptr);
        timing.mark(cmd, LightingGpuTiming::Aa, false);
        if (aa == AaPass::Smaa) {
            run_smaa(cmd, desc, lit_tmp_tex_.bindless_slot, scene_set, scene_w, scene_h,
                     static_cast<std::uint8_t *>(params_cpu_ptr) + kPassAa * sizeof(LightingComputeParams),
                     params_bda + kPassAa * sizeof(LightingComputeParams));
        } else {
            run_pass(fxaa_pipe_, scene_set, scene_w, scene_h, kPassAa);
        }
        timing.mark(cmd, LightingGpuTiming::Aa, true);
    } else if (use_hdr_src) {
        // HDR input -> composite & tonemap directly into RGBA8 scene_color (no in-place read needed!).
        push_barrier(scene_color, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                     0, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        flush_barriers();
        run_comp(active_comp_pipe, scene_set);
        if (run_overlay_vfx) {
            run_weather(scene_color, scene_color_view, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
        }
    } else {
        // AA off, LDR input: composite in place directly on scene_color!
        push_barrier(scene_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                     VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
                     VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
        flush_barriers();
        run_comp(active_comp_inplace_pipe, scene_set);
        if (run_overlay_vfx) {
            run_weather(scene_color, scene_color_view, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                        VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_TRANSFER_READ_BIT);
        }
    }
    return true;
}

GatheringCueParams LightingPipeline::gathering_cue_params(const LightingFrameInput &in, std::uint32_t depth_slot,
                                                          std::uint32_t w, std::uint32_t h, float elapsed_sec,
                                                          bool has_mat_id) const noexcept {
    GatheringCueParams gp{};
    const auto &view = in.fog_camera.world_to_eye;
    std::copy(view.begin(), view.end(), gp.view);
    for (std::size_t row = 0; row < 3u; ++row) { // rigid inverse: [R^T | -R^T t]
        for (std::size_t col = 0; col < 3u; ++col) {
            gp.inv_view[col * 4u + row] = view[row * 4u + col];
            gp.inv_view[12u + row] -= view[row * 4u + col] * view[12u + col];
        }
    }
    gp.inv_view[15] = 1.0f;
    gp.proj_info[0] = 1.0f / std::max(std::fabs(in.proj[0]), 1e-4f);
    gp.proj_info[1] = 1.0f / std::max(std::fabs(in.proj[5]), 1e-4f);
    gp.proj_info[2] = in.proj[10];
    gp.proj_info[3] = in.proj[14];
    gp.vz_and_size[0] = in.vz_scale;
    gp.vz_and_size[1] = in.vz_center;
    gp.vz_and_size[2] = static_cast<float>(w);
    gp.vz_and_size[3] = static_cast<float>(h);
    gp.time_and_level[0] = elapsed_sec;
    gp.time_and_level[1] = static_cast<float>(in.fog_camera.gathering_cue_level);
    gp.time_and_level[2] = active_is_cave_ || is_night(in) ? 1.0f : 0.0f;
    std::ranges::copy(in.fog_camera.mining_glow, gp.glow);
    gp.slots[0] = depth_slot;
    gp.slots[3] = in.fog_camera.gathering_spot_count;
    gp.slots[1] = has_mat_id ? 1u : 0u;
    std::uint32_t lines = 0u;
    for (std::uint32_t i = 0u; i < in.fog_camera.gathering_spot_count; ++i) {
        const auto &spot = in.fog_camera.gathering_spots[i];
        gp.spots[i][0] = spot.x;
        gp.spots[i][1] = spot.y;
        gp.spots[i][2] = spot.z;
        if (spot.bugs) {
            gp.slots[2] += in.fog_camera.gathering_cue_level >= 2 ? 5u : 3u;
            continue;
        }
        const std::uint32_t first = lines;
        for (const auto &line : spot.crack) {
            if (lines == GatheringCueParams::kMaxLines) break;
            const float ends[6]{float(line.ax), float(line.ay), float(line.az),
                                float(line.bx), float(line.by), float(line.bz)};
            std::memcpy(gp.lines[lines++], ends, sizeof(ends));
        }
        if (spot.crack.empty() && lines < GatheringCueParams::kMaxLines) { // light the ground of the spot
            const float ends[6]{spot.x, spot.y, spot.z, spot.x, spot.y, spot.z};
            std::memcpy(gp.lines[lines++], ends, sizeof(ends));
        }
        // A mining spot past the last line has none to show; -1 keeps it from being taken for bugs.
        gp.spots[i][3] = lines == first ? -1.0f : static_cast<float>(lines - first);
        for (auto line = first; line < lines; ++line) {
            const auto eye = [&](const float *point, std::size_t row) {
                return view[row] * point[0] + view[4u + row] * point[1] +
                       view[8u + row] * point[2] + view[12u + row];
            };
            const auto &ends = gp.lines[line];
            const float depth_a = -eye(ends[0], 2), depth_b = -eye(ends[1], 2);
            const float near_z = std::min(depth_a, depth_b), far_z = std::max(depth_a, depth_b);
            const float pixel_reach = 10.0f * gp.proj_info[0] / gp.vz_and_size[2];
            // Receiver depth is bounded by the endpoint depth plus the transverse reach
            // and the shader's longitudinal slack (90 cm + 3% of distance along the ray).
            const float upper = pixel_reach < 0.97f
                ? std::max(0.0f, (far_z + 200.0f) / (0.97f - pixel_reach)) + 1.0f
                : std::numeric_limits<float>::infinity();
            const float reach = std::max(110.0f, pixel_reach * upper) + 1.0f;
            gp.line_depth[line][0] = near_z - reach - 91.0f - 0.03f * upper;
            gp.line_depth[line][1] = upper;

            const float near = near_z - reach;
            const float far = far_z + reach;

            const auto tile_range = [&](float lo, float hi, float inv_projection) {
                lo -= reach;
                hi += reach;
                // Clip the expanded segment box against positive depth before division.
                // Its projection is unbounded on any side that extends past the eye plane.
                const float divisor_lo = lo < 0.0f ? near : far;
                const float divisor_hi = hi > 0.0f ? near : far;
                const auto tile = [](float ndc) {
                    return static_cast<unsigned>(std::clamp((ndc + 1.0f) * 4.0f, 0.0f, 7.0f));
                };
                const float ndc_lo = divisor_lo > 0.0f ? lo / (divisor_lo * inv_projection) : -1.0f;
                const float ndc_hi = divisor_hi > 0.0f ? hi / (divisor_hi * inv_projection) : 1.0f;
                if (ndc_lo > 1.0f || ndc_hi < -1.0f) return std::pair{8u, 0u};
                return std::pair{tile(ndc_lo), tile(ndc_hi)};
            };
            const float x_lo = std::min(eye(ends[0], 0), eye(ends[1], 0));
            const float x_hi = std::max(eye(ends[0], 0), eye(ends[1], 0));
            const float y_lo = std::min(-eye(ends[0], 1), -eye(ends[1], 1));
            const float y_hi = std::max(-eye(ends[0], 1), -eye(ends[1], 1));
            const float x_dist = std::max({x_lo, -x_hi, 0.0f});
            const float y_dist = std::max({y_lo, -y_hi, 0.0f});
            const float z_dist = std::max({near_z, -far_z, 0.0f});
            // The original depth tolerance can admit a segment just behind the eye.
            // Its closest point on the infinite ray can then lie on the negative half.
            const bool near_eye = near <= 0.0f &&
                x_dist * x_dist + y_dist * y_dist + z_dist * z_dist <= reach * reach + 94.0f * 94.0f;
            if (far <= 0.0f && !near_eye) continue;
            const auto [x0, x1] = near_eye ? std::pair{0u, 7u} : tile_range(x_lo, x_hi, gp.proj_info[0]);
            const auto [y0, y1] = near_eye ? std::pair{0u, 7u} : tile_range(y_lo, y_hi, gp.proj_info[1]);
            for (unsigned y = y0; y <= y1; ++y) {
                for (unsigned x = x0; x <= x1; ++x) {
                    const unsigned tile = y * 8u + x;
                    const auto bit = 1u << (tile % 32u);
                    gp.line_tiles[line][tile / 32u] |= bit;
                    gp.spot_tiles[i][tile / 32u] |= bit;
                }
            }
        }
        gp.slots[2] += std::popcount(gp.spot_tiles[i][0]) + std::popcount(gp.spot_tiles[i][1]);
    }
    return gp;
}

void LightingPipeline::draw_gathering_cues(VkCommandBuffer cmd, VkPipeline pipe, VkDeviceAddress params_bda,
                                           std::uint32_t instances) const {
    if (instances == 0u) return;
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
    vkCmdPushConstants(cmd, weather_layout_, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(params_bda), &params_bda);
    vkCmdDraw(cmd, 6u, instances, 0u, 0u);
}

bool LightingPipeline::dispatch_gathering_cues(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc,
                                               VkImage scene_color, VkImageView scene_color_view,
                                               std::uint32_t scene_depth_slot, std::uint32_t scene_w,
                                               std::uint32_t scene_h, const LightingFrameInput &in,
                                               void *params_cpu_ptr, VkDeviceAddress params_bda, float elapsed_sec,
                                               VkFormat scene_color_format) {
    const VkPipeline pipe = gathering_cue_pipe_[scene_color_format == VK_FORMAT_A2B10G10R10_UNORM_PACK32 ? 1u : 0u];
    if (pipe == VK_NULL_HANDLE || !params_cpu_ptr || params_bda == 0 || scene_depth_slot == 0) return false;
    const GatheringCueParams gp = gathering_cue_params(in, scene_depth_slot, scene_w, scene_h, elapsed_sec, false);
    std::memcpy(params_cpu_ptr, &gp, sizeof(gp));
    ensure_fallback_mat(cmd);

    // The scene's own draws were in an earlier render pass over the same attachment.
    Context::cmd_transition_image(cmd, scene_color, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                  VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    VkRenderingAttachmentInfo color{}; color.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color.imageView = scene_color_view;
    color.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    VkRenderingInfo ri{}; ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{0, 0}, {scene_w, scene_h}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &color;
    ctx.checkpoint(cmd, Context::Pass::Gathering);
    vkCmdBeginRendering(cmd, &ri);
    const VkDescriptorSet sets[2] = {desc.set(), get_or_bind_mat_set(ctx, VK_NULL_HANDLE)};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, weather_layout_, 0, 2, sets, 0, nullptr);
    const VkViewport vp{0.0f, 0.0f, static_cast<float>(scene_w), static_cast<float>(scene_h), 0.0f, 1.0f};
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &ri.renderArea);
    draw_gathering_cues(cmd, pipe, params_bda, gp.slots[2]);
    vkCmdEndRendering(cmd);
    // Compute: the stage the next transition out of GENERAL waits for (VkBackend::transition_resource).
    Context::cmd_transition_image(cmd, scene_color, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
                                  VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                                  VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    ctx.checkpoint(cmd, Context::Pass::OverlayEnd);
    return true;
}

bool LightingPipeline::dispatch_aa_only(VkCommandBuffer cmd, const Context &ctx, BindlessDescriptors &desc, AaPass aa,
                                        VkImage scene_color, VkImageView scene_color_view,
                                        std::uint32_t scene_w, std::uint32_t scene_h,
                                        void *params_cpu_ptr, VkDeviceAddress params_bda, LightingGpuTiming timing,
                                        VkFormat scene_color_format) {
    if (aa == AaPass::None || !ready() || !params_cpu_ptr || params_bda == 0) return false;
    if (!ensure_lit_tmp(ctx, desc, scene_w, scene_h, scene_color_format)) return false;
    if (aa == AaPass::Smaa && !ensure_smaa_targets(cmd, ctx, desc, scene_w, scene_h)) return false;

    VkDescriptorSet scene_set = get_or_bind_scene_set(ctx, scene_color_view);

    // The AA passes read neighbours, so they cannot work in place: copy the active 3D region (scene_w x scene_h)
    // from scene_color -> lit_tmp_tex_, then filter back into scene_color.
    Context::cmd_transition_image(cmd, lit_tmp_tex_.image, VK_IMAGE_ASPECT_COLOR_BIT,
                                  VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                  VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                  VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy cp{};
    cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    cp.extent = {scene_w, scene_h, 1};
    vkCmdCopyImage(cmd, scene_color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   lit_tmp_tex_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);

    VkImageMemoryBarrier2 bars[2]{};
    bars[0] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT,
               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
               lit_tmp_tex_.image, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    bars[1] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
               VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT,
               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
               VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_GENERAL,
               VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
               scene_color, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 2, bars};
    vkCmdPipelineBarrier2(cmd, &dep);

    timing.mark(cmd, LightingGpuTiming::Aa, false);
    if (aa == AaPass::Smaa) {
        run_smaa(cmd, desc, lit_tmp_tex_.bindless_slot, scene_set, scene_w, scene_h, params_cpu_ptr, params_bda);
    } else {
        LightingComputeParams p{};
        p.aux_slots[0] = lit_tmp_tex_.bindless_slot;
        p.aux_slots[1] = BindlessDescriptors::sampler_index(true, false, true, true, 1);
        p.aux_slots[2] = scene_w;
        p.aux_slots[3] = scene_h;
        std::memcpy(params_cpu_ptr, &p, sizeof(p));

        const VkDescriptorSet bindless_set = desc.set();
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 0, 1, &bindless_set, 0, nullptr);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fxaa_pipe_);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, pipe_layout_, 1, 1, &scene_set, 0, nullptr);
        vkCmdPushConstants(cmd, pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params_bda), &params_bda);
        vkCmdDispatch(cmd, (scene_w + 7u) / 8u, (scene_h + 7u) / 8u, 1u);
    }
    timing.mark(cmd, LightingGpuTiming::Aa, true);
    return true;
}

} // namespace mhf::psp::vk
