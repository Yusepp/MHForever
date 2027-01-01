// Drawing a 3D scene sample: post-processing, upscaling and the native render clock's scene render.

#include "vk_backend_impl.hpp"

#include "base/resolution.hpp"

namespace mhf::psp::vkimpl {

bool VkBackend::gpu_frame_slot_ready(bool optional, int placement_slot) const {
    // If the active frame slice is already recording, its slot was already waited on in ensure_recording().
    if ((recording_native_ ? native_frames_[native_slot_] : frames_[frame_slot_]).recording) return true;
    // A native frame being recorded presents under the rule it was admitted by: its own slot, not the frame before.
    auto needed = optional || recording_native_ ? native_wait_signal() : guest_slot_signal();
    if (placement_slot >= 0) needed = std::max(needed, placement_output_until_[placement_slot]);
    if (needed == 0u || ctx_.graphics_timeline == VK_NULL_HANDLE) return true;
    std::uint64_t completed = 0u;
    if (vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &completed) != VK_SUCCESS) return false;
    bool ready = completed >= needed;
    if (ready && optional && !recording_native_) {
        const auto &nf = native_frames_[native_next_slot()];
        if (nf.async_timeline_value != 0u &&
            ctx_.query_timeline(ctx_.compute_timeline) < nf.async_timeline_value) {
            ready = false;
        }
    }
    // Which submission a not-ready native frame waits on: shared slots (guest or effects) or its own frames.
    if (pace_trace_ && optional && !ready) {
        if (native_shares_guest_slot() && completed < guest_slot_signal()) ++pace_wait_shared_;
        else if (completed < native_reuse_signal()) ++pace_wait_native_;
        else ++pace_wait_other_;
    }
    const auto scene = native_scene_pending_ ? blend_newer_.scene : (native_camera_window_ ? blend_older_.scene : 0u);
    if (native_admission_trace_ && optional && scene &&
        (admission_trace_scene_ != scene || admission_trace_signal_ != needed ||
         admission_trace_ready_ != ready)) {
        admission_trace_scene_ = scene;
        admission_trace_signal_ = needed;
        admission_trace_ready_ = ready;
        std::fprintf(stderr, "[vk][native-admission] event=gpu_observe scene=%llu host_us=%lld required=%llu "
                             "completed=%llu guest_signal=%llu native_signal=%llu ready=%d pending=%d seq=%llu\n",
                     static_cast<unsigned long long>(admission_trace_scene_),
                     render_trace_us(std::chrono::steady_clock::now()), static_cast<unsigned long long>(needed),
                     static_cast<unsigned long long>(completed), static_cast<unsigned long long>(guest_slot_signal()),
                     static_cast<unsigned long long>(native_frame_signal()), ready, native_scene_pending_.has_value(),
                     static_cast<unsigned long long>(submit_sequence_));
    }
    return ready;
}

bool VkBackend::raw_slot_ready(int slot) const {
    if (slot < 0 || slot >= 3) return false;
    const SnapRawBuf &b = raw_ring_[slot];
    if (b.last_gpu_timeline == 0u || ctx_.graphics_timeline == VK_NULL_HANDLE) return true;
    std::uint64_t completed = 0u;
    if (vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &completed) != VK_SUCCESS) return false;
    return completed >= b.last_gpu_timeline;
}

int VkBackend::pick_ready_raw_slot(int exclude_a, int exclude_b) const {
    for (int offset = 0; offset < 3; ++offset) {
        const int s = (raw_next_slot_ + offset) % 3;
        if (s == exclude_a || s == exclude_b) continue;
        if (raw_slot_ready(s)) return s;
    }
    return -1;
}

bool VkBackend::prepare_snap_raw(SnapRawBuf &dst, std::size_t rbytes) {
    if (rbytes == 0) return false;
    if (dst.last_gpu_timeline != 0 && ctx_.query_timeline(ctx_.graphics_timeline) < dst.last_gpu_timeline) return false;
    if (dst.buffer.size < rbytes) {
        // The slot's last GPU use has completed, including when replacing its buffer.
        dst.buffer.destroy_now(ctx_);
        dst.last_gpu_timeline = 0;
        if (!dst.buffer.create(ctx_, "snapshot vertices", std::max(rbytes, std::size_t{4u << 20}),
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                               vk::upload_memory()))
            return false;
    }
    return dst.buffer.mapped && dst.buffer.address != 0;
}

bool VkBackend::upload_snap_raw(SnapRawBuf &dst, const std::vector<vk::RawGpuVertex> &verts,
                                const std::vector<vk::SkinGpuVertex> &skin_verts) {
    const std::size_t rbytes = verts.size() * sizeof(vk::RawGpuVertex);
    const std::size_t sbytes = skin_verts.size() * sizeof(vk::SkinGpuVertex);
    if (!prepare_snap_raw(dst, rbytes + sbytes)) return false;
    std::memcpy(dst.buffer.mapped, verts.data(), rbytes);
    if (sbytes > 0u) {
        std::memcpy(static_cast<std::uint8_t *>(dst.buffer.mapped) + rbytes, skin_verts.data(), sbytes);
        dst.skin_address = dst.buffer.address + rbytes;
    } else {
        dst.skin_address = 0u;
    }
    if (pace_trace_) pace_raw_bytes_ += rbytes + sbytes;
    return true;
}

void VkBackend::snapshot_soft_depth(RenderTarget &rt, std::uint32_t active_w, std::uint32_t active_h) {
    auto &images = scratch();
    if (rt.depth.image == VK_NULL_HANDLE || !ensure_recording()) return;
    end_render_pass();
    if (images.soft_depth_copy.image == VK_NULL_HANDLE ||
        images.soft_depth_copy.width != rt.depth.width || images.soft_depth_copy.height != rt.depth.height) {
        retire_image(images.soft_depth_copy);
        if (!images.soft_depth_copy.create(ctx_, &descriptors_, images.name, rt.depth.width, rt.depth.height, VK_FORMAT_D32_SFLOAT,
                                     VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                     VK_IMAGE_ASPECT_DEPTH_BIT)) {
            return;
        }
    }
    const std::uint32_t cw = active_w > 0u ? std::min(active_w, rt.depth.width) : rt.depth.width;
    const std::uint32_t ch = active_h > 0u ? std::min(active_h, rt.depth.height) : rt.depth.height;
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(images.soft_depth_copy, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageCopy cp{};
    cp.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    cp.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    cp.extent = {cw, ch, 1};
    vkCmdCopyImage(recording_cmd(), rt.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   images.soft_depth_copy.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
    transition_resource(images.soft_depth_copy, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
}

bool VkBackend::snapshot_water_bg(RenderTarget &rt, bool use_hdr, std::uint32_t active_w, std::uint32_t active_h) {
    auto &images = scratch();
    if (rt.depth.image == VK_NULL_HANDLE) return false;
    vk::Image &src_col = (use_hdr && images.hdr_color.image != VK_NULL_HANDLE) ? images.hdr_color : rt.color;
    if (src_col.image == VK_NULL_HANDLE || !ensure_recording()) return false;
    end_render_pass();

    const VkFormat col_fmt = src_col.format;
    // Half-res reflection snapshot & replay (4x lower fillrate/bandwidth, visually identical under water waves!).
    const std::uint32_t alloc_rw = std::max(1u, src_col.width / 2u);
    const std::uint32_t alloc_rh = std::max(1u, src_col.height / 2u);
    const std::uint32_t src_w = active_w > 0u ? std::min(active_w, src_col.width) : src_col.width;
    const std::uint32_t src_h = active_h > 0u ? std::min(active_h, src_col.height) : src_col.height;
    const std::uint32_t rw = std::max(1u, src_w / 2u);
    const std::uint32_t rh = std::max(1u, src_h / 2u);
    if (images.water_bg_color.image == VK_NULL_HANDLE || images.water_bg_color.width != alloc_rw ||
        images.water_bg_color.height != alloc_rh || images.water_bg_color.format != col_fmt) {
        retire_image(images.water_bg_color);
        if (!images.water_bg_color.create(ctx_, &descriptors_, images.name, alloc_rw, alloc_rh, col_fmt,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
    }
    if (images.water_bg_depth.image == VK_NULL_HANDLE || images.water_bg_depth.width != alloc_rw ||
        images.water_bg_depth.height != alloc_rh) {
        retire_image(images.water_bg_depth);
        if (!images.water_bg_depth.create(ctx_, &descriptors_, images.name, alloc_rw, alloc_rh, VK_FORMAT_D32_SFLOAT,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                    VK_IMAGE_ASPECT_DEPTH_BIT)) {
            return false;
        }
    }

    // Batch all 4 image transitions before and after the water blits into one vkCmdPipelineBarrier2 each.
    auto make_bar = [](vk::Image &res, VkImageLayout new_layout,
                       VkPipelineStageFlags2 src_stage, VkAccessFlags2 src_access,
                       VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
        VkImageMemoryBarrier2 b{};
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcStageMask = res.layout == VK_IMAGE_LAYOUT_UNDEFINED ? VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT : src_stage;
        b.srcAccessMask = res.layout == VK_IMAGE_LAYOUT_UNDEFINED ? 0u : src_access;
        b.dstStageMask = dst_stage;
        b.dstAccessMask = dst_access;
        b.oldLayout = res.layout;
        b.newLayout = new_layout;
        b.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.image = res.image;
        b.subresourceRange = {res.aspect, 0, res.mip_levels, 0, 1};
        res.layout = new_layout;
        return b;
    };
    {
        std::array<VkImageMemoryBarrier2, 4> pre{};
        std::uint32_t n = 0;
        auto push = [&](vk::Image &r, VkImageLayout nl, VkPipelineStageFlags2 ss, VkAccessFlags2 sa,
                        VkPipelineStageFlags2 ds, VkAccessFlags2 da) {
            if (r.image != VK_NULL_HANDLE && r.layout != nl) pre[n++] = make_bar(r, nl, ss, sa, ds, da);
        };
        push(src_col, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        push(images.water_bg_color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0u,
             VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        push(rt.depth, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
             VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT, VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
             VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        push(images.water_bg_depth, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
             VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, 0u,
             VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        if (n > 0) {
            const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, n, pre.data()};
            vkCmdPipelineBarrier2(recording_cmd(), &dep);
        }
    }

    VkImageBlit bl_c{};
    bl_c.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl_c.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    bl_c.srcOffsets[1] = {static_cast<std::int32_t>(src_w), static_cast<std::int32_t>(src_h), 1};
    bl_c.dstOffsets[1] = {static_cast<std::int32_t>(rw), static_cast<std::int32_t>(rh), 1};
    vkCmdBlitImage(recording_cmd(), src_col.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   images.water_bg_color.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl_c, VK_FILTER_LINEAR);

    VkImageBlit bl_d{};
    bl_d.srcSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    bl_d.dstSubresource = {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    bl_d.srcOffsets[1] = {static_cast<std::int32_t>(std::min(src_w, rt.depth.width)),
                          static_cast<std::int32_t>(std::min(src_h, rt.depth.height)), 1};
    bl_d.dstOffsets[1] = {static_cast<std::int32_t>(rw), static_cast<std::int32_t>(rh), 1};
    vkCmdBlitImage(recording_cmd(), rt.depth.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   images.water_bg_depth.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &bl_d, VK_FILTER_NEAREST);

    {
        const std::array<VkImageMemoryBarrier2, 4> post{{
            make_bar(images.water_bg_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            make_bar(images.water_bg_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                     VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                     VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT),
            make_bar(src_col, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                     VK_PIPELINE_STAGE_2_BLIT_BIT, 0u,
                     VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                     VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT),
            make_bar(rt.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                     VK_PIPELINE_STAGE_2_BLIT_BIT, 0u,
                     VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                     VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT),
        }};
        const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr,
                                   static_cast<std::uint32_t>(post.size()), post.data()};
        vkCmdPipelineBarrier2(recording_cmd(), &dep);
    }
    return images.water_bg_color.bindless_slot != 0u && images.water_bg_depth.bindless_slot != 0u;
}

std::uint32_t VkBackend::build_view_lights(
    const interpolation::Matrix &view_mat, const std::vector<SemanticPointLight> &vfx_lights,
    std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> &out_lights,
    const SemanticSceneFrame *scene_lights) const {
    if (!want_vk_effect(LiveSettings::kVkEffectDynamicLights)) return 0u;
    std::uint32_t count = 0u;
    auto push_world_light = [&](const SemanticPointLight &src) {
        if (count >= vk::LightingFrameInput::kMaxViewLights || src.intensity <= 0.01f || src.radius <= 1.0f) return;
        const float wx = src.world_pos[0], wy = src.world_pos[1], wz = src.world_pos[2];
        const float vx = view_mat[0] * wx + view_mat[4] * wy + view_mat[8] * wz + view_mat[12];
        const float vy = view_mat[1] * wx + view_mat[5] * wy + view_mat[9] * wz + view_mat[13];
        const float vz = view_mat[2] * wx + view_mat[6] * wy + view_mat[10] * wz + view_mat[14];
        // Cull lights well behind the camera or far beyond visible range.
        if (vz > src.radius || vz < -2500.0f) return;
        vk::ViewPointLight &dst = out_lights[count++];
        // Negate Y to match lighting_composite.comp's +Y-down screen-aligned view space.
        dst.pos_radius[0] = vx;
        dst.pos_radius[1] = -vy;
        dst.pos_radius[2] = vz;
        dst.pos_radius[3] = src.radius;
        dst.color_intensity[0] = std::pow(std::clamp(src.color[0], 0.0f, 1.0f), 2.2f);
        dst.color_intensity[1] = std::pow(std::clamp(src.color[1], 0.0f, 1.0f), 2.2f);
        dst.color_intensity[2] = std::pow(std::clamp(src.color[2], 0.0f, 1.0f), 2.2f);
        dst.color_intensity[3] = src.intensity;
    };
    for (const auto &l : vfx_lights) push_world_light(l);
    SemanticSceneFrame current_lights{};
    if (!scene_lights) {
        std::lock_guard<std::mutex> lock(live_->semantic_mutex);
        current_lights = live_->semantic_frame;
        scene_lights = &current_lights;
    }
    const auto count_lights = std::min<std::size_t>(scene_lights->light_count, scene_lights->lights.size());
    for (std::size_t i = 0; i < count_lights; ++i) push_world_light(scene_lights->lights[i]);
    return count;
}

void VkBackend::render_sun_shadow_pass(const interpolation::Matrix &view_mat, const vk::LightingFrameInput &light_in,
                                       const std::vector<vk::ShadowVertex> &verts,
                                       const std::vector<vk::ShadowBatch> &batches,
                                       const NativeRenderSample *native) {
    auto &sun_shadows = active_sun_shadows();
    // CSM and Hardware Ray-Traced shadows are strictly mutually exclusive: when RT shadows are active,
    // skip CSM completely so zero GPU time is spent rendering unused shadow maps.
    const bool rt_shadows_active = active_rt_shadows().ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing);
    if (rt_shadows_active || !sun_shadows.ready() || !want_vk_effect(LiveSettings::kVkEffectSunShadows) ||
        active_lighting().active_is_cave() || verts.empty() || batches.empty()) {
        sun_shadows.invalidate();
        return;
    }
    const auto trace_start = native && native_admission_trace_ ? std::chrono::steady_clock::now()
                                                               : std::chrono::steady_clock::time_point{};
    if (!ensure_recording()) return;
    end_render_pass();
    FrameSlice &f = recording_frame();
    const std::size_t vbytes = verts.size() * sizeof(vk::ShadowVertex);
    auto vsl = f.vertices.allocate(vbytes, 16);
    if (!vsl.ptr) {
        sun_shadows.invalidate();
        return;
    }
    std::memcpy(vsl.ptr, verts.data(), vbytes);
    if (native) blend_native_shadow_casters(verts, reinterpret_cast<vk::ShadowVertex *>(vsl.ptr), *native);
    const std::size_t nb = std::min<std::size_t>(batches.size(), 4096u); // ~400 KB of params at most; the village passes 512
    auto psl = f.params.allocate(nb * sizeof(vk::ShadowDrawParams), 16);
    if (!psl.ptr) {
        sun_shadows.invalidate();
        return;
    }
    float sun_dir[3]{};
    active_lighting().resolve_sun_dir_world(light_in, sun_dir);
    sun_shadows.render(recording_cmd(), ctx_, descriptors_, view_mat.data(), sun_dir, verts, batches,
                       vsl.buffer, vsl.offset, psl.ptr, psl.address, nb,
                       want_vk_effect(LiveSettings::kVkEffectSoftShadows));
    if (native && native_admission_trace_)
        std::fprintf(stderr, "[vk][native-shadow-record] scene=%llu batches=%zu bytes=%zu record_us=%lld\n",
                     static_cast<unsigned long long>(blend_older_.scene), nb, vbytes,
                     render_trace_us(std::chrono::steady_clock::now()) - render_trace_us(trace_start));
}

static constexpr std::size_t kLightingParamBytes =
    sizeof(vk::LightingComputeParams) * vk::LightingPipeline::kParamSlotsPerDispatch;

bool VkBackend::apply_post_3d(RenderTarget &rt, const vk::LightingFrameInput &in, bool use_hdr,
                              const vk::ViewPointLight *view_lights, std::uint32_t view_light_count,
                              const interpolation::Matrix *view_mat, bool force_skip_aa,
                              vk::LightingGpuTiming lighting_timing, vk::MappedRingBuffer::Slice reserved,
                              std::uint32_t active_w, std::uint32_t active_h) {
    lit_moonlit_ = false; // set again below when the lighting pass runs
    auto &sun_shadows = active_sun_shadows();
    auto &rt_shadows = active_rt_shadows();
    auto &images = scratch();
    if (!active_lighting().ready()) return !use_hdr;
    if (rt.color.image == VK_NULL_HANDLE || rt.depth.image == VK_NULL_HANDLE ||
        rt.color.bindless_slot == 0 || rt.depth.bindless_slot == 0) return !use_hdr;

    const std::uint32_t mask = live_->vulkan_effects_mask.load(std::memory_order_relaxed);
    constexpr std::uint32_t kNonFxaaLightingMask = LiveSettings::kVkEffectComputeMask & ~LiveSettings::kVkEffectFxaa;
    const bool want_lighting = live_->enhanced_lighting.load(std::memory_order_relaxed) &&
                               !active_lighting().active_is_ice_cave() &&
                               ((mask & kNonFxaaLightingMask) != 0u);
    // The AA pass is fused into the lighting pass, or runs alone when lighting is off for this frame.
    const int aa_mode = force_skip_aa ? LiveSettings::kAaOff : effective_aa_mode();
    const vk::AaPass aa = aa_mode == LiveSettings::kAaSmaa ? vk::AaPass::Smaa
                          : aa_mode == LiveSettings::kAaFxaa ? vk::AaPass::Fxaa
                                                             : vk::AaPass::None;
    if (use_hdr && !want_lighting) return false;
    const bool cues_alone = !want_lighting && vk::LightingPipeline::gathering_cue_spots(in) != 0u;
    if (!want_lighting && aa == vk::AaPass::None && !cues_alone) return !use_hdr;

    ScopedTimer prof_scope(prof_.enabled, prof_.light_ns);

    const bool has_stride_padding = (&rt != &interp_rt_);
    const auto gs = static_cast<std::uint32_t>(guest_scale());
    const std::uint32_t alloc_w = (has_stride_padding && rt.width > 480u && rt.color.width == rt.width * gs)
                                      ? (480u * gs)
                                      : rt.color.width;
    const std::uint32_t alloc_h = (has_stride_padding && rt.height > 272u && rt.color.height == rt.height * gs)
                                      ? (272u * gs)
                                      : rt.color.height;
    const std::uint32_t w = (!has_stride_padding && active_w > 0u) ? std::min(active_w, alloc_w) : alloc_w;
    const std::uint32_t h = (!has_stride_padding && active_h > 0u) ? std::min(active_h, alloc_h) : alloc_h;
    if (w < 64u || h < 64u) return !use_hdr;

    if (!ensure_recording()) return false;
    end_render_pass();

    FrameSlice &f = recording_frame();
    const float elapsed_sec = active_native_sample_ ? active_visual_time_sec_
                                                 : (static_cast<float>(frame_number_) * (1.0f / 30.0f));
    if (cues_alone) {
        const auto cue_params = f.params.allocate(sizeof(vk::GatheringCueParams), 16);
        if (!cue_params.ptr) return !use_hdr;
        transition_resource(rt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        transition_resource(rt.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        if (active_lighting().dispatch_gathering_cues(recording_cmd(), ctx_, descriptors_, rt.color.image,
                                                      rt.color.view, rt.depth.bindless_slot, w, h, in, cue_params.ptr,
                                                      cue_params.address, elapsed_sec, rt.color.format)) {
            rt.color.layout = VK_IMAGE_LAYOUT_GENERAL;
        }
    }
    if (want_lighting) {
        auto pslice = reserved.ptr ? reserved : f.params.allocate(kLightingParamBytes, 16);
        if (!pslice.ptr) return !use_hdr;

        std::uint32_t hdr_slot = 0u;
        VkImageView mat_view = VK_NULL_HANDLE;
        if (use_hdr) {
            if (!images.hdr_color.image || !images.hdr_color.bindless_slot) return false;
            transition_resource(images.hdr_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            hdr_slot = images.hdr_color.bindless_slot;
            if (images.mat_id.image != VK_NULL_HANDLE && images.mat_id.view != VK_NULL_HANDLE) {
                // Lighting reads this in compute, the gathering cues in a fragment shader.
                transition_resource(images.mat_id, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                    VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                mat_view = images.mat_id.view;
            }
        } else {
            transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        // Lighting samples depth in compute and the fire, weather and combat fragment shaders.
        transition_resource(rt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

        VkDeviceAddress lights_bda = 0;
        std::uint32_t light_cnt = 0;
        if (view_lights && view_light_count > 0u) {
            const std::uint32_t clamped = std::min<std::uint32_t>(
                view_light_count, static_cast<std::uint32_t>(vk::LightingFrameInput::kMaxViewLights));
            auto lslice = f.params.allocate(clamped * sizeof(vk::ViewPointLight), 16);
            if (lslice.ptr) {
                std::memcpy(lslice.ptr, view_lights, clamped * sizeof(vk::ViewPointLight));
                lights_bda = lslice.address;
                light_cnt = clamped;
            }
        }

        vk::LightingFrameInput fin = in;
        fin.frame_index = recording_native_ && native_lighting_ ? blend_older_.scene : frame_number_;
        fin.render_seq = active_render_seq_;
        float shadow_from_view[16]{};
        std::uint32_t shadow_slot = 0u;
        std::uint32_t rt_slot = 0u;
        if (view_mat != nullptr) {
            if (rt_shadows.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing)) {
                auto rtslice = f.params.allocate(sizeof(vk::RtShadowParams), 16);
                if (rtslice.ptr) {
                    float sun_dir[3]{};
                    active_lighting().resolve_sun_dir_world(fin, sun_dir);
                    // Probe GI (vkRtGi, needs RT): its debug views also run the probes with the toggle off.
                    // On native frames, render_native_scene() already dispatched update_gi() right after update_bvh()
                    // to overlap with 3D rasterization; only run it here if not yet dispatched.
                    const bool apply_gi = want_vk_effect(LiveSettings::kVkEffectRtGi);
                    if (!rt_shadows.has_pending_gi() && (apply_gi || vk::RayTracedShadows::gi_debug_view() != 0)) {
                        auto gislice = f.params.allocate(sizeof(vk::RtGiParams), 16);
                        if (gislice.ptr) {
                            vk::RtGiLight light{};
                            std::copy_n(sun_dir, 3, light.sun_dir_world);
                            light.sun = !active_lighting().active_is_cave();
                            active_lighting().gi_light(light.sun_rgb, light.sky_rgb);
                            light.strength = 0.8f;
                            light.apply = apply_gi;
                            // Per-pixel GI rays (vkRtGiContact): one noisy sample a frame, so only with the
                            // temporal filter.
                            light.rays = apply_gi && want_vk_effect(LiveSettings::kVkEffectRtGiContact) &&
                                         want_vk_effect(LiveSettings::kVkEffectTemporalFilter);
                            light.lights = view_lights;
                            light.light_count = view_lights != nullptr ? view_light_count : 0u;
                            lighting_timing.mark(recording_cmd(), vk::LightingGpuTiming::RtGi, false);
                            ctx_.checkpoint(recording_cmd(), vk::Context::Pass::Probes);
                            rt_shadows.update_gi(recording_cmd(), ctx_, descriptors_, descriptors_.set(),
                                                 active_rt_slot(), w, h, view_mat->data(), light, gislice.ptr,
                                                 gislice.address, alloc_w, alloc_h);
                            lighting_timing.mark(recording_cmd(), vk::LightingGpuTiming::RtGi, true);
                        }
                    }
                    lighting_timing.mark(recording_cmd(), vk::LightingGpuTiming::RtShadows, false);
                    fin.temporal_shadows = recording_native_ && native_prev_from_curr_.has_value() &&
                                           want_vk_effect(LiveSettings::kVkEffectTemporalFilter);
                    ctx_.checkpoint(recording_cmd(), vk::Context::Pass::Rays);
                    const bool want_rt_godrays =
                        want_vk_effect(LiveSettings::kVkEffectVolumetricFog) &&
                        active_lighting().active_mist_enabled(fin);
                    // A frame without HDR 3D has no material image: it reads "unknown" everywhere, so nothing reflects.
                    const VkImageView rt_mat_view = mat_view != VK_NULL_HANDLE
                        ? mat_view : active_lighting().ensure_fallback_mat_view(recording_cmd());
                    if (rt_shadows.trace(recording_cmd(), ctx_, descriptors_, descriptors_.set(), active_rt_slot(), w, h,
                                          rt.depth.bindless_slot, view_mat->data(), fin, sun_dir,
                                          active_lighting().active_is_cave(), want_rt_godrays,
                                          lights_bda, light_cnt, rtslice.ptr, rtslice.address,
                                          /*defer_post_barrier=*/true, rt_mat_view,
                                          active_lighting().active_weather_is_rain(), alloc_w, alloc_h)) {
                        rt_slot = rt_shadows.shadow_slot();
                        fin.rt_gi_slot = rt_shadows.gi_slot();
                        fin.rt_gi_params_bda = rt_shadows.gi_params_bda();
                        fin.rt_gi_rays = rt_shadows.gi_rays();
                        fin.rt_gi_w = rt_shadows.gi_width();
                        fin.rt_gi_h = rt_shadows.gi_height();
                        fin.rt_shadow_defer_img = rt_shadows.shadow_image();
                        fin.rt_gi_defer_img = rt_shadows.gi_image();
                        fin.rt_refl_slot = rt_shadows.refl_slot();
                        fin.rt_refl_defer_img = rt_shadows.refl_image();
                    }
                    lighting_timing.mark(recording_cmd(), vk::LightingGpuTiming::RtShadows, true);
                }
            }
            if (rt_slot == 0u && !active_lighting().active_is_cave() && sun_shadows.valid()) {
                sun_shadows.compute_shadow_from_view(view_mat->data(), shadow_from_view);
                shadow_slot = sun_shadows.map_slot();
            }
        }
        if (recording_native_ && pace_trace_ && blend_older_.scene % 30u == 0u) {
            std::fprintf(stderr, "[vk][native-shadow] scene=%llu rt=%d sun=%d rt_isolated=%d sun_isolated=%d\n",
                         static_cast<unsigned long long>(blend_older_.scene), rt_slot != 0u, shadow_slot != 0u,
                         &rt_shadows == &native_shadows_.rt, &sun_shadows == &native_shadows_.sun);
        }
        if (native_lighting_trace_) {
            float sun_dir[3]{};
            active_lighting().resolve_sun_dir_world(fin, sun_dir);
            std::fprintf(stderr,
                         "[vk][lighting-sun-source] scene=%llu native=%d zone=%d light0=%d "
                         "direction=(%.4f,%.4f,%.4f) sun=%d rt=%d\n",
                         static_cast<unsigned long long>(fin.frame_index), recording_native_,
                         active_lighting().active_zone(), fin.has_light0, sun_dir[0], sun_dir[1], sun_dir[2],
                         shadow_slot != 0u, rt_slot != 0u);
        }
        const bool had_water = main_has_water_;
        const bool had_poison_water = main_has_poison_water_;
        main_has_water_ = false;
        main_has_poison_water_ = false;
        const std::uint32_t soft_dslot = (images.soft_depth_copy.image != VK_NULL_HANDLE && images.soft_depth_copy.bindless_slot != 0)
                                             ? images.soft_depth_copy.bindless_slot
                                             : 0u;
        // The temporal filter reprojects with the camera change since the previous native frame; cuts and the
        // game's own frames have none, which restarts its history.
        std::optional<vk::TemporalReprojection> reproj;
        if (recording_native_ && native_prev_from_curr_) {
            const auto &m = *native_prev_from_curr_;
            auto &r = reproj.emplace();
            for (int row = 0; row < 3; ++row)
                for (int col = 0; col < 4; ++col) r.rows[row][col] = m[static_cast<std::size_t>(col * 4 + row)];
            if (std::fabs(native_prev_proj_[0]) > 1e-5f) r.prev_p00 = native_prev_proj_[0];
            if (std::fabs(native_prev_proj_[5]) > 1e-5f) r.prev_p11 = native_prev_proj_[5];
            auto &obj_motion = images.obj_motion;
            if (obj_motion_slot_ != 0u && obj_motion.bindless_slot == obj_motion_slot_) {
                transition_resource(obj_motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                r.obj_motion_slot = obj_motion_slot_;
                r.motion_image = obj_motion.image;
                r.motion_view = obj_motion.view;
            }
        }
        active_lighting().set_temporal_reprojection(reproj);
        active_lighting().set_far_shadow_slot(shadow_slot != 0u ? sun_shadows.far_slot() : 0u);
        if (recording_native_ && native_lighting_) {
            native_lighting_->set_shared_grade_lut(lighting_.grade_lut_slot());
        }
        if (active_lighting().dispatch(recording_cmd(), ctx_, descriptors_, rt.color.image, rt.color.view, rt.color.bindless_slot,
                               rt.depth.bindless_slot, w, h, fin, pslice.ptr, pslice.address, aa,
                               hdr_slot, lights_bda, light_cnt, shadow_slot,
                               shadow_slot != 0u ? shadow_from_view : nullptr, rt_slot,
                               view_mat != nullptr ? view_mat->data() : nullptr, elapsed_sec,
                               mat_view, soft_dslot, had_water, lighting_timing, had_poison_water,
                               rt.color.format, alloc_w, alloc_h)) {
            if (fin.rt_shadow_defer_img != VK_NULL_HANDLE) rt_shadows.mark_post_barrier_done();
            rt.color.layout = VK_IMAGE_LAYOUT_GENERAL;
            lit_moonlit_ = active_lighting().moonlit();
        } else {
            return !use_hdr;
        }
    } else if (aa != vk::AaPass::None) {
        auto pslice = f.params.allocate(sizeof(vk::LightingComputeParams), 16);
        if (!pslice.ptr) return !use_hdr;

        transition_resource(rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        if (active_lighting().dispatch_aa_only(recording_cmd(), ctx_, descriptors_, aa, rt.color.image, rt.color.view,
                                               w, h, pslice.ptr, pslice.address, lighting_timing, rt.color.format,
                                               alloc_w, alloc_h)) {
            rt.color.layout = VK_IMAGE_LAYOUT_GENERAL;
        }
    }
    return true;
}

void VkBackend::fill_motion_projection(vk::MotionVectorParams &mvp, std::uint32_t render_w, std::uint32_t render_h,
                                       float jx, float jy) const {
    // Unprojected with this native frame's projection and projected into the previous frame with that one's, so a
    // zoom is motion too.
    const auto scale = [](float v, float fallback) { return std::fabs(v) > 1e-5f ? v : fallback; };
    const auto &pr = native_proj_, &pp = native_prev_proj_;
    mvp.proj_info[0] = 1.0f / scale(pr[0], 1.35f);
    mvp.proj_info[1] = 1.0f / scale(pr[5], 2.40f);
    mvp.proj_info[2] = pr[10];
    mvp.proj_info[3] = pr[14];
    mvp.vz_and_size[0] = reversed_z_pass_ ? -std::fabs(last_light_in_.vz_scale) : std::fabs(last_light_in_.vz_scale);
    mvp.vz_and_size[1] = last_light_in_.vz_center;
    mvp.vz_and_size[2] = static_cast<float>(render_w);
    mvp.vz_and_size[3] = static_cast<float>(render_h);
    mvp.jitter_proj[0] = jx * 2.0f / static_cast<float>(render_w);
    mvp.jitter_proj[1] = jy * 2.0f / static_cast<float>(render_h);
    mvp.jitter_proj[2] = scale(pp[0], 1.35f);
    mvp.jitter_proj[3] = scale(pp[5], 2.40f);
}

bool VkBackend::run_fsr_upscale_pass(RenderTarget &rt, std::uint32_t render_w, std::uint32_t render_h,
                                     std::uint32_t alloc_w, std::uint32_t alloc_h,
                                     std::uint32_t disp_w, std::uint32_t disp_h, float jx, float jy,
                                     bool reset_history) {
    if (!upscaler_.ensure_context(ctx_, alloc_w, alloc_h, disp_w, disp_h)) return false;

    if (fsr_out_color_.image == VK_NULL_HANDLE || fsr_out_depth_.image == VK_NULL_HANDLE ||
        fsr_out_color_.width != disp_w || fsr_out_color_.height != disp_h) {
        retire_image(fsr_out_color_);
        retire_image(fsr_out_depth_);
        if (!fsr_out_color_.create(ctx_, &descriptors_, "upscaler out color", disp_w, disp_h, ctx_.scene_color_format(),
                                   VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                       VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                   VK_IMAGE_ASPECT_COLOR_BIT) ||
            !fsr_out_depth_.create(ctx_, nullptr, "upscaler out depth", disp_w, disp_h, VK_FORMAT_D32_SFLOAT,
                                   VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT, VK_IMAGE_ASPECT_DEPTH_BIT)) {
            retire_image(fsr_out_color_);
            retire_image(fsr_out_depth_);
            return false;
        }
    }

    FrameSlice &f = recording_frame();
    transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    auto mv_slice = f.params.allocate(sizeof(vk::MotionVectorParams), 16);
    if (!mv_slice.ptr) return false;

    const auto &pr = native_proj_;
    const float p11 = std::fabs(pr[5]) > 1e-5f ? pr[5] : 2.40f;
    vk::MotionVectorParams mvp{};
    fill_motion_projection(mvp, render_w, render_h, jx, jy);
    mvp.slots[0] = rt.depth.bindless_slot;
    mvp.slots[1] = render_w;
    mvp.slots[2] = render_h;

    // Reprojected with the camera change since the previous native frame; none resets the history.
    bool valid_mv = false;
    {
        reset_history = reset_history || !native_prev_from_curr_;
        if (!reset_history) {
            const auto &prev_from_curr = *native_prev_from_curr_;
            mvp.row0[0] = prev_from_curr[0]; mvp.row0[1] = prev_from_curr[4]; mvp.row0[2] = prev_from_curr[8];  mvp.row0[3] = prev_from_curr[12];
            mvp.row1[0] = prev_from_curr[1]; mvp.row1[1] = prev_from_curr[5]; mvp.row1[2] = prev_from_curr[9];  mvp.row1[3] = prev_from_curr[13];
            mvp.row2[0] = prev_from_curr[2]; mvp.row2[1] = prev_from_curr[6]; mvp.row2[2] = prev_from_curr[10]; mvp.row2[3] = prev_from_curr[14];
            valid_mv = true;
            auto &obj_motion = scratch().obj_motion;
            if (obj_motion_slot_ != 0u && obj_motion.bindless_slot == obj_motion_slot_) {
                transition_resource(obj_motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                    VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                mvp.obj_slots[0] = obj_motion_slot_;
            }
        }
    }
    mvp.slots[3] = valid_mv ? 1u : 0u;

    if (!upscaler_.dispatch_motion_vectors(recording_cmd(), ctx_, descriptors_.set(), mvp, mv_slice.ptr, mv_slice.address,
                                           alloc_w, alloc_h)) {
        return false;
    }

    transition_resource(fsr_out_color_, VK_IMAGE_LAYOUT_GENERAL,
                        VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);

    const float fov_y = 2.0f * std::atan(1.0f / std::max(std::fabs(p11), 0.1f));
    const float a_p = pr[10];
    const float b_p = pr[14];
    float z_near = 1.0f, z_far = 10000.0f;
    if (std::fabs(a_p - 1.0f) > 1e-4f && std::fabs(a_p + 1.0f) > 1e-4f && std::fabs(b_p) > 1e-4f) {
        const float n_cand = std::fabs(b_p / (a_p - 1.0f));
        const float f_cand = std::fabs(b_p / (a_p + 1.0f));
        if (n_cand > 0.01f && f_cand > n_cand + 1.0f && f_cand < 1e7f) {
            z_near = n_cand;
            z_far = f_cand;
        }
    }
    // Native frames arrive at a variable rate: give FSR the measured interval.
    float sub_ms = pacer_.capped() ? static_cast<float>(1000.0 / pacer_.cap_fps()) : 8.333f;
    const auto now = std::chrono::steady_clock::now();
    if (!reset_history && native_fsr_last_ != std::chrono::steady_clock::time_point{})
        sub_ms = std::clamp(std::chrono::duration<float, std::milli>(now - native_fsr_last_).count(), 1.0f, 50.0f);
    native_fsr_last_ = now;

    vk::UpscalerDispatchInput uin{};
    uin.cmd = recording_cmd();
    uin.color = rt.color.image;
    uin.color_format = rt.color.format;
    uin.depth = rt.depth.image;
    uin.depth_format = VK_FORMAT_D32_SFLOAT;
    uin.motion_vectors = upscaler_.mv_image();
    uin.motion_format = VK_FORMAT_R16G16_SFLOAT;
    uin.reactive = upscaler_.reactive_image(); // 0 everywhere unless the native pass wrote object motion
    uin.output = fsr_out_color_.image;
    uin.output_format = fsr_out_color_.format;
    uin.render_w = render_w;
    uin.render_h = render_h;
    uin.alloc_render_w = alloc_w;
    uin.alloc_render_h = alloc_h;
    uin.display_w = disp_w;
    uin.display_h = disp_h;
    uin.jitter_x = jx;
    uin.jitter_y = jy;
    uin.mv_scale_x = static_cast<float>(render_w);
    uin.mv_scale_y = static_cast<float>(render_h);
    uin.frame_time_ms = sub_ms;
    uin.camera_near = z_near;
    uin.camera_far = z_far;
    uin.camera_fov_y_rad = fov_y;
    uin.sharpness = upscaler_.sharpness();
    uin.enable_sharpening = upscaler_.sharpness() > 0.01f;
    uin.reset = reset_history;

    ctx_.checkpoint(recording_cmd(), vk::Context::Pass::Upscale);
    if (!upscaler_.dispatch(uin)) return false;
    fsr_out_color_.layout = VK_IMAGE_LAYOUT_GENERAL;
    return true;
}

bool VkBackend::render_scene_sample(float phase, NativeRenderSample &native) {
    auto &sun_shadows = active_sun_shadows();
    auto &rt_shadows = active_rt_shadows();
    const bool isolated_sun = &sun_shadows == &native_shadows_.sun;
    const bool isolated_rt = &rt_shadows == &native_shadows_.rt;
    auto &images = scratch();
    const auto now = std::chrono::steady_clock::now();
    // Native frames own the placement output of their slot; without native slots the shared effect slot does.
    const int placement_slot = recording_native_ ? native_slot_ : effect_slot_ & 1;
    if (test_render_stall_ms_ > 0 && last_present_wall_.time_since_epoch().count() != 0 &&
        (now - last_present_wall_) < std::chrono::milliseconds(test_render_stall_ms_)) {
        ++pace_stall_skips_;
        return false;
    }
    if (graphics_failed_ || now < present_retry_ || (submitted_image_ && !fg_render_ahead()) || fg_backlogged() ||
        !gpu_frame_slot_ready(true, placement_slot)) {
        return false;
    }
    if (prof_.enabled) ++prof_.interp_calls;
    ScopedTimer prof_scope(prof_.enabled, prof_.interp_ns);
    auto *old_raw = recording_on_native_worker_ ? &native_raw_
                  : raw_old_slot_ >= 0 ? &raw_ring_[raw_old_slot_] : nullptr;
    if (blend_older_.raw_verts.empty() || !old_raw || old_raw->buffer.empty()) {
        // No retained scene to draw: show the latest rendered frame again.
        if (last_shown_slot_ != 0)
            return show_to_swapchain(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                                     {SampleKind::Repeat, last_shown_scene_}, true);
        return false;
    }
    SnapRawBuf &cur_old_buf = *old_raw;
    SnapRawBuf *cur_new_buf_ptr = nullptr;
    // Native objects are drawn back from the newest scene toward their previous-scene partners by this weight.
    // Paired even at the newest endpoint (weight 0), so the frame still knows where its objects were before.
    const bool native_paired = recording_on_native_worker_ && native_pair_scene_ != 0u &&
                               native_pair_scene_ == native_raw_prev_scene_ && !native_raw_prev_.buffer.empty();
    const float native_back = native_paired ? std::clamp(1.0f - phase, 0.0f, 1.0f) : 0.0f;
    if (native_paired) cur_new_buf_ptr = &native_raw_prev_;
    native_back_ = native_back;
    struct AnimPhaseScope {
        float &dst_phase;
        float &dst_vtime;
        std::uint64_t &dst_rseq;
        bool &dst_native;
        float previous_phase, previous_time;
        std::uint64_t previous_sequence;
        bool previous_native;
        AnimPhaseScope(float &dp, float &dt, std::uint64_t &dr, bool &dn, float phase, std::uint64_t sequence,
                       const NativeRenderSample &native)
            : dst_phase(dp), dst_vtime(dt), dst_rseq(dr), dst_native(dn),
              previous_phase(dp), previous_time(dt), previous_sequence(dr), previous_native(dn) {
            dst_phase = std::clamp(phase, 0.0f, 1.0f);
            dst_vtime = static_cast<float>(native.visual_time_sec);
            dst_rseq = sequence;
            dst_native = true;
        }
        ~AnimPhaseScope() {
            dst_phase = previous_phase;
            dst_vtime = previous_time;
            dst_rseq = previous_sequence;
            dst_native = previous_native;
        }
    } anim_phase_scope(active_anim_phase_, active_visual_time_sec_, active_render_seq_, active_native_sample_,
                       phase, pacer_.render_seq_id(), native);

    // Defer the cross-submit barrier past place_v2, water_plane and update_bvh so frame N+1's geometry
    // placement and dynamic BVH build overlap frame N's post-processing, SMAA and swapchain blit.
    if (!ensure_recording(/*defer_cross_submit=*/true)) return false;
    end_render_pass();
    struct HudLayerScope {
        bool &pass;
        std::uint32_t &slot;
        explicit HudLayerScope(bool &p, std::uint32_t &s) noexcept : pass(p), slot(s) {
            pass = false;
            slot = 0u;
        }
        ~HudLayerScope() noexcept {
            pass = false;
            slot = 0u;
        }
    } hud_layer_scope(hud_layer_pass_, pending_hud_slot_);

    const bool time_gpu = recording_on_native_worker_ && native_gpu_queries_;
    const bool time_passes = time_gpu && native_pass_timing_;
    const std::uint32_t query_base = native_gpu_query_base();
    const auto mark_pass = [&](NativeGpuTimestamp mark) {
        if (time_passes)
            vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, native_gpu_queries_,
                                 query_base + mark);
    };
    if (time_gpu) {
        vkCmdResetQueryPool(recording_cmd(), native_gpu_queries_, query_base, time_passes ? kGpuAsyncTimestamps : 2u);
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, native_gpu_queries_,
                             query_base + kGpuFrameBegin);
    }

    if (upscaler_.library_loaded()) {
        const auto want_mode = static_cast<vk::UpscalerMode>(
            LiveSettings::normalize_upscaler(live_->upscaler_mode.load(std::memory_order_relaxed)));
        const auto want_qual =
            static_cast<vk::UpscalerQuality>(std::clamp(live_->fsr_quality.load(std::memory_order_relaxed), 0, 5));
        if (want_mode != upscaler_.mode() || want_qual != upscaler_.quality()) {
            reset_resolution_history();
            upscaler_.set_mode(want_mode);
            upscaler_.set_quality(want_qual);
            std::fprintf(stderr, "[vk][resolution] scale=%d upscaler=%d quality=%d\n",
                         scale_, static_cast<int>(want_mode), static_cast<int>(want_qual));
        }
    }

    native_prev_from_curr_.reset();
    {
        interpolation::Matrix inverse_view;
        if (native_history_valid_ && interpolation::affine_inverse(native.sampled_view, inverse_view)) {
            const auto prev_from_curr = interpolation::multiply(native_history_view_, inverse_view);
            const interpolation::CutThresholds cut{};
            const auto angle = interpolation::rotation_angle_degrees(native_history_view_, native.sampled_view);
            const auto distance = std::hypot(prev_from_curr[12], prev_from_curr[13], prev_from_curr[14]);
            if (angle <= cut.max_camera_angle_degrees && distance <= cut.max_camera_distance)
                native_prev_from_curr_ = prev_from_curr;
        }
        // A zoom changes the projection between native frames: the camera draws use the sampled one.
        std::array<float, 16> frame_proj{};
        if (native.current_projection) frame_proj = native.sampled_projection;
        else std::copy_n(blend_older_.light_in.proj, 16, frame_proj.begin());
        native_prev_proj_ = native_history_valid_ ? native_proj_ : frame_proj;
        native_proj_ = frame_proj;
        native_history_view_ = native.sampled_view;
        native_history_valid_ = true;
    }

    struct ReversedZPass {
        bool &flag;
        ~ReversedZPass() { flag = false; }
    } reversed_z_scope{reversed_z_pass_};
    reversed_z_pass_ = true;

    // Native 3D renders directly to exact PC display resolutions (adapting width on widescreen/ultrawide)
    // with zero PSP 512-stride or 1088-row padding. When FSR4 is enabled, this is FSR4's output resolution.
    // Under Dynamic Resolution Scaling (DRS), all render targets stay allocated at ceiling (max_rw, max_rh)
    // and only the active viewport sub-rect [0, pw) x [0, ph) scales frame-to-frame (zero reallocation).
    const float wide = live_->wide_aspect.load(std::memory_order_relaxed);
    const Resolution nat_res = native_resolution(scale_, wide);
    const bool use_fsr = upscaler_.active() && nat_res.width >= 480 && nat_res.height >= 272;
    live_->perf.upscaling.store(use_fsr, std::memory_order_relaxed);
    const std::uint32_t nat_w = static_cast<std::uint32_t>(nat_res.width);
    const std::uint32_t nat_h = static_cast<std::uint32_t>(nat_res.height);
    std::uint32_t disp_w = 0, disp_h = 0;
    std::uint32_t max_rw = nat_w, max_rh = nat_h;
    if (use_fsr) {
        disp_w = nat_w;
        disp_h = nat_h;
        auto [rw, rh] = upscaler_.render_resolution(disp_w, disp_h);
        max_rw = rw;
        max_rh = rh;
    }
    std::uint32_t pw = max_rw;
    std::uint32_t ph = max_rh;
    if (live_->dynamic_res.load(std::memory_order_relaxed)) {
        const float min_scale =
            static_cast<float>(LiveSettings::normalize_dynamic_res_min(
                live_->dynamic_res_min.load(std::memory_order_relaxed))) * 0.01f;
        // FSR4 supports at most 3.0x upscaling per axis; enforce a 4-px aligned floor above disp / 3.
        const std::uint32_t fsr_min_w = use_fsr ? std::max(64u, (disp_w + 2u) / 3u) : 64u;
        const std::uint32_t fsr_min_h = use_fsr ? std::max(64u, (disp_h + 2u) / 3u) : 64u;
        auto [aw, ah] = drs_.resolve_extent(max_rw, max_rh, min_scale, fsr_min_w, fsr_min_h);
        pw = aw;
        ph = ah;
    }
    const std::uint32_t fsr_render_w = use_fsr ? pw : 0u;
    const std::uint32_t fsr_render_h = use_fsr ? ph : 0u;

    if (interp_rt_.color.image == VK_NULL_HANDLE || interp_rt_.depth.image == VK_NULL_HANDLE ||
        interp_rt_.color.width != max_rw || interp_rt_.color.height != max_rh) {
        reset_resolution_history();
        retire_image(interp_rt_.color);
        retire_image(interp_rt_.depth);
        interp_rt_.width = blend_older_.width;
        interp_rt_.height = blend_older_.height;
        interp_rt_.stride = blend_older_.width;
        if (!interp_rt_.color.create(ctx_, &descriptors_, "interp target color", max_rw, max_rh, ctx_.scene_color_format(),
                                     VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                         VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                     VK_IMAGE_ASPECT_COLOR_BIT) ||
            !interp_rt_.depth.create(ctx_, &descriptors_, "interp target depth", max_rw, max_rh, VK_FORMAT_D32_SFLOAT,
                                     VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                         VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                                     VK_IMAGE_ASPECT_DEPTH_BIT)) {
            retire_image(interp_rt_.color);
            retire_image(interp_rt_.depth);
            return false;
        }
    }
    interp_rt_.address = blend_older_.shown_addr;

    // Object motion (frame generation, FSR; the temporal filter reuses it when present): how much further back toward the previous scene the last native
    // frame drew the paired objects. Frames of one scene differ by their phases; the next scene adds one whole step.
    // A frame drawn unpaired showed its scene's newest endpoint, phase 1.
    // The temporal filter alone does not pay for the extra 3D target (+0.34 ms): it reprojects with the camera only.
    const bool want_obj_motion = (use_fsr || frame_gen_active()) && native_prev_from_curr_.has_value();
    // Past the previous scene's pose (a frame drawn in the scene before) the objects were on that scene's own path
    // (native_prior_pairs_). Over more than two scenes nothing is known, and frame generation shows the new frame alone.
    float obj_motion_dphase = 0.0f;
    fg_motion_known_ = true;
    if (want_obj_motion && native_paired) {
        const float step = phase + static_cast<float>(blend_older_.scene - native_motion_scene_) - native_motion_phase_;
        fg_motion_known_ = step <= 2.0f;
        if (fg_motion_known_) obj_motion_dphase = std::max(step, 0.0f);
    }
    native_motion_scene_ = blend_older_.scene;
    native_motion_phase_ = native_paired ? phase : 1.0f;

    float fsr_jx = 0.0f, fsr_jy = 0.0f;
    float jitter_x_ndc = 0.0f, jitter_y_ndc = 0.0f, mip_lod_bias = 0.0f;
    if (use_fsr) {
        upscaler_.jitter_offset(fsr_jitter_idx_++, fsr_render_w, disp_w, fsr_jx, fsr_jy);
        const float vp_w = static_cast<float>(fsr_render_w) * static_cast<float>(blend_older_.width) / 480.0f;
        const float vp_h = static_cast<float>(fsr_render_h) * static_cast<float>(blend_older_.height) / 272.0f;
        jitter_x_ndc = fsr_jx * 2.0f / vp_w;
        jitter_y_ndc = fsr_jy * 2.0f / vp_h;
        mip_lod_bias = vk::VkUpscaler::mip_lod_bias(fsr_render_w, disp_w);
    }

    // 1. Build per-draw interpolated DrawTransform array from precomputed per-frame invariants.
    FrameSlice &f = recording_frame();
    const std::size_t ndraws = blend_older_.summaries.size();
    const bool time_draw_cpu = native_draw_cpu_trace_ && recording_on_native_worker_;
    const bool time_placement = time_draw_cpu || frame_trace_;
    const auto placement_start = time_placement ? std::chrono::steady_clock::now()
                                                : std::chrono::steady_clock::time_point{};
    const auto discard_sample = [&](const char *reason) {
        if (incomplete_frames_++ < 8u)
            std::fprintf(stderr, "[vk] discarded incomplete native scene %llu (%s)\n",
                         static_cast<unsigned long long>(blend_older_.scene), reason);
        native_history_valid_ = false;
        fsr_need_reset_ = true;
        submit_recorded_without_present();
        return false;
    };

    // Reserve the final HDR conversion and flat geometry before optional bone and shadow uploads.
    const bool want_hdr = want_enhanced_3d_hdr();
    const auto lighting_params = want_hdr ? f.params.allocate(kLightingParamBytes) : vk::MappedRingBuffer::Slice{};
    if (want_hdr && !lighting_params.ptr) return discard_sample("lighting parameters");
    VkBuffer flat_vb = VK_NULL_HANDLE;
    VkDeviceSize flat_base_off = 0;
    const bool flat_uploaded = !blend_older_.flat_verts.empty();
    if (flat_uploaded) {
        const std::size_t bytes = blend_older_.flat_verts.size() * sizeof(GpuVertex);
        const auto vertices = f.vertices.allocate(bytes);
        if (!vertices.ptr) return discard_sample("flat vertices");
        std::memcpy(vertices.ptr, blend_older_.flat_verts.data(), bytes);
        if (pace_trace_) pace_flat_bytes_ += bytes;
        flat_vb = vertices.buffer;
        flat_base_off = vertices.offset;
    }

    // One for each distinct view, projection and viewport, then one for each paired draw (PreparedScene).
    const std::size_t shared_transforms = prepared_.shared.size();
    const std::size_t transform_count = shared_transforms + native_pairs_.size();
    const auto tslice = f.params.allocate(transform_count * sizeof(vk::DrawTransform), 16);
    const auto index_slice = f.params.allocate(ndraws * sizeof(std::uint32_t), 16);
    if (!tslice.ptr || !index_slice.ptr) {
        if (prof_.enabled) ++prof_.repeated_transform_frames;
        return discard_sample("draw transforms");
    }
    std::memcpy(index_slice.ptr, prepared_.transform_of.data(), ndraws * sizeof(std::uint32_t));
    auto *transforms = reinterpret_cast<vk::DrawTransform *>(tslice.ptr);
    const interpolation::Matrix &cam_rt = native.camera_delta;
    float identity_3x4[12];
    pack_3x4(interpolation::identity(), identity_3x4);

    // Capture the EXACT interpolated world->view matrix & projection that `place_v2.comp` actually uses
    // to rasterize the terrain into `interp_rt_.depth` (eliminates any phase=0 vs phase>0 camera desync!).
    bool has_exact_terrain_view = false;
    interpolation::Matrix exact_terrain_view{interpolation::identity()};
    float exact_terrain_proj[16]{};
    float exact_terrain_vz_scale = 32767.5f;
    float exact_terrain_vz_center = 32767.5f;
    const auto mul_cam_row3x4 = [](const interpolation::Matrix &cam, const float b[12], float out[12]) noexcept {
        for (int r = 0; r < 3; ++r) {
            const float c0 = cam[r], c1 = cam[4 + r], c2 = cam[8 + r], c3 = cam[12 + r];
            out[r * 4 + 0] = c0 * b[0] + c1 * b[4] + c2 * b[8];
            out[r * 4 + 1] = c0 * b[1] + c1 * b[5] + c2 * b[9];
            out[r * 4 + 2] = c0 * b[2] + c1 * b[6] + c2 * b[10];
            out[r * 4 + 3] = c0 * b[3] + c1 * b[7] + c2 * b[11] + c3;
        }
    };

    // The last native frame's blend weight toward the previous scene; past 1 it was drawn in that scene, between it and
    // the one before: there each object's weight on its own path is `before_tick`.
    const float back_prev = native_back + obj_motion_dphase;
    const float before_tick = back_prev - 1.0f;
    const auto cam_prior = interpolation::multiply(cam_rt, native_pair_camera_);

    // The bones a paired skinned draw is blended from. Draws in a run with the same ones share a GPU palette.
    struct PaletteSource {
        std::uint32_t bones = PreparedDraw::kUnpaired, prior_bones = PreparedDraw::kUnpaired;
        bool has_prior = false;
        bool operator==(const PaletteSource &) const = default;
    };
    const auto palette_source = [&](const NativePair &pair) {
        const NativePair *prior = before_tick > 0.0f ? native_prior_pair(pair) : nullptr;
        return PaletteSource{pair.bones, prior ? prior->bones : PreparedDraw::kUnpaired, prior != nullptr};
    };
    vk::BonePaletteGpu *bone_palettes = nullptr;
    VkDeviceAddress bone_palettes_addr = 0u;
    std::uint32_t bone_palette_idx = 0u;
    if (native_paired && cur_old_buf.skin_address != 0u) {
        std::uint32_t runs = 0u;
        PaletteSource last{};
        for (const auto &pair : native_pairs_) {
            if (pair.bones == PreparedDraw::kUnpaired) continue;
            const auto source = palette_source(pair);
            runs += runs == 0u || source != last;
            last = source;
        }
        const auto bslice = runs ? f.params.allocate(runs * sizeof(vk::BonePaletteGpu), 16) : vk::MappedRingBuffer::Slice{};
        if (bslice.ptr) {
            bone_palettes = reinterpret_cast<vk::BonePaletteGpu *>(bslice.ptr);
            bone_palettes_addr = bslice.address;
        }
    }
    PaletteSource last_source{};
    std::uint32_t last_palette = PreparedDraw::kUnpaired; // unpaired: those bones cannot be blended

    // Writes the transform of draw `i`, moved by `pair` if it has one.
    const auto place = [&](std::size_t i, const NativePair *pair, vk::DrawTransform &tr) {
        const auto &older = blend_older_.summaries[i];
        std::copy_n(identity_3x4, 12, tr.mv_prev);
        const bool use_camera = older.eligible;
        auto used_world_to_eye = use_camera ? interpolation::multiply(cam_rt, older.view) : older.view;
        tr.pair_info[2] = 0u;
        bool used_bone_slerp = false;
        if (pair && pair->eye_fixed) {
            used_world_to_eye = older.view;
            pack_3x4(used_world_to_eye, tr.mv_old);
            pack_3x4(used_world_to_eye, tr.mv_new);
            interpolation::Matrix curr_from_prev{};
            if (native_prev_from_curr_ && interpolation::affine_inverse(*native_prev_from_curr_, curr_from_prev))
                pack_3x4(curr_from_prev, tr.mv_prev);
        } else if (pair && pair->has_vertex_pair) {
            pack_3x4(used_world_to_eye, tr.mv_old);
            pack_3x4(interpolation::multiply(cam_rt, pair->prev_view), tr.mv_new);
            tr.pair_info[2] = 1u;
            if (pair->bones != PreparedDraw::kUnpaired && bone_palettes) {
                if (const auto source = palette_source(*pair); source != last_source) {
                    last_source = source;
                    // Built here and copied once: the upload memory is write-combined, so reading it back is very slow.
                    vk::BonePaletteGpu palette{};
                    const bool need_prev = want_obj_motion && obj_motion_dphase > 0.0f;
                    const auto &both = native_pair_bones_[pair->bones];
                    const PairBones *prior = source.prior_bones != PreparedDraw::kUnpaired
                                                 ? &native_prior_pair_bones_[source.prior_bones] : nullptr;
                    if (prior && prior->count != both.count) prior = nullptr;
                    // Without a pair of its own the last frame held it at its scene's pose.
                    const float held_prev = before_tick > 0.0f && !source.has_prior ? 1.0f : back_prev;
                    bool ok = true;
                    for (std::uint8_t b = 0; b < both.count; ++b) {
                        float eye_b[12]{};
                        if (!bones::slerp_bone_row_major(both.older[b], both.newer[b], native_back, eye_b)) {
                            ok = false;
                            break;
                        }
                        mul_cam_row3x4(cam_rt, eye_b, palette.curr[b]);
                        float prev_b[12]{};
                        if (need_prev && prior &&
                            bones::slerp_bone_row_major(prior->older[b], prior->newer[b], before_tick, prev_b)) {
                            mul_cam_row3x4(cam_prior, prev_b, palette.prev[b]);
                        } else if (need_prev &&
                                   bones::slerp_bone_row_major(both.older[b], both.newer[b], held_prev, prev_b)) {
                            mul_cam_row3x4(cam_rt, prev_b, palette.prev[b]);
                        } else {
                            std::copy_n(palette.curr[b], 12, palette.prev[b]);
                        }
                    }
                    last_palette = ok ? bone_palette_idx++ : PreparedDraw::kUnpaired;
                    if (ok) std::memcpy(&bone_palettes[last_palette], &palette, sizeof(palette));
                }
                if (last_palette != PreparedDraw::kUnpaired) {
                    tr.pair_info[2] = 1u | 2u | (last_palette << 8u);
                    tr.pair_info[3] = pair->skin_start;
                    used_bone_slerp = true;
                }
            }
        } else if (pair && (pair->has_rigid || pair->has_inv_world_old)) {
            const auto object = pair->has_rigid
                ? interpolation::multiply(interpolation::rigid_at(pair->rm, native_back), older.view)
                : interpolation::multiply(interpolation::blend_affine(pair->eye_old, pair->eye_new, native_back),
                                          pair->inv_world_old);
            used_world_to_eye = interpolation::multiply(cam_rt, object);
            pack_3x4(used_world_to_eye, tr.mv_old);
            pack_3x4(used_world_to_eye, tr.mv_new);
            interpolation::Matrix eye_to_world{};
            if (obj_motion_dphase > 0.0f && interpolation::affine_inverse(used_world_to_eye, eye_to_world)) {
                // The same object one frame earlier, under the current camera.
                const NativePair *prior =
                    before_tick > 0.0f && pair->has_inv_world_old ? native_prior_pair(*pair) : nullptr;
                interpolation::Matrix prev_to_eye;
                if (prior) {
                    const auto eye = prior->has_rigid
                        ? interpolation::multiply(interpolation::rigid_at(prior->rm, before_tick), prior->eye_old)
                        : interpolation::blend_affine(prior->eye_old, prior->eye_new, before_tick);
                    prev_to_eye = interpolation::multiply(interpolation::multiply(cam_prior, eye), pair->inv_world_old);
                } else {
                    const float held_prev = std::min(back_prev, 1.0f); // unpaired there: held at its scene's pose
                    prev_to_eye = interpolation::multiply(
                        cam_rt, pair->has_rigid
                                    ? interpolation::multiply(interpolation::rigid_at(pair->rm, held_prev), older.view)
                                    : interpolation::multiply(
                                          interpolation::blend_affine(pair->eye_old, pair->eye_new, held_prev),
                                          pair->inv_world_old));
                }
                pack_3x4(interpolation::multiply(prev_to_eye, eye_to_world), tr.mv_prev);
            }
        } else {
            pack_3x4(used_world_to_eye, tr.mv_old);
            pack_3x4(used_world_to_eye, tr.mv_new);
        }
        const bool zoomed = use_camera && native.current_projection &&
            std::equal(older.projection.begin(), older.projection.end(), native.current_projection->begin(),
                       [](float a, float b) { return std::fabs(a - b) <= 0.0001f * std::max(1.0f, std::fabs(b)); });
        const auto &projection = zoomed ? native.sampled_projection : older.projection;
        std::copy_n(projection.data(), 16, tr.proj);
        const auto &pd = prepared_.draws[i];
        tr.pair_info[0] = pd.old_start;
        tr.pair_info[1] = pd.new_start;
        if (!used_bone_slerp) tr.pair_info[3] = pd.max_deform_bits;
        set_placement_viewport(tr, blend_older_.viewports[i], /*reversed_z=*/true);
        return PlacedView{used_world_to_eye, &projection};
    };
    placed_views_.clear();
    for (std::size_t t = 0; t < shared_transforms; ++t) {
        vk::DrawTransform tr{};
        placed_views_.push_back(place(prepared_.shared[t], nullptr, tr));
        std::memcpy(&transforms[t], &tr, sizeof(tr));
    }
    for (std::size_t p = 0; p < native_pairs_.size(); ++p) {
        const auto &pair = native_pairs_[p];
        vk::DrawTransform tr{};
        placed_views_.push_back(place(pair.draw, native_paired ? &pair : nullptr, tr));
        std::memcpy(&transforms[shared_transforms + p], &tr, sizeof(tr));
    }
    if (prepared_.terrain_draw < ndraws) {
        const auto &view = placed_views_[prepared_.transform_of[prepared_.terrain_draw]];
        const auto &vp = blend_older_.viewports[prepared_.terrain_draw];
        has_exact_terrain_view = true;
        exact_terrain_view = view.to_eye;
        std::copy_n(view.projection->data(), 16, exact_terrain_proj);
        exact_terrain_vz_scale = vp[2];
        exact_terrain_vz_center = vp[5];
    }

    const auto placement_elapsed = time_placement ? std::chrono::steady_clock::now() - placement_start
                                                 : std::chrono::steady_clock::duration{};
    if (frame_trace_) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(placement_elapsed);
        std::fprintf(stderr, "[vk][native-placement] scene=%llu finalize_us=%lld\n",
                     static_cast<unsigned long long>(blend_older_.scene),
                     static_cast<long long>(us.count()));
    }

    // 2. GPU Compute: dual-stream per-vertex interpolation + Sutherland-Hodgman near-plane clipping!
    const std::uint32_t raw_count = static_cast<std::uint32_t>(blend_older_.raw_verts.size());
    const VkDeviceAddress new_addr = cur_new_buf_ptr ? cur_new_buf_ptr->buffer.address : 0;
    if (!interpolator_.reserve(ctx_, retirer_, placement_slot, raw_count, vk::after_recording(ctx_)))
        return discard_sample("placement output");
    if (time_gpu && time_passes)
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, native_gpu_queries_,
                             query_base + kGpuPlacementBegin);
    interpolator_.dispatch_place_v2(recording_cmd(), placement_slot, cur_old_buf.buffer.address, new_addr, tslice.address,
                                    index_slice.address, raw_count,
                                    native_back, want_obj_motion,
                                    obj_motion_dphase, cur_old_buf.skin_address, bone_palettes_addr);
    if (time_gpu && time_passes)
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, native_gpu_queries_,
                             query_base + kGpuPlacementEnd);
    f.placement_output = placement_slot;
    cur_old_buf.last_gpu_timeline = vk::after_recording(ctx_);
    if (cur_new_buf_ptr) cur_new_buf_ptr->last_gpu_timeline = vk::after_recording(ctx_);

    // 3. Render interpolated 3D + 2D batches into interp_rt_ via Dynamic Rendering.
    const int aa = effective_aa_mode();
    bool pass_hdr = want_hdr && ensure_hdr_targets(max_rw, max_rh);

    // Update Partitioned RT BVH (static BLAS cached once per zone; dynamic character BLAS smoothly interpolated
    // every native frame so hunter/monster shadows glide with zero 30 Hz vibration!), OR render the
    // 2048x2048 Sun Shadow Map once per 30 Hz game frame (phase <= 0).
    // IMPORTANT: Use the EXACT interpolated terrain `world->eye` matrix & projection captured from the
    // `place_v2.comp` transform loop above so RT world-position reconstruction matches `interp_rt_.depth`
    // identically on every native frame of a tick, whatever its phase — zero 30 Hz shadow oscillation!
    const interpolation::Matrix interp_view = has_exact_terrain_view ? exact_terrain_view : native.sampled_view;
    vk::LightingFrameInput interp_light_in = blend_older_.light_in;
    if (interp_light_in.fog_camera.valid) {
        interp_light_in.fog_camera.world_to_eye =
            interpolation::multiply(cam_rt, interp_light_in.fog_camera.world_to_eye);
    }
    if (has_exact_terrain_view) {
        std::copy_n(exact_terrain_proj, 16, interp_light_in.proj);
        interp_light_in.vz_scale = exact_terrain_vz_scale;
        interp_light_in.vz_center = exact_terrain_vz_center;
    }
    // Negative vz_scale signals Reversed-Z D32_SFLOAT (near=1.0, far=0.0) to depth_common.glsl across all passes.
    interp_light_in.vz_scale = -std::fabs(interp_light_in.vz_scale);
    const float *m = interp_view.data();
    interp_light_in.view_rot[0] = m[0]; interp_light_in.view_rot[1] = m[4]; interp_light_in.view_rot[2] = m[8];
    interp_light_in.view_rot[3] = m[1]; interp_light_in.view_rot[4] = m[5]; interp_light_in.view_rot[5] = m[9];
    interp_light_in.view_rot[6] = m[2]; interp_light_in.view_rot[7] = m[6]; interp_light_in.view_rot[8] = m[10];
    interp_light_in.has_view_rot = true;
    // Each shared transform's frustum in its draws' own raw coordinates: the game's world, or its eye space where the
    // game folds the camera into every world matrix (quests).
    auto &frusta = scene_frusta_;
    frusta.assign(shared_transforms, cull::Frustum{});
    for (std::size_t t = 0; t < shared_transforms; ++t) {
        const auto &vp = blend_older_.viewports[prepared_.shared[t]];
        if (std::fabs(vp[0]) >= 239.0f && std::fabs(vp[1]) >= 135.0f) // a smaller one does not end at the screen's edge
            frusta[t] = cull::extract_frustum(placed_views_[t].projection->data(), placed_views_[t].to_eye.data());
    }
    const auto off_screen = [&](const RecordedBatch &rb) {
        return rb.placement < frusta.size() && !cull::aabb_visible(frusta[rb.placement], rb.aabb.min, rb.aabb.max);
    };
    // The part of the screen the open water can cover, 0..1 across the visible picture; empty (x0 > x1) without any.
    struct { float x0 = 1.0f, y0 = 1.0f, x1 = 0.0f, y1 = 0.0f; } water_area;
    unsigned water_batches = 0, water_visible = 0;
    // Dispatch water_plane.comp right after place_v2 (before RT BVH/GI) so its compute barrier never stalls
    // async probe GI or mid-frame 3D rasterization on water scenes.
    bool want_modern_water = want_vk_effect(LiveSettings::kVkEffectWaterReflections) &&
                             !active_lighting().active_is_snowy_peak();
    VkDeviceAddress planar_mirror_addr = 0;
    bool has_water_y = false;
    float water_min_y = 0.0f;
    float water_max_y = 0.0f;
    if (want_modern_water) {
        planar_ranges_.clear();
        bool all_water_aabbs = true;
        for (const auto &rb : blend_older_.batches) {
            if (rb.v_count == 0 || rb.setup.through || rb.setup.target != blend_older_.shown_addr) continue;
            const auto cls = static_cast<MaterialClass>(rb.setup.material_id);
            const bool open_water = cls == MaterialClass::Water || cls == MaterialClass::ShallowWater;
            if (!open_water && cls != MaterialClass::CutoutPuddle) continue;
            const bool visible = !off_screen(rb);
            ++water_batches;
            water_visible += visible;
            if (!open_water || !rb.use_gpu_raw) continue;
            if (static_cast<std::uint64_t>(rb.v_offset) + rb.v_count > blend_older_.raw_verts.size()) continue;
            planar_ranges_.push_back(rb.v_offset);
            planar_ranges_.push_back(rb.v_count);
            if (visible) {
                cull::ScreenBounds bounds{{0.0f, 0.0f}, {1.0f, 1.0f}}; // the whole screen
                if (rb.placement < frusta.size() && frusta[rb.placement].valid) {
                    const auto &view = placed_views_[rb.placement];
                    bounds = cull::screen_bounds(interpolation::multiply(*view.projection, view.to_eye).data(),
                                                 rb.aabb.min, rb.aabb.max);
                    const auto &vp = blend_older_.viewports[prepared_.shared[rb.placement]];
                    const auto across = [](float &low, float &high, float scale, float center, float size) {
                        const float a = (low * scale + center) / size, b = (high * scale + center) / size;
                        low = std::min(a, b);
                        high = std::max(a, b);
                    };
                    across(bounds.min[0], bounds.max[0], vp[0], vp[3] - vp[6], 480.0f);
                    across(bounds.min[1], bounds.max[1], vp[1], vp[4] - vp[7], 272.0f);
                }
                water_area.x0 = std::min(water_area.x0, std::max(bounds.min[0], 0.0f));
                water_area.y0 = std::min(water_area.y0, std::max(bounds.min[1], 0.0f));
                water_area.x1 = std::max(water_area.x1, std::min(bounds.max[0], 1.0f));
                water_area.y1 = std::max(water_area.y1, std::min(bounds.max[1], 1.0f));
            }
            if (rb.in_world && rb.aabb.valid) {
                water_min_y = has_water_y ? std::min(water_min_y, rb.aabb.min[1]) : rb.aabb.min[1];
                water_max_y = has_water_y ? std::max(water_max_y, rb.aabb.max[1]) : rb.aabb.max[1];
                has_water_y = true;
            } else {
                all_water_aabbs = false;
            }
        }
        if (!all_water_aabbs) has_water_y = false;
        want_modern_water = water_visible != 0;
        if (!planar_ranges_.empty() && water_area.x0 < water_area.x1 && water_area.y0 < water_area.y1) {
            const float *v = interp_view.data();
            const float ux = v[4], uy = -v[5], uz = v[6]; // world up in the +Y-down view space of ge_draw_water.frag
            const float ul = std::sqrt(ux * ux + uy * uy + uz * uz);
            if (ul >= 1e-4f) {
                const float *pr = interp_light_in.proj;
                vk::MirrorParams mirror{};
                mirror.proj[0] = 1.0f / std::max(std::fabs(pr[0]), 1e-4f);
                mirror.proj[1] = 1.0f / std::max(std::fabs(pr[5]), 1e-4f);
                mirror.proj[2] = pr[10];
                mirror.proj[3] = pr[14];
                mirror.depth[0] = std::fabs(interp_light_in.vz_scale);
                mirror.depth[1] = interp_light_in.vz_center;
                mirror.plane[0] = ux / ul;
                mirror.plane[1] = uy / ul;
                mirror.plane[2] = uz / ul;
                auto msl = recording_frame().params.allocate(sizeof(mirror), 16);
                auto rsl = recording_frame().params.allocate(planar_ranges_.size() * sizeof(std::uint32_t), 16);
                if (msl.ptr && rsl.ptr) {
                    std::memcpy(msl.ptr, &mirror, sizeof(mirror));
                    std::memcpy(rsl.ptr, planar_ranges_.data(), planar_ranges_.size() * sizeof(std::uint32_t));
                    if (interpolator_.dispatch_water_plane(recording_cmd(), placement_slot, rsl.address,
                                                           static_cast<std::uint32_t>(planar_ranges_.size() / 2u),
                                                           msl.address, 480.0f, 272.0f)) {
                        planar_mirror_addr = msl.address;
                    }
                }
            }
        }
    }
    mark_pass(kGpuShadowBegin);
    const auto rt_start = time_placement ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (rt_shadows.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing)) {
        // The dynamic BLAS (characters, and small rigid weapons and props whether they move or not) is placed on the GPU
        // from the same transforms as place_v2.comp, so shadows never part from what casts them.
        interpolation::Matrix inv_interp_view{interpolation::identity()};
        const bool have_inv_view = interpolation::affine_inverse(interp_view, inv_interp_view);
        vk::RtPlacedMeshes placed{};
        if (have_inv_view && !rt_place_chunks_.empty()) {
            const std::size_t bytes = rt_place_chunks_.size() * sizeof(vk::RtPlaceChunk);
            if (const auto chunks = f.params.allocate(bytes, 16); chunks.ptr) {
                std::memcpy(chunks.ptr, rt_place_chunks_.data(), bytes);
                placed.push = {cur_old_buf.buffer.address, new_addr ? new_addr : cur_old_buf.buffer.address,
                               tslice.address, index_slice.address, cur_old_buf.skin_address, bone_palettes_addr,
                               chunks.address};
                pack_3x4(inv_interp_view, placed.push.eye_to_world);
                placed.push.phase = native_back;
                placed.push.chunk_count = static_cast<std::uint32_t>(rt_place_chunks_.size());
                placed.triangles = rt_place_triangles_;
            }
        }
        const bool check_static = isolated_rt ? native_shadows_.rt_scene != blend_older_.scene : phase <= 0.0f;
        // The static vertices are in the game's world of their frame; the trace works in interp_view's world, which
        // the game's eye reaches through the native camera's delta, as the dynamic vertices above do.
        interpolation::Matrix static_to_trace{interpolation::identity()};
        if (have_inv_view) {
            static_to_trace = interpolation::multiply(
                inv_interp_view, interpolation::multiply(cam_rt, blend_older_.rt_static_view));
        }
        // update_bvh and probe GI run on the async compute queue, beside the placement, scene, water and soft depth
        // passes; the lighting pass waits for them.
        const bool apply_gi = want_vk_effect(LiveSettings::kVkEffectRtGi);
        const bool run_gi = rt_shadows.ready() && (apply_gi || vk::RayTracedShadows::gi_debug_view() != 0);
        vk::MappedRingBuffer::Slice gislice{};
        std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> gi_vlights{};
        vk::RtGiLight light{};
        std::uint32_t gi_w = 0u, gi_h = 0u;
        if (run_gi) {
            gislice = recording_frame().params.allocate(sizeof(vk::RtGiParams), 16);
            if (gislice.ptr) {
                const std::uint32_t gi_vl_count =
                    build_view_lights(interp_view, blend_older_.vfx_lights, gi_vlights, &blend_older_.scene_lights);
                float sun_dir[3]{};
                active_lighting().resolve_sun_dir_world(interp_light_in, sun_dir);
                std::copy_n(sun_dir, 3, light.sun_dir_world);
                light.sun = !active_lighting().active_is_cave();
                active_lighting().gi_light(light.sun_rgb, light.sky_rgb);
                light.strength = 0.8f;
                light.apply = apply_gi;
                light.rays = apply_gi && want_vk_effect(LiveSettings::kVkEffectRtGiContact) &&
                             want_vk_effect(LiveSettings::kVkEffectTemporalFilter);
                light.lights = gi_vl_count > 0u ? gi_vlights.data() : nullptr;
                light.light_count = gi_vl_count;
                // Matches trace()'s exact native viewport (pw x ph, zero PSP stride padding).
                gi_w = pw;
                gi_h = ph;
            }
        }
        const VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                          VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
        for (const VkCommandBuffer cmd : {f.async_bvh_cmd, f.async_cmd}) {
            if (const VkResult ar = vkBeginCommandBuffer(cmd, &bi); ar != VK_SUCCESS) {
                fail_graphics("vkBeginCommandBuffer(async-rt)", ar);
                return false;
            }
        }
        const auto mark_async = [&](VkCommandBuffer cmd, NativeAsyncTimestamp mark) {
            if (time_passes)
                vkCmdWriteTimestamp2(cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, native_gpu_queries_, query_base + mark);
        };
        if (time_passes)
            vkCmdResetQueryPool(f.async_bvh_cmd, native_gpu_queries_, query_base + kGpuAsyncTimestamps,
                                kGpuQueryCount - kGpuAsyncTimestamps);
        mark_async(f.async_bvh_cmd, kGpuBvhBegin);
        ctx_.checkpoint(f.async_bvh_cmd, vk::Context::Pass::Geometry);
        rt_shadows.update_bvh(f.async_bvh_cmd, ctx_, active_rt_slot(), blend_older_.rt_static_verts,
                              blend_older_.rt_static_batches, blend_older_.rt_static_albedo, blend_older_.rt_dyn_verts,
                              interp_view.data(), static_to_trace.data(), check_static, placed);
        mark_async(f.async_bvh_cmd, kGpuBvhEnd);
        mark_async(f.async_cmd, kGpuGiBegin);
        frame_work_.rt_static_triangles = rt_shadows.take_static_triangles_built();
        if (gislice.ptr) {
            ctx_.checkpoint(f.async_cmd, vk::Context::Pass::Probes);
            rt_shadows.update_gi(f.async_cmd, ctx_, descriptors_, descriptors_.set(), active_rt_slot(), gi_w, gi_h,
                                 interp_view.data(), light, gislice.ptr, gislice.address, max_rw, max_rh);
        }
        mark_async(f.async_cmd, kGpuGiEnd);
        for (const VkCommandBuffer cmd : {f.async_bvh_cmd, f.async_cmd}) {
            if (const VkResult er = vkEndCommandBuffer(cmd); er != VK_SUCCESS) {
                fail_graphics("vkEndCommandBuffer(async-rt)", er);
                return false;
            }
        }
        if (!submit_async_rt()) return false;
        emit_cross_submit_barrier();
        if (isolated_rt) native_shadows_.rt_scene = blend_older_.scene;
        sun_shadows.invalidate();
        if (isolated_sun) native_shadows_.sun_scene = 0u;
    } else {
        // The host reads the whole slot. Mark skipped async queries unavailable.
        if (time_passes)
            vkCmdResetQueryPool(recording_cmd(), native_gpu_queries_, query_base + kGpuAsyncTimestamps,
                                kGpuQueryCount - kGpuAsyncTimestamps);
        emit_cross_submit_barrier();
        // The sun shadow map follows every native view.
        rt_shadows.invalidate();
        render_sun_shadow_pass(interp_view, interp_light_in, blend_older_.shadow_verts, blend_older_.shadow_batches,
                               &native);
        if (isolated_sun) native_shadows_.sun_scene = blend_older_.scene;
    }

    const auto rt_elapsed = time_placement ? std::chrono::steady_clock::now() - rt_start
                                          : std::chrono::steady_clock::duration{};
    const auto cpu_time = [&] {
        return time_draw_cpu ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    };
    struct {
        std::uint64_t state_ns{}, emit_ns{}, water_ns{}, reflection_ns{}, soft_depth_ns{}, lighting_ns{};
        unsigned draws{}, through_draws{}, reflection_draws{};
    } draw_cpu;
    const auto setup_begin = cpu_time();
    mark_pass(kGpuSceneBegin);
    if (!pass_hdr) {
        transition_resource(interp_rt_.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    }
    transition_resource(interp_rt_.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

    const bool obj_motion = want_obj_motion && pass_hdr && ensure_obj_motion_target(max_rw, max_rh);
    obj_motion_slot_ = obj_motion ? images.obj_motion.bindless_slot : 0u;
    std::array<VkRenderingAttachmentInfo, 3> color_atts{};
    color_atts[0].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_atts[0].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_atts[0].clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};

    color_atts[1].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_atts[1].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    color_atts[1].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_atts[1].clearValue.color.uint32[0] = 0u;

    color_atts[2] = color_atts[1];
    color_atts[2].clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};

    VkRenderingAttachmentInfo depth_att{};
    depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_att.clearValue.depthStencil = {0.0f, 0u};

    if (pass_hdr) {
        transition_resource(images.hdr_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.mat_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        color_atts[0].imageView = images.hdr_color.view;
        color_atts[1].imageView = images.mat_id.view;
        depth_att.imageView = interp_rt_.depth.view;
        if (obj_motion) {
            transition_resource(images.obj_motion, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            color_atts[2].imageView = images.obj_motion.view;
        }
    } else {
        color_atts[0].imageView = interp_rt_.color.view;
        depth_att.imageView = interp_rt_.depth.view;
    }

    const cull::Frustum native_frustum =
        has_exact_terrain_view ? cull::extract_frustum(exact_terrain_proj, interp_view.data()) : cull::Frustum{};

    // GPU-driven static terrain culling & multi-draw indirect batching:
    // Group consecutive static terrain draws that share pipeline/dynamic state (differing only in
    // bindless texture / DrawParams), run zone_cull.comp once, and emit 1 vkCmdDrawIndirectCount per group.
    using IndirectGroup = IndirectGroupScratch;
    auto &indirect_groups = scene_indirect_groups_;
    indirect_groups.clear();
    bool zone_cull_active = false;
    if (interpolator_.zone_cull_ready() && !blend_older_.batches.empty()) {
        const auto eligible = [&](const RecordedBatch &rb) -> bool {
            if (!rb.is_scenery || !rb.use_gpu_raw || rb.v_count == 0u ||
                rb.setup.target != blend_older_.shown_addr || rb.setup.through ||
                rb.setup.self_sampled || rb.setup.soft_billboard) {
                return false;
            }
            if (static_cast<std::uint64_t>(rb.v_offset) + rb.v_count > blend_older_.raw_verts.size()) return false;
            const auto R = [&](std::uint32_t reg) { return key_reg(rb.setup.key, reg); };
            if ((R(kClearMode) & 1u) != 0u) return false;
            const auto mcls = static_cast<MaterialClass>(rb.setup.material_id);
            if (mcls == MaterialClass::Water || mcls == MaterialClass::ShallowWater ||
                mcls == MaterialClass::CutoutPuddle || mcls == MaterialClass::WaterSparkle ||
                mcls == MaterialClass::WeatherSheet) {
                return false;
            }
            return true;
        };
        const auto compatible = [](const DrawSetup &a, const DrawSetup &b) -> bool {
            if (a.material_id != b.material_id) return false;
            static constexpr std::uint32_t kPipeRegs[] = {
                kClearMode, kTextureMapEnable, kAlphaTestEnable, kAlphaBlendEnable, kBlendMode,
                kBlendFixedA, kBlendFixedB, kZTestEnable, kZTest, kZWriteDisable,
                kScissor1, kScissor2, kMinZ, kMaxZ, kMaskRgb, kMaskAlpha, kStencilTestEnable,
            };
            for (const std::uint32_t reg : kPipeRegs) {
                if (key_reg(a.key, reg) != key_reg(b.key, reg)) return false;
            }
            return true;
        };

        std::uint32_t total_batched = 0u;
        const std::size_t nb = blend_older_.batches.size();
        for (std::size_t bi = 0; bi < nb;) {
            if (!eligible(blend_older_.batches[bi])) {
                ++bi;
                continue;
            }
            std::size_t end = bi + 1u;
            while (end < nb && eligible(blend_older_.batches[end]) &&
                   compatible(blend_older_.batches[bi].setup, blend_older_.batches[end].setup) &&
                   total_batched + (end - bi + 1u) <= vk::GpuInterpolator::kMaxIndirectBatches) {
                ++end;
            }
            const std::uint32_t run = static_cast<std::uint32_t>(end - bi);
            if (run >= 2u && indirect_groups.size() < vk::GpuInterpolator::kMaxIndirectGroups) {
                const std::uint32_t gid = static_cast<std::uint32_t>(indirect_groups.size());
                indirect_groups.push_back({static_cast<std::uint32_t>(bi), run, gid, total_batched, 0u});
                total_batched += run;
            }
            bi = end;
        }

        if (total_batched > 0u) {
            auto dp_slice = f.params.allocate(std::size_t(total_batched) * sizeof(vk::DrawParams), 16);
            auto cb_slice = f.params.allocate(std::size_t(total_batched) * sizeof(vk::ZoneCullBatch), 16);
            auto fr_slice = f.params.allocate(frusta.size() * sizeof(cull::Frustum::planes), 16);
            if (dp_slice.ptr && cb_slice.ptr && fr_slice.ptr) {
                auto *dp_out = reinterpret_cast<vk::DrawParams *>(dp_slice.ptr);
                auto *cb_out = reinterpret_cast<vk::ZoneCullBatch *>(cb_slice.ptr);
                for (std::size_t t = 0; t < frusta.size(); ++t)
                    std::memcpy(fr_slice.ptr + t * sizeof(cull::Frustum::planes), frusta[t].planes,
                                sizeof(cull::Frustum::planes));
                for (auto &g : indirect_groups) {
                    g.params_base_addr = dp_slice.address + VkDeviceAddress(g.cmd_base) * sizeof(vk::DrawParams);
                    for (std::uint32_t k = 0; k < g.count; ++k) {
                        const auto &rb = blend_older_.batches[g.first_batch + k];
                        const std::uint32_t slot_i = g.cmd_base + k;
                        vk::DrawParams dp{};
                        fill_ge_draw_params(rb.setup, blend_older_.width, blend_older_.height, false, pass_hdr,
                                            jitter_x_ndc, jitter_y_ndc, mip_lod_bias, 0u, false, dp);
                        std::memcpy(&dp_out[slot_i], &dp, sizeof(dp));
                        vk::ZoneCullBatch cb{};
                        if (rb.placement < frusta.size() && frusta[rb.placement].valid) {
                            std::copy_n(rb.aabb.min, 3, cb.aabb_min);
                            std::copy_n(rb.aabb.max, 3, cb.aabb_max);
                            cb.frustum = rb.placement + 1u;
                        }
                        cb.first_vertex = rb.v_offset;
                        cb.vertex_count = rb.v_count;
                        cb.draw_params_idx = k; // relative to g.params_base_addr
                        cb.group_id = g.group_id;
                        cb.group_cmd_base = g.cmd_base;
                        cb_out[slot_i] = cb;
                    }
                }
                zone_cull_active = interpolator_.dispatch_zone_cull(
                    recording_cmd(), placement_slot, cb_slice.address, total_batched,
                    static_cast<std::uint32_t>(indirect_groups.size()), fr_slice.address);
            }
            if (!zone_cull_active) indirect_groups.clear();
        }
    }

    // GPU-driven frustum + water-plane culling & indirect draw compaction for water reflection passes
    // (replays skinned + static batches via vkCmdDrawIndirectCount; MHF_VK_WATER_GPU_CULL=0 disables for A/B testing).
    using WaterIndirectGroup = WaterIndirectGroupScratch;
    auto &water_replay_groups = scene_water_replay_groups_;
    auto &water_planar_groups = scene_water_planar_groups_;
    water_replay_groups.clear();
    water_planar_groups.clear();
    bool water_cull_active = false;
    static const bool s_water_gpu_cull = [] {
        const char *v = std::getenv("MHF_VK_WATER_GPU_CULL");
        return !(v != nullptr && v[0] == '0');
    }();
    if (s_water_gpu_cull && want_modern_water && interpolator_.water_cull_ready() && !blend_older_.batches.empty()) {
        const std::size_t nb = blend_older_.batches.size();
        std::size_t first_water_idx = nb;
        for (std::size_t bi = 0; bi < nb; ++bi) {
            const auto &rb = blend_older_.batches[bi];
            if (rb.v_count == 0 || rb.setup.target != blend_older_.shown_addr || rb.setup.through) continue;
            if ((key_reg(rb.setup.key, kClearMode) & 1u) != 0u) continue;
            const auto mcls = static_cast<MaterialClass>(rb.setup.material_id);
            if (mcls == MaterialClass::Water || mcls == MaterialClass::ShallowWater ||
                mcls == MaterialClass::CutoutPuddle) {
                first_water_idx = bi;
                break;
            }
        }
        if (first_water_idx < nb) {
            const auto refl_eligible = [&](const RecordedBatch &rb) -> bool {
                if (!rb.use_gpu_raw || rb.v_count == 0u || rb.setup.target != blend_older_.shown_addr ||
                    rb.setup.through || rb.setup.self_sampled || rb.setup.soft_billboard || rb.setup.is_additive_vfx) {
                    return false;
                }
                if (static_cast<std::uint64_t>(rb.v_offset) + rb.v_count > blend_older_.raw_verts.size()) return false;
                const auto R = [&](std::uint32_t reg) { return key_reg(rb.setup.key, reg); };
                if ((R(kClearMode) & 1u) || !(R(kZTestEnable) & 1u) || (R(kZWriteDisable) & 1u)) return false;
                const auto mcls = static_cast<MaterialClass>(rb.setup.material_id);
                if (mcls == MaterialClass::Water || mcls == MaterialClass::ShallowWater ||
                    mcls == MaterialClass::CutoutPuddle || mcls == MaterialClass::WaterSparkle ||
                    mcls == MaterialClass::HazeIgnore || mcls == MaterialClass::WeatherSheet ||
                    mcls == MaterialClass::Fire) {
                    return false;
                }
                return true;
            };
            const auto refl_compatible = [](const DrawSetup &a, const DrawSetup &b) -> bool {
                if (a.material_id != b.material_id) return false;
                static constexpr std::uint32_t kPipeRegs[] = {
                    kClearMode, kTextureMapEnable, kAlphaTestEnable, kAlphaBlendEnable, kBlendMode,
                    kBlendFixedA, kBlendFixedB, kZTestEnable, kZTest, kZWriteDisable,
                    kScissor1, kScissor2, kMinZ, kMaxZ, kMaskRgb, kMaskAlpha, kStencilTestEnable,
                };
                for (const std::uint32_t reg : kPipeRegs) {
                    if (key_reg(a.key, reg) != key_reg(b.key, reg)) return false;
                }
                return true;
            };

            auto &replay_indices = scene_water_replay_indices_;
            auto &planar_indices = scene_water_planar_indices_;
            replay_indices.clear();
            planar_indices.clear();
            if (replay_indices.capacity() < nb) replay_indices.reserve(nb);
            if (planar_indices.capacity() < nb) planar_indices.reserve(nb);
            for (std::size_t bi = first_water_idx + 1u; bi < nb; ++bi) {
                const auto &rb = blend_older_.batches[bi];
                if (rb.v_count != 0 && rb.setup.target == blend_older_.shown_addr &&
                    rb.setup.through && !rb.setup.self_sampled) {
                    break;
                }
                if (!refl_eligible(rb)) continue;
                if (off_screen(rb)) continue;
                replay_indices.push_back(static_cast<std::uint32_t>(bi));
            }
            if (planar_mirror_addr != 0u) {
                for (std::size_t bi = 0; bi < nb; ++bi) {
                    const auto &rb = blend_older_.batches[bi];
                    if (!refl_eligible(rb)) continue;
                    if (has_water_y && rb.is_scenery && rb.in_world && rb.aabb.valid) {
                        constexpr float kWaterPad = 4.0f;
                        const float lo_y = water_min_y - kWaterPad;
                        const float hi_y = water_max_y + kWaterPad;
                        if (rb.aabb.max[1] < lo_y) continue;
                        if (native_frustum.valid) {
                            const float ref_min[3] = {rb.aabb.min[0], 2.0f * lo_y - rb.aabb.max[1], rb.aabb.min[2]};
                            const float ref_max[3] = {rb.aabb.max[0], 2.0f * hi_y - rb.aabb.min[1], rb.aabb.max[2]};
                            if (!cull::aabb_visible(native_frustum, ref_min, ref_max)) continue;
                        }
                    }
                    planar_indices.push_back(static_cast<std::uint32_t>(bi));
                }
            }

            std::uint32_t w_batched = 0u;
            std::uint32_t w_groups = 0u;
            const auto build_groups = [&](const std::vector<std::uint32_t> &idxs,
                                          std::vector<WaterIndirectGroup> &out_groups) -> bool {
                std::size_t pos = 0;
                while (pos < idxs.size()) {
                    std::size_t end = pos + 1u;
                    while (end < idxs.size() &&
                           refl_compatible(blend_older_.batches[idxs[pos]].setup,
                                           blend_older_.batches[idxs[end]].setup)) {
                        ++end;
                    }
                    const std::uint32_t run = static_cast<std::uint32_t>(end - pos);
                    if (w_batched + run > vk::GpuInterpolator::kMaxIndirectBatches ||
                        w_groups >= vk::GpuInterpolator::kMaxIndirectGroups) {
                        return false;
                    }
                    out_groups.push_back({idxs[pos], run, w_groups++, w_batched, 0u});
                    w_batched += run;
                    pos = end;
                }
                return true;
            };
            if (build_groups(replay_indices, water_replay_groups) &&
                build_groups(planar_indices, water_planar_groups) && w_batched > 0u) {
                auto wdp_slice = f.params.allocate(std::size_t(w_batched) * sizeof(vk::DrawParams), 16);
                auto wcb_slice = f.params.allocate(std::size_t(w_batched) * sizeof(vk::WaterCullBatch), 16);
                if (wdp_slice.ptr && wcb_slice.ptr) {
                    auto *dp_out = reinterpret_cast<vk::DrawParams *>(wdp_slice.ptr);
                    auto *cb_out = reinterpret_cast<vk::WaterCullBatch *>(wcb_slice.ptr);
                    const auto fill_pass = [&](const std::vector<std::uint32_t> &idxs,
                                               std::vector<WaterIndirectGroup> &groups, bool is_mirror) {
                        std::size_t cursor = 0;
                        for (auto &g : groups) {
                            g.params_base_addr = wdp_slice.address + VkDeviceAddress(g.cmd_base) * sizeof(vk::DrawParams);
                            for (std::uint32_t k = 0; k < g.count; ++k) {
                                const auto &rb = blend_older_.batches[idxs[cursor++]];
                                const std::uint32_t slot_i = g.cmd_base + k;
                                vk::DrawParams dp{};
                                fill_ge_draw_params(rb.setup, blend_older_.width, blend_older_.height, false, pass_hdr,
                                                    is_mirror ? 0.0f : jitter_x_ndc, is_mirror ? 0.0f : jitter_y_ndc,
                                                    is_mirror ? 0.0f : mip_lod_bias, 0u, /*reflection_replay=*/true,
                                                    dp);
                                std::memcpy(&dp_out[slot_i], &dp, sizeof(dp));
                                vk::WaterCullBatch cb{};
                                cb.first_vertex = rb.v_offset;
                                cb.vertex_count = rb.v_count;
                                cb.draw_params_idx = k;
                                cb.group_id = g.group_id;
                                cb.group_cmd_base = g.cmd_base;
                                cb.is_mirror = is_mirror ? 1u : 0u;
                                cb_out[slot_i] = cb;
                            }
                        }
                    };
                    fill_pass(replay_indices, water_replay_groups, false);
                    fill_pass(planar_indices, water_planar_groups, true);
                    water_cull_active = interpolator_.dispatch_water_cull(
                        recording_cmd(), placement_slot, wcb_slice.address, w_batched, w_groups, planar_mirror_addr,
                        480.0f, 272.0f);
                }
            }
            if (!water_cull_active) {
                water_replay_groups.clear();
                water_planar_groups.clear();
            }
        }
    }

    VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {pw, ph}}, 1, 0,
                       pass_hdr ? (obj_motion ? 3u : 2u) : 1u, color_atts.data(), &depth_att, nullptr};
    struct ObjMotionPass {
        bool &flag;
        ~ObjMotionPass() { flag = false; }
    } obj_motion_scope{obj_motion_pass_};
    obj_motion_pass_ = obj_motion;
    sync_rendering_attachments(recording_cmd());
    vkCmdBeginRendering(recording_cmd(), &ri);

    VkDescriptorSet set0 = descriptors_.set();
    vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
    // Frame generation keeps each real native frame's picture before the HUD, its depth and motion.
    const bool fg_frame = frame_gen_active();
    bool interp_upscaled = false;
    // Capture once per scene after upscaling but before the HUD (native target has zero PSP stride padding).
    const auto capture_native_killcam = [&] {
        if (killcam_native_scene_ == blend_older_.scene || !killcam_wanted()) return;
        auto &source = interp_upscaled ? fsr_out_color_ : interp_rt_.color;
        const std::uint32_t sw = interp_upscaled ? disp_w : pw;
        const std::uint32_t sh = interp_upscaled ? disp_h : ph;
        if (capture_killcam_image(source, sw, sh, blend_older_.shown_addr)) {
            killcam_native_scene_ = blend_older_.scene;
            killcam_clean_native_ = true;
        }
    };
    const std::uint32_t vis_w = pw;
    const std::uint32_t vis_h = ph;
    const auto fg_capture_pre_hud = [&] {
        if (!fg_frame || fg_pre_captured_) return;
        if (interp_upscaled)
            fg_capture_pre(fsr_out_color_, interp_rt_.depth, disp_w, disp_h, fsr_render_w, fsr_render_h,
                           disp_w, disp_h, max_rw, max_rh, fsr_jx, fsr_jy);
        else
            fg_capture_pre(interp_rt_.color, interp_rt_.depth, vis_w, vis_h, vis_w, vis_h,
                           max_rw, max_rh, max_rw, max_rh, 0.0f, 0.0f);
    };
    VkViewport vp_full{0.0f, 0.0f,
                       static_cast<float>(pw) * static_cast<float>(blend_older_.width) / 480.0f,
                       static_cast<float>(ph) * static_cast<float>(blend_older_.height) / 272.0f,
                       0.0f, 1.0f};
    vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
    PassStateCache interp_state{};
    VkBuffer last_vb = VK_NULL_HANDLE;
    VkDeviceSize last_vb_off = UINT64_MAX;
    bool interp_saw_3d = false;
    bool interp_lit = false;
    bool interp_hud_layer = false;
    bool interp_depth_snapped = false;
    bool interp_water_snapped = false;
    vk::RingRef interp_water_params{};

    std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> interp_vlights{};
    std::uint32_t interp_vl_count = 0u;
    interp_vl_count = build_view_lights(interp_view, blend_older_.vfx_lights, interp_vlights,
                                       &blend_older_.scene_lights);

    bool draw_failed = false;
    const auto draw_recorded_batch = [&](const RecordedBatch &rb, bool clear, bool soft,
                                         VkDeviceAddress water_params_addr, bool reflection_replay,
                                         VkDeviceAddress mirror_addr = 0u) {
        if (mirror_addr == 0u && off_screen(rb)) return;
        VkDeviceAddress params_addr = 0;
        const bool apply_fsr_jitter = use_fsr && !clear && !rb.setup.through && mirror_addr == 0u;
        const float jx_ndc = apply_fsr_jitter ? jitter_x_ndc : 0.0f;
        const float jy_ndc = apply_fsr_jitter ? jitter_y_ndc : 0.0f;
        const float lod_b = apply_fsr_jitter ? mip_lod_bias : 0.0f;
        {
            ScopedTimer timer(time_draw_cpu && !reflection_replay, draw_cpu.state_ns);
            VkExtent2D target_extent = ri.renderArea.extent;
            if (reflection_replay) {
                target_extent = {std::max(1u, pw / 2u), std::max(1u, ph / 2u)};
            }
            const bool target_10bit = !pass_hdr && !interp_hud_layer && ctx_.caps.color_10bit;
            if (!bind_ge_draw_state(recording_cmd(), rb.setup, blend_older_.width, blend_older_.height, soft,
                                    pass_hdr, jx_ndc, jy_ndc, lod_b,
                                    params_addr, interp_state, water_params_addr, reflection_replay, target_extent,
                                    false, target_10bit)) {
                if (!reflection_replay) draw_failed = true;
                return;
            }
        }

        ScopedTimer timer(time_draw_cpu && !reflection_replay, draw_cpu.emit_ns);
        std::uint32_t draw_vcount = rb.v_count;
        std::uint32_t first_vertex = 0;
        if (rb.use_gpu_raw) {
            if (static_cast<std::uint64_t>(rb.v_offset) + rb.v_count > blend_older_.raw_verts.size()) return;
            recording_frame().placement_output = placement_slot;
            VkBuffer gpu_vb = interpolator_.out_vertex_buffer(placement_slot);
            if (last_vb != gpu_vb || last_vb_off != 0) {
                const VkDeviceSize zero = 0;
                vkCmdBindVertexBuffers(recording_cmd(), 0, 1, &gpu_vb, &zero);
                last_vb = gpu_vb;
                last_vb_off = 0;
            }
            // place_v2.comp emits 1x clip-space vertices (3 verts/tri); hardware clipping handles w <= 0.
            first_vertex = rb.v_offset;
            draw_vcount = rb.v_count;
        } else {
            if (!flat_uploaded) return;
            if (last_vb != flat_vb || last_vb_off != flat_base_off) {
                vkCmdBindVertexBuffers(recording_cmd(), 0, 1, &flat_vb, &flat_base_off);
                last_vb = flat_vb;
                last_vb_off = flat_base_off;
            }
            first_vertex = rb.v_offset;
        }
        vk::DrawPush push{params_addr, 0u};
        if (mirror_addr != 0u) {
            push.motion_on = 2u;
            push.motion_addr = mirror_addr;
        } else if (rb.use_gpu_raw && obj_motion_pass_ && !reflection_replay) {
            push.motion_on = 1u;
            push.motion_addr = interpolator_.out_motion_address(placement_slot);
        }
        if (rb.use_gpu_raw) push.motion_on |= 4u;
        if (reversed_z_pass_) push.motion_on |= 8u;
        vkCmdPushConstants(recording_cmd(), pipelines_.ge_layout, pipelines_.ge_push_stages,
                           0, sizeof(push), &push);
        vkCmdDraw(recording_cmd(), draw_vcount, 1, first_vertex, 0);
        if (time_draw_cpu) {
            if (reflection_replay) {
                ++draw_cpu.reflection_draws;
            } else {
                ++draw_cpu.draws;
                draw_cpu.through_draws += rb.setup.through;
            }
        }
        if (reflection_replay && prof_.enabled) {
            ++prof_.reflection_replay_batches;
            if (rb.setup.is_skinned) ++prof_.reflection_replay_skinned;
        }
    };

    // Seed the reflection source at the original water boundary, then add later
    // depth-writing geometry using the same interpolated vertices as the main scene.
    const auto replay_reflection_scene = [&](auto first) {
        ScopedTimer timer(time_draw_cpu, draw_cpu.reflection_ns);
        const auto is_replay_batch = [&](const RecordedBatch &later) -> bool {
            if (later.v_count == 0 || later.setup.target != blend_older_.shown_addr) return false;
            if (later.setup.through || later.setup.self_sampled || later.setup.soft_billboard ||
                later.setup.is_additive_vfx) {
                return false;
            }
            const auto R = [&](std::uint32_t reg) { return key_reg(later.setup.key, reg); };
            if ((R(kClearMode) & 1u) || !(R(kZTestEnable) & 1u) || (R(kZWriteDisable) & 1u)) return false;
            const auto material = static_cast<MaterialClass>(later.setup.material_id);
            if (material == MaterialClass::Water || material == MaterialClass::ShallowWater ||
                material == MaterialClass::CutoutPuddle ||
                material == MaterialClass::WaterSparkle || material == MaterialClass::HazeIgnore ||
                material == MaterialClass::WeatherSheet || material == MaterialClass::Fire) {
                return false;
            }
            return !off_screen(later);
        };
        bool any_replay = false;
        for (auto it = first; it != blend_older_.batches.end(); ++it) {
            if (it->v_count != 0 && it->setup.target == blend_older_.shown_addr &&
                it->setup.through && !it->setup.self_sampled) {
                break;
            }
            if (is_replay_batch(*it)) {
                any_replay = true;
                break;
            }
        }
        if (!any_replay) return;

        const std::uint32_t alloc_rw = images.water_bg_color.width;
        const std::uint32_t alloc_rh = images.water_bg_color.height;
        const std::uint32_t rw = std::max(1u, pw / 2u);
        const std::uint32_t rh = std::max(1u, ph / 2u);
        if (pass_hdr) {
            if (images.water_replay_mat.image == VK_NULL_HANDLE ||
                images.water_replay_mat.width != alloc_rw || images.water_replay_mat.height != alloc_rh) {
                retire_image(images.water_replay_mat);
                if (!images.water_replay_mat.create(ctx_, nullptr, images.name, alloc_rw, alloc_rh, VK_FORMAT_R8_UINT,
                                              VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT)) return;
            }
            if (images.water_replay_mat.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                vk::Context::cmd_transition_image(recording_cmd(), images.water_replay_mat.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            }
            transition_resource(images.water_replay_mat, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        const auto depth_stages = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT |
                                  VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        const auto depth_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT |
                                  VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
        transition_resource(images.water_bg_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.water_bg_depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL, depth_stages, depth_access);

        auto reflection_colors = color_atts;
        for (auto &att : reflection_colors) att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        reflection_colors[0].imageView = images.water_bg_color.view;
        // The GE HDR pipeline requires its material attachment. Replay masks its writes.
        if (pass_hdr) {
            reflection_colors[1].imageView = images.water_replay_mat.view;
            reflection_colors[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            reflection_colors[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
        auto reflection_depth = depth_att;
        reflection_depth.imageView = images.water_bg_depth.view;
        reflection_depth.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        auto reflection_pass = ri;
        reflection_pass.colorAttachmentCount = pass_hdr ? 2u : 1u; // replay pipelines carry no object motion
        reflection_pass.renderArea = {{0, 0}, {rw, rh}};
        reflection_pass.pColorAttachments = reflection_colors.data();
        reflection_pass.pDepthAttachment = &reflection_depth;
        vkCmdBeginRendering(recording_cmd(), &reflection_pass);
        VkViewport vp_refl{0.0f, 0.0f,
                           static_cast<float>(rw) * static_cast<float>(blend_older_.width) / 480.0f,
                           static_cast<float>(rh) * static_cast<float>(blend_older_.height) / 272.0f,
                           0.0f, 1.0f};
        vkCmdSetViewport(recording_cmd(), 0, 1, &vp_refl);
        interp_state.reset();
        last_vb = VK_NULL_HANDLE;

        if (water_cull_active) {
            const VkExtent2D refl_ext{rw, rh};
            const bool target_10bit = !pass_hdr && !interp_hud_layer && ctx_.caps.color_10bit;
            VkBuffer gpu_vb = interpolator_.out_vertex_buffer(placement_slot);
            for (const auto &g : water_replay_groups) {
                const auto &rep = blend_older_.batches[g.rep_batch];
                VkDeviceAddress unused_params = 0u;
                if (bind_ge_draw_state(recording_cmd(), rep.setup, blend_older_.width, blend_older_.height, false,
                                       pass_hdr, jitter_x_ndc, jitter_y_ndc, mip_lod_bias, unused_params, interp_state, 0u,
                                       /*reflection_replay=*/true, refl_ext, /*skip_params_alloc=*/true,
                                       target_10bit)) {
                    recording_frame().placement_output = placement_slot;
                    if (last_vb != gpu_vb || last_vb_off != 0) {
                        const VkDeviceSize zero = 0;
                        vkCmdBindVertexBuffers(recording_cmd(), 0, 1, &gpu_vb, &zero);
                        last_vb = gpu_vb;
                        last_vb_off = 0;
                    }
                    vk::DrawPush push{g.params_base_addr, 0u};
                    push.motion_on = 4u | (reversed_z_pass_ ? 8u : 0u);
                    vkCmdPushConstants(recording_cmd(), pipelines_.ge_layout, pipelines_.ge_push_stages,
                                       0, sizeof(push), &push);
                    vkCmdDrawIndirectCount(recording_cmd(), interpolator_.water_cmd_buffer(placement_slot),
                                           VkDeviceSize(g.cmd_base) * sizeof(VkDrawIndirectCommand),
                                           interpolator_.water_count_buffer(placement_slot),
                                           VkDeviceSize(g.group_id) * sizeof(std::uint32_t),
                                           g.count, sizeof(VkDrawIndirectCommand));
                    if (time_draw_cpu) ++draw_cpu.reflection_draws;
                    if (prof_.enabled) ++prof_.reflection_replay_batches;
                }
            }
            // Any rare non-GPU-raw (flat_verts) batch still draws directly.
            for (auto it = first; it != blend_older_.batches.end(); ++it) {
                const auto &later = *it;
                if (later.v_count != 0 && later.setup.target == blend_older_.shown_addr &&
                    later.setup.through && !later.setup.self_sampled) {
                    break;
                }
                if (later.use_gpu_raw || !is_replay_batch(later)) continue;
                draw_recorded_batch(later, false, false, 0, true);
            }
        } else {
            for (auto it = first; it != blend_older_.batches.end(); ++it) {
                const auto &later = *it;
                if (later.v_count != 0 && later.setup.target == blend_older_.shown_addr &&
                    later.setup.through && !later.setup.self_sampled) {
                    break;
                }
                if (!is_replay_batch(later)) continue;
                draw_recorded_batch(later, false, false, 0, true);
            }
        }
        vkCmdEndRendering(recording_cmd());
        transition_resource(images.water_bg_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        transition_resource(images.water_bg_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };

    // Planar water mirror: the opaque 3D draws again, mirrored in the water plane, into a target as large as the
    // water snapshot. The water samples it where the screen-space trace cannot see, e.g. treetops off the top of the
    // screen when the camera looks down. The plane is the median height of the scene's open water.
    bool planar_ready = false;
    float mirror_share = 0.0f; // of the picture, drawn
    const auto render_planar_reflection = [&] {
        ScopedTimer timer(time_draw_cpu, draw_cpu.reflection_ns);
        if (planar_mirror_addr == 0) return;

        const auto &bg = images.water_bg_color;
        const std::uint32_t alloc_rw = bg.width, alloc_rh = bg.height;
        const std::uint32_t rw = std::max(1u, pw / 2u), rh = std::max(1u, ph / 2u);
        if (images.water_planar_color.image == VK_NULL_HANDLE || images.water_planar_color.width != alloc_rw ||
            images.water_planar_color.height != alloc_rh || images.water_planar_color.format != bg.format) {
            retire_image(images.water_planar_color);
            if (!images.water_planar_color.create(ctx_, &descriptors_, images.name, alloc_rw, alloc_rh, bg.format,
                                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT,
                                                  VK_IMAGE_ASPECT_COLOR_BIT)) return;
        }
        if (images.water_planar_depth.image == VK_NULL_HANDLE || images.water_planar_depth.width != alloc_rw ||
            images.water_planar_depth.height != alloc_rh) {
            retire_image(images.water_planar_depth);
            if (!images.water_planar_depth.create(ctx_, &descriptors_, images.name, alloc_rw, alloc_rh, VK_FORMAT_D32_SFLOAT,
                                                  VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT,
                                                  VK_IMAGE_ASPECT_DEPTH_BIT)) return;
        }
        if (pass_hdr) {
            if (images.water_replay_mat.image == VK_NULL_HANDLE ||
                images.water_replay_mat.width != alloc_rw || images.water_replay_mat.height != alloc_rh) {
                retire_image(images.water_replay_mat);
                if (!images.water_replay_mat.create(ctx_, nullptr, images.name, alloc_rw, alloc_rh, VK_FORMAT_R8_UINT,
                                                    VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT))
                    return;
            }
            if (images.water_replay_mat.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
                // The reflection replay wrote it just before: order the two passes' writes.
                vk::Context::cmd_transition_image(recording_cmd(), images.water_replay_mat.image, VK_IMAGE_ASPECT_COLOR_BIT,
                    VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
            }
            transition_resource(images.water_replay_mat, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        }
        transition_resource(images.water_planar_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.water_planar_depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
        auto mirror_colors = color_atts;
        mirror_colors[0].imageView = images.water_planar_color.view;
        mirror_colors[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        mirror_colors[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        mirror_colors[0].clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
        if (pass_hdr) {
            mirror_colors[1].imageView = images.water_replay_mat.view;
            mirror_colors[1].loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
            mirror_colors[1].storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        }
        auto mirror_depth = depth_att;
        mirror_depth.imageView = images.water_planar_depth.view;
        mirror_depth.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        mirror_depth.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        mirror_depth.clearValue.depthStencil = {0.0f, 0u};
        auto mirror_pass = ri;
        mirror_pass.colorAttachmentCount = pass_hdr ? 2u : 1u; // replay pipelines carry no object motion
        // The water samples the mirror at its own place on the screen, shifted by its ripples: 0.05 of the picture
        // times the tilt of a wave's normal, which stays under 90 degrees (ge_draw_water.frag).
        constexpr float kRipple = 0.05f * 1.5f;
        const auto edge = [](float at, std::uint32_t size) {
            return static_cast<std::int32_t>(std::clamp(at, 0.0f, 1.0f) * static_cast<float>(size));
        };
        const std::int32_t mx0 = std::max(edge(water_area.x0 - kRipple, rw) - 1, 0);
        const std::int32_t my0 = std::max(edge(water_area.y0 - kRipple, rh) - 1, 0);
        const auto mx1 = std::min(static_cast<std::uint32_t>(edge(water_area.x1 + kRipple, rw)) + 2u, rw);
        const auto my1 = std::min(static_cast<std::uint32_t>(edge(water_area.y1 + kRipple, rh)) + 2u, rh);
        mirror_pass.renderArea = {{mx0, my0}, {mx1 - static_cast<std::uint32_t>(mx0), my1 - static_cast<std::uint32_t>(my0)}};
        mirror_share = static_cast<float>(mirror_pass.renderArea.extent.width) *
                       static_cast<float>(mirror_pass.renderArea.extent.height) / static_cast<float>(rw * rh);
        mirror_pass.pColorAttachments = mirror_colors.data();
        mirror_pass.pDepthAttachment = &mirror_depth;
        vkCmdBeginRendering(recording_cmd(), &mirror_pass);
        VkViewport vp_mirror{0.0f, 0.0f, static_cast<float>(rw), static_cast<float>(rh), 0.0f, 1.0f};
        vkCmdSetViewport(recording_cmd(), 0, 1, &vp_mirror);
        interp_state.reset();
        interp_state.area = mirror_pass.renderArea;
        last_vb = VK_NULL_HANDLE;
        if (water_cull_active) {
            const VkExtent2D mirror_ext{rw, rh};
            const bool target_10bit = !pass_hdr && !interp_hud_layer && ctx_.caps.color_10bit;
            VkBuffer gpu_vb = interpolator_.out_vertex_buffer(placement_slot);
            for (const auto &g : water_planar_groups) {
                const auto &rep = blend_older_.batches[g.rep_batch];
                VkDeviceAddress unused_params = 0u;
                if (bind_ge_draw_state(recording_cmd(), rep.setup, blend_older_.width, blend_older_.height, false,
                                       pass_hdr, 0.0f, 0.0f, 0.0f, unused_params, interp_state, 0u,
                                       /*reflection_replay=*/true, mirror_ext, /*skip_params_alloc=*/true,
                                       target_10bit)) {
                    recording_frame().placement_output = placement_slot;
                    if (last_vb != gpu_vb || last_vb_off != 0) {
                        const VkDeviceSize zero = 0;
                        vkCmdBindVertexBuffers(recording_cmd(), 0, 1, &gpu_vb, &zero);
                        last_vb = gpu_vb;
                        last_vb_off = 0;
                    }
                    vk::DrawPush push{g.params_base_addr, 0u};
                    push.motion_on = 2u | 4u | (reversed_z_pass_ ? 8u : 0u);
                    push.motion_addr = planar_mirror_addr;
                    vkCmdPushConstants(recording_cmd(), pipelines_.ge_layout, pipelines_.ge_push_stages,
                                       0, sizeof(push), &push);
                    vkCmdDrawIndirectCount(recording_cmd(), interpolator_.water_cmd_buffer(placement_slot),
                                           VkDeviceSize(g.cmd_base) * sizeof(VkDrawIndirectCommand),
                                           interpolator_.water_count_buffer(placement_slot),
                                           VkDeviceSize(g.group_id) * sizeof(std::uint32_t),
                                           g.count, sizeof(VkDrawIndirectCommand));
                    if (time_draw_cpu) ++draw_cpu.reflection_draws;
                    if (prof_.enabled) ++prof_.reflection_replay_batches;
                }
            }
            for (const auto &rb : blend_older_.batches) {
                if (rb.use_gpu_raw || rb.v_count == 0 || rb.setup.target != blend_older_.shown_addr ||
                    rb.setup.through || rb.setup.self_sampled || rb.setup.soft_billboard || rb.setup.is_additive_vfx) {
                    continue;
                }
                const auto R = [&](std::uint32_t reg) { return key_reg(rb.setup.key, reg); };
                if ((R(kClearMode) & 1u) || !(R(kZTestEnable) & 1u) || (R(kZWriteDisable) & 1u)) continue;
                const auto cls = static_cast<MaterialClass>(rb.setup.material_id);
                if (cls == MaterialClass::Water || cls == MaterialClass::ShallowWater ||
                    cls == MaterialClass::CutoutPuddle || cls == MaterialClass::WaterSparkle ||
                    cls == MaterialClass::HazeIgnore || cls == MaterialClass::WeatherSheet ||
                    cls == MaterialClass::Fire)
                    continue;
                draw_recorded_batch(rb, false, false, 0, true, planar_mirror_addr);
            }
        } else {
            for (const auto &rb : blend_older_.batches) {
                if (rb.v_count == 0 || rb.setup.target != blend_older_.shown_addr || rb.setup.through ||
                    rb.setup.self_sampled || rb.setup.soft_billboard || rb.setup.is_additive_vfx) continue;
                const auto R = [&](std::uint32_t reg) { return key_reg(rb.setup.key, reg); };
                // As the reflection replay: no sky dome or other untested layers. Where the mirror is empty the water
                // keeps its own sky fallback, which weighs the sky physically instead of as a mirror hit.
                if ((R(kClearMode) & 1u) || !(R(kZTestEnable) & 1u) || (R(kZWriteDisable) & 1u)) continue;
                const auto cls = static_cast<MaterialClass>(rb.setup.material_id);
                if (cls == MaterialClass::Water || cls == MaterialClass::ShallowWater ||
                    cls == MaterialClass::CutoutPuddle || cls == MaterialClass::WaterSparkle ||
                    cls == MaterialClass::HazeIgnore || cls == MaterialClass::WeatherSheet ||
                    cls == MaterialClass::Fire)
                    continue;
                if (has_water_y && rb.is_scenery && rb.in_world && rb.aabb.valid) {
                    // Skip terrain strictly below the water plane (clipped by gl_ClipDistance[0]) or outside the
                    // conservative mirrored frustum across [water_min_y, water_max_y].
                    constexpr float kWaterPad = 4.0f;
                    const float lo_y = water_min_y - kWaterPad;
                    const float hi_y = water_max_y + kWaterPad;
                    if (rb.aabb.max[1] < lo_y) continue;
                    if (native_frustum.valid) {
                        const float ref_min[3] = {rb.aabb.min[0], 2.0f * lo_y - rb.aabb.max[1], rb.aabb.min[2]};
                        const float ref_max[3] = {rb.aabb.max[0], 2.0f * hi_y - rb.aabb.min[1], rb.aabb.max[2]};
                        if (!cull::aabb_visible(native_frustum, ref_min, ref_max)) continue;
                    }
                }
                draw_recorded_batch(rb, false, false, 0, true, planar_mirror_addr);
            }
        }
        vkCmdEndRendering(recording_cmd());
        transition_resource(images.water_planar_color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        transition_resource(images.water_planar_depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        planar_ready = true;
    };

    const auto finish_scene_lighting = [&] {
        ScopedTimer timer(time_draw_cpu, draw_cpu.lighting_ns);
        mark_pass(kGpuRasterEnd);
        if (!submit_before_async_wait()) return false;
        mark_pass(kGpuPostBegin);
        const vk::LightingGpuTiming timing{
            time_passes ? native_gpu_queries_ : VK_NULL_HANDLE,
            query_base + kGpuTimestampCount};
        const bool ok = apply_post_3d(interp_rt_, interp_light_in, pass_hdr, interp_vlights.data(), interp_vl_count,
                                      &interp_view, /*force_skip_aa=*/use_fsr, timing, lighting_params, pw, ph);
        mark_pass(kGpuPostEnd);
        return ok;
    };
    const auto upscale = [&] {
        mark_pass(kGpuUpscaleBegin);
        const bool ok = run_fsr_upscale_pass(interp_rt_, fsr_render_w, fsr_render_h, max_rw, max_rh,
                                             disp_w, disp_h, fsr_jx, fsr_jy, fsr_need_reset_);
        mark_pass(kGpuUpscaleEnd);
        return ok;
    };
    bool timed_water = false;
    std::size_t next_indirect_group = 0u;
    const auto loop_begin = cpu_time();
    for (auto it = blend_older_.batches.begin(); it != blend_older_.batches.end(); ++it) {
        const std::uint32_t batch_idx = static_cast<std::uint32_t>(it - blend_older_.batches.begin());
        if (zone_cull_active && next_indirect_group < indirect_groups.size() &&
            batch_idx == indirect_groups[next_indirect_group].first_batch) {
            const IndirectGroup &g = indirect_groups[next_indirect_group++];
            const auto &rep = *it;
            VkDeviceAddress unused_params = 0u;
            if (bind_ge_draw_state(recording_cmd(), rep.setup, blend_older_.width, blend_older_.height, false,
                                   pass_hdr, jitter_x_ndc, jitter_y_ndc, mip_lod_bias, unused_params, interp_state, 0u, false,
                                   ri.renderArea.extent, /*skip_params_alloc=*/true,
                                   /*target_10bit=*/!pass_hdr && !interp_hud_layer && ctx_.caps.color_10bit)) {
                recording_frame().placement_output = placement_slot;
                VkBuffer gpu_vb = interpolator_.out_vertex_buffer(placement_slot);
                if (last_vb != gpu_vb || last_vb_off != 0) {
                    const VkDeviceSize zero = 0;
                    vkCmdBindVertexBuffers(recording_cmd(), 0, 1, &gpu_vb, &zero);
                    last_vb = gpu_vb;
                    last_vb_off = 0;
                }
                vk::DrawPush push{g.params_base_addr, 0u};
                if (obj_motion_pass_) {
                    push.motion_on = 1u;
                    push.motion_addr = interpolator_.out_motion_address(placement_slot);
                }
                push.motion_on |= 4u;
                if (reversed_z_pass_) push.motion_on |= 8u;
                vkCmdPushConstants(recording_cmd(), pipelines_.ge_layout, pipelines_.ge_push_stages,
                                   0, sizeof(push), &push);
                vkCmdDrawIndirectCount(recording_cmd(), interpolator_.indirect_cmd_buffer(placement_slot),
                                       VkDeviceSize(g.cmd_base) * sizeof(VkDrawIndirectCommand),
                                       interpolator_.indirect_count_buffer(placement_slot),
                                       VkDeviceSize(g.group_id) * sizeof(std::uint32_t),
                                       g.count, sizeof(VkDrawIndirectCommand));
                interp_saw_3d = true;
                if (time_draw_cpu) ++draw_cpu.draws;
            } else {
                draw_failed = true;
            }
            it += static_cast<std::ptrdiff_t>(g.count - 1u);
            continue;
        }
        const auto &rb = *it;
        if (rb.v_count == 0 || rb.setup.target != blend_older_.shown_addr) continue;
        const auto R = [&](std::uint32_t reg) { return key_reg(rb.setup.key, reg); };
        const bool clear = (R(kClearMode) & 1u) != 0;

        const auto mat_cls = static_cast<MaterialClass>(rb.setup.material_id);
        const bool is_untex_rain_streak = !clear && active_lighting().active_weather_is_rain() &&
                                          !(R(kTextureMapEnable) & 1u) && (R(kAlphaBlendEnable) & 1u) &&
                                          (((R(kBlendMode) >> 8u) & 0xFu) == 0u) &&
                                          (R(kZWriteDisable) & 1u) && rb.setup.through && rb.v_count >= 24u;
        if (!clear && (mat_cls == MaterialClass::WeatherSheet || is_untex_rain_streak) &&
            want_vk_effect(LiveSettings::kVkEffectWeather)) {
            continue;
        }
        const std::uint32_t bm_raw = R(kBlendMode);
        const bool is_add_blend = is_water_overlay_blend(R(kAlphaBlendEnable), bm_raw, R(kBlendFixedB));
        const bool is_water_surf = !clear && !rb.setup.through &&
                                   (mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater ||
                                    mat_cls == MaterialClass::CutoutPuddle);
        const bool is_water_sparkle = !clear && !rb.setup.through &&
                                      mat_cls == MaterialClass::WaterSparkle && is_add_blend;

        // Snapshot opaque 3D depth once before depth-tested non-depth-writing camera-facing billboards (Soft Particles!).
        const bool is_soft_particle = !clear && !rb.setup.through && !is_water_surf && !is_water_sparkle &&
                                      rb.setup.soft_billboard &&
                                      want_vk_effect(LiveSettings::kVkEffectSoftParticles);
        if (is_soft_particle && !interp_depth_snapped) {
            ScopedTimer timer(time_draw_cpu, draw_cpu.soft_depth_ns);
            vkCmdEndRendering(recording_cmd());
            mark_pass(kGpuSoftDepthBegin);
            snapshot_soft_depth(interp_rt_, pw, ph);
            mark_pass(kGpuSoftDepthEnd);
            interp_depth_snapped = true;
            color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color_atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            color_atts[2].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
            sync_rendering_attachments(recording_cmd());
            vkCmdBeginRendering(recording_cmd(), &ri);
            vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
            vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
            interp_state.reset();
            last_vb = VK_NULL_HANDLE;
        }

        VkDeviceAddress water_params_addr = 0u;
        if (is_water_surf && want_modern_water && !interp_lit) {
            ScopedTimer timer(time_draw_cpu, draw_cpu.water_ns);
            if (!interp_water_snapped) {
                vkCmdEndRendering(recording_cmd());
                if (!timed_water) mark_pass(kGpuWaterBegin);
                interp_water_snapped = snapshot_water_bg(interp_rt_, pass_hdr, pw, ph);
                if (interp_water_snapped) replay_reflection_scene(it + 1);
                if (interp_water_snapped) render_planar_reflection();
                if (!timed_water) mark_pass(kGpuWaterEnd);
                timed_water = true;
                color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                color_atts[1].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                color_atts[2].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                sync_rendering_attachments(recording_cmd());
                vkCmdBeginRendering(recording_cmd(), &ri);
                vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
                vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
                interp_state.reset();
                last_vb = VK_NULL_HANDLE;
            }
            if (interp_water_snapped) {
                auto &params = recording_frame().params;
                water_params_addr = interp_water_params.in(params);
                if (water_params_addr == 0u) {
                    auto wslice = params.allocate(sizeof(vk::WaterFrameParams), 16);
                    if (wslice.ptr) {
                        vk::WaterFrameParams wp{};
                        const float vp_w = static_cast<float>(pw);
                        const float vp_h = static_cast<float>(ph);
                        const float elapsed_sec = active_visual_time_sec_;
                        active_lighting().fill_water_frame_params(wp, interp_light_in,
                                                          interp_view.data(),
                                                          vp_w, vp_h, elapsed_sec,
                                                          images.water_bg_color.bindless_slot, images.water_bg_depth.bindless_slot);
                        if (planar_ready) {
                            wp.planar[0] = images.water_planar_color.bindless_slot;
                            wp.planar[1] = images.water_planar_depth.bindless_slot;
                            wp.planar[2] = 1u;
                            wp.planar_mirror = planar_mirror_addr;
                        }
                        std::memcpy(wslice.ptr, &wp, sizeof(wp));
                        interp_water_params = {&params, params.generation, wslice.address};
                        water_params_addr = wslice.address;
                    }
                }
            }
        }

        // Run enhanced lighting & AA strictly after 3D draws and before 2D HUD draws on native frames too!
        if (!clear) {
            if (!rb.setup.through) {
                interp_saw_3d = true;
            } else if (interp_saw_3d && !interp_lit && !rb.setup.self_sampled) {
                const bool need_boundary = pass_hdr || use_fsr ||
                                           (active_lighting().ready() &&
                                            (live_->enhanced_lighting.load(std::memory_order_relaxed) ||
                                             aa != LiveSettings::kAaOff ||
                                             vk::LightingPipeline::gathering_cue_spots(interp_light_in) != 0u));
                if (need_boundary) {
                    vkCmdEndRendering(recording_cmd());
                    if (draw_failed) return discard_sample("scene draw");
                    if (!finish_scene_lighting()) return discard_sample("HDR conversion");
                    interp_lit = true;
                    // The 2D HUD draws into the single RGBA8 target.
                    pass_hdr = false;
                    obj_motion_pass_ = false;
                    ri.colorAttachmentCount = 1u;
                    if (use_fsr && upscale()) {
                        interp_upscaled = true;
                        fsr_need_reset_ = false;
                        jitter_x_ndc = 0.0f;
                        jitter_y_ndc = 0.0f;
                        mip_lod_bias = 0.0f;
                        capture_native_killcam();
                        ri.renderArea = {{0, 0}, {disp_w, disp_h}};
                        vp_full = {0.0f, 0.0f,
                                   static_cast<float>(disp_w) * static_cast<float>(blend_older_.width) / 480.0f,
                                   static_cast<float>(disp_h) * static_cast<float>(blend_older_.height) / 272.0f,
                                   0.0f, 1.0f};
                    } else {
                        capture_native_killcam();
                    }
                    // Route post-3D 2D HUD draws to the separate transparent hud_layer_ (composited after FSR4 and
                    // Frame Gen) whenever all remaining batches use premultiplied-alpha-compatible blend modes.
                    bool can_use_hud_layer = ctx_.caps.extended_dynamic_state3;
                    if (can_use_hud_layer) {
                        for (auto hi = it; hi != blend_older_.batches.end(); ++hi) {
                            if (hi->v_count == 0 || hi->setup.target != blend_older_.shown_addr) continue;
                            const auto HR = [&](std::uint32_t reg) { return key_reg(hi->setup.key, reg); };
                            if ((HR(kClearMode) & 1u) != 0u || !hi->setup.through || hi->setup.self_sampled) {
                                can_use_hud_layer = false;
                                break;
                            }
                            if ((HR(kAlphaBlendEnable) & 1u) != 0u) {
                                const std::uint32_t bm = HR(kBlendMode);
                                const std::uint32_t op = (bm >> 8u) & 0xFu;
                                const std::uint32_t sf = bm & 0xFu;
                                const std::uint32_t df = (bm >> 4u) & 0xFu;
                                // Premultiplied-alpha HUD supports ADD with src/const/alpha factors and dst != DST_COLOR/DST_ALPHA.
                                if (op != 0u || sf == 0u || sf == 1u || sf == 4u || sf == 5u ||
                                    df == 0u || df == 1u || df == 4u || df == 5u) {
                                    can_use_hud_layer = false;
                                    break;
                                }
                            }
                        }
                    }
                    auto &hud_img = hud_targets_[static_cast<std::size_t>(native_slot_)];
                    // Allocate HUD layer at full display resolution (zero reallocation under DRS; keeps HUD/text razor-sharp).
                    const std::uint32_t hud_w = interp_upscaled ? disp_w : max_rw;
                    const std::uint32_t hud_h = interp_upscaled ? disp_h : max_rh;
                    if (can_use_hud_layer &&
                        (hud_img.image == VK_NULL_HANDLE || hud_img.width != hud_w || hud_img.height != hud_h)) {
                        retire_image(hud_img);
                        if (!hud_img.create(ctx_, &descriptors_, "hud layer", hud_w, hud_h, VK_FORMAT_R8G8B8A8_UNORM,
                                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                            VK_IMAGE_ASPECT_COLOR_BIT)) {
                            can_use_hud_layer = false;
                        }
                    }
                    if (fg_frame) fg_capture_pre_hud();
                    if (can_use_hud_layer) {
                        interp_hud_layer = true;
                        hud_layer_pass_ = true;
                        if (!interp_upscaled && (pw != hud_w || ph != hud_h)) {
                            ri.renderArea = {{0, 0}, {hud_w, hud_h}};
                            vp_full = {0.0f, 0.0f,
                                       static_cast<float>(hud_w) * static_cast<float>(blend_older_.width) / 480.0f,
                                       static_cast<float>(hud_h) * static_cast<float>(blend_older_.height) / 272.0f,
                                       0.0f, 1.0f};
                        }
                        transition_resource(hud_img, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                        color_atts[0].imageView = hud_img.view;
                        color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        color_atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                        color_atts[0].clearValue.color = {{0.0f, 0.0f, 0.0f, 0.0f}};
                        if (interp_upscaled) {
                            transition_resource(fsr_out_depth_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                            depth_att.imageView = fsr_out_depth_.view;
                            depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                            depth_att.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                        } else {
                            transition_resource(interp_rt_.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                                VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                                VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                            depth_att.imageView = interp_rt_.depth.view;
                            depth_att.loadOp = (pw != hud_w || ph != hud_h) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
                            depth_att.storeOp = (pw != hud_w || ph != hud_h) ? VK_ATTACHMENT_STORE_OP_DONT_CARE : VK_ATTACHMENT_STORE_OP_STORE;
                        }
                    } else if (interp_upscaled) {
                        transition_resource(fsr_out_color_, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                        transition_resource(fsr_out_depth_, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                        color_atts[0].imageView = fsr_out_color_.view;
                        color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                        color_atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                        depth_att.imageView = fsr_out_depth_.view;
                        depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                        depth_att.storeOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
                    } else {
                        transition_resource(interp_rt_.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
                        transition_resource(interp_rt_.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                                            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
                        color_atts[0].imageView = interp_rt_.color.view;
                        color_atts[0].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                        color_atts[0].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                        depth_att.imageView = interp_rt_.depth.view;
                        depth_att.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
                        depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
                    }
                    ctx_.checkpoint(recording_cmd(), vk::Context::Pass::Hud);
                    sync_rendering_attachments(recording_cmd());
                    vkCmdBeginRendering(recording_cmd(), &ri);
                    vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
                    vkCmdSetViewport(recording_cmd(), 0, 1, &vp_full);
                    interp_state.reset();
                    last_vb = VK_NULL_HANDLE;
                }
            }
        }

        draw_recorded_batch(rb, clear, is_soft_particle, water_params_addr, false);
    }

    vkCmdEndRendering(recording_cmd());
    if (draw_failed) return discard_sample("scene or HUD draw");
    if (pass_hdr && !interp_saw_3d) return discard_sample("empty HDR scene");
    hud_layer_pass_ = false;
    if (interp_hud_layer) {
        auto &hud_img = hud_targets_[static_cast<std::size_t>(native_slot_)];
        transition_resource(hud_img, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        pending_hud_slot_ = hud_img.bindless_slot;
        pending_hud_uv_[0] = 1.0f;
        pending_hud_uv_[1] = 1.0f;
    }
    mark_pass(kGpuSceneEnd);
    const auto loop_end = cpu_time();
    const auto lighting_in_loop_ns = draw_cpu.lighting_ns;
    if (frame_trace_) {
        unsigned scenery = 0, placeable = 0, culled = 0;
        for (const auto &rb : blend_older_.batches) {
            scenery += rb.is_scenery;
            placeable += rb.placement != UINT32_MAX;
            culled += off_screen(rb);
        }
        std::fprintf(stderr, "[vk][native-work] scene=%llu draws=%zu shared_transforms=%zu paired_transforms=%zu "
                             "transform_kb=%zu palettes=%u batches=%zu scenery=%u cullable=%u culled=%u indirect_groups=%zu "
                             "water=%u water_visible=%u mirror_share=%.2f rt_dynamic_tris=%u rt_record_us=%.2f\n",
                     static_cast<unsigned long long>(blend_older_.scene), ndraws, shared_transforms, native_pairs_.size(),
                     (transform_count * sizeof(vk::DrawTransform) + ndraws * sizeof(std::uint32_t)) / 1024u,
                     bone_palette_idx, blend_older_.batches.size(), scenery, placeable, culled,
                     indirect_groups.size(), water_batches, water_visible, static_cast<double>(mirror_share),
                     rt_place_triangles_, std::chrono::duration<double, std::micro>(rt_elapsed).count());
    }
    if (interp_saw_3d && !interp_lit) {
        if (!finish_scene_lighting()) return discard_sample("HDR conversion");
        if (use_fsr && upscale()) {
            interp_upscaled = true;
            fsr_need_reset_ = false;
        }
        capture_native_killcam();
    }
    if (time_gpu)
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, native_gpu_queries_,
                             query_base + kGpuFrameEnd);
    const PresentSource source{SampleKind::NativeCamera, blend_older_.scene, 0u};
    const auto present_scene = [&](std::uint32_t slot, float uv_x, float uv_y) {
        const auto seq = submit_sequence_;
        const bool presented = show_to_swapchain(slot, uv_x, uv_y, true, source, true);
        if (time_draw_cpu && submit_sequence_ != seq) {
            using Us = std::chrono::duration<double, std::micro>;
            std::fprintf(stderr,
                         "[vk][native-placement-cpu] seq=%llu scene=%llu total_us=%.2f draws=%zu\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene),
                         Us(placement_elapsed).count(), ndraws);
            std::fprintf(stderr,
                         "[vk][native-draw-cpu] seq=%llu scene=%llu setup_us=%.2f loop_us=%.2f "
                         "state_us=%.2f emit_us=%.2f water_us=%.2f reflection_us=%.2f soft_depth_us=%.2f "
                         "lighting_in_loop_us=%.2f lighting_tail_us=%.2f draws=%u through_draws=%u reflection_draws=%u\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene),
                         Us(loop_begin - setup_begin).count(), Us(loop_end - loop_begin).count(),
                         draw_cpu.state_ns / 1000.0, draw_cpu.emit_ns / 1000.0,
                         draw_cpu.water_ns / 1000.0, draw_cpu.reflection_ns / 1000.0, draw_cpu.soft_depth_ns / 1000.0,
                         lighting_in_loop_ns / 1000.0, (draw_cpu.lighting_ns - lighting_in_loop_ns) / 1000.0,
                         draw_cpu.draws, draw_cpu.through_draws, draw_cpu.reflection_draws);
        }
        return presented;
    };
    if (fg_frame) {
        // No HUD drawn: the picture before the HUD is the final one.
        fg_capture_pre_hud();
        if (fg_pre_captured_) {
            fg_capture_final(interp_upscaled ? fsr_out_color_ : interp_rt_.color, interp_hud_layer);
            return fg_present_bundle(blend_older_.scene);
        }
    }
    if (interp_upscaled) {
        transition_resource(fsr_out_color_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        ctx_.checkpoint(recording_cmd(), vk::Context::Pass::Present);
        maybe_save_vk_snapshot(fsr_out_color_, disp_w, disp_h);
        return present_scene(fsr_out_color_.bindless_slot, 1.0f, 1.0f);
    }
    transition_resource(interp_rt_.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);

    const float uv_x = static_cast<float>(vis_w) / static_cast<float>(interp_rt_.color.width);
    const float uv_y = static_cast<float>(vis_h) / static_cast<float>(interp_rt_.color.height);
    maybe_save_vk_snapshot(interp_rt_.color, vis_w, vis_h);
    return present_scene(interp_rt_.color.bindless_slot, uv_x, uv_y);
}

} // namespace mhf::psp::vkimpl
