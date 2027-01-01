// Frame generation on top of the native render clock (Phase G). Real native frames render exactly as with frame
// generation off, as fast as the GPU allows. When a real frame B is done, the same submission builds N - 1 frames
// between the real frame before it, A, and B, from pictures, motion and depth (frame_gen.comp), and draws them and B
// into swapchain images. Those wait in fg_queue_ and are presented evenly across the measured real frame interval,
// while the GPU already renders the next real frame. Shown frames = N x real frames; one real interval of latency.

#include "vk_backend_impl.hpp"

#include "vk_shaders_spv.hpp"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <span>

namespace mhf::psp::vkimpl {

namespace {

// frame_gen.comp's modes and push constants.
enum FrameGenMode : std::uint32_t {
    kFgCapture = 0,
    kFgCaptureFinal = 1,
    kFgClear = 2,
    kFgSplat = 3,
    kFgFill = 4,
    kFgResolve = 5,
    kFgClaim = 6,
};

struct FrameGenPush {
    VkDeviceAddress params;
    VkDeviceAddress keys;
    std::uint32_t mode;
    std::uint32_t cur;
    std::uint32_t src_slot; // capture: bindless source
    std::uint32_t outs;     // generation: generated frames
    std::uint32_t render_size[2];
    std::uint32_t disp_size[2];
    float phases[4];        // generation: output k is at t = phases[k] between A (0) and B (1)
    std::uint32_t pre_slots[2];
    std::uint32_t linear_sampler;
    std::uint32_t separate_hud;
    std::uint32_t prev_render_size[2];
    std::uint32_t prev_disp_size[2];
};
static_assert(sizeof(FrameGenPush) == 96);

constexpr std::uint32_t kFgBindings = 7u;
constexpr std::uint32_t kFgOuts = 3u;
constexpr std::uint32_t kFgImages = 2u * 4u + kFgOuts * 2u + 2u;

// Fixed multipliers generate N - 1 images together. Auto can fill a whole chunk.
constexpr std::uint32_t output_count(int mode) {
    return mode == 1 ? kFgOuts : mode > 1 ? static_cast<std::uint32_t>(mode - 1) : 0u;
}

// pre, final, linz, mv, lo: per real frame; fill, out: per generated frame.
constexpr std::uint32_t binding_count(std::uint32_t binding) { return binding == 4u || binding == 5u ? kFgOuts : 2u; }

} // namespace

bool VkBackend::init_frame_gen() {
    // The splat keeps depth and motion in one 64-bit atomic.
    if (!ctx_.caps.int64_buffer_atomics) {
        std::fprintf(stderr, "[vk][frame-gen] unavailable: no 64-bit buffer atomics\n");
        return false;
    }
    auto fail = [&]() {
        destroy_frame_gen();
        return false;
    };
    // Set 1: pre[2], final[2], linz[2], mv[2], fill[3], out[3], lo[2] (storage images).
    VkDescriptorSetLayoutBinding b[kFgBindings]{};
    for (std::uint32_t i = 0; i < kFgBindings; ++i)
        b[i] = {i, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, binding_count(i), VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo dslci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr, 0,
                                                kFgBindings, b};
    if (vkCreateDescriptorSetLayout(ctx_.device, &dslci, nullptr, &fg_set_layout_) != VK_SUCCESS) return fail();
    const VkDescriptorSetLayout sets[2] = {descriptors_.layout(), fg_set_layout_};
    const VkPushConstantRange pcr{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(FrameGenPush)};
    const VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, sets, 1, &pcr};
    if (vkCreatePipelineLayout(ctx_.device, &plci, nullptr, &fg_pipe_layout_) != VK_SUCCESS) return fail();
    auto mod = ctx_.create_scoped_shader_module(vk::shaders::kFrameGenCompSpv);
    if (!mod) return fail();
    VkComputePipelineCreateInfo cpci{};
    cpci.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO;
    cpci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod,
                  "main", nullptr};
    cpci.layout = fg_pipe_layout_;
    const VkResult pr = vkCreateComputePipelines(ctx_.device, ctx_.pipeline_cache, 1, &cpci, nullptr, &fg_pipe_);
    if (pr != VK_SUCCESS) return fail();
    // Two sets used in turn: a resize rewrites the one the frames in flight no longer use.
    const VkDescriptorPoolSize ps{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 2u * kFgImages};
    const VkDescriptorPoolCreateInfo dpci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO, nullptr, 0, 2, 1, &ps};
    if (vkCreateDescriptorPool(ctx_.device, &dpci, nullptr, &fg_pool_) != VK_SUCCESS) return fail();
    const VkDescriptorSetLayout layouts[2] = {fg_set_layout_, fg_set_layout_};
    const VkDescriptorSetAllocateInfo dsai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO, nullptr, fg_pool_, 2, layouts};
    if (vkAllocateDescriptorSets(ctx_.device, &dsai, fg_sets_.data()) != VK_SUCCESS) return fail();
    const VkQueryPoolCreateInfo qpci{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP,
                                     2u * static_cast<std::uint32_t>(fg_present_cmds_.size()), 0};
    if (vkCreateQueryPool(ctx_.device, &qpci, nullptr, &fg_queries_) != VK_SUCCESS) fg_queries_ = VK_NULL_HANDLE;
    const VkSemaphoreCreateInfo sem_ci{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, nullptr, 0};
    for (auto &present : fg_present_cmds_) {
        const VkCommandPoolCreateInfo pool_ci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr,
                                              VK_COMMAND_POOL_CREATE_TRANSIENT_BIT, ctx_.families.graphics};
        if (vkCreateCommandPool(ctx_.device, &pool_ci, nullptr, &present.pool) != VK_SUCCESS) return fail();
        const VkCommandBufferAllocateInfo cbai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, present.pool,
                                               VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
        if (vkAllocateCommandBuffers(ctx_.device, &cbai, &present.cmd) != VK_SUCCESS) return fail();
        for (auto &sem : present.image_available)
            if (vkCreateSemaphore(ctx_.device, &sem_ci, nullptr, &sem) != VK_SUCCESS) return fail();
    }
    return true;
}

void VkBackend::fg_images(const std::function<void(vk::Image &, bool shown)> &fn) {
    for (auto &h : fg_hist_) {
        fn(h.pre, true);
        fn(h.final, true);
        fn(h.linz, false);
        fn(h.mv, false);
        fn(h.lo, false);
    }
    for (auto &r : fg_fill_) {
        if (!r.empty()) fn(r, false);
    }
    for (auto &out : fg_out_) {
        if (!out.empty()) fn(out, true);
    }
}

void VkBackend::destroy_frame_gen() {
    fg_images([&](vk::Image &r, bool shown) { r.destroy_now(ctx_, shown ? &descriptors_ : nullptr); });
    fg_keys_.destroy_now(ctx_);
    if (fg_queries_ != VK_NULL_HANDLE) vkDestroyQueryPool(ctx_.device, fg_queries_, nullptr);
    fg_queries_ = VK_NULL_HANDLE;
    for (auto &pc : fg_present_cmds_) {
        for (auto sem : pc.image_available)
            if (sem != VK_NULL_HANDLE) vkDestroySemaphore(ctx_.device, sem, nullptr);
        if (pc.pool != VK_NULL_HANDLE) vkDestroyCommandPool(ctx_.device, pc.pool, nullptr);
    }
    fg_present_cmds_ = {};
    fg_query_written_ = {};
    if (fg_pipe_ != VK_NULL_HANDLE) vkDestroyPipeline(ctx_.device, fg_pipe_, nullptr);
    if (fg_pipe_layout_ != VK_NULL_HANDLE) vkDestroyPipelineLayout(ctx_.device, fg_pipe_layout_, nullptr);
    if (fg_pool_ != VK_NULL_HANDLE) vkDestroyDescriptorPool(ctx_.device, fg_pool_, nullptr);
    if (fg_set_layout_ != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(ctx_.device, fg_set_layout_, nullptr);
    fg_pipe_ = VK_NULL_HANDLE;
    fg_pipe_layout_ = VK_NULL_HANDLE;
    fg_pool_ = VK_NULL_HANDLE;
    fg_sets_ = {};
    fg_set_timeline_ = {};
    fg_set_ = VK_NULL_HANDLE;
    fg_set_layout_ = VK_NULL_HANDLE;
}

void VkBackend::release_frame_gen_images() {
    fg_images([&](vk::Image &r, bool) { retire_image(r); });
    retirer_.retire(fg_keys_, vk::after_recording(ctx_));
    fg_set_ = VK_NULL_HANDLE;
    fg_disp_w_ = fg_disp_h_ = fg_render_w_ = fg_render_h_ = 0;
    fg_active_disp_w_ = fg_active_disp_h_ = fg_active_render_w_ = fg_active_render_h_ = 0;
    fg_slot_disp_w_ = {};
    fg_slot_disp_h_ = {};
    fg_slot_render_w_ = {};
    fg_slot_render_h_ = {};
}

bool VkBackend::ensure_frame_gen_images(std::uint32_t disp_w, std::uint32_t disp_h, std::uint32_t render_w,
                                        std::uint32_t render_h) {
    if (fg_sets_[0] == VK_NULL_HANDLE || output_count(native_fg_) == 0u) return false;
    if (fg_set_ != VK_NULL_HANDLE && fg_disp_w_ == disp_w && fg_disp_h_ == disp_h && fg_render_w_ == render_w &&
        fg_render_h_ == render_h)
        return true;
    const auto set_index = fg_set_index_ ^ 1u;
    // A rapid resize can reuse a set still referenced by a recent submission.
    // Wait before retiring the old images or allocating the new ones.
    if (!wait_gpu(ctx_.graphics_timeline, fg_set_timeline_[set_index], "frame generation resize wait")) return false;
    release_frame_gen_images();
    reset_frame_gen();
    constexpr VkImageUsageFlags storage = VK_IMAGE_USAGE_STORAGE_BIT;
    constexpr VkImageUsageFlags shown = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    constexpr VkImageAspectFlags color = VK_IMAGE_ASPECT_COLOR_BIT;
    bool ok = true;
    const auto field_w = (render_w + 1u) / 2u, field_h = (render_h + 1u) / 2u;
    const VkFormat color_fmt = ctx_.scene_color_format();
    for (auto &h : fg_hist_) {
        ok = ok && h.pre.create(ctx_, &descriptors_, "frame gen pre", disp_w, disp_h, color_fmt, shown, color) &&
             h.final.create(ctx_, &descriptors_, "frame gen final", disp_w, disp_h, color_fmt, shown, color) &&
             h.linz.create(ctx_, nullptr, "frame gen depth", render_w, render_h, VK_FORMAT_R16_SFLOAT, storage, color) &&
             h.mv.create(ctx_, nullptr, "frame gen motion", render_w, render_h, VK_FORMAT_R16G16_SFLOAT, storage, color) &&
             h.lo.create(ctx_, nullptr, "frame gen field", field_w, field_h, VK_FORMAT_R32G32_UINT, storage, color);
    }
    const auto outputs = output_count(native_fg_);
    for (auto &fill : std::span(fg_fill_).first(outputs))
        ok = ok && fill.create(ctx_, nullptr, "frame gen fill", field_w, field_h, VK_FORMAT_R16G16B16A16_SFLOAT, storage, color);
    // The shader keeps its claim layer at index three for every multiplier.
    ok = ok && fg_keys_.create(ctx_, "frame gen keys",
                               VkDeviceSize{field_w} * field_h * (kFgOuts + 1u) * sizeof(std::uint64_t),
                               VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT,
                               vk::device_memory());
    for (auto &out : std::span(fg_out_).first(outputs))
        ok = ok && out.create(ctx_, &descriptors_, "frame gen out", disp_w, disp_h, color_fmt,
                              shown | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, color); // snapshot readback
    if (!ok) {
        release_frame_gen_images();
        return false;
    }
    std::array<VkDescriptorImageInfo, kFgImages> ii{};
    std::size_t n = 0;
    const auto info = [&](const vk::Image &r) { ii[n++] = {VK_NULL_HANDLE, r.view, VK_IMAGE_LAYOUT_GENERAL}; };
    // Resolve samples pre through set 0 while the same views remain storage images in set 1.
    for (auto &h : fg_hist_) {
        descriptors_.update_texture(ctx_, h.pre.bindless_slot, h.pre.view, VK_IMAGE_LAYOUT_GENERAL);
        info(h.pre);
    }
    for (auto &h : fg_hist_) info(h.final);
    for (auto &h : fg_hist_) info(h.linz);
    for (auto &h : fg_hist_) info(h.mv);
    // The shader declares three descriptors per array. Unused entries still require valid views.
    for (const auto &r : fg_fill_) info(r.empty() ? fg_fill_[0] : r);
    for (const auto &out : fg_out_) info(out.empty() ? fg_out_[0] : out);
    for (auto &h : fg_hist_) info(h.lo);
    fg_set_index_ = set_index;
    fg_set_ = fg_sets_[fg_set_index_];
    VkWriteDescriptorSet w[kFgBindings]{};
    for (std::uint32_t i = 0, first = 0; i < kFgBindings; ++i) {
        w[i] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, fg_set_, i, 0, binding_count(i),
                VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &ii[first], nullptr, nullptr};
        first += binding_count(i);
    }
    vkUpdateDescriptorSets(ctx_.device, kFgBindings, w, 0, nullptr);
    fg_disp_w_ = disp_w;
    fg_disp_h_ = disp_h;
    fg_render_w_ = render_w;
    fg_render_h_ = render_h;
    return true;
}

void VkBackend::fg_storage_layout() {
    fg_images([&](vk::Image &r, bool) {
        transition_resource(r, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    });
    // An earlier submission may still read the history this one overwrites (the layouts do not change, so the
    // transitions above emit nothing for it).
    const VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                              VK_ACCESS_2_SHADER_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
    const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(recording_cmd(), &dep);
}

void VkBackend::fg_dispatch(std::uint32_t mode, std::uint32_t layers, std::uint32_t src_slot, VkDeviceAddress params) {
    const bool display = mode == kFgCaptureFinal || mode == kFgResolve;
    const bool field = (mode >= kFgClear && mode <= kFgFill) || mode == kFgClaim; // the half-size motion field
    const std::uint32_t active_rw = fg_active_render_w_ ? fg_active_render_w_ : fg_render_w_;
    const std::uint32_t active_rh = fg_active_render_h_ ? fg_active_render_h_ : fg_render_h_;
    const std::uint32_t active_dw = fg_active_disp_w_ ? fg_active_disp_w_ : fg_disp_w_;
    const std::uint32_t active_dh = fg_active_disp_h_ ? fg_active_disp_h_ : fg_disp_h_;
    const std::uint32_t prev_idx = fg_cur_ ^ 1u;
    const std::uint32_t prev_rw = fg_slot_render_w_[prev_idx] ? fg_slot_render_w_[prev_idx] : active_rw;
    const std::uint32_t prev_rh = fg_slot_render_h_[prev_idx] ? fg_slot_render_h_[prev_idx] : active_rh;
    const std::uint32_t prev_dw = fg_slot_disp_w_[prev_idx] ? fg_slot_disp_w_[prev_idx] : active_dw;
    const std::uint32_t prev_dh = fg_slot_disp_h_[prev_idx] ? fg_slot_disp_h_[prev_idx] : active_dh;
    // The capture covers both the render size (motion) and the display size (picture).
    // Splat iterates both cur and prev field domains so dispatch over max(cur, prev) field size.
    const std::uint32_t field_w = mode == kFgSplat ? (std::max(active_rw, prev_rw) + 1u) / 2u : (active_rw + 1u) / 2u;
    const std::uint32_t field_h = mode == kFgSplat ? (std::max(active_rh, prev_rh) + 1u) / 2u : (active_rh + 1u) / 2u;
    const std::uint32_t w = display ? active_dw : field ? field_w : std::max(active_rw, active_dw);
    const std::uint32_t h = display ? active_dh : field ? field_h : std::max(active_rh, active_dh);
    const FrameGenPush push{params,
                            fg_keys_.address,
                            mode,
                            fg_cur_,
                            src_slot,
                            fg_outs_,
                            {active_rw, active_rh},
                            {active_dw, active_dh},
                            {fg_phases_[0], fg_phases_[1], fg_phases_[2], fg_phases_[3]},
                            {fg_hist_[0].pre.bindless_slot, fg_hist_[1].pre.bindless_slot},
                            vk::BindlessDescriptors::sampler_index(true, false, true, true, 1),
                            pending_hud_slot_ != 0u ? 1u : 0u,
                            {prev_rw, prev_rh},
                            {prev_dw, prev_dh}};
    VkCommandBuffer cmd = recording_cmd();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fg_pipe_);
    const VkDescriptorSet sets[2] = {descriptors_.set(), fg_set_};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, fg_pipe_layout_, 0, 2, sets, 0, nullptr);
    vkCmdPushConstants(cmd, fg_pipe_layout_, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push);
    vkCmdDispatch(cmd, (w + 7u) / 8u, (h + 7u) / 8u, layers);
    // Each mode reads what the one before it wrote (images and the key buffer).
    const VkMemoryBarrier2 mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                              VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                                  VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
    const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &mb, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(cmd, &dep);
}

bool VkBackend::fg_capture_pre(vk::Image &color, vk::Image &depth, std::uint32_t disp_w,
                               std::uint32_t disp_h, std::uint32_t render_w, std::uint32_t render_h,
                               std::uint32_t max_disp_w, std::uint32_t max_disp_h,
                               std::uint32_t max_render_w, std::uint32_t max_render_h, float jx, float jy) {
    end_render_pass();
    if (!ensure_frame_gen_images(max_disp_w, max_disp_h, max_render_w, max_render_h)) return false;
    auto slice = recording_frame().params.allocate(sizeof(vk::MotionVectorParams), 16);
    if (!slice.ptr) return false;

    // The same reprojection as the upscaler's motion vectors (run_fsr_upscale_pass), from this frame to the real
    // native frame before it.
    vk::MotionVectorParams mvp{};
    fill_motion_projection(mvp, render_w, render_h, jx, jy);
    mvp.slots[0] = depth.bindless_slot;
    mvp.slots[1] = render_w;
    mvp.slots[2] = render_h;
    if (native_prev_from_curr_) {
        const auto &m = *native_prev_from_curr_;
        for (int c = 0; c < 4; ++c) {
            mvp.row0[c] = m[c * 4 + 0];
            mvp.row1[c] = m[c * 4 + 1];
            mvp.row2[c] = m[c * 4 + 2];
        }
        mvp.slots[3] = 1u;
        auto &obj_motion = scratch().obj_motion;
        if (obj_motion_slot_ != 0u && obj_motion.bindless_slot == obj_motion_slot_) {
            transition_resource(obj_motion, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            mvp.obj_slots[0] = obj_motion_slot_;
        }
    }
    std::memcpy(slice.ptr, &mvp, sizeof(mvp));

    // The new frame goes into the other history slot; the pair is usable when the camera continued from the last one.
    fg_pair_valid_ = fg_cur_valid_ && native_prev_from_curr_.has_value() && fg_motion_known_;
    fg_cur_ ^= 1u;
    fg_cur_valid_ = false;
    fg_active_disp_w_ = disp_w;
    fg_active_disp_h_ = disp_h;
    fg_active_render_w_ = render_w;
    fg_active_render_h_ = render_h;
    fg_slot_disp_w_[fg_cur_] = disp_w;
    fg_slot_disp_h_[fg_cur_] = disp_h;
    fg_slot_render_w_[fg_cur_] = render_w;
    fg_slot_render_h_[fg_cur_] = render_h;
    transition_resource(color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    transition_resource(depth, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    fg_storage_layout();
    fg_dispatch(kFgCapture, 1u, color.bindless_slot, slice.address);
    fg_pre_captured_ = true;
    return true;
}

void VkBackend::fg_capture_final(vk::Image &color, bool separate_hud) {
    if (!separate_hud) {
        end_render_pass();
        transition_resource(color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                            VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        fg_storage_layout();
        fg_dispatch(kFgCaptureFinal, 1u, color.bindless_slot, 0u);
    }
    fg_cur_valid_ = true;
    fg_pre_captured_ = false;

    // The real frame rate, from the interval between real frames (a long gap is a pause, not a rate).
    const auto now = std::chrono::steady_clock::now();
    if (fg_last_real_.time_since_epoch().count() != 0) {
        const auto dt = std::chrono::duration_cast<std::chrono::nanoseconds>(now - fg_last_real_);
        if (dt >= std::chrono::milliseconds(2) && dt <= std::chrono::milliseconds(100))
            fg_real_period_ = fg_real_period_.count() == 0 ? dt : (fg_real_period_ * 7 + dt) / 8;
    }
    fg_last_real_ = now;
}

void VkBackend::fg_generate(const float *phases, std::uint32_t outs) {
    // Every generated frame of the bundle in the same dispatches, one per z layer (splats: two layers each, B and A).
    fg_outs_ = outs;
    std::copy_n(phases, outs, fg_phases_.begin());
    fg_storage_layout();
    fg_dispatch(kFgClear, outs + 1u, 0u, 0u); // and the claims
    fg_dispatch(kFgClaim, 1u, 0u, 0u);
    fg_dispatch(kFgSplat, 2u * outs, 0u, 0u);
    fg_dispatch(kFgFill, outs, 0u, 0u);
    fg_dispatch(kFgResolve, outs, 0u, 0u);
}

std::int64_t VkBackend::fg_refresh_ns() const noexcept {
    if (swapchain_.timing.refresh_ns) return static_cast<std::int64_t>(swapchain_.timing.refresh_ns);
    return native_refresh_ns_ > 0 ? native_refresh_ns_ : 16'666'667;
}

std::int64_t VkBackend::fg_shown_period_ns() const noexcept {
    const double cap = pacer_.generated_cap_fps(fg_every_refresh());
    const std::int64_t refresh = fg_refresh_ns();
    // Within half a percent the cap is the refresh itself.
    const auto period = cap > 0.0 ? static_cast<std::int64_t>(1e9 / cap) : refresh;
    return period > refresh + refresh / 200 ? period : refresh;
}

std::uint32_t VkBackend::fg_plan_bundle(std::array<float, kFgBundle> &phases) {
    // The content time each shown frame stands for, between A (the real frame before) and B (this one).
    const std::int64_t ta = fg_last_sample_ns_, tb = native_frame_timing_.sample_ns;
    fg_last_sample_ns_ = tb;
    if (native_fg_ >= 2) {
        // xN: N frames per real frame, evenly between A and B, ending with B.
        const std::uint32_t frames = fg_pair_valid_ && fg_real_period_.count() > 0 ? static_cast<std::uint32_t>(native_fg_)
                                                                                   : 1u;
        for (std::uint32_t k = 0; k < frames; ++k) phases[k] = static_cast<float>(k + 1u) / static_cast<float>(frames);
        return frames;
    }
    // Auto: one frame per refresh (or per period of a lower cap), each that much content time after the one before, so
    // motion advances evenly whatever the real rate. B itself is shown only when a refresh lands on it.
    if (!fg_pair_valid_ || tb <= ta || !fg_auto_clock_.started()) {
        fg_auto_clock_.restart_at(tb);
        fg_auto_clock_.add_pending(1);
        phases[0] = 1.0f;
        return 1u;
    }
    return fg_auto_clock_.plan(ta, tb, fg_shown_period_ns(), steady_ns(std::chrono::steady_clock::now()),
                               fg_queue_.size() + (submitted_image_ ? 1u : 0u),
                               fg_display_queue_.slip(fg_refresh_ns() + FrameGenClock::kMarginNs, fg_shown_period_ns()),
                               phases);
}

void VkBackend::fg_note_auto_ready(std::chrono::steady_clock::time_point now) {
    // The first frame of each Auto bundle, in order: its completion tells the content clock how early it was.
    if (native_fg_ != 1) return;
    const auto completed = ctx_.query_timeline(ctx_.graphics_timeline);
    const auto note = [&](SubmittedImage &image) {
        if (image.fg_bundle_frames == 0u) return true;
        if (image.timeline > completed) return false;
        fg_auto_clock_.on_ready(steady_ns(now), std::exchange(image.fg_bundle_frames, 0u), fg_shown_period_ns());
        return true;
    };
    if (submitted_image_ && !note(*submitted_image_)) return;
    for (auto &image : fg_queue_)
        if (!note(image)) return;
}

void VkBackend::fg_note_ready(std::chrono::steady_clock::time_point ready) noexcept {
    // A real bundle became ready on the GPU. A gap past 100 ms is a pause, not a rate: the window starts again.
    if (fg_ready_.last.time_since_epoch().count() != 0) {
        const auto dt = std::chrono::duration_cast<std::chrono::nanoseconds>(ready - fg_ready_.last).count();
        if (dt > 100'000'000) fg_ready_.count = 0;
        else if (dt > 0) fg_ready_.ns[fg_ready_.count++ % fg_ready_.ns.size()] = dt;
    }
    fg_ready_.last = ready;
}

std::chrono::nanoseconds VkBackend::fg_xn_spacing(std::uint32_t frames) const noexcept {
    // FSR 3.1's frame pacing: the mean real interval split evenly, less a tenth of its deviation and 0.1 ms, so the
    // display stays just ahead of the real frames. Until ten intervals are known, the smoothed CPU-side period.
    if (!fg_ready_.full()) return fg_real_period_ / static_cast<std::int64_t>(frames);
    const double spacing = fg_ready_.mean() / static_cast<double>(frames) - 0.1 * fg_ready_.deviation() - 100'000.0;
    return std::chrono::nanoseconds(static_cast<std::int64_t>(std::max(spacing, 0.0)));
}

bool VkBackend::fg_take_present_slot(std::chrono::steady_clock::time_point now, std::chrono::nanoseconds spacing) {
    // Spaced on an absolute grid from the previous present; a late present restarts the grid instead of catching up
    // (catching up shows the next frame early: an uneven pair). Wake-up delays below kFgGridSlack stay on the grid.
    const auto due = fg_present_at_ + spacing;
    if (now < due) return false;
    fg_present_at_ = now > due + std::min<std::chrono::nanoseconds>(spacing / 2, kFgGridSlack) ? now : due;
    return true;
}

bool VkBackend::fg_present_bundle(std::uint64_t scene) {
    struct ClearPendingHud {
        std::uint32_t &slot;
        ~ClearPendingHud() noexcept { slot = 0u; }
    } clear_hud{pending_hud_slot_};
    // Snapshot pacing/content-time so returning false before acquiring any swapchain image never advances them.
    const std::int64_t saved_real_due_ns = fg_real_due_ns_;
    const std::int64_t saved_last_sample_ns = fg_last_sample_ns_;
    const double saved_last_tick = fg_last_tick_;
    const FrameGenClock saved_auto_clock = fg_auto_clock_;
    auto rollback_pacing = [&]() noexcept {
        fg_real_due_ns_ = saved_real_due_ns;
        fg_last_sample_ns_ = saved_last_sample_ns;
        fg_last_tick_ = saved_last_tick;
        fg_auto_clock_ = saved_auto_clock;
        return false;
    };
    // Show the frames between the last two real frames (and the newest one when its time comes).
    std::array<float, kFgBundle> phases{};
    if (const std::int64_t period = fg_real_cap_period().count(); period > 0) {
        fg_real_due_ns_ = std::max(fg_real_due_ns_, native_frame_timing_.start_ns - period) + period +
                          fg_display_queue_.slip(fg_refresh_ns(), period);
    }
    const std::int64_t content_a = fg_last_sample_ns_; // A, for the trace
    const double tick_a = std::exchange(fg_last_tick_, native_frame_timing_.tick);
    const std::uint32_t frames = fg_plan_bundle(phases);
    // Auto with real frames faster than the refresh: this one's content time is not shown; its picture still serves
    // as the next pair's A. A queue the display fell far behind on is not added to either.
    if (frames == 0u || fg_queue_.size() >= 2u * phases.size()) {
        if (native_fg_ == 1) fg_auto_clock_.add_pending(-static_cast<std::int64_t>(frames));
        native_frame_timing_ = {};
        return true;
    }
    const auto [pw, ph] = window_size();
    if (swapchain_.handle == VK_NULL_HANDLE || swapchain_dirty_ || pw <= 0 || ph <= 0 ||
        static_cast<std::uint32_t>(pw) != swapchain_.extent.width ||
        static_cast<std::uint32_t>(ph) != swapchain_.extent.height) {
        // Recreated once every image of the old swapchain has been presented.
        swapchain_dirty_ = true;
        if (submitted_image_ || !fg_queue_.empty() || pw <= 0 || ph <= 0) return rollback_pacing();
        if (!recreate_swapchain(pw, ph) || !ensure_recording()) return rollback_pacing();
    }
    upload_overlay_if_needed();

    // Wait on the oldest present bundle first so its acquire semaphores, command pool and timestamp queries are free.
    const std::size_t present_idx = fg_present_next_ % fg_present_cmds_.size();
    auto &blits = fg_present_cmds_[present_idx];
    if (!wait_gpu(ctx_.graphics_timeline, blits.timeline, "frame generation present wait")) return rollback_pacing();

    // Acquire every image first: the number acquired is the number of frames shown.
    std::array<std::uint32_t, kFgBundle> images{};
    std::array<VkSemaphore, kFgBundle> acquired{};
    std::uint32_t count = 0;
    {
        // VkSwapchainKHR is externally synchronized: serialize vkAcquireNextImageKHR against present_worker_'s
        // vkQueuePresentKHR and presentation-timing queries on the same swapchain.
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        for (; count < frames; ++count) {
            const VkSemaphore sem = blits.image_available[count];
            const VkResult acq =
                vkAcquireNextImageKHR(ctx_.device, swapchain_.handle, 0u, sem, VK_NULL_HANDLE, &images[count]);
            if (acq == VK_SUBOPTIMAL_KHR || acq == VK_ERROR_OUT_OF_DATE_KHR) swapchain_dirty_ = true;
            if (acq == VK_NOT_READY || acq == VK_TIMEOUT || acq == VK_ERROR_OUT_OF_DATE_KHR) break;
            if (acq != VK_SUCCESS && acq != VK_SUBOPTIMAL_KHR) {
                fail_graphics("frame generation swapchain acquire", acq);
                return rollback_pacing();
            }
            acquired[count] = sem;
        }
    }
    if (count == 0u) {
        if (pace_trace_) ++pace_acquire_retries_;
        present_retry_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
        return rollback_pacing();
    }
    ++fg_present_next_;
    if (count < frames) {
        // Fewer images than planned: the ones there are reach B sooner.
        if (native_fg_ >= 2)
            for (std::uint32_t k = 0; k < count; ++k) phases[k] = static_cast<float>(k + 1u) / static_cast<float>(count);
        phases[count - 1u] = 1.0f;
        fg_auto_clock_.restart_at(fg_last_sample_ns_);
        fg_auto_clock_.add_pending(static_cast<std::int64_t>(count) - frames);
    }
    std::uint32_t generated = 0;
    while (generated < count && phases[generated] < 0.999f) ++generated;

    // GPU time of generation, two queries per present bundle, read back once blits.timeline completes.
    const std::uint32_t query = 2u * static_cast<std::uint32_t>(present_idx);
    const bool time_gpu = fg_queries_ != VK_NULL_HANDLE && recording_native_;
    if (time_gpu) {
        std::array<std::uint64_t, 2> ticks{};
        if (fg_query_written_[present_idx] &&
            vkGetQueryPoolResults(ctx_.device, fg_queries_, query, 2u, sizeof(ticks), ticks.data(),
                                  sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS) {
            const double us =
                static_cast<double>((ticks[1] - ticks[0]) & native_gpu_mask_) * native_gpu_ns_per_tick_ / 1000.0;
            fg_gpu_busy_us_ = fg_gpu_busy_us_ == 0.0 ? us : fg_gpu_busy_us_ * 0.9 + us * 0.1;
            if (pace_trace_) fg_gpu_us_sum_ += us;
            if (pace_trace_ && ++fg_gpu_samples_ == 120u) {
                std::fprintf(stderr, "[vk][frame-gen-gpu] avg_us=%.1f real_period_us=%lld\n",
                             fg_gpu_us_sum_ / fg_gpu_samples_,
                             static_cast<long long>(fg_real_period_.count() / 1000));
                fg_gpu_us_sum_ = 0.0;
                fg_gpu_samples_ = 0;
            }
        }
        vkCmdResetQueryPool(recording_cmd(), fg_queries_, query, 2u);
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, fg_queries_, query);
        fg_query_written_[present_idx] = true;
    }
    // Generated frames come in chunks of up to three: the first with the real frame, the others after the blits of
    // the chunk before (into the same images), so a long real interval needs no more images.
    const bool separate_hud = pending_hud_slot_ != 0u;
    auto &final = separate_hud ? fg_hist_[fg_cur_].pre : fg_hist_[fg_cur_].final;
    const auto chunk = output_count(native_fg_);
    const auto generate = [&](std::uint32_t first) {
        const std::uint32_t outs = std::min(chunk, generated - first);
        fg_generate(phases.data() + first, outs);
        for (std::uint32_t k = 0; k < outs; ++k)
            transition_resource(fg_out_[k], VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        if (!separate_hud)
            transition_resource(final, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };
    if (generated == 0u) {
        if (!separate_hud)
            transition_resource(final, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
                                VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    } else {
        generate(0u);
    }
    // The real frame and its generated ones go to the GPU in a batch of their own; only the blits into the swapchain
    // images wait for those images (under FIFO an acquired image can still be on screen), so real frames are never
    // held to the display's cadence.
    if (!waits_ok()) return false;
    end_render_pass();
    if (time_gpu)
        vkCmdWriteTimestamp2(recording_cmd(), VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, fg_queries_, query + 1u);
    end_guest_gpu_timing();
    if (const VkResult r = vkEndCommandBuffer(recording_cmd()); r != VK_SUCCESS) {
        fail_graphics("vkEndCommandBuffer", r);
        return false;
    }
    FrameSlice &slice = recording_frame();
    const VkCommandBuffer render_cmd = slice.cmd;
    if (const VkResult r = vkResetCommandPool(ctx_.device, blits.pool, 0); r != VK_SUCCESS) {
        fail_graphics("vkResetCommandPool", r);
        return false;
    }
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if (const VkResult r = vkBeginCommandBuffer(blits.cmd, &begin); r != VK_SUCCESS) {
        fail_graphics("vkBeginCommandBuffer", r);
        return false;
    }
    const std::uint32_t active_dw = fg_active_disp_w_ ? fg_active_disp_w_ : fg_disp_w_;
    const std::uint32_t active_dh = fg_active_disp_h_ ? fg_active_disp_h_ : fg_disp_h_;
    const float fg_uv_x = fg_disp_w_ ? static_cast<float>(active_dw) / static_cast<float>(fg_disp_w_) : 1.0f;
    const float fg_uv_y = fg_disp_h_ ? static_cast<float>(active_dh) / static_cast<float>(fg_disp_h_) : 1.0f;
    std::swap(slice.cmd, blits.cmd); // record_swapchain_blit records into recording_cmd()
    for (std::uint32_t k = 0; k < count; ++k) {
        if (k < generated && k > 0u && k % chunk == 0u) {
            end_render_pass();
            generate(k);
        }
        const auto slot = k < generated ? fg_out_[k % chunk].bindless_slot : final.bindless_slot;
        record_swapchain_blit(images[k], slot, fg_uv_x, fg_uv_y, true);
    }
    pending_hud_slot_ = 0u;
    end_render_pass();
    if (const VkResult r = vkEndCommandBuffer(recording_cmd()); r != VK_SUCCESS) {
        std::swap(slice.cmd, blits.cmd);
        fail_graphics("vkEndCommandBuffer", r);
        return false;
    }
    std::swap(slice.cmd, blits.cmd);
    slice.recording = false;
    // The render batch signals rendered (what the native slot waits for before reuse); the blits wait for it as well,
    // so the timeline's values are signalled in order.
    const std::uint64_t rendered = ctx_.graphics_timeline_value + 1u;
    const std::uint64_t sig = rendered + 1u;
    std::array<VkSemaphoreSubmitInfo, kFgBundle + 1u> waits{};
    std::array<VkSemaphoreSubmitInfo, kFgBundle + 1u> signals{};
    for (std::uint32_t k = 0; k < count; ++k) {
        waits[k] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, acquired[k], 0,
                    VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0};
        signals[k] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, swapchain_.render_finished[images[k]], 0,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    }
    signals[count] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
                      VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    waits[count] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, rendered,
                    VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    VkSemaphoreSubmitInfo render_wait{};
    std::uint32_t render_wait_count = 0u;
    if (const std::uint64_t compute_wait = std::exchange(slice.pending_compute_wait, 0u); compute_wait != 0u) {
        render_wait = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.compute_timeline, compute_wait,
                       VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        render_wait_count = 1u;
    }
    const VkSemaphoreSubmitInfo rendered_signal{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline,
                                                rendered, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    const VkCommandBufferSubmitInfo render_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, render_cmd, 0};
    const VkCommandBufferSubmitInfo blit_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, blits.cmd, 0};
    const VkSubmitInfo2 render_si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, render_wait_count,
                                  render_wait_count ? &render_wait : nullptr, 1, &render_info, 1,
                                  &rendered_signal};
    const VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, count + 1u, waits.data(), 1, &blit_info,
                           count + 1u, signals.data()};
    {
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        if (!submit_graphics(si, sig, &render_si, rendered)) return false;
    }
    note_native_submit();
    blits.timeline = sig;
    fg_set_timeline_[fg_set_index_] = sig;
    advance_submission_slots();

    // The previous bundle normally still waits for the GPU (two real frames in flight), with the end of the one before
    // it on screen, and each is shown over its own real interval. More than two bundles waiting means the display fell
    // behind: the old frames go out at once.
    const auto waiting = fg_queue_.size() + (submitted_image_ ? 1u : 0u);
    const bool behind = native_fg_ >= 2 && waiting > 2u * count; // Auto's planner drops content instead
    if (behind)
        for (auto &queued : fg_queue_) queued.fg_spacing = std::chrono::nanoseconds::zero();
    // xN: a little under the real interval split evenly (fg_xn_spacing), so a late bundle, not the display, is what
    // waits (it restarts the grid). Auto: one shown period each; at the full refresh under FIFO the display spaces them.
    auto spacing = native_fg_ >= 2 ? fg_xn_spacing(count)
                 : fg_display_paced() ? std::chrono::nanoseconds::zero()
                                      : std::chrono::nanoseconds(fg_shown_period_ns());
    const auto submitted = std::chrono::steady_clock::now();
    for (std::uint32_t k = 0; k < count; ++k) {
        const bool real = k >= generated;
        SubmittedImage image{images[k], sig, frame_number_, pacer_.sim_tick_id(), submitted,
                             {real ? SampleKind::NativeCamera : SampleKind::Interpolated, scene}, ++submit_sequence_};
        if (k == 0u) {
            image.fg_bundle_first = true;
            image.fg_bundle_frames = count;
        }
        if (real) image.native_timing = std::exchange(native_frame_timing_, {});
        // The first image follows the previous real frame's last one by one spacing as well.
        image.fg_spacing = count == 1u && native_fg_ >= 2 ? std::chrono::nanoseconds::zero() : spacing;
        const double span = static_cast<double>(fg_last_sample_ns_ - content_a);
        image.content_ns = real ? fg_last_sample_ns_ : content_a + static_cast<std::int64_t>(phases[k] * span);
        image.content_tick = real ? fg_last_tick_ : std::lerp(tick_a, fg_last_tick_, static_cast<double>(phases[k]));
        fg_queue_.push_back(image);
    }
    hand_timed_presents(); // xN frames go to the present worker now, which times them
    if (generated > 0u) maybe_save_vk_snapshot(fg_out_[0], active_dw, active_dh);
    return true;
}

void VkBackend::set_frame_gen_mode(int mode) {
    // Auto or x2..x4, generated on top of the native render clock's real frames.
    reset_frame_gen();
    const int next = std::clamp(mode, 0, 4);
    if (output_count(next) != output_count(native_fg_)) release_frame_gen_images();
    native_fg_ = next;
    native_rate_period_ns_ = 0; // the new mode renders real frames at another rate
    // Three bundles at once (one presenting, one waiting for the display, one on the GPU; fg_backlogged) need about
    // 3N - 1 images beyond the usual count; an Auto bundle holds up to kFgBundle. Off needs none, which saves up to
    // eleven images (about 90 MB at 1080p).
    const std::uint32_t images = native_fg_ == 0 ? 0u
                                 : native_fg_ == 1 ? static_cast<std::uint32_t>(kFgBundle)
                                                   : 3u * static_cast<std::uint32_t>(native_fg_) - 1u;
    if (swapchain_.prefer_fifo != fg_wants_fifo() || swapchain_.frame_gen_images != images) {
        swapchain_.prefer_fifo = fg_wants_fifo();
        swapchain_.frame_gen_images = images;
        swapchain_dirty_ = true;
    }
    std::fprintf(stderr, "[vk][frame-gen] requested=%d native=%d\n", mode, native_fg_);
}

void VkBackend::reset_frame_gen() noexcept {
    fg_cur_valid_ = fg_pair_valid_ = fg_pre_captured_ = false;
    fg_last_real_ = {};
    fg_last_sample_ns_ = 0;
    fg_auto_clock_ = {};
    fg_display_queue_.reset();
    fg_presented_ = {};
    // Bundles still queued were planned by the old clock.
    if (submitted_image_) submitted_image_->fg_bundle_frames = 0u;
    for (auto &image : fg_queue_) image.fg_bundle_frames = 0u;
    fg_ready_ = {};
    fg_turn_ns_ = 0; // another mode, another cost
}

} // namespace mhf::psp::vkimpl
