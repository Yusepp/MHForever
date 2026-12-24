#include "vk_pipelines.hpp"
#include "vk_shaders_spv.hpp"
#include "../gpu_common.hpp"
#include "base/thread_name.hpp"

#include <array>
#include <chrono>
#include <cstddef>
#include <cstdio>

namespace mhf::psp::vk {

namespace {

VkPipeline create_fullscreen_pipe(const Context &ctx, VkPipelineLayout layout, VkShaderModule vs, VkShaderModule fs,
                                  VkFormat color_fmt, bool premul_blend) {
    std::array<VkPipelineShaderStageCreateInfo, 2> stages{};
    stages[0] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, vs, "main", nullptr};
    stages[1] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, fs, "main", nullptr};

    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0, 0, nullptr, 0, nullptr};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                              VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST, VK_FALSE};
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};
    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState att{};
    att.blendEnable = premul_blend ? VK_TRUE : VK_FALSE;
    att.srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    att.dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    att.colorBlendOp = VK_BLEND_OP_ADD;
    att.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    att.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
    att.alphaBlendOp = VK_BLEND_OP_ADD;
    att.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = 1;
    cb.pAttachments = &att;

    std::array<VkDynamicState, 2> dyn = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0,
                                        static_cast<std::uint32_t>(dyn.size()), dyn.data()};

    VkPipelineRenderingCreateInfo rci{};
    rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rci.colorAttachmentCount = 1;
    rci.pColorAttachmentFormats = &color_fmt;

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.pNext = &rci;
    pci.stageCount = static_cast<std::uint32_t>(stages.size());
    pci.pStages = stages.data();
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pViewportState = &vp;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &ds;
    pci.layout = layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(ctx.device, ctx.pipeline_cache, 1, &pci, nullptr, &pipe) != VK_SUCCESS) return VK_NULL_HANDLE;
    return pipe;
}

} // namespace

bool Pipelines::init(const Context &ctx, VkDescriptorSetLayout bindless_layout, VkFormat swap_fmt) {
    auto make_layout = [&](std::uint32_t push_size, VkShaderStageFlags stages) -> VkPipelineLayout {
        VkPushConstantRange pcr{stages, 0, push_size};
        VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0,
                                        1, &bindless_layout, 1, &pcr};
        VkPipelineLayout pl = VK_NULL_HANDLE;
        if (vkCreatePipelineLayout(ctx.device, &plci, nullptr, &pl) != VK_SUCCESS) return VK_NULL_HANDLE;
        return pl;
    };

    present_layout = make_layout(sizeof(PresentPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
    blur_layout = make_layout(sizeof(BlurPush), VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT);
    ge_push_stages = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT |
                     (ctx.caps.tessellation ? VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT : 0u);
    ge_layout = make_layout(sizeof(DrawPush), ge_push_stages);
    if (!present_layout || !blur_layout || !ge_layout) {
        shutdown(ctx);
        return false;
    }

    ge_vert = ctx.create_shader_module(shaders::kGeDrawVertSpv);
    if (ctx.caps.tessellation) {
        ge_tesc = ctx.create_shader_module(shaders::kGeDrawTessCtrlSpv);
        ge_tese = ctx.create_shader_module(shaders::kGeDrawTessEvalSpv);
    }
    ge_frag = ctx.create_shader_module(shaders::kGeDrawFragSpv);
    ge_water_frag = ctx.create_shader_module(shaders::kGeDrawWaterFragSpv);
    auto blur_vs = ctx.create_scoped_shader_module(shaders::kBlurVertSpv);
    auto blur_fs = ctx.create_scoped_shader_module(shaders::kBlurFragSpv);
    if (!ge_vert || !ge_frag || !ge_water_frag || !blur_vs || !blur_fs) {
        shutdown(ctx);
        return false;
    }
    blur_pipe = create_fullscreen_pipe(ctx, blur_layout, blur_vs, blur_fs, color_format, false);
    if (!blur_pipe || !rebuild_swapchain_pipelines(ctx, swap_fmt)) {
        shutdown(ctx);
        return false;
    }
    cache_warmer_ = std::jthread([this, &ctx](std::stop_token stop) { warm_cache(ctx, stop); });
    return true;
}

bool Pipelines::rebuild_swapchain_pipelines(const Context &ctx, VkFormat swap_fmt) {
    // Viewport and scissor are dynamic. A resize alone does not change the pipelines.
    if (present_pipe && overlay_pipe && present_format == swap_fmt) return true;

    auto p_vs = ctx.create_scoped_shader_module(shaders::kPresentVertSpv);
    auto p_fs = ctx.create_scoped_shader_module(shaders::kPresentFragSpv);
    auto o_fs = ctx.create_scoped_shader_module(shaders::kOverlayFragSpv);
    if (!p_vs || !p_fs || !o_fs) {
        return false;
    }
    const auto present = create_fullscreen_pipe(ctx, present_layout, p_vs, p_fs, swap_fmt, false);
    if (!present) return false;
    const auto overlay = create_fullscreen_pipe(ctx, present_layout, p_vs, o_fs, swap_fmt, true);
    if (!overlay) {
        vkDestroyPipeline(ctx.device, present, nullptr);
        return false;
    }

    // Swapchain recreation waited for the old pipelines. Publish only a complete pair.
    if (present_pipe) vkDestroyPipeline(ctx.device, present_pipe, nullptr);
    if (overlay_pipe) vkDestroyPipeline(ctx.device, overlay_pipe, nullptr);
    present_pipe = present;
    overlay_pipe = overlay;
    present_format = swap_fmt;
    return true;
}

VkPipeline Pipelines::get_ge_pipeline(const Context &ctx, GePipelineKey key) {
    if (ctx.caps.extended_dynamic_state3) {
        key.blend_enable = 0;
        key.color_op = 0;
        key.src_factor = 1;
        key.dst_factor = 0;
        key.color_mask = 0xFu;
        key.mat_write = 1;
        key.motion_write = 1;
    } else if (!key.hdr_3d) {
        key.mat_write = 1;
        key.motion_write = 1;
    }
    const std::uint64_t h = key.hash();
    if (const auto it = ge_pipes.find(h); it != ge_pipes.end()) return it->second;

    const auto start = std::chrono::steady_clock::now();
    const VkPipeline pipe = create_ge_pipeline(ctx, key);
    if (pipe == VK_NULL_HANDLE) return VK_NULL_HANDLE;
    const auto us = static_cast<std::uint32_t>(
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count());
    ++compiled;
    compile_us += us;
    if (us >= 1000u)
        std::fprintf(stderr, "[vk][pipeline] key=0x%llx compile_us=%u\n", static_cast<unsigned long long>(h), us);
    ge_pipes.emplace(h, pipe);
    return pipe;
}

// Compiles what the 3D pass draws with into the pipeline cache, so that no frame has to: one pipeline takes 4-48 ms.
// Without dynamic blending a key also depends on the game's blend modes, and pipelines compile on first use.
void Pipelines::warm_cache(const Context &ctx, std::stop_token stop) const {
    set_thread_name("mhf-pipelines");
    if (!ctx.caps.extended_dynamic_state3) return;
    static constexpr GePipelineKey kScene[] = {
        {.spec_textured = 1, .spec_alpha_test = 1},
        {.spec_textured = 1, .spec_alpha_test = 0},
        {.spec_textured = 0, .spec_alpha_test = 0},
        {.spec_clear = 1, .spec_textured = 0, .spec_alpha_test = 0},
        {.is_water = 1},
        {.tessellated = 1},
        {.spec_proc_mat = 1},
    };
    for (const std::uint8_t motion : {1, 0}) {
        for (GePipelineKey key : kScene) {
            if (stop.stop_requested()) return;
            if (key.tessellated && !ctx.caps.tessellation) continue;
            key.hdr_3d = 1;
            key.obj_motion = motion;
            vkDestroyPipeline(ctx.device, create_ge_pipeline(ctx, key), nullptr);
        }
    }
}

VkPipeline Pipelines::create_ge_pipeline(const Context &ctx, const GePipelineKey &key) const {
    const std::uint32_t spec_data[6] = {key.spec_clear, key.spec_textured, key.spec_alpha_test,
                                        key.spec_zrange, key.hdr_3d, key.spec_proc_mat};
    const std::array<VkSpecializationMapEntry, 6> spec_entries = {{
        {0, 0, sizeof(std::uint32_t)},
        {1, sizeof(std::uint32_t), sizeof(std::uint32_t)},
        {2, 2 * sizeof(std::uint32_t), sizeof(std::uint32_t)},
        {3, 3 * sizeof(std::uint32_t), sizeof(std::uint32_t)},
        {4, 4 * sizeof(std::uint32_t), sizeof(std::uint32_t)},
        {5, 5 * sizeof(std::uint32_t), sizeof(std::uint32_t)},
    }};
    VkSpecializationInfo spec{static_cast<std::uint32_t>(spec_entries.size()), spec_entries.data(),
                              sizeof(spec_data), spec_data};

    const bool use_tess = key.tessellated != 0u && ctx.caps.tessellation &&
                          ge_tesc != VK_NULL_HANDLE && ge_tese != VK_NULL_HANDLE;
    std::array<VkPipelineShaderStageCreateInfo, 4> stages{};
    std::uint32_t stage_count = 0u;
    stages[stage_count++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                             VK_SHADER_STAGE_VERTEX_BIT, ge_vert, "main", nullptr};
    if (use_tess) {
        stages[stage_count++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                 VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, ge_tesc, "main", nullptr};
        stages[stage_count++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                                 VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT, ge_tese, "main", nullptr};
    }
    stages[stage_count++] = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0,
                             VK_SHADER_STAGE_FRAGMENT_BIT, key.is_water ? ge_water_frag : ge_frag, "main", &spec};

    using gpu_common::GpuVertex;
    VkVertexInputBindingDescription binding{0, sizeof(GpuVertex), VK_VERTEX_INPUT_RATE_VERTEX};
    std::array<VkVertexInputAttributeDescription, 6> attrs = {{
        {0, 0, VK_FORMAT_R32G32B32A32_SFLOAT, static_cast<std::uint32_t>(offsetof(GpuVertex, x))},
        {1, 0, VK_FORMAT_R32G32_SFLOAT, static_cast<std::uint32_t>(offsetof(GpuVertex, u))},
        {2, 0, VK_FORMAT_R8G8B8A8_UNORM, static_cast<std::uint32_t>(offsetof(GpuVertex, color))},
        {3, 0, VK_FORMAT_R8G8B8A8_UNORM, static_cast<std::uint32_t>(offsetof(GpuVertex, spec))},
        {4, 0, VK_FORMAT_R32_SFLOAT, static_cast<std::uint32_t>(offsetof(GpuVertex, fog))},
        {5, 0, VK_FORMAT_R32_UINT, static_cast<std::uint32_t>(offsetof(GpuVertex, normal_oct))},
    }};
    VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO, nullptr, 0,
                                            1, &binding, static_cast<std::uint32_t>(attrs.size()), attrs.data()};
    VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO, nullptr, 0,
                                              use_tess ? VK_PRIMITIVE_TOPOLOGY_PATCH_LIST
                                                       : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST,
                                              VK_FALSE};
    VkPipelineTessellationStateCreateInfo ts{VK_STRUCTURE_TYPE_PIPELINE_TESSELLATION_STATE_CREATE_INFO, nullptr, 0, 3u};
    VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, nullptr, 0, 1, nullptr, 1, nullptr};

    VkPipelineRasterizationStateCreateInfo rs{};
    rs.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    rs.depthClampEnable = ctx.caps.depth_clamp ? VK_TRUE : VK_FALSE;
    rs.polygonMode = VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
    rs.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo ms{};
    ms.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineDepthStencilStateCreateInfo dss{};
    dss.sType = VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO;

    std::array<VkPipelineColorBlendAttachmentState, 3> atts{};
    atts[0].blendEnable = key.blend_enable ? VK_TRUE : VK_FALSE;
    atts[0].srcColorBlendFactor = static_cast<VkBlendFactor>(key.src_factor);
    atts[0].dstColorBlendFactor = static_cast<VkBlendFactor>(key.dst_factor);
    atts[0].colorBlendOp = static_cast<VkBlendOp>(key.color_op);
    atts[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    atts[0].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    atts[0].alphaBlendOp = VK_BLEND_OP_ADD;
    atts[0].colorWriteMask = key.color_mask;
    // Attachment 1 (when hdr_3d == 1): R8_UINT categorical MaterialClass MRT (blending always disabled).
    atts[1].blendEnable = VK_FALSE;
    atts[1].srcColorBlendFactor = VK_BLEND_FACTOR_ONE;
    atts[1].dstColorBlendFactor = VK_BLEND_FACTOR_ZERO;
    atts[1].colorBlendOp = VK_BLEND_OP_ADD;
    atts[1].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
    atts[1].dstAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
    atts[1].alphaBlendOp = VK_BLEND_OP_ADD;
    atts[1].colorWriteMask = key.mat_write ? VK_COLOR_COMPONENT_R_BIT : 0u;
    // Attachment 2 (obj_motion): eye-space object motion for FSR and frame generation, written by the surfaces
    // whose depth it is paired with. Its .w is the upscaler's reactive mask: overlays raise only that, by MAX.
    atts[2] = atts[1];
    atts[2].colorWriteMask = key.motion_write ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                                 VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT)
                                              : VK_COLOR_COMPONENT_A_BIT;
    if (!key.motion_write) {
        atts[2].blendEnable = VK_TRUE;
        atts[2].dstColorBlendFactor = atts[2].dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        atts[2].colorBlendOp = atts[2].alphaBlendOp = VK_BLEND_OP_MAX;
    }

    const std::uint32_t att_count = key.hdr_3d ? (key.obj_motion ? 3u : 2u) : 1u;
    VkPipelineColorBlendStateCreateInfo cb{};
    cb.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    cb.attachmentCount = att_count;
    cb.pAttachments = atts.data();

    std::vector<VkDynamicState> dyn = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_DEPTH_TEST_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_WRITE_ENABLE,
        VK_DYNAMIC_STATE_DEPTH_COMPARE_OP,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    };
    if (ctx.caps.extended_dynamic_state3) {
        dyn.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_ENABLE_EXT);
        dyn.push_back(VK_DYNAMIC_STATE_COLOR_BLEND_EQUATION_EXT);
        dyn.push_back(VK_DYNAMIC_STATE_COLOR_WRITE_MASK_EXT);
    }
    VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, nullptr, 0,
                                        static_cast<std::uint32_t>(dyn.size()), dyn.data()};

    const VkFormat ldr_fmt = key.color_10bit ? VK_FORMAT_A2B10G10R10_UNORM_PACK32 : color_format;
    const std::array<VkFormat, 3> color_fmts = {key.hdr_3d ? hdr_color_format : ldr_fmt, mat_id_format,
                                                obj_motion_format};
    VkPipelineRenderingCreateInfo rci{};
    rci.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO;
    rci.colorAttachmentCount = att_count;
    rci.pColorAttachmentFormats = color_fmts.data();
    rci.depthAttachmentFormat = depth_format;

    VkGraphicsPipelineCreateInfo pci{};
    pci.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pci.pNext = &rci;
    pci.stageCount = stage_count;
    pci.pStages = stages.data();
    pci.pVertexInputState = &vi;
    pci.pInputAssemblyState = &ia;
    pci.pTessellationState = use_tess ? &ts : nullptr;
    pci.pViewportState = &vp;
    pci.pRasterizationState = &rs;
    pci.pMultisampleState = &ms;
    pci.pDepthStencilState = &dss;
    pci.pColorBlendState = &cb;
    pci.pDynamicState = &ds;
    pci.layout = ge_layout;

    VkPipeline pipe = VK_NULL_HANDLE;
    if (vkCreateGraphicsPipelines(ctx.device, ctx.pipeline_cache, 1, &pci, nullptr, &pipe) != VK_SUCCESS) {
        std::fprintf(stderr, "[vk] failed to create GE pipeline (key=0x%llx)\n",
                     static_cast<unsigned long long>(key.hash()));
        return VK_NULL_HANDLE;
    }
    return pipe;
}

void Pipelines::shutdown(const Context &ctx) {
    cache_warmer_ = {}; // stops and joins
    for (auto &[k, p] : ge_pipes) {
        if (p != VK_NULL_HANDLE) vkDestroyPipeline(ctx.device, p, nullptr);
    }
    ge_pipes.clear();
    if (present_pipe) { vkDestroyPipeline(ctx.device, present_pipe, nullptr); present_pipe = VK_NULL_HANDLE; }
    if (overlay_pipe) { vkDestroyPipeline(ctx.device, overlay_pipe, nullptr); overlay_pipe = VK_NULL_HANDLE; }
    if (blur_pipe) { vkDestroyPipeline(ctx.device, blur_pipe, nullptr); blur_pipe = VK_NULL_HANDLE; }
    if (ge_vert) { vkDestroyShaderModule(ctx.device, ge_vert, nullptr); ge_vert = VK_NULL_HANDLE; }
    if (ge_tesc) { vkDestroyShaderModule(ctx.device, ge_tesc, nullptr); ge_tesc = VK_NULL_HANDLE; }
    if (ge_tese) { vkDestroyShaderModule(ctx.device, ge_tese, nullptr); ge_tese = VK_NULL_HANDLE; }
    if (ge_frag) { vkDestroyShaderModule(ctx.device, ge_frag, nullptr); ge_frag = VK_NULL_HANDLE; }
    if (ge_water_frag) { vkDestroyShaderModule(ctx.device, ge_water_frag, nullptr); ge_water_frag = VK_NULL_HANDLE; }
    if (present_layout) { vkDestroyPipelineLayout(ctx.device, present_layout, nullptr); present_layout = VK_NULL_HANDLE; }
    if (blur_layout) { vkDestroyPipelineLayout(ctx.device, blur_layout, nullptr); blur_layout = VK_NULL_HANDLE; }
    if (ge_layout) { vkDestroyPipelineLayout(ctx.device, ge_layout, nullptr); ge_layout = VK_NULL_HANDLE; }
}

} // namespace mhf::psp::vk
