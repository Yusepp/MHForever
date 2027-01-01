// Showing frames: the swapchain blit, the present worker and its pacing, and when the display wants service.

#include "vk_backend_impl.hpp"

namespace mhf::psp::vkimpl {

const char *VkBackend::sample_kind_name(SampleKind kind) {
    constexpr const char *names[] = {"guest", "native", "native_camera", "interp", "repeat", "overlay"};
    static_assert(std::size(names) == static_cast<std::size_t>(SampleKind::Count));
    return names[static_cast<std::size_t>(kind)];
}

VkResult VkBackend::wait_present_backlog() {
    // MAILBOX replaces superseded frames and IMMEDIATE flips without a FIFO queue; only FIFO modes build a backlog.
    if (swapchain_.present_mode == VK_PRESENT_MODE_MAILBOX_KHR ||
        swapchain_.present_mode == VK_PRESENT_MODE_IMMEDIATE_KHR) {
        return VK_SUCCESS;
    }
    if (swapchain_dirty_ || swapchain_.handle == VK_NULL_HANDLE) return VK_SUCCESS;
    return present_backlog(swapchain_.handle, swapchain_.timing, swapchain_.next_present_id);
}

VkResult VkBackend::present_backlog(VkSwapchainKHR swapchain, const vk::Swapchain::Timing &timing,
                                    std::uint64_t next_id) const {
    // Done when at most two presents are queued beyond the one on screen; never blocks.
#ifdef VK_KHR_PRESENT_WAIT_EXTENSION_NAME
    if ((timing.id2 ? timing.wait2 : ctx_.caps.present_wait && vkWaitForPresentKHR) && next_id > 2u) {
        const VkPresentWait2InfoKHR wait2{VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR, nullptr, next_id - 2u, 0u};
        return timing.id2 ? vkWaitForPresent2KHR(ctx_.device, swapchain, &wait2)
                          : vkWaitForPresentKHR(ctx_.device, swapchain, next_id - 2u, 0u);
    }
#endif
    return VK_SUCCESS;
}

bool VkBackend::recreate_swapchain(int width, int height) {
    swapchain_dirty_ = true;
    submit_recorded_without_present();
    if (graphics_failed_ || !swapchain_.recreate(ctx_, width, height)) {
        (void)waits_ok(); // a failed wait stops the renderer; any other failure is retried
        return false;
    }
    if (!pipelines_.rebuild_swapchain_pipelines(ctx_, swapchain_.format)) {
        std::fprintf(stderr, "[vk] could not rebuild presentation pipelines for format %d\n",
                     static_cast<int>(swapchain_.format));
        return false;
    }
    swapchain_dirty_ = false;
    return true;
}

bool VkBackend::show_to_swapchain(std::uint32_t tex_slot, float uv_max_x, float uv_max_y, bool linear_filter,
                                  PresentSource source, bool non_blocking) {
    // Ensure a separate-HUD bindless slot never leaks onto the next unrelated present on early return.
    struct ClearPendingHud {
        std::uint32_t &slot;
        ~ClearPendingHud() noexcept { slot = 0u; }
    } clear_hud{pending_hud_slot_};
    if (pace_trace_ && guest_unlit_ && source.kind == SampleKind::Guest) ++pace_unlit_guest_;
    const auto now = std::chrono::steady_clock::now();
    if (graphics_failed_ || now < present_retry_ || submitted_image_ || !fg_queue_.empty() ||
        (non_blocking && !gpu_frame_slot_ready())) {
        submit_recorded_without_present();
        return false;
    }
    if (!ensure_recording()) return false;
    end_render_pass();

    const auto [pw, ph] = window_size();
    if (pw <= 0 || ph <= 0) {
        submit_recorded_without_present();
        return false;
    }

    // Check backpressure before submitting and leave the GE worker free on timeout.
    if (const auto wait = wait_present_backlog(); wait == VK_TIMEOUT) {
        if (pace_trace_) ++pace_present_retries_;
        present_retry_ = now + std::chrono::milliseconds(1);
        submit_recorded_without_present();
        return false;
    } else if (wait == VK_ERROR_OUT_OF_DATE_KHR) {
        swapchain_dirty_ = true;
    } else if (wait != VK_SUCCESS && wait != VK_SUBOPTIMAL_KHR) {
        fail_graphics("present readiness", wait);
        return false;
    }

    if (swapchain_.handle == VK_NULL_HANDLE || swapchain_dirty_ ||
        static_cast<std::uint32_t>(pw) != swapchain_.extent.width ||
        static_cast<std::uint32_t>(ph) != swapchain_.extent.height) {
        if (!recreate_swapchain(pw, ph) || !ensure_recording()) return false;
    }

    // Overlay GPU work is confined to this presentation command buffer, including uploads.
    upload_overlay_if_needed();

    std::uint32_t img_idx = 0;
    const auto acq_t0 = prof_.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const std::uint64_t acq_timeout = non_blocking ? 0u : UINT64_MAX;
    VkResult acq = vkAcquireNextImageKHR(ctx_.device, swapchain_.handle, acq_timeout,
                                         recording_frame().image_available, VK_NULL_HANDLE, &img_idx);
    if (prof_.enabled) {
        prof_.acq_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - acq_t0).count());
    }
    if (acq == VK_TIMEOUT || acq == VK_NOT_READY) {
        if (pace_trace_) ++pace_acquire_retries_;
        present_retry_ = now + std::chrono::milliseconds(1);
        submit_recorded_without_present();
        return false;
    }
    if (acq == VK_ERROR_OUT_OF_DATE_KHR) {
        // This frame has no acquired image. A failed rebuild stays dirty for the next frame.
        (void)recreate_swapchain(pw, ph);
        return false;
    }
    if (acq == VK_SUBOPTIMAL_KHR) {
        swapchain_dirty_ = true;
    } else if (acq != VK_SUCCESS) {
        fail_graphics("swapchain acquire", acq);
        return false;
    }

    record_swapchain_blit(img_idx, tex_slot, uv_max_x, uv_max_y, linear_filter);
    pending_hud_slot_ = 0u;
    return submit_swapchain_image(img_idx, source);
}

void VkBackend::record_swapchain_blit(std::uint32_t img_idx, std::uint32_t tex_slot, float uv_max_x, float uv_max_y,
                                      bool linear_filter) {
    // The game runs on behind the in-game menu, blurred with its HUD.
    bool draw_hud = pending_hud_slot_ != 0u;
    if (overlay_visible_ && overlay_continuous_) {
        build_menu_blur(tex_slot, uv_max_x, uv_max_y);
        if (blur_src_slot_ != 0) {
            tex_slot = blur_src_slot_;
            uv_max_x = uv_max_y = 1.0f;
            linear_filter = true;
            draw_hud = false;
        }
    }

    VkCommandBuffer cmd = recording_cmd();
    VkImage swap_img = swapchain_.images[img_idx];
    vk::Context::cmd_transition_image(cmd, swap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                                      VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);

    // Letterboxed viewport (or widescreen when active). Compute before vkCmdBeginRendering so fullscreen blits
    // skip the redundant full-swapchain LOAD_OP_CLEAR.
    const float win_w = static_cast<float>(swapchain_.extent.width);
    const float win_h = static_cast<float>(swapchain_.extent.height);
    const float wide = live_->wide_aspect.load(std::memory_order_relaxed);
    const float target_aspect = wide > 0.0f ? wide : (480.0f / 272.0f);
    float draw_w = win_w, draw_h = win_h;
    if (win_w / win_h > target_aspect) draw_w = win_h * target_aspect;
    else draw_h = win_w / target_aspect;
    const float vx = (win_w - draw_w) * 0.5f;
    const float vy = (win_h - draw_h) * 0.5f;
    const bool fills_swapchain = (vx <= 0.5f && vy <= 0.5f && draw_w >= win_w - 1.0f && draw_h >= win_h - 1.0f);
    VkViewport vp{vx, vy, draw_w, draw_h, 0.0f, 1.0f};
    VkRect2D sc{{static_cast<std::int32_t>(vx), static_cast<std::int32_t>(vy)},
                {static_cast<std::uint32_t>(draw_w), static_cast<std::uint32_t>(draw_h)}};
    if (fills_swapchain) {
        sc = {{0, 0}, swapchain_.extent};
    }

    VkRenderingAttachmentInfo att{};
    att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    att.imageView = swapchain_.views[img_idx];
    att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    att.loadOp = fills_swapchain ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR;
    att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    att.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};

    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{0, 0}, swapchain_.extent};
    ri.layerCount = 1;
    ri.colorAttachmentCount = 1;
    ri.pColorAttachments = &att;

    vkCmdBeginRendering(cmd, &ri);

    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);

    VkDescriptorSet set0 = descriptors_.set();
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.present_pipe);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.present_layout, 0, 1, &set0, 0, nullptr);

    vk::PresentPush pp{{uv_max_x, uv_max_y}, tex_slot,
                       vk::BindlessDescriptors::sampler_index(linear_filter, false, true, true, 1),
                       swapchain_.is_10bit() ? (1.0f / 1023.0f) : 0.0f};
    vkCmdPushConstants(cmd, pipelines_.present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                       0, sizeof(pp), &pp);
    vkCmdDraw(cmd, 3, 1, 0, 0);

    // Composite separate 2D HUD layer (premultiplied alpha) after upscaling and frame generation.
    if (draw_hud) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.overlay_pipe);
        vk::PresentPush hp{{pending_hud_uv_[0], pending_hud_uv_[1]}, pending_hud_slot_,
                           vk::BindlessDescriptors::sampler_index(linear_filter, false, true, true, 1), 1.0f};
        vkCmdPushConstants(cmd, pipelines_.present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(hp), &hp);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    // Draw overlay (system dialogs, in-game menu, HUD overlays).
    if (overlay_visible_ && overlay_tex_.bindless_slot != 0) {
        const float ov_aspect = overlay_aspect_ > 0.0f ? overlay_aspect_ : (480.0f / 272.0f);
        float ow = win_w, oh = win_h;
        if (win_w / win_h > ov_aspect) ow = win_h * ov_aspect;
        else oh = win_w / ov_aspect;
        // Snap overlay placement to whole pixels; sample nearest when 1:1 to avoid bilinear text blur.
        ow = std::min(std::round(ow), win_w);
        oh = std::min(std::round(oh), win_h);
        const float ox = std::max(0.0f, std::floor((win_w - ow) * 0.5f));
        const float oy = std::max(0.0f, std::floor((win_h - oh) * 0.5f));
        VkViewport ovp{ox, oy, ow, oh, 0.0f, 1.0f};
        VkRect2D osc{{static_cast<std::int32_t>(ox), static_cast<std::int32_t>(oy)},
                     {static_cast<std::uint32_t>(ow), static_cast<std::uint32_t>(oh)}};
        vkCmdSetViewport(cmd, 0, 1, &ovp);
        vkCmdSetScissor(cmd, 0, 1, &osc);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.overlay_pipe);
        const float ft = std::clamp(static_cast<float>(SDL_GetTicks() - overlay_shown_at_ms_) / 150.0f, 0.0f, 1.0f);
        const float alpha = ft * (2.0f - ft); // smooth ease-out fade-in
        const bool exact_1to1 = (static_cast<std::uint32_t>(ow) == overlay_tex_.width &&
                                 static_cast<std::uint32_t>(oh) == overlay_tex_.height);
        vk::PresentPush op{{1.0f, 1.0f}, overlay_tex_.bindless_slot,
                           vk::BindlessDescriptors::sampler_index(!exact_1to1, false, true, true, 1), alpha};
        vkCmdPushConstants(cmd, pipelines_.present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(op), &op);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    // The performance overlay's bar, pixel for pixel against a corner or the middle of the top or bottom edge.
    if (perf_visible_ && perf_tex_.bindless_slot != 0) {
        const auto pw = static_cast<float>(perf_tex_.width), ph = static_cast<float>(perf_tex_.height);
        const int corner = live_->perf.corner.load(std::memory_order_relaxed); // 1..3 along the top, 4..6 back along the bottom
        const int column = corner <= 3 ? corner - 1 : 6 - corner;
        const float px = std::max(0.0f, column == 0 ? 0.0f : column == 1 ? std::round((win_w - pw) * 0.5f) : win_w - pw);
        const float py = std::max(0.0f, corner <= 3 ? 0.0f : win_h - ph);
        const VkViewport pvp{px, py, pw, ph, 0.0f, 1.0f};
        const VkRect2D psc{{static_cast<std::int32_t>(px), static_cast<std::int32_t>(py)},
                           {static_cast<std::uint32_t>(std::min(pw, win_w - px)),
                            static_cast<std::uint32_t>(std::min(ph, win_h - py))}};
        vkCmdSetViewport(cmd, 0, 1, &pvp);
        vkCmdSetScissor(cmd, 0, 1, &psc);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.overlay_pipe);
        vk::PresentPush pp_perf{{1.0f, 1.0f}, perf_tex_.bindless_slot,
                                vk::BindlessDescriptors::sampler_index(false, false, true, true, 1), 1.0f};
        vkCmdPushConstants(cmd, pipelines_.present_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(pp_perf), &pp_perf);
        vkCmdDraw(cmd, 3, 1, 0, 0);
    }

    vkCmdEndRendering(cmd);

    vk::Context::cmd_transition_image(cmd, swap_img, VK_IMAGE_ASPECT_COLOR_BIT,
                                      VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                                      VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                                      VK_PIPELINE_STAGE_2_BOTTOM_OF_PIPE_BIT, 0);
}

bool VkBackend::submit_swapchain_image(std::uint32_t swap_img_idx, PresentSource source) {
    FrameSlice &f = recording_frame();
    if (!finish_recording()) return false;

    const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;

    std::array<VkSemaphoreSubmitInfo, 3> waits{{{
        VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, f.image_available, 0,
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, 0}}};
    std::uint32_t wait_count = 1u;
    if (const std::uint64_t compute_wait = std::exchange(f.pending_compute_wait, 0u); compute_wait != 0u) {
        waits[wait_count++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.compute_timeline, compute_wait,
                               VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
    }
    if (test_gpu_stall_ms_ > 0 && !test_gpu_gate_ && quest_presents_ >= 90u) {
        VkSemaphoreTypeCreateInfo type{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr,
                                       VK_SEMAPHORE_TYPE_TIMELINE, 0};
        VkSemaphoreCreateInfo create{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &type, 0};
        const auto result = vkCreateSemaphore(ctx_.device, &create, nullptr, &test_gpu_gate_);
        if (result == VK_SUCCESS) {
            waits[wait_count++] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, test_gpu_gate_, 1,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
            const auto delay = std::chrono::milliseconds(test_gpu_stall_ms_);
            stall_trace_until_ = std::chrono::steady_clock::now() + delay + std::chrono::seconds(2);
            const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now().time_since_epoch()).count();
            std::fprintf(stderr, "[vk][gpu-stall] scheduled_ms=%d signal=%llu host_us=%lld\n", test_gpu_stall_ms_,
                         static_cast<unsigned long long>(sig), static_cast<long long>(host_us));
            test_gpu_release_ = std::jthread([device = ctx_.device, gate = test_gpu_gate_, delay] {
                std::this_thread::sleep_for(delay);
                const VkSemaphoreSignalInfo signal{VK_STRUCTURE_TYPE_SEMAPHORE_SIGNAL_INFO, nullptr, gate, 1};
                const auto released = vkSignalSemaphore(device, &signal);
                const auto released_at = std::chrono::duration_cast<std::chrono::microseconds>(
                    std::chrono::steady_clock::now().time_since_epoch()).count();
                std::fprintf(stderr, "[vk][gpu-stall] release=%d host_us=%lld\n",
                             static_cast<int>(released), static_cast<long long>(released_at));
            });
        } else {
            std::fprintf(stderr, "[vk][gpu-stall] create failed (%d)\n", static_cast<int>(result));
        }
        test_gpu_stall_ms_ = 0;
    }
    VkCommandBufferSubmitInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
    std::array<VkSemaphoreSubmitInfo, 2> signals = {{
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, swapchain_.render_finished[swap_img_idx], 0,
         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
        {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
         VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0},
    }};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, wait_count, waits.data(), 1, &cmd_info,
                     static_cast<std::uint32_t>(signals.size()), signals.data()};

    std::chrono::microseconds queue_wait{};
    {
        const auto requested = native_lock_trace_ ? std::chrono::steady_clock::now()
                                                  : std::chrono::steady_clock::time_point{};
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        if (native_lock_trace_)
            queue_wait = std::chrono::duration_cast<std::chrono::microseconds>(
                std::chrono::steady_clock::now() - requested);
        if (!submit_graphics(si, sig)) return false;
    }
    if (source.kind == SampleKind::NativeCamera) {
        note_native_submit();
        if (test_texture_trim_pending_) trim_game_texture_cache(true);
        if (test_pack_trim_pending_ && frame_number_ % 30u == 0u &&
            pack_streamer_.trim_vram(ctx_, descriptors_, frame_number_, leased_scene_textures(), true)) {
            pack_cache_.clear();
            frame_tex_cache_.clear();
            test_pack_trim_pending_ = false;
        }
    }
    advance_submission_slots();
    submitted_image_ = SubmittedImage{swap_img_idx, sig, frame_number_, pacer_.sim_tick_id(),
                                      std::chrono::steady_clock::now(), source, ++submit_sequence_};
    if (source.kind == SampleKind::NativeCamera) {
        submitted_image_->native_timing = std::exchange(native_frame_timing_, {});
        submitted_image_->content_ns = submitted_image_->native_timing.sample_ns;
        submitted_image_->content_tick = submitted_image_->native_timing.tick;
    }
    if (frame_trace_) {
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            submitted_image_->submitted_at.time_since_epoch()).count();
        std::fprintf(stderr,
                     "[vk][queue-submit] seq=%llu signal=%llu tick=%llu source=%llu next_source=%llu "
                     "kind=%s host_us=%lld native_cmd=%d render_worker=%d queue_wait_us=%lld\n",
                     static_cast<unsigned long long>(submitted_image_->sequence), static_cast<unsigned long long>(sig),
                     static_cast<unsigned long long>(submitted_image_->tick), static_cast<unsigned long long>(source.scene),
                     static_cast<unsigned long long>(source.next_scene), sample_kind_name(source.kind),
                     static_cast<long long>(host_us), recording_native_,
                     recording_on_native_worker_, static_cast<long long>(queue_wait.count()));
    }
    return true;
}

VkBackend::PresentCompletion VkBackend::queue_present(const PresentJob &job) {
    VkPresentInfoKHR info{VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, nullptr,
                          1, &job.render_finished, 1, &job.swapchain, &job.image, nullptr};
    VkPresentIdKHR present_id{VK_STRUCTURE_TYPE_PRESENT_ID_KHR, nullptr, 1, &job.id};
    VkPresentTimingInfoEXT timing_info{VK_STRUCTURE_TYPE_PRESENT_TIMING_INFO_EXT, nullptr, 0, 0,
                                       job.timing.domain_id, job.timing.stages, 0};
    VkPresentTimingsInfoEXT timings{VK_STRUCTURE_TYPE_PRESENT_TIMINGS_INFO_EXT, nullptr, 1, &timing_info};
    VkPresentId2KHR present_id2{VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, job.timing.enabled ? &timings : nullptr, 1, &job.id};
    if (job.id != 0u) info.pNext = job.timing.id2 ? static_cast<const void *>(&present_id2) : &present_id;
    const auto requested = native_lock_trace_ ? std::chrono::steady_clock::now()
                                              : std::chrono::steady_clock::time_point{};
    std::chrono::steady_clock::time_point started{};
    VkResult result = VK_SUCCESS;
    std::chrono::steady_clock::time_point returned{};
    {
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        started = std::chrono::steady_clock::now();
        result = vkQueuePresentKHR(ctx_.graphics_queue, &info);
        returned = std::chrono::steady_clock::now();
        PresentCompletion completion{
            result, returned, std::chrono::duration_cast<std::chrono::microseconds>(returned - started),
            native_lock_trace_ ? std::chrono::duration_cast<std::chrono::microseconds>(started - requested)
                               : std::chrono::microseconds::zero()};
        completion.timing_counter = job.timing.counter;
        if (job.timing.enabled && job.id != 0u) read_scanout_reports(job, completion);
        return completion;
    }
}

void VkBackend::read_scanout_reports(const PresentJob &job, PresentCompletion &completion) {
    // Drain completed reports so the swapchain's timing queue never fills; keep the newest few.
    constexpr std::uint32_t kReports = 8u;
    std::array<std::array<VkPresentStageTimeEXT, 4>, kReports> stages{};
    std::array<VkPastPresentationTimingEXT, kReports> reports{};
    for (std::uint32_t i = 0; i < kReports; ++i) {
        reports[i] = {};
        reports[i].sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_EXT;
        reports[i].presentStageCount = static_cast<std::uint32_t>(stages[i].size());
        reports[i].pPresentStages = stages[i].data();
    }
    const VkPastPresentationTimingInfoEXT info{VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_INFO_EXT, nullptr, 0, job.swapchain};
    for (int pass = 0; pass < 4; ++pass) {
        VkPastPresentationTimingPropertiesEXT props{}; props.sType = VK_STRUCTURE_TYPE_PAST_PRESENTATION_TIMING_PROPERTIES_EXT; props.pNext = nullptr;
        props.presentationTimingCount = kReports;
        props.pPresentationTimings = reports.data();
        const auto result = vkGetPastPresentationTimingEXT(ctx_.device, &info, &props);
        if (result != VK_SUCCESS && result != VK_INCOMPLETE) return;
        if (props.timingPropertiesCounter != completion.timing_counter) {
            // The refresh can arrive after the swapchain is made (Gamescope sends it with the first presents).
            completion.timing_counter = props.timingPropertiesCounter;
            VkSwapchainTimingPropertiesEXT timing{VK_STRUCTURE_TYPE_SWAPCHAIN_TIMING_PROPERTIES_EXT, nullptr, 0, 0};
            std::uint64_t counter = 0;
            if (vkGetSwapchainTimingPropertiesEXT(ctx_.device, job.swapchain, &timing, &counter) == VK_SUCCESS) {
                completion.refresh_ns = timing.refreshDuration;
                completion.vrr = vk::vrr_from_interval(timing.refreshInterval);
            }
        }
        for (std::uint32_t i = 0; i < props.presentationTimingCount; ++i) {
            const auto &report = reports[i];
            if (!report.reportComplete || report.presentStageCount == 0u) continue;
            const auto &last = report.pPresentStages[report.presentStageCount - 1u];
            if (completion.scanout_count < completion.scanouts.size())
                completion.scanouts[completion.scanout_count++] = {
                    report.presentId, vk::time_domain_to_ns(job.timing.domain, last.time), last.stage};
        }
        if (result != VK_INCOMPLETE) return;
    }
}

void VkBackend::present_worker_main(std::stop_token stop) {
    set_thread_name("mhf-present");
    // As FSR 3.1's presenter thread, this thread times the frames itself: xN by their content time, Auto's one spacing
    // after the one before, on a grid restarted when the GPU or the display was late. They arrive as soon as they are
    // submitted (hand_timed_presents), so neither waits for the render lock, which the GE holds for whole display lists.
    std::chrono::steady_clock::time_point grid{};
    FrameShowClock show_clock;
    std::unique_lock lock(present_worker_mutex_);
    while (present_worker_wake_.wait(lock, stop, [this] { return !present_jobs_.empty(); })) {
        const auto job = present_jobs_.front();
        present_jobs_.pop_front();
        lock.unlock();
        std::chrono::steady_clock::time_point ready_at{};
        if (job.ready_timeline != 0u) {
            ready_at = job.ready_at.time_since_epoch().count() != 0 ? job.ready_at
                                                                    : wait_present_gpu(job.ready_timeline);
            auto due = grid.time_since_epoch().count() != 0 ? grid + job.spacing : ready_at;
            if (job.content_ns != 0)
                due = std::chrono::steady_clock::time_point(std::chrono::nanoseconds(show_clock.due(
                    job.content_ns, steady_ns(ready_at), job.min_step_ns, job.spacing.count())));
            else if (ready_at > due + kFgGridSlack) due = ready_at;
#ifdef _WIN32
            {
                constexpr auto kSpinMargin = std::chrono::microseconds(1500);
                auto cur = std::chrono::steady_clock::now();
                if (due - cur > kSpinMargin) {
                    std::this_thread::sleep_until(due - kSpinMargin);
                    cur = std::chrono::steady_clock::now();
                }
                while (cur < due) {
                    std::this_thread::yield();
                    cur = std::chrono::steady_clock::now();
                }
            }
#else
            std::this_thread::sleep_until(due);
#endif
            grid = due;
            // Auto at the full refresh: FIFO shows each frame for one refresh, so only the backlog is held back.
            const auto shown_in_time = [&] {
                std::lock_guard queue(ctx_.graphics_queue_mutex); // the swapchain is externally synchronized
                return present_backlog(job.swapchain, job.timing, job.id) != VK_TIMEOUT;
            };
            for (int i = 0; job.display_paced && i < 200 && !stop.stop_requested() && !shown_in_time(); ++i)
                std::this_thread::sleep_for(std::chrono::microseconds(500));
        } else {
            grid = {};
            show_clock.reset();
#ifdef _WIN32
            {
                constexpr auto kSpinMargin = std::chrono::microseconds(1500);
                auto cur = std::chrono::steady_clock::now();
                if (job.not_before - cur > kSpinMargin) {
                    std::this_thread::sleep_until(job.not_before - kSpinMargin);
                    cur = std::chrono::steady_clock::now();
                }
                while (cur < job.not_before) {
                    std::this_thread::yield();
                    cur = std::chrono::steady_clock::now();
                }
            }
#else
            std::this_thread::sleep_until(job.not_before);
#endif
        }
        auto completion = queue_present(job);
        completion.ready_at = ready_at;
        if (job.ready_timeline != 0u && completion.returned_at > grid + kFgGridSlack) grid = completion.returned_at;
        lock.lock();
        present_completions_.push_back(completion);
        lock.unlock();
        wake_native_worker(); // it collects the completion and may render once a frame has gone out
        lock.lock();
    }
}

void VkBackend::present_watch_main(std::stop_token stop) {
    set_thread_name("mhf-watch");
    // FSR 3.1's interpolation thread: each xN frame's GPU completion is timed as it happens. The presenter would only
    // reach a queued frame after the present before it, so its time would follow the display's cadence, and the
    // spacing derived from it (fg_xn_spacing) would copy that cadence instead of the real rate.
    std::unique_lock lock(present_worker_mutex_);
    while (present_watch_wake_.wait(lock, stop, [this] { return !present_watch_jobs_.empty(); })) {
        auto job = present_watch_jobs_.front();
        present_watch_jobs_.pop_front();
        lock.unlock();
        // The drawing ends one value before the blits, which may still wait for the display to release their images.
        note_fg_done(job.ready_timeline - 1u, job.submitted_ns, steady_ns(wait_present_gpu(job.ready_timeline - 1u)));
        job.ready_at = wait_present_gpu(job.ready_timeline);
        lock.lock();
        present_jobs_.push_back(job);
        present_worker_wake_.notify_one();
    }
}

void VkBackend::wake_native_worker() {
    native_wake_pending_.store(true, std::memory_order_release);
    // Taking the render lock orders this after a worker that is about to sleep. Held, the worker is busy and reads
    // the flag before it sleeps; only one between reading it and sleeping misses this and falls back to its poll.
    { std::unique_lock render(render_access_mutex_, std::try_to_lock); }
    native_render_wake_.notify_all();
}

void VkBackend::gpu_watch_main(std::stop_token stop) {
    set_thread_name("mhf-gpu-watch");
    std::unique_lock lock(gpu_watch_mutex_);
    while (gpu_watch_wake_.wait(lock, stop, [this] { return gpu_watch_value_ != 0u; })) {
        const std::uint64_t value = std::exchange(gpu_watch_value_, 0u);
        lock.unlock();
        // Bounded, so a lost device or a stop request cannot hold the thread.
        const VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &ctx_.graphics_timeline,
                                       &value};
        if (vkWaitSemaphores(ctx_.device, &wait, 20'000'000ull) == VK_SUCCESS) wake_native_worker();
        lock.lock();
    }
}

std::uint64_t VkBackend::native_gpu_wait_value() const {
    // The earliest GPU event the worker can act on: its submitted image becoming ready to present, or every
    // submission a new native frame waits for (gpu_frame_slot_ready) being done.
    const std::uint64_t completed = ctx_.query_timeline(ctx_.graphics_timeline);
    std::uint64_t value = 0u;
    if (submitted_image_ && !submitted_image_->ready && !submitted_image_->queued_to_worker &&
        submitted_image_->timeline > completed)
        value = submitted_image_->timeline;
    for (const auto &image : fg_queue_) { // Auto's clock times each bundle (fg_note_auto_ready)
        if (image.fg_bundle_frames == 0u || image.timeline <= completed) continue;
        value = value == 0u ? image.timeline : std::min(value, image.timeline);
        break;
    }
    if (native_worker_has_scene()) {
        const std::uint64_t slot = native_wait_signal();
        if (slot > completed) value = value == 0u ? slot : std::min(value, slot);
    }
    return value;
}

std::chrono::steady_clock::time_point VkBackend::wait_present_gpu(std::uint64_t timeline) {
    // Bounded, so a lost device cannot hold the worker.
    auto ready = std::chrono::steady_clock::now();
    if (ctx_.query_timeline(ctx_.graphics_timeline) < timeline) {
        const VkSemaphoreWaitInfo wait{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &ctx_.graphics_timeline,
                                       &timeline};
        (void)vkWaitSemaphores(ctx_.device, &wait, 100'000'000ull);
        ready = std::chrono::steady_clock::now();
    }
    return ready;
}

void VkBackend::hand_timed_presents() {
    // xN frames go to the present worker in present order as soon as they are submitted; an untimed image goes out
    // by itself once the ones before it are done (present_ready_image).
    if (!present_worker_.joinable()) return;
    const auto now = std::chrono::steady_clock::now();
    std::unique_lock lock(present_worker_mutex_, std::defer_lock);
    // MAILBOX would replace a frame shown for less than a refresh, which is the point past the refresh; under FIFO the
    // display queues it.
    const auto min_step =
        swapchain_.present_mode == VK_PRESENT_MODE_MAILBOX_KHR && !fg_past_refresh() ? fg_refresh_ns() : 0;
    const auto hand = [&](SubmittedImage &image) {
        if (image.queued_to_worker) return true;
        if (!fg_timed(image)) return false;
        if (ctx_.caps.present_id || swapchain_.timing.id2) image.present_id = swapchain_.next_present_id++;
        if (pace_trace_)
            image.present_job_us = std::chrono::duration_cast<std::chrono::microseconds>(now - image.submitted_at).count();
        image.queued_to_worker = true;
        if (!lock.owns_lock()) lock.lock();
        (present_watch_.joinable() ? present_watch_jobs_ : present_jobs_)
            .push_back({.swapchain = swapchain_.handle,
                        .render_finished = swapchain_.render_finished[image.image],
                        .image = image.image,
                        .id = image.present_id,
                        .timing = swapchain_.timing,
                        .spacing = image.fg_spacing,
                        .content_ns = native_fg_ >= 2 ? image.content_ns : 0,
                        .min_step_ns = min_step,
                        .ready_timeline = image.timeline,
                        .display_paced = fg_display_paced(),
                        .submitted_ns = steady_ns(image.submitted_at)});
        return true;
    };
    if (submitted_image_ && !hand(*submitted_image_)) return;
    for (auto &image : fg_queue_)
        if (!hand(image)) break;
    if (!lock.owns_lock()) return;
    lock.unlock();
    (present_watch_.joinable() ? present_watch_wake_ : present_worker_wake_).notify_one();
}

bool VkBackend::may_queue_native_present_early() const noexcept {
    return present_worker_.joinable() && submitted_image_ &&
           submitted_image_->fg_spacing.count() < 0 && submitted_image_->source.kind == SampleKind::NativeCamera;
}

// The performance overlay: each present of a real or a generated frame (repeats are neither); once a second, the
// device-local memory in use, for systems that report none of their own. With frame generation a real frame is the
// first present of its render (`render`: the submit's timeline value, shared by a bundle's images), generated or not:
// Auto shows one frame per refresh, mostly generated ones, and often skips the real image itself, so counting real
// images alone would report a few real frames a second.
void VkBackend::record_perf_present(SampleKind kind, std::uint64_t render, std::chrono::steady_clock::time_point at) {
    auto &perf = live_->perf;
    if (!perf.on.load(std::memory_order_relaxed) || kind == SampleKind::Repeat || kind == SampleKind::Overlay) return;
    bool real = true;
    if (kind == SampleKind::NativeCamera || kind == SampleKind::Interpolated) {
        real = render != perf_render_;
        perf_render_ = render;
    }
    const bool generated = kind == SampleKind::Interpolated;
    perf.frames.push({steady_ns(at), !real ? perf::FrameKind::Generated
                                     : generated ? perf::FrameKind::RealGenerated : perf::FrameKind::Real});
    if (at - perf_published_ < std::chrono::seconds(1)) return;
    perf_published_ = at;
    VmaBudget heaps[VK_MAX_MEMORY_HEAPS]{};
    vmaGetHeapBudgets(ctx_.allocator, heaps);
    VkPhysicalDeviceMemoryProperties memory{};
    vkGetPhysicalDeviceMemoryProperties(ctx_.physical_device, &memory);
    std::uint64_t used = 0, total = 0;
    for (std::uint32_t i = 0; i < memory.memoryHeapCount; ++i) {
        if ((memory.memoryHeaps[i].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) == 0u) continue;
        used += heaps[i].usage;
        total += memory.memoryHeaps[i].size;
    }
    perf.vram_used.store(used, std::memory_order_relaxed);
    perf.vram_total.store(total, std::memory_order_relaxed);
}

void VkBackend::present_ready_image(std::chrono::steady_clock::time_point now) {
    fg_note_auto_ready(now);
    if (!submitted_image_ && !fg_queue_.empty()) {
        submitted_image_ = fg_queue_.front();
        fg_queue_.pop_front();
    }
    if (graphics_failed_ || !submitted_image_) return;
    hand_timed_presents();
    auto &pending = *submitted_image_;

    if (!pending.ready) {
        std::uint64_t complete = 0u;
        const auto result = vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &complete);
        if (result != VK_SUCCESS) {
            fail_graphics("pending present timeline", result);
            return;
        }
        if (complete >= pending.timeline) {
            pending.ready = true;
            // Without GPU timestamps (render_native_camera), the time until this thread saw the frame done.
            if (native_gpu_queries_ == VK_NULL_HANDLE && pending.source.kind == SampleKind::NativeCamera &&
                pending.native_timing.start_ns)
                note_native_render_cost(std::chrono::nanoseconds(steady_ns(now) - pending.native_timing.start_ns));
            if (pace_trace_) {
                pending.gpu_ready_us = std::chrono::duration_cast<std::chrono::microseconds>(
                    now.time_since_epoch()).count();
            }
            const auto delay = std::chrono::duration_cast<std::chrono::microseconds>(now - pending.submitted_at);
            if (delay <= std::chrono::milliseconds(30))
                render_lead_ = std::clamp((render_lead_ * 7 + delay) / 8, std::chrono::microseconds(500),
                                          std::chrono::microseconds(16000));
        }
    }

    PresentCompletion completion{};
    if (pending.queued_to_worker) {
        std::lock_guard lock(present_worker_mutex_);
        if (present_completions_.empty()) return;
        completion = present_completions_.front();
        present_completions_.pop_front();
    } else {
        if (!pending.ready && !may_queue_native_present_early()) return;
        // Frame generation spaces its own frames; the FPS limit already paced their real frame. The present worker
        // holds a capped frame until its deadline: here the GE's display lists would block the render lock past it.
        const auto deadline = pending.fg_spacing.count() < 0 ? pacer_.present_deadline(now) : now;
        if (now < deadline && !present_worker_.joinable()) return;
        if (pending.fg_spacing.count() >= 0 && !fg_take_present_slot(now, pending.fg_spacing)) return;
        if (fg_display_paced()) {
            // FIFO shows each image for one refresh; only the backlog is held back here.
            const auto wait = wait_present_backlog();
            if (wait == VK_TIMEOUT) return;
            if (wait == VK_ERROR_OUT_OF_DATE_KHR) swapchain_dirty_ = true;
        }

        // The per-image binary semaphore waits for the already-submitted render on the GPU.
        pending.early_present = !pending.ready;
        if (pace_trace_) {
            pending.present_job_us = std::chrono::duration_cast<std::chrono::microseconds>(
                now - pending.submitted_at).count();
        }
        if (ctx_.caps.present_id || swapchain_.timing.id2) pending.present_id = swapchain_.next_present_id++;
        const PresentJob job{.swapchain = swapchain_.handle,
                             .render_finished = swapchain_.render_finished[pending.image],
                             .image = pending.image,
                             .id = pending.present_id,
                             .timing = swapchain_.timing,
                             .not_before = deadline};
        if (present_worker_.joinable()) {
            // Keep the submitted image pending so acquisition and recreation cannot overtake the worker.
            pending.queued_to_worker = true;
            {
                std::lock_guard lock(present_worker_mutex_);
                present_jobs_.push_back(job);
            }
            present_worker_wake_.notify_one();
            return;
        }
        completion = queue_present(job);
    }

    auto image = pending;
    submitted_image_.reset();
    if (completion.ready_at.time_since_epoch().count() != 0) {
        // A timed frame generation present (present_worker_main): a real bundle's GPU completion paces the spacing.
        if (image.fg_bundle_first) fg_note_ready(completion.ready_at);
        if (pace_trace_)
            image.gpu_ready_us = std::chrono::duration_cast<std::chrono::microseconds>(
                completion.ready_at.time_since_epoch()).count();
    }
    const auto pres = completion.result;
    if (pres == VK_ERROR_OUT_OF_DATE_KHR || pres == VK_SUBOPTIMAL_KHR) swapchain_dirty_ = true;
    if (pres == VK_ERROR_OUT_OF_DATE_KHR) return;
    if (pres != VK_SUCCESS && pres != VK_SUBOPTIMAL_KHR) {
        fail_graphics("swapchain present", pres);
        return;
    }
    if (image.present_id != 0u && image.native_timing.start_ns) {
        auto timing = image.native_timing;
        timing.present_id = image.present_id;
        native_timing_ring_[native_timing_next_++ % native_timing_ring_.size()] = timing;
    }
    if (pace_trace_ && image.present_id != 0u && image.content_ns != 0)
        pace_content_ring_[pace_content_next_++ % pace_content_ring_.size()] = {image.present_id, image.content_ns,
                                                                                image.content_tick};
    if (native_fg_ != 0 && swapchain_.present_mode == VK_PRESENT_MODE_FIFO_KHR && image.present_id != 0u)
        fg_presented_[image.present_id % fg_presented_.size()] = {image.present_id, steady_ns(completion.returned_at)};
    swapchain_.timing.counter = completion.timing_counter;
    if (completion.refresh_ns) {
        auto &t = swapchain_.timing;
        t.refresh_ns = completion.refresh_ns;
        // The measured refresh wobbles by a few hundred nanoseconds: log a real change (over 0.5%) or a VRR switch.
        const auto moved = t.refresh_ns > t.logged_refresh_ns ? t.refresh_ns - t.logged_refresh_ns : t.logged_refresh_ns - t.refresh_ns;
        const int vrr = completion.vrr != -1 ? completion.vrr : t.vrr;
        if (vrr != t.vrr || moved * 200u > t.logged_refresh_ns) {
            t.vrr = vrr;
            t.logged_refresh_ns = t.refresh_ns;
            std::fprintf(stderr, "[vk][present-timing] refresh %.2f Hz vrr=%s\n",
                         t.refresh_ns ? 1e9 / static_cast<double>(t.refresh_ns) : 0.0,
                         t.vrr == 1 ? "yes" : t.vrr == 0 ? "no" : "unknown");
        }
    }
    if (completion.scanout_count != 0u) record_scanouts(completion);
    record_perf_present(image.source.kind, image.timeline, completion.returned_at);
    last_present_wall_ = completion.returned_at;
    apply_display_pacing(); // follows the display's VRR state and refresh as present timing reports them
    pacer_.on_present(last_present_wall_);
    if (pace_trace_) {
        ++pace_samples_[static_cast<std::size_t>(image.source.kind)];
        if (pace_last_present_ != std::chrono::steady_clock::time_point{})
            pace_gaps_us_.push_back(static_cast<std::uint32_t>(std::min<long long>(
                std::chrono::duration_cast<std::chrono::microseconds>(last_present_wall_ - pace_last_present_).count(),
                UINT32_MAX)));
        pace_last_present_ = last_present_wall_;
    }
    if (frame_trace_) {
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            last_present_wall_.time_since_epoch()).count();
        std::fprintf(stderr,
                     "[vk][queue-present] scene=%llu signal=%llu host_us=%lld seq=%llu tick=%llu source=%llu "
                     "kind=%s ready_observed_us=%lld present_id=%llu present_worker=%d present_call_us=%lld "
                     "early_present=%d submit_to_job_us=%lld queue_wait_us=%lld content_us=%lld content_tick=%.4f\n",
                     static_cast<unsigned long long>(image.scene), static_cast<unsigned long long>(image.timeline),
                     static_cast<long long>(host_us), static_cast<unsigned long long>(image.sequence),
                     static_cast<unsigned long long>(image.tick), static_cast<unsigned long long>(image.source.scene),
                     sample_kind_name(image.source.kind), static_cast<long long>(image.gpu_ready_us),
                     static_cast<unsigned long long>(image.present_id), image.queued_to_worker,
                     static_cast<long long>(completion.call_time.count()), image.early_present,
                     static_cast<long long>(image.present_job_us),
                     static_cast<long long>(completion.queue_wait.count()),
                     static_cast<long long>(image.content_ns / 1000), image.content_tick);
    }
    quest_presents_ += live_->quest_hud.load(std::memory_order_relaxed);
    ++pace_presents_;
}

void VkBackend::present_ordinary(std::uint32_t slot, float uv_x, float uv_y, bool linear, PresentSource source) {
    if (show_to_swapchain(slot, uv_x, uv_y, linear, source, true)) {
        pending_present_.reset();
    } else if (!graphics_failed_ && slot != 0) {
        pending_present_ = PendingPresent{slot, uv_x, uv_y, linear, source};
    }
}

std::optional<std::chrono::steady_clock::time_point> VkBackend::next_wakeup() const {
    if (!native_render_worker_.joinable()) return display_wakeup();
    std::unique_lock lock(render_access_mutex_, std::try_to_lock);
    if (!lock) return std::chrono::steady_clock::now() + std::chrono::milliseconds(1);
    return native_worker_has_scene() ? std::nullopt : display_wakeup();
}

std::optional<std::chrono::steady_clock::time_point> VkBackend::display_wakeup(const char **wait_reason) const {
    auto wake = display_wakeup_for(wait_reason, false);
    if (frame_gen_active() && wake && fg_real_cap_period().count() > 0 && std::chrono::steady_clock::now() < fg_real_due()) {
        // The cap holds the next real frame until its time: wake for it exactly, neither spinning nor polling past it.
        if (submitted_image_) wake = std::min(*wake, fg_real_due());
        else if (fg_queue_.empty()) wake = std::max(*wake, fg_real_due());
    } else if (submitted_image_ && fg_render_ahead()) {
        const char *ahead_reason = nullptr;
        if (const auto ahead = display_wakeup_for(&ahead_reason, true); ahead && (!wake || *ahead < *wake)) {
            if (wait_reason) *wait_reason = ahead_reason;
            wake = ahead;
        }
    }
    return wake;
}

std::optional<std::chrono::steady_clock::time_point> VkBackend::display_wakeup_for(const char **wait_reason,
                                                                                   bool render_ahead) const {
    const auto reason = [wait_reason](const char *value) {
        if (wait_reason) *wait_reason = value;
    };
    if (graphics_failed_ || live_->window_pixels.load(std::memory_order_relaxed) == 0u) {
        reason("inactive");
        return std::nullopt;
    }
    const auto now = std::chrono::steady_clock::now();
    // When the worker and GPU/present watchers are active, wake_native_worker() signals completions immediately;
    // a 4 ms fallback avoids ~3,000/s spurious polls and render_access_mutex_ contention while staying bounded.
    const auto event_poll = (native_render_worker_.joinable() && gpu_watch_.joinable())
                                ? std::chrono::milliseconds(4)
                                : std::chrono::microseconds(500);
    if (test_render_stall_ms_ > 0 && last_present_wall_.time_since_epoch().count() != 0) {
        const auto stall_end = last_present_wall_ + std::chrono::milliseconds(test_render_stall_ms_);
        if (now < stall_end) {
            reason("test_stall");
            return stall_end;
        }
    }
    if (!render_ahead && !submitted_image_ && !fg_queue_.empty()) {
        reason("frame_gen");
        return now;
    }
    if (render_ahead) {
        // Only the native render can run beside a pending present.
        if (!native_scene_pending_ && !native_camera_window_) return std::nullopt;
    } else if (submitted_image_) {
        if (submitted_image_->queued_to_worker) {
            reason("present_return");
            std::lock_guard lock(present_worker_mutex_);
            return !present_completions_.empty() ? now : now + event_poll;
        }
        if (submitted_image_->ready && fg_display_paced()) {
            // Held back by the FIFO backlog: the next refresh frees it.
            reason("present_deadline");
            return now + std::chrono::microseconds(300);
        }
        if (submitted_image_->ready || may_queue_native_present_early()) {
            reason("present_deadline");
            if (submitted_image_->fg_spacing.count() >= 0) return fg_present_at_ + submitted_image_->fg_spacing;
            return present_worker_.joinable() ? now : pacer_.present_deadline(now);
        }
        reason("present_gpu");
        return now + event_poll;
    }
    if (pending_present_) {
        const auto slot_ready = gpu_frame_slot_ready() ? now : now + std::chrono::microseconds(500);
        return std::max(slot_ready, present_retry_);
    }
    if (now < native_test_deadline_ &&
        (native_scene_pending_ || (native_camera_window_ && now < native_camera_window_->expires))) {
        reason("native_deadline");
        return native_test_deadline_;
    }
    if (native_scene_pending_) {
        const int active_slot = native_camera_window_ ? raw_old_slot_ : -1;
        const bool can_render = native_camera_window_ && now < native_camera_window_->expires;
        const bool ready = gpu_frame_slot_ready(true) &&
                           (can_render || native_render_worker_.joinable() ||
                            pick_ready_raw_slot(active_slot, -1) >= 0);
        reason(ready || present_retry_ > now + event_poll ? "present_retry" : "gpu_reuse");
        return std::max({ready ? now : now + event_poll, present_retry_,
                         frame_gen_active() ? native_gpu_start_due(now) : now});
    }
    if (native_camera_window_) {
        const auto &window = *native_camera_window_;
        if (now < window.expires) {
            const auto slot_ready = gpu_frame_slot_ready(true) ? now : now + event_poll;
            reason(slot_ready == now || present_retry_ > slot_ready ? "present_retry" : "gpu_reuse");
            const auto start = frame_gen_active() ? native_gpu_start_due(now) : native_render_start_due(now);
            if (start > slot_ready && start > present_retry_) reason("render_start");
            return std::min(window.expires, std::max({slot_ready, present_retry_, start}));
        }
        return now;
    }
    if (menu_redraws_guest_frame()) {
        return std::max({last_menu_draw_ + std::chrono::milliseconds(16), present_retry_, pacer_.present_deadline(now)});
    }
    return std::nullopt;
}

void VkBackend::tick() {
    if (native_render_worker_.joinable()) {
        std::unique_lock lock(render_access_mutex_, std::try_to_lock);
        if (lock && !native_worker_has_scene()) service_display();
    } else {
        service_display();
    }
}

void VkBackend::service_display(bool native_only) {
    if (live_->window_pixels.load(std::memory_order_relaxed) == 0u) return;
    const auto now = std::chrono::steady_clock::now();
    present_ready_image(now);
    if (graphics_failed_ || (submitted_image_ && !fg_render_ahead()) || fg_backlogged()) return;
    if (pending_present_) {
        if (submitted_image_ || !fg_queue_.empty()) return;
        const auto pending = *pending_present_;
        present_ordinary(pending.slot, pending.uv_x, pending.uv_y, pending.linear, pending.source);
        return;
    }
    if (now < native_test_deadline_ &&
        (native_scene_pending_ || (native_camera_window_ && now < native_camera_window_->expires))) return;
    // Generated frames show a while after they are done anyway: rendering earlier than the GPU needs only ages them.
    if (frame_gen_active() && (native_scene_pending_ || native_camera_window_) && now < native_gpu_start_due(now)) return;
    if (native_scene_pending_) {
        if (now >= present_retry_ && gpu_frame_slot_ready(true) && activate_native_scene()) {
            render_native_camera(std::chrono::steady_clock::now());
            return;
        }
        if (!native_camera_window_) return;
    }
    if (native_camera_window_) {
        if (now < native_camera_window_->expires) {
            if (now < native_render_start_due(now)) return; // capped: start late, so the shown frame is new
            render_native_camera(now);
            return;
        }
        const bool needs_fallback = native_camera_window_->last_phase < 0.0f;
        native_camera_window_.reset();
        native_test_deadline_ = {};
        // An unlit guest frame stays hidden: the last native frame remains on screen until the next guest frame.
        if (!native_scene_pending_ && needs_fallback && last_shown_slot_ != 0 && !last_shown_unlit_) {
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                             {SampleKind::Guest, last_shown_scene_});
            return;
        }
    }
    if (native_scene_pending_ || submitted_image_ || !fg_queue_.empty()) return;
    if (native_only) return;
    if (menu_redraws_guest_frame()) {
        show_to_swapchain(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                          {SampleKind::Overlay, last_shown_scene_}, true);
        last_menu_draw_ = now;
    }
}

} // namespace mhf::psp::vkimpl
