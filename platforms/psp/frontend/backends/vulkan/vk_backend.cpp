// Modern Vulkan 1.3+ drawing backend for the GE (see VULKAN.md).
//
// - Vulkan 1.3 dynamic rendering, Synchronization2, timeline semaphores, VMA, volk via SDL3.
// - Global bindless texture array (16384 UPDATE_AFTER_BIND slots) + 64 immutable samplers.
// - Persistently mapped per-frame ring buffers for GpuVertex, BDA DrawParams, and texture staging.
// - Specialized SPIR-V GE pipelines with Extended Dynamic State 1/2/3 + on-disk VkPipelineCache.
// - Upscaled render target pool, RTT + self-sampling copies, block transfers, overlays, compute
//   lighting/VFX, GPU frame interpolation, and HUD-free internal-res killcam capture.

#include "vk_backend_impl.hpp"

#include <fstream>

namespace mhf::psp {

namespace vkimpl {

bool VkBackend::init() {
    const auto *dump = std::getenv("MHF_VK_DUMP_MAT_KEYS");
    const auto *mode = std::getenv("MHF_VK_DEBUG_MAT");
    material_audit_.init(dump && *dump == '1', mode ? mode : "");
    if (material_audit_.enabled()) {
        if (const auto *path = std::getenv("MHF_VK_MAT_CANDIDATES")) {
            std::ifstream input(path);
            if (!material_audit_.load(input))
                std::fprintf(stderr, "[vk] cannot load material candidates from %s\n", path);
        } else if (material_audit_.needs_candidates()) {
            std::fprintf(stderr, "[vk] no MHF_VK_MAT_CANDIDATES supplied\n");
        }
    }
    if (const char *v = std::getenv("MHF_VK_PROFILE"); v != nullptr && v[0] == '1') {
        prof_.enabled = true;
        prof_.window_start = std::chrono::steady_clock::now();
    }
    if (!ctx_.init(window_)) return false;
    live_->ray_query_supported.store(ctx_.caps.ray_query, std::memory_order_relaxed);

    auto [pw, ph] = window_size();
    if (pw <= 0 || ph <= 0) {
        pw = 480 * scale_;
        ph = 272 * scale_;
    }
    swapchain_.prefer_mailbox = target_fps_ <= 0 || target_fps_ == FramePacer::kAutoFps; // Auto: until VRR is seen
    if (!swapchain_.create(ctx_, pw, ph)) return false;
    if (!descriptors_.init(ctx_)) return false;
    if (!pipelines_.init(ctx_, descriptors_.layout(), swapchain_.format)) return false;
    pack_streamer_.init(ctx_, retirer_, live_->texture_pack_folder, live_->texture_pack_game,
                        live_->builtin_textures_folder);
    lighting_.init(ctx_, descriptors_.layout(), retirer_, live_);
    sun_shadows_.init(ctx_, descriptors_.layout(), descriptors_);
    rt_shadows_.init(ctx_, descriptors_.layout(), retirer_);
    interpolator_.init(ctx_);
    // The upscaler (FSR4) from LiveSettings (env vars MHF_FSR / MHF_FSR_QUALITY override).
    upscaler_.set_mode(static_cast<vk::UpscalerMode>(
        LiveSettings::normalize_upscaler(live_->upscaler_mode.load(std::memory_order_relaxed))));
    upscaler_.set_quality(
        static_cast<vk::UpscalerQuality>(std::clamp(live_->fsr_quality.load(std::memory_order_relaxed), 0, 5)));
    const bool fsr_loaded = upscaler_.init(ctx_, descriptors_.layout());
    if (!init_frame_gen()) std::fprintf(stderr, "[vk][frame-gen] pipeline unavailable\n");
    live_->fsr_plugin_loaded.store(fsr_loaded, std::memory_order_relaxed);
    live_->upscalers_available.store(upscaler_.available_mask(), std::memory_order_relaxed);
    if (!fsr_loaded) {
        live_->upscaler_mode.store(0, std::memory_order_relaxed);
    } else {
        live_->upscaler_mode.store(static_cast<int>(upscaler_.mode()), std::memory_order_relaxed);
        live_->fsr_quality.store(static_cast<int>(upscaler_.quality()), std::memory_order_relaxed);
    }

    for (auto &frame : frames_) {
        if (!frame.init(ctx_)) return false;
    }

    batch_.reserve(65536);
    const int init_fg = live_->frame_gen.exchange(-2, std::memory_order_relaxed);
    if (const char *stall_env = std::getenv("MHF_TEST_RENDER_STALL_MS")) {
        test_render_stall_ms_ = std::clamp(std::atoi(stall_env), 0, 2000);
    }
    if (const char *stall_env = std::getenv("MHF_TEST_GPU_STALL_MS")) {
        test_gpu_stall_ms_ = std::clamp(std::atoi(stall_env), 0, 2000);
    }
    // The native render clock: real frames between game ticks; frame generation works on them.
    if (init_fg != -2) set_frame_gen_mode(init_fg);
    pacer_.set_fps_limit(target_fps_);
    apply_display_pacing();
    native_actor_motion_trace_ = trace_enabled("motion");
    if (const char *v = std::getenv("MHF_TEST_NATIVE_FPS")) {
        const int fps = std::atoi(v);
        if (fps >= 31 && fps <= 240) {
            native_test_period_ = std::chrono::microseconds(1'000'000 / fps);
            std::fprintf(stderr, "[vk][native-deadline] control_fps=%d period_us=%lld\n",
                         fps, static_cast<long long>(native_test_period_.count()));
        }
    }
    if (const char *v = std::getenv("MHF_TEST_PACK_TRIM")) test_pack_trim_pending_ = v[0] == '1';
    if (const char *v = std::getenv("MHF_TEST_TEXTURE_CACHE_LIMIT")) {
        const int limit = std::atoi(v);
        if (limit >= 128 && static_cast<std::size_t>(limit) < kMaxCachedTextures) {
            game_texture_cache_limit_ = static_cast<std::size_t>(limit);
            test_texture_trim_pending_ = true;
            std::fprintf(stderr, "[vk][scene-texture-test] guest_limit=%zu pack_bypassed=1\n",
                         game_texture_cache_limit_);
        }
    }
    if (!native_frames_[0].init(ctx_, kNativeVertexRingBytes, kNativeParamsRingBytes, kNativeStagingRingBytes) ||
        !native_frames_[1].init(ctx_, kNativeVertexRingBytes, kNativeParamsRingBytes, kNativeStagingRingBytes)) {
        for (auto &frame : native_frames_) frame.destroy(ctx_);
        std::fprintf(stderr, "[vk] native display frame allocation failed, using shared frame resources\n");
    } else if (active_lighting().ready()) {
        native_lighting_ = std::make_unique<vk::LightingPipeline>();
        if (!native_lighting_->init(ctx_, descriptors_.layout(), retirer_, live_, false)) {
            native_lighting_->shutdown(ctx_, descriptors_);
            native_lighting_.reset();
            std::fprintf(stderr, "[vk] native lighting allocation failed, using shared lighting history\n");
        } else {
            native_lighting_->set_ssgi_alternate(true);
        }
    }
    if (native_frames_[0].cmd) {
        if (sun_shadows_.ready() && !native_shadows_.sun.init(ctx_, descriptors_.layout(), descriptors_))
            native_shadows_.sun.shutdown(ctx_, descriptors_);
        // Two native frames can be on the GPU, each tracing its own ring slot (static BLAS included).
        if (rt_shadows_.ready() && !native_shadows_.rt.init(ctx_, descriptors_.layout(), retirer_, kFramesInFlight))
            native_shadows_.rt.shutdown(ctx_, descriptors_);
    }
    if (const char *pt = std::getenv("MHF_PACE_TRACE")) {
        pace_trace_ = pt[0] == '1' || pt[0] == '2';
        frame_trace_ = pt[0] == '2';
    }
    if (pace_trace_) {
        const char *driver = SDL_GetCurrentVideoDriver();
        std::fprintf(stderr, "[vk][pace-config] sdl=%s present_mode=%d swapchain=%ux%u images=%zu scanout=%s refresh_ns=%llu\n",
                     driver ? driver : "unknown", static_cast<int>(swapchain_.present_mode),
                     swapchain_.extent.width, swapchain_.extent.height, swapchain_.images.size(),
                     swapchain_.timing.enabled ? "present_timing" : "unavailable",
                     static_cast<unsigned long long>(swapchain_.timing.refresh_ns));
        if (native_frames_[0].cmd)
            std::fprintf(stderr, "[vk][native-shadow-config] sun_isolated=%d rt_isolated=%d\n",
                         native_shadows_.sun.ready(), native_shadows_.rt.ready());
    }
    if (native_frames_[0].cmd) {
        native_lock_trace_ = trace_enabled("lock");
        native_admission_trace_ = trace_enabled("admission");
        native_draw_cpu_trace_ = trace_enabled("cpu");
        if (const char *v = std::getenv("MHF_NATIVE_OBJECT_BLEND")) native_object_blend_ = v[0] != '0';
        native_lighting_trace_ = trace_enabled("lighting");
        native_pass_trace_ = native_lighting_trace_ || trace_enabled("passes");
        native_pass_timing_ = native_pass_trace_ || pace_trace_ || prof_.enabled;
        { // a real frame's GPU time for the [vk][rate] line (two timestamps a frame), and the traces
            std::uint32_t count = 0;
            vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical_device, &count, nullptr);
            std::vector<VkQueueFamilyProperties> families(count);
            vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical_device, &count, families.data());
            if (ctx_.families.graphics < count) {
                const auto bits = families[ctx_.families.graphics].timestampValidBits;
                VkPhysicalDeviceProperties props{};
                vkGetPhysicalDeviceProperties(ctx_.physical_device, &props);
                if (bits != 0 && props.limits.timestampComputeAndGraphics) {
                    const VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0,
                                                     VK_QUERY_TYPE_TIMESTAMP,
                                                     native_gpu_query_count() * kFramesInFlight, 0};
                    if (vkCreateQueryPool(ctx_.device, &info, nullptr, &native_gpu_queries_) == VK_SUCCESS) {
                        native_gpu_mask_ = UINT64_MAX >> (64u - bits);
                        native_gpu_ns_per_tick_ = props.limits.timestampPeriod;
                    } else {
                        native_gpu_queries_ = VK_NULL_HANDLE;
                    }
                }
            }
        }
        {
            // The performance overlay reads this adapter's counters (Windows: by LUID).
            VkPhysicalDeviceIDProperties id{}; id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
            VkPhysicalDeviceProperties2 props{}; props.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2; props.pNext = &id;
            vkGetPhysicalDeviceProperties2(ctx_.physical_device, &props);
            std::uint64_t luid = 0;
            if (id.deviceLUIDValid) std::memcpy(&luid, id.deviceLUID, sizeof luid); // LUID: low part, then high part
            live_->perf.adapter_luid.store(luid, std::memory_order_relaxed);
        }
        try {
            present_worker_ = std::jthread([this](std::stop_token stop) { present_worker_main(stop); });
        } catch (const std::system_error &) {
            std::fprintf(stderr, "[vk] presentation worker failed to start, using inline presentation\n");
        }
        if (present_worker_.joinable()) {
            try {
                present_watch_ = std::jthread([this](std::stop_token stop) { present_watch_main(stop); });
            } catch (const std::system_error &) {
                std::fprintf(stderr, "[vk] present watch failed to start, the presentation worker times the GPU\n");
            }
        }
        try {
            native_render_worker_ = std::jthread([this](std::stop_token stop) { native_render_worker_main(stop); });
        } catch (const std::system_error &) {
            std::fprintf(stderr, "[vk] native render worker failed to start, using GE recording\n");
        }
        if (native_render_worker_.joinable()) {
            try {
                gpu_watch_ = std::jthread([this](std::stop_token stop) { gpu_watch_main(stop); });
            } catch (const std::system_error &) {
                std::fprintf(stderr, "[vk] GPU watch failed to start, the render worker polls\n");
            }
        }
    }
    if (pace_trace_) {
        std::uint32_t count = 0;
        vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical_device, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(ctx_.physical_device, &count, families.data());
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(ctx_.physical_device, &props);
        const auto bits = ctx_.families.graphics < count ? families[ctx_.families.graphics].timestampValidBits : 0u;
        const VkQueryPoolCreateInfo info{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 4u, 0};
        if (bits != 0 && vkCreateQueryPool(ctx_.device, &info, nullptr, &guest_gpu_queries_) == VK_SUCCESS) {
            native_gpu_mask_ = UINT64_MAX >> (64u - bits);
            guest_gpu_ns_per_tick_ = props.limits.timestampPeriod;
        } else {
            guest_gpu_queries_ = VK_NULL_HANDLE;
        }
    }
    pace_window_start_ = std::chrono::steady_clock::now();
    static constexpr const char *kFrameGenNames[] = {"off", "auto", "x2", "x3", "x4"};
    std::fprintf(stderr, "[vk] ready, internal resolution %dx%d, frame-gen=%s, fps-limit=%d%s\n", 480 * scale_,
                 272 * scale_, kFrameGenNames[std::clamp(native_fg_, 0, 4)], pacer_.fps_limit(),
                 pacer_.fps_limit() == 0 ? " (uncapped)" : pacer_.fps_limit() == FramePacer::kAutoFps ? " (auto)" : "");
    return true;
}

// Teardown order: workers stop, the GPU goes idle, owners destroy their objects or hand them to the retirer, the
// retirer drains, then device-lifetime objects, the swapchain and the context (VMA, device, surface, instance).
// Safe after a partial init and on a second call: the context releases whatever handles it holds.
void VkBackend::shutdown() {
    if (gpu_watch_.joinable()) {
        gpu_watch_.request_stop();
        gpu_watch_.join();
    }
    if (native_render_worker_.joinable()) {
        native_render_worker_.request_stop();
        native_render_worker_.join();
    }
    native_pair_job_.stop();
    if (test_gpu_release_.joinable()) test_gpu_release_.join();
    if (present_watch_.joinable()) {
        present_watch_.request_stop();
        present_watch_.join();
    }
    if (present_worker_.joinable()) {
        present_worker_.request_stop();
        present_worker_.join();
    }
    material_audit_.finish();
    if (ctx_.device != VK_NULL_HANDLE) destroy_device_objects();
    ctx_.shutdown();
}

void VkBackend::destroy_device_objects() {
    if (ctx_.allocator != VK_NULL_HANDLE && trace_enabled("memory")) vk::print_memory_by_name(ctx_);
    // Teardown cannot be put off: after a failed wait the objects still have to go before their device.
    if (const auto r = ctx_.wait_idle(); r != VK_SUCCESS)
        std::fprintf(stderr, "[vk] shutdown wait failed (%d)\n", static_cast<int>(r));
    if (test_gpu_gate_) vkDestroySemaphore(ctx_.device, test_gpu_gate_, nullptr);
    if (native_gpu_queries_) vkDestroyQueryPool(ctx_.device, native_gpu_queries_, nullptr);
    if (guest_gpu_queries_) vkDestroyQueryPool(ctx_.device, guest_gpu_queries_, nullptr);
    test_gpu_gate_ = VK_NULL_HANDLE;
    native_gpu_queries_ = VK_NULL_HANDLE;
    guest_gpu_queries_ = VK_NULL_HANDLE;

    for (auto &[addr, rt] : targets_) {
        rt.color.destroy_now(ctx_, &descriptors_);
        rt.depth.destroy_now(ctx_, &descriptors_);
    }
    targets_.clear();
    for (auto &[hash, tex] : textures_) tex.image.destroy_now(ctx_, &descriptors_);
    textures_.clear();

    for (vk::Image *image : {&cpu_display_tex_, &copy_tex_, &overlay_tex_, &perf_tex_, &blur_a_, &blur_b_, &killcam_clean_,
                             &killcam_staging_, &killcam_pinned_.image, &interp_rt_.color, &interp_rt_.depth,
                             &fsr_out_color_, &fsr_out_depth_, &hud_targets_[0], &hud_targets_[1], &vram_rb_img_})
        image->destroy_now(ctx_, &descriptors_);
    for (auto *image : guest_scratch_.images()) image->destroy_now(ctx_, &descriptors_);
    for (auto *image : native_scratch_.images()) image->destroy_now(ctx_, &descriptors_);
    for (auto &ks : killcam_slots_) ks.image.destroy_now(ctx_, &descriptors_);
    vram_rb_buf_.destroy_now(ctx_);
    destroy_frame_gen();
    for (auto &slot : raw_ring_) slot.buffer.destroy_now(ctx_);
    for (SnapRawBuf *raw : {&native_raw_, &native_raw_staging_, &native_raw_spare_, &native_raw_prev_})
        raw->buffer.destroy_now(ctx_);

    pack_streamer_.shutdown(ctx_, descriptors_);
    native_shadows_.rt.shutdown(ctx_, descriptors_);
    native_shadows_.sun.shutdown(ctx_, descriptors_);
    rt_shadows_.shutdown(ctx_, descriptors_);
    sun_shadows_.shutdown(ctx_, descriptors_);
    if (native_lighting_) {
        native_lighting_->shutdown(ctx_, descriptors_);
        native_lighting_.reset();
    }
    lighting_.shutdown(ctx_, descriptors_);
    interpolator_.shutdown(ctx_);
    upscaler_.shutdown(ctx_);

    collect_retired(UINT64_MAX);

    for (auto &frame : native_frames_) frame.destroy(ctx_);
    for (auto &frame : frames_) frame.destroy(ctx_);

    pipelines_.shutdown(ctx_);
    descriptors_.shutdown(ctx_);
    swapchain_.destroy(ctx_);
}

void VkBackend::retire_image(vk::Image &res) {
    if (res.empty()) return;
    // Clear the borrowed copies of the view and slot before they can be reused.
    if (res.view != VK_NULL_HANDLE) {
        lighting_.invalidate_scene_view(res.view);
        if (native_lighting_) native_lighting_->invalidate_scene_view(res.view);
    }
    if (res.bindless_slot != 0) {
        if (res.bindless_slot == last_shown_slot_) last_shown_slot_ = 0;
        if (res.bindless_slot == blur_src_slot_) blur_src_slot_ = 0;
        if (res.bindless_slot == pending_hud_slot_) pending_hud_slot_ = 0;
    }
    retirer_.retire(res, &descriptors_, vk::after_retained_scenes(ctx_));
}

void VkBackend::collect_retired(std::uint64_t completed) {
    for (std::size_t slot = 0; slot < native_texture_timeline_.size(); ++slot) {
        if (native_texture_timeline_[slot] != 0u && completed >= native_texture_timeline_[slot]) {
            submitted_native_textures_[slot].reset();
            native_texture_timeline_[slot] = 0u;
        }
    }
    descriptors_.collect_retired(completed);
    retirer_.collect(ctx_, completed);
}

vk::BindlessDescriptors::TextureSlots VkBackend::leased_scene_textures() const noexcept {
    auto leased = submitted_native_textures_[0] | submitted_native_textures_[1];
    if (!cur_snap_.unblendable) leased |= cur_snap_.texture_slots;
    if (native_scene_pending_) leased |= blend_newer_.texture_slots;
    if (native_camera_window_) leased |= blend_older_.texture_slots;
    return leased;
}

void VkBackend::trim_game_texture_cache(bool force_test) {
    if (!force_test && textures_.size() < game_texture_cache_limit_) return;
    auto leased = leased_scene_textures();
    std::vector<std::pair<std::uint64_t, std::uint64_t>> ages;
    ages.reserve(textures_.size());
    for (const auto &[hash, texture] : textures_) {
        if (!leased[texture.image.bindless_slot]) ages.emplace_back(texture.last_used, hash);
    }
    const auto protected_count = textures_.size() - ages.size();
    const bool exhausted = ages.empty();
    if (force_test && (exhausted || protected_count == 0)) return;
    if (exhausted) {
        // The current scene cannot retain every slot and also admit a new texture at this cache limit.
        discard_native_scene();
        cur_snap_.unblendable = true;
        cur_snap_.texture_slots.reset();
        leased = leased_scene_textures();
        for (const auto &[hash, texture] : textures_) {
            if (!leased[texture.image.bindless_slot]) ages.emplace_back(texture.last_used, hash);
        }
    }
    const auto evict_count = std::min<std::size_t>(64u, ages.size());
    if (evict_count < ages.size())
        std::nth_element(ages.begin(), ages.begin() + static_cast<std::ptrdiff_t>(evict_count), ages.end());
    for (std::size_t i = 0; i < evict_count; ++i) {
        const auto texture = textures_.find(ages[i].second);
        assert(!leased[texture->second.image.bindless_slot]);
        retire_image(texture->second.image);
        textures_.erase(texture);
    }
    frame_tex_cache_.clear();
    if (force_test) test_texture_trim_pending_ = false;
    if (pace_trace_)
        std::fprintf(stderr, "[vk][scene-texture-trim] scene=%llu evicted=%zu leased=%zu exhausted=%d "
                             "test=%d native_signal=%llu\n",
                     static_cast<unsigned long long>(frame_number_), evict_count, protected_count, exhausted,
                     force_test, static_cast<unsigned long long>(std::max(native_texture_timeline_[0],
                                                                          native_texture_timeline_[1])));
}

void VkBackend::emit_cross_submit_barrier() {
    FrameSlice &f = recording_frame();
    if (!f.recording || !std::exchange(f.cross_submit_pending, false)) return;
    // Native and guest frames share images across submissions (render targets, temporal history, FG outputs).
    // Scope to actual producer/consumer stages rather than ALL_COMMANDS so the GPU avoids a full-pipeline drain.
    VkPipelineStageFlags2 dst_stages =
        VK_PIPELINE_STAGE_2_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT |
        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
        VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
        VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    if (ctx_.caps.ray_query) dst_stages |= VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR;
    const VkMemoryBarrier2 cross_submit{
        VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr,
        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT |
            VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT |
            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT |
            VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
            VK_ACCESS_2_TRANSFER_WRITE_BIT,
        dst_stages, VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT};
    const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &cross_submit, 0, nullptr, 0, nullptr};
    vkCmdPipelineBarrier2(f.cmd, &dep);
}

bool VkBackend::wait_gpu(VkSemaphore timeline, std::uint64_t value, const char *operation) {
    const auto result = ctx_.wait_timeline(timeline, value);
    if (result != VK_SUCCESS) fail_graphics(operation, result);
    return result == VK_SUCCESS;
}

bool VkBackend::waits_ok() {
    const auto result = ctx_.wait_error.load();
    if (result != VK_SUCCESS) fail_graphics("GPU wait", result);
    return result == VK_SUCCESS;
}

bool VkBackend::ensure_recording(bool defer_cross_submit, std::source_location from) {
    if (graphics_failed_ || !waits_ok()) return false;
    FrameSlice &f = recording_frame();
    if (f.recording) {
        if (!defer_cross_submit && f.cross_submit_pending) emit_cross_submit_barrier();
        return true;
    }
    const auto t0 = (prof_.enabled || pace_trace_) ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
    // Native frames wait for their own slot only, unless they fall back to the shared effect resources.
    const auto wait_value = recording_native_ && !native_shares_guest_slot()
                                ? f.timeline_value : std::max(guest_slot_signal(), f.timeline_value);
    if (!wait_gpu(ctx_.graphics_timeline, wait_value, "frame slot wait") ||
        !wait_gpu(ctx_.compute_timeline, f.async_timeline_value, "async compute slot wait"))
        return false;
    if (pace_trace_) {
        const auto after = std::chrono::steady_clock::now();
        const auto waited = std::chrono::duration_cast<std::chrono::microseconds>(after - t0).count();
        frame_work_.slot_wait_us += static_cast<std::uint32_t>(waited);
        if (waited >= 8000) {
            const auto start = std::chrono::duration_cast<std::chrono::microseconds>(t0.time_since_epoch()).count();
            std::fprintf(stderr, "[vk][ge-slot-wait] signal=%llu host_us=%lld wait_us=%lld caller=%s line=%u native=%d\n",
                         static_cast<unsigned long long>(wait_value), static_cast<long long>(start),
                         static_cast<long long>(waited), from.function_name(), static_cast<unsigned>(from.line()),
                         recording_native_);
        }
    }
    if (prof_.enabled) {
        prof_.wait_gpu_ns += static_cast<std::uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count());
    }
    collect_retired(ctx_.query_timeline(ctx_.graphics_timeline));
    if (!overlay_visible_ && !f.overlay_staging.empty()) f.overlay_staging.destroy_now(ctx_);

    if (const VkResult r = f.begin(ctx_); r != VK_SUCCESS) {
        fail_graphics("vkBeginCommandBuffer", r);
        return false;
    }
    f.recording = true;
    f.cross_submit_pending = true;
    if (!defer_cross_submit) emit_cross_submit_barrier();
    if (guest_gpu_queries_ && !recording_native_) {
        const auto slot = static_cast<std::uint32_t>(frame_slot_ & 1);
        if (guest_query_done_[slot]) {
            // The slot's previous submission retired above, so its timestamps are available.
            std::array<std::uint64_t, 2> ticks{};
            if (vkGetQueryPoolResults(ctx_.device, guest_gpu_queries_, slot * 2u, 2u, sizeof(ticks), ticks.data(),
                                      sizeof(std::uint64_t), VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
                guest_gpu_ms_ += static_cast<double>((ticks[1] - ticks[0]) & native_gpu_mask_) *
                                 guest_gpu_ns_per_tick_ / 1e6;
            guest_query_done_[slot] = false;
        }
        vkCmdResetQueryPool(f.cmd, guest_gpu_queries_, slot * 2u, 2u);
        vkCmdWriteTimestamp2(f.cmd, VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT, guest_gpu_queries_, slot * 2u);
        guest_query_open_[slot] = true;
    }
    return true;
}

void VkBackend::end_render_pass() {
    auto &frame = recording_frame();
    if (!frame.in_render_pass) return;
    vkCmdEndRendering(frame.cmd);
    frame.in_render_pass = false;
    frame.pass_hdr = false;
    frame.target_addr = UINT32_MAX;
}

bool VkBackend::ensure_hdr_targets(std::uint32_t pw, std::uint32_t ph) {
    auto &images = scratch();
    if (pw == 0 || ph == 0) return false;
    if (images.hdr_color.image == VK_NULL_HANDLE || images.hdr_color.width != pw || images.hdr_color.height != ph) {
        retire_image(images.hdr_color);
        if (!images.hdr_color.create(ctx_, &descriptors_, images.name, pw, ph, VK_FORMAT_R16G16B16A16_SFLOAT,
                               VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                                   VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                               VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
    }
    if (images.mat_id.image == VK_NULL_HANDLE || images.mat_id.width != pw || images.mat_id.height != ph) {
        retire_image(images.mat_id);
        if (!images.mat_id.create(ctx_, nullptr, images.name, pw, ph, VK_FORMAT_R8_UINT,
                            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
    }
    return images.hdr_color.bindless_slot != 0 && images.mat_id.view != VK_NULL_HANDLE;
}

bool VkBackend::ensure_obj_motion_target(std::uint32_t pw, std::uint32_t ph) {
    auto &motion = scratch().obj_motion;
    if (motion.image == VK_NULL_HANDLE || motion.width != pw || motion.height != ph) {
        retire_image(motion);
        if (!motion.create(ctx_, &descriptors_, scratch().name, pw, ph, pipelines_.obj_motion_format,
                           VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
    }
    return motion.bindless_slot != 0;
}

void VkBackend::transition_resource(vk::Image &res, VkImageLayout new_layout,
                                    VkPipelineStageFlags2 dst_stage, VkAccessFlags2 dst_access) {
    if (res.image == VK_NULL_HANDLE || res.layout == new_layout) return;
    VkPipelineStageFlags2 src_stage = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
    VkAccessFlags2 src_access = VK_ACCESS_2_MEMORY_WRITE_BIT;
    if (res.layout == VK_IMAGE_LAYOUT_UNDEFINED) {
        src_stage = VK_PIPELINE_STAGE_2_TOP_OF_PIPE_BIT;
        src_access = 0;
    } else if (res.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        src_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_GENERAL) {
        src_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        src_access = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
        src_access = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT;
        src_access = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
        src_access = VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        src_access = VK_ACCESS_2_TRANSFER_WRITE_BIT;
    } else if (res.layout == VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL) {
        src_stage = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
        src_access = VK_ACCESS_2_TRANSFER_READ_BIT;
    }
    vk::Context::cmd_transition_image(recording_cmd(), res.image, res.aspect, res.layout, new_layout,
                                      src_stage, src_access, dst_stage, dst_access, 0, res.mip_levels);
    res.layout = new_layout;
}

RenderTarget &VkBackend::ensure_target(std::uint32_t address, std::uint32_t stride, std::uint32_t format,
                                       std::uint32_t min_h) {
    const std::uint32_t w = std::max(stride, 64u);
    const std::uint32_t h = std::max(min_h, 272u);
    auto &rt = targets_[address];
    const std::uint32_t pw = w * static_cast<std::uint32_t>(scale_);
    const std::uint32_t ph = h * static_cast<std::uint32_t>(scale_);
    if (rt.color.image == VK_NULL_HANDLE || rt.color.width != pw || rt.color.height != ph) {
        frame_tex_cache_.clear();
        retire_image(rt.color);
        retire_image(rt.depth);
        rt.address = address;
        rt.stride = w;
        rt.width = w;
        rt.height = h;
        rt.format = format;
        rt.content_scene = 0;
        const bool color_ok = rt.color.create(
            ctx_, &descriptors_, "render target color", pw, ph, VK_FORMAT_R8G8B8A8_UNORM,
            VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            VK_IMAGE_ASPECT_COLOR_BIT);
        const bool depth_ok = color_ok && rt.depth.create(
            ctx_, &descriptors_, "render target depth", pw, ph, VK_FORMAT_D32_SFLOAT,
            VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT |
                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
            VK_IMAGE_ASPECT_DEPTH_BIT);
        if (!depth_ok) {
            rt.color.destroy_now(ctx_, &descriptors_);
            rt.depth.destroy_now(ctx_, &descriptors_);
        }
    } else {
        rt.stride = w;
        rt.format = format;
    }
    return rt;
}

void VkBackend::begin_target_pass(RenderTarget &rt, bool use_hdr) {
    if (rt.color.empty() || rt.depth.empty()) return;
    auto &images = scratch();
    if (!ensure_recording()) return;
    if (use_hdr && !ensure_hdr_targets(rt.color.width, rt.color.height)) use_hdr = false;
    if (recording_frame().in_render_pass && recording_frame().target_addr == rt.address &&
        recording_frame().pass_hdr == use_hdr) {
        return;
    }
    end_render_pass();

    const bool first_use_color = (rt.color.layout == VK_IMAGE_LAYOUT_UNDEFINED);
    const bool first_use_depth = (rt.depth.layout == VK_IMAGE_LAYOUT_UNDEFINED);
    if (!use_hdr) {
        transition_resource(rt.color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
    }
    transition_resource(rt.depth, VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL,
                        VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT,
                        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);

    VkRenderingAttachmentInfo color_att{};
    color_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    color_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    color_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    color_att.clearValue.color = {{0.0f, 0.0f, 0.0f, 1.0f}};

    VkRenderingAttachmentInfo mat_att{};
    mat_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    mat_att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    mat_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    mat_att.clearValue.color.uint32[0] = 0u;

    VkRenderingAttachmentInfo depth_att{};
    depth_att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
    depth_att.imageLayout = VK_IMAGE_LAYOUT_DEPTH_ATTACHMENT_OPTIMAL;
    depth_att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    depth_att.clearValue.depthStencil = {1.0f, 0u};

    if (use_hdr) {
        transition_resource(images.hdr_color, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        transition_resource(images.mat_id, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                            VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        const VkAttachmentLoadOp hdr_load = main_hdr_started_ ? VK_ATTACHMENT_LOAD_OP_LOAD : VK_ATTACHMENT_LOAD_OP_CLEAR;
        color_att.imageView = images.hdr_color.view;
        color_att.loadOp = hdr_load;
        mat_att.imageView = images.mat_id.view;
        mat_att.loadOp = hdr_load;
        depth_att.imageView = rt.depth.view;
        depth_att.loadOp = first_use_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        main_hdr_started_ = true;
    } else {
        color_att.imageView = rt.color.view;
        color_att.loadOp = first_use_color ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        depth_att.imageView = rt.depth.view;
        depth_att.loadOp = first_use_depth ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
    }

    const std::array<VkRenderingAttachmentInfo, 2> color_atts = {color_att, mat_att};
    VkRenderingInfo ri{};
    ri.sType = VK_STRUCTURE_TYPE_RENDERING_INFO;
    ri.renderArea = {{0, 0}, {rt.color.width, rt.color.height}};
    ri.layerCount = 1;
    ri.colorAttachmentCount = use_hdr ? 2u : 1u;
    ri.pColorAttachments = color_atts.data();
    ri.pDepthAttachment = &depth_att;

    sync_rendering_attachments(recording_cmd());
    vkCmdBeginRendering(recording_cmd(), &ri);
    main_pass_state_.reset();
    VkDescriptorSet set0 = descriptors_.set();
    vkCmdBindDescriptorSets(recording_cmd(), VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.ge_layout, 0, 1, &set0, 0, nullptr);
    VkViewport vp{0.0f, 0.0f, static_cast<float>(rt.color.width), static_cast<float>(rt.color.height), 0.0f, 1.0f};
    vkCmdSetViewport(recording_cmd(), 0, 1, &vp);
    recording_frame().in_render_pass = true;
    recording_frame().pass_hdr = use_hdr;
    recording_frame().target_addr = rt.address;
    rt.last_draw = frame_number_;
}

bool VkBackend::upload_texture_2d(vk::Image &dst, std::uint32_t w, std::uint32_t h, const void *rgba_pixels) {
    if (!ensure_recording()) return false;
    end_render_pass();

    const std::size_t bytes = static_cast<std::size_t>(w) * h * 4u;
    auto &frame = recording_frame();
    VkBuffer source = VK_NULL_HANDLE;
    vk::MappedRingBuffer::Slice slice;
    // A window-sized menu or HUD can exceed the whole ring (about 32 MiB at 4K), or just
    // what remains after the performance panel and game textures. Reuse this slot's spill
    // buffer only after ensure_recording has waited for the previous submission.
    const std::size_t aligned = (frame.staging.offset + 15u) & ~std::size_t{15};
    if (&dst == &overlay_tex_ && (aligned > frame.staging.capacity || bytes > frame.staging.capacity - aligned)) {
        auto &spill = frame.overlay_staging;
        if (frame.overlay_staging_used || spill.size < bytes) {
            if (frame.overlay_staging_used) retirer_.retire(spill, vk::after_recording(ctx_));
            else spill.destroy_now(ctx_);
            frame.overlay_staging_used = false;
            if (!spill.create(ctx_, "overlay staging", bytes, VK_BUFFER_USAGE_TRANSFER_SRC_BIT, vk::upload_memory())) {
                std::fprintf(stderr, "[vk] overlay staging allocation failed (%ux%u, %zu bytes)\n", w, h, bytes);
                return false;
            }
        }
        source = spill.buffer;
        slice.ptr = static_cast<std::uint8_t *>(spill.mapped);
        frame.overlay_staging_used = true;
    } else {
        slice = frame.staging.allocate(bytes, 16);
        source = slice.buffer;
    }
    if (!slice.ptr) return false;

    if (dst.image == VK_NULL_HANDLE || dst.width != w || dst.height != h) {
        vk::Image replacement;
        if (!replacement.create(ctx_, &descriptors_, "uploaded texture", w, h, VK_FORMAT_R8G8B8A8_UNORM,
                                VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT)) {
            return false;
        }
        if (replacement.bindless_slot == 0) {
            replacement.destroy_now(ctx_, &descriptors_);
            return false;
        }
        retire_image(dst);
        dst = std::move(replacement);
    }

    std::memcpy(slice.ptr, rgba_pixels, bytes);
    ++frame_work_.textures;
    frame_work_.texture_bytes += static_cast<std::uint32_t>(bytes);

    transition_resource(dst, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkBufferImageCopy region{};
    region.bufferOffset = slice.offset;
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    vkCmdCopyBufferToImage(recording_cmd(), source, dst.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &region);

    transition_resource(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    return true;
}

void VkBackend::resolve_texture(const gpu::Ge &ge) {
    const auto info = ge.texture_info();
    setup_.tex_width = static_cast<float>(std::max(info.width, 1u));
    setup_.tex_height = static_cast<float>(std::max(info.height, 1u));

    // Check per-frame texture cache first (RTT entries are never inserted here, and ensure_target()/block_transfer()
    // clear it on target creation, resize, or VRAM copies).
    bool rtt_hit = false;
    bool cache_hit = false;
    std::uint64_t param_key = 0u;
    if (info.width > 0 && info.height > 0) {
        const bool indexed = info.format >= 4u && info.format <= 7u;
        param_key = static_cast<std::uint64_t>(info.address) * 1315423911ull ^
                    (static_cast<std::uint64_t>(info.format) << 40u) ^
                    (static_cast<std::uint64_t>(info.width) << 20u) ^
                    static_cast<std::uint64_t>(info.height) ^
                    (static_cast<std::uint64_t>(info.stride) << 48u) ^
                    (info.swizzled ? 0x8000000000000000ull : 0u);
        if (indexed) {
            param_key ^= (static_cast<std::uint64_t>(ge.reg(kClutFormat)) * 0x9E3779B97F4A7C15ull) ^
                         (ge.clut_generation() * 0xBF58476D1CE4E5B9ull);
        }
        if (const auto fit = frame_tex_cache_.find(param_key); fit != frame_tex_cache_.end()) {
            if (prof_.enabled) ++prof_.tex_hits;
            setup_.tex_slot = fit->second.tex_slot;
            setup_.texture_mips = fit->second.texture_mips;
            setup_.linear_override = fit->second.linear_override;
            setup_.is_killcam = fit->second.is_killcam;
            setup_.pack_active = fit->second.pack_active;
            setup_.material_id = fit->second.material_id;
            setup_.poison_water = fit->second.poison_water;
            setup_.tex_mean = fit->second.tex_mean;
            setup_.tex_data_hash = fit->second.tex_data_hash;
            setup_.tex_clut_hash = fit->second.tex_clut_hash;
            std::copy_n(fit->second.uv_xform, 4, setup_.uv_xform);
            cache_hit = true;
        }
    }

    // Check if texture lives inside an existing RenderTarget (render-to-texture).
    const std::uint32_t tex_vram = info.address & 0x1FFFFFFFu;
    if (!cache_hit && tex_vram >= 0x04000000u && tex_vram < 0x04800000u) {
        const std::uint32_t off = tex_vram & 0x001FFFFFu;
        for (auto &[rt_addr, rt] : targets_) {
            const std::uint32_t bpp = rt.bytes_per_pixel();
            const std::uint32_t rt_bytes = rt.stride * rt.height * bpp;
            if (off >= rt_addr && off < rt_addr + rt_bytes) {
                cur_snap_.unblendable = true;
                            trace_stalled_target_use("texture", rt_addr, setup_.target);
                const std::uint32_t rel_px = (off - rt_addr) / bpp;
                const std::uint32_t oy = rel_px / rt.stride;
                const std::uint32_t ox = rel_px % rt.stride;
                setup_.uv_xform[0] = static_cast<float>(info.width) / static_cast<float>(rt.width);
                setup_.uv_xform[1] = static_cast<float>(info.height) / static_cast<float>(rt.height);
                setup_.uv_xform[2] = static_cast<float>(ox) / static_cast<float>(rt.width);
                setup_.uv_xform[3] = static_cast<float>(oy) / static_cast<float>(rt.height);

                if (rt_addr == setup_.target) {
                    // Self-sampling: copy active target into copy_tex_ to avoid read/write hazard.
                    if (!ensure_recording()) return;
                    end_render_pass();
                    if (copy_tex_.image == VK_NULL_HANDLE || copy_tex_.width != rt.color.width || copy_tex_.height != rt.color.height) {
                        retire_image(copy_tex_);
                        copy_tex_.create(ctx_, &descriptors_, "target copy", rt.color.width, rt.color.height, VK_FORMAT_R8G8B8A8_UNORM,
                                         VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                         VK_IMAGE_ASPECT_COLOR_BIT);
                    }
                    if (copy_tex_.image != VK_NULL_HANDLE) {
                        transition_resource(rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
                        transition_resource(copy_tex_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
                        VkImageCopy cp{};
                        cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
                        cp.extent = {rt.color.width, rt.color.height, 1};
                        vkCmdCopyImage(recording_cmd(), rt.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                       copy_tex_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
                        transition_resource(copy_tex_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                        setup_.tex_slot = copy_tex_.bindless_slot;
                        setup_.self_sampled = true;
                    }
                } else {
                    if (!ensure_recording()) return;
                    end_render_pass();
                    transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
                    setup_.tex_slot = rt.color.bindless_slot;
                }
                rtt_hit = true;
                break;
            }
        }
    }

    if (!cache_hit && !rtt_hit && info.width > 0 && info.height > 0) {
        {
            if (prof_.enabled) ++prof_.tex_misses;
            // Compute content hash ONCE per unique texture per frame.
            const std::uint64_t h = ge.texture_hash();
            auto build_facts = [&]() {
                textures::TextureFacts facts{};
                facts.address = info.address;
                facts.buffer_width = info.stride;
                facts.format = info.format;
                facts.width = info.width;
                facts.height = info.height;
                facts.dimension = static_cast<std::uint16_t>(ge.reg(kTexSize0) & 0xFFFFu);
                facts.clut_format_word = (kClutFormat << 24u) | (ge.reg(kClutFormat) & 0xFFFFFFu);
                facts.clut = ge.clut_bytes();
                facts.clut_last_bytes = ge.clut_last_bytes();
                facts.clut_max_bytes = ge.clut_max_bytes();
                return facts;
            };
            if (!setup_.through && live_->enhanced_lighting.load(std::memory_order_relaxed)) {
                setup_.material_id = static_cast<std::uint8_t>(lighting_.note_texture(
                    h, build_facts(),
                    [&ge](std::uint32_t addr, std::uint32_t sz) { return ge.guest_bytes(addr, sz); },
                    &setup_.tex_data_hash, &setup_.tex_clut_hash));
                // Poison water is shallow water to everything but the water shader.
                if (setup_.material_id == static_cast<std::uint8_t>(MaterialClass::PoisonWater)) {
                    setup_.material_id = static_cast<std::uint8_t>(MaterialClass::ShallowWater);
                    setup_.poison_water = true;
                }
            }

            // The average colour of the game's own texture is the albedo a ray hitting this draw sees.
            if (!setup_.through && rt_shadows_.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing)) {
                auto mit = tex_mean_cache_.find(h);
                if (mit == tex_mean_cache_.end()) {
                    float rgb[3]{};
                    std::uint32_t packed = 0u;
                    if (vk::texture_mean_rgb(build_facts(), [&ge](std::uint32_t addr, std::uint32_t sz) {
                            return ge.guest_bytes(addr, sz);
                        }, rgb)) {
                        packed = 0xFF000000u;
                        for (int c = 0; c < 3; ++c)
                            packed |= static_cast<std::uint32_t>(std::lround(std::clamp(rgb[c], 0.0f, 1.0f) *
                                                                             255.0f)) << (8 * c);
                    }
                    if (tex_mean_cache_.size() > 16384u) tex_mean_cache_.clear();
                    mit = tex_mean_cache_.emplace(h, packed).first;
                }
                setup_.tex_mean = mit->second;
            }

            // Phase 3: check texture pack (cached by content hash so XXHash never runs on repeated draws).
            std::uint32_t pack_slot = 0;
            // The cache pressure probe must exercise guest uploads even when a pack is configured.
            const bool want_pack = game_texture_cache_limit_ == kMaxCachedTextures &&
                                   pack_streamer_.active() && live_->texture_pack.load(std::memory_order_relaxed);
            if (want_pack) {
                auto pit = pack_cache_.find(h);
                const bool need_query = (pit == pack_cache_.end()) ||
                                        (pit->second.pending && pit->second.last_try_frame != frame_number_);
                if (need_query) {
                    if (prof_.enabled) ++prof_.pack_queries;
                    const textures::TextureFacts facts = build_facts();
                    textures::Filter pfilter = textures::Filter::Auto;
                    bool has_mips = false, made_mips = false;
                    bool pending = false;
                    const std::uint32_t slot = pack_streamer_.lookup_or_queue(
                        ctx_, descriptors_, facts,
                        [&ge](std::uint32_t addr, std::uint32_t sz) { return ge.guest_bytes(addr, sz); },
                        [this]() -> VkCommandBuffer {
                            if (!ensure_recording()) return VK_NULL_HANDLE;
                            end_render_pass();
                            ++frame_work_.pack_textures;
                            return recording_cmd();
                        },
                        frame_number_, has_mips, made_mips, pfilter, pending);
                    PackCacheEntry entry{};
                    entry.slot = slot;
                    entry.has_mips = has_mips;
                    entry.made_mips = made_mips;
                    entry.linear_override = (pfilter == textures::Filter::Linear);
                    entry.pending = pending;
                    entry.last_try_frame = frame_number_;
                    if (pack_cache_.size() >= kMaxPackCacheEntries) {
                        pack_cache_.clear();
                    }
                    pit = pack_cache_.insert_or_assign(h, entry).first;
                }
                if (pit != pack_cache_.end() && pit->second.slot != 0) {
                    pack_slot = pit->second.slot;
                    if (!need_query) pack_streamer_.touch(pack_slot, frame_number_);
                    setup_.pack_active = true;
                    setup_.tex_slot = pack_slot;
                    setup_.texture_mips =
                        pit->second.has_mips &&
                        (!pit->second.made_mips || live_->texture_pack_mipmaps.load(std::memory_order_relaxed));
                    setup_.linear_override = pit->second.linear_override;
                }
            }
            if (pack_slot == 0) {
                std::uint32_t kc_slot = 0;
                std::uint32_t kc_ox = 0, kc_oy = 0;
                const bool kc_candidate = setup_.through && info.format <= 3u &&
                                          ((info.stride >= 480u && info.width >= 32u && info.height >= 16u) ||
                                           (info.width >= 480u && info.height >= 256u));
                if (kc_candidate) {
                    kc_slot = match_killcam_hires(info.address, info.stride, info.width, info.height, info.format,
                                                  info.swizzled, nullptr, kc_ox, kc_oy);
                }
                if (kc_slot != 0) {
                    setup_.tex_slot = kc_slot;
                    setup_.uv_xform[0] = static_cast<float>(info.width) / 480.0f;
                    setup_.uv_xform[1] = static_cast<float>(info.height) / 272.0f;
                    setup_.uv_xform[2] = static_cast<float>(kc_ox) / 480.0f;
                    setup_.uv_xform[3] = static_cast<float>(kc_oy) / 272.0f;
                    setup_.linear_override = true;
                    setup_.is_killcam = true;
                } else {
                    auto it = textures_.find(h);
                    if (it == textures_.end()) {
                        trim_game_texture_cache();
                        decode_buf_.resize(static_cast<std::size_t>(info.width) * info.height);
                        ge.decode_texture(decode_buf_.data());
                        if (kc_candidate) {
                            kc_slot = match_killcam_hires(info.address, info.stride, info.width, info.height, info.format,
                                                          info.swizzled, decode_buf_.data(), kc_ox, kc_oy);
                        }
                        if (kc_slot != 0) {
                            setup_.tex_slot = kc_slot;
                            setup_.uv_xform[0] = static_cast<float>(info.width) / 480.0f;
                            setup_.uv_xform[1] = static_cast<float>(info.height) / 272.0f;
                            setup_.uv_xform[2] = static_cast<float>(kc_ox) / 480.0f;
                            setup_.uv_xform[3] = static_cast<float>(kc_oy) / 272.0f;
                            setup_.linear_override = true;
                            setup_.is_killcam = true;
                        } else {
                            CachedTexture ct{};
                            ct.last_used = frame_number_;
                            if (upload_texture_2d(ct.image, info.width, info.height, decode_buf_.data())) {
                                it = textures_.emplace(h, std::move(ct)).first;
                                setup_.tex_slot = it->second.image.bindless_slot;
                            }
                        }
                    } else {
                        it->second.last_used = frame_number_;
                        setup_.tex_slot = it->second.image.bindless_slot;
                    }
                }
            }
            FrameTexBinding bind{};
            bind.tex_slot = setup_.tex_slot;
            bind.texture_mips = setup_.texture_mips;
            bind.linear_override = setup_.linear_override;
            bind.is_killcam = setup_.is_killcam;
            bind.pack_active = setup_.pack_active;
            bind.material_id = setup_.material_id;
            bind.poison_water = setup_.poison_water;
            bind.tex_mean = setup_.tex_mean;
            bind.tex_data_hash = setup_.tex_data_hash;
            bind.tex_clut_hash = setup_.tex_clut_hash;
            std::copy_n(setup_.uv_xform, 4, bind.uv_xform);
            if (bind.tex_slot != 0) frame_tex_cache_.emplace(param_key, bind);
        }
    }
}

void VkBackend::apply_state(const gpu::Ge &ge) {
    if (graphics_failed_) return;
    const std::uint64_t sgen = ge.state_generation();
    const std::uint64_t cgen = ge.camera_generation();
    // Fast path: neither GE register state nor world/view camera matrices changed since last triangle.
    if (have_state_ && sgen == last_state_gen_ && cgen == last_cam_gen_) return;
    // Only evaluate camera-facing billboard orientation on depth-tested, non-depth-writing blended draws.
    const bool soft_regs = (ge.reg(kAlphaBlendEnable) & 1u) != 0 && (ge.reg(kZTestEnable) & 1u) != 0 &&
                           (ge.reg(kZWriteDisable) & 1u) != 0;
    bool soft_billboard = false;
    if (soft_regs && (ge.reg(0x1Du) & 1u) == 0) {
        const auto &wm_cur = ge.world_matrix().m;
        const auto &vm_cur = ge.view_matrix().m;
        const float c2x = vm_cur[0] * wm_cur[6] + vm_cur[3] * wm_cur[7] + vm_cur[6] * wm_cur[8];
        const float c2y = vm_cur[1] * wm_cur[6] + vm_cur[4] * wm_cur[7] + vm_cur[7] * wm_cur[8];
        const float c2z = vm_cur[2] * wm_cur[6] + vm_cur[5] * wm_cur[7] + vm_cur[8] * wm_cur[8];
        const float c2xy2 = c2x * c2x + c2y * c2y;
        const float c2z2 = c2z * c2z;
        soft_billboard = (c2z2 > 1e-6f) && (c2xy2 < 0.01f * (c2xy2 + c2z2));
    }
    last_cam_gen_ = cgen;
    if (have_state_ && sgen == last_state_gen_ && soft_billboard == setup_.soft_billboard) return;

    DrawKey key{};
    for (std::size_t i = 0; i < kStateRegs.size(); ++i) key[i] = ge.reg(kStateRegs[i]);
    key[kStateRegs.size()] = static_cast<std::uint32_t>(ge.clut_generation() & 0xFFFFFFFFu);
    key[kStateRegs.size() + 1] = ge.reg(kMaskAlpha);

    last_state_gen_ = sgen;
    if (have_state_ && key == state_key_ && soft_billboard == setup_.soft_billboard) return;
    draw_batch();
    ScopedTimer prof_scope(prof_.enabled, prof_.apply_ns);

    state_key_ = key;
    have_state_ = true;
    setup_ = DrawSetup{};
    setup_.key = key;
    setup_.through = (ge.reg(kVertexType) & 0x800000u) != 0;
    setup_.is_skinned = !setup_.through && (((ge.reg(kVertexType) >> 9u) & 3u) != 0);

    const std::uint32_t fb_addr = ((ge.reg(kFramebufPtr) & 0xFFFFFFu) | ((ge.reg(kFramebufWidth) & 0xFF0000u) << 8u)) & 0x001FFFFFu;
    const std::uint32_t fb_stride = ge.reg(kFramebufWidth) & 0xFFFFu;
    const std::uint32_t fb_fmt = ge.reg(kFramebufPixFormat) & 3u;
    setup_.target = fb_addr;
    ensure_target(fb_addr, fb_stride, fb_fmt, 272u);

    const bool clear = (ge.reg(kClearMode) & 1u) != 0;
    const bool textured = !clear && (ge.reg(kTextureMapEnable) & 1u) != 0;
    {
        const bool ab = (ge.reg(kAlphaBlendEnable) & 1u) != 0;
        const bool zw_off = (ge.reg(kZWriteDisable) & 1u) != 0;
        const std::uint32_t bm = ge.reg(kBlendMode);
        const std::uint32_t bop = (bm >> 8u) & 0xFu;
        const std::uint32_t bdst = (bm >> 4u) & 0xFu;
        const bool dst_one = (bdst == 10u && (ge.reg(kBlendFixedB) & 0xFFFFFFu) == 0xFFFFFFu);
        setup_.is_additive_vfx = !clear && !setup_.through && ab && zw_off && bop == 0u && dst_one;
    }
    if (!setup_.through) {
        if ((ge.reg(0x18u) & 1u) != 0 && !cur_light_in_.has_light0 && !setup_.is_skinned) {
            auto f24 = [](std::uint32_t r) {
                const std::uint32_t bits = r << 8u;
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                return f;
            };
            cur_light_in_.light0_dir[0] = f24(ge.reg(0x63u));
            cur_light_in_.light0_dir[1] = f24(ge.reg(0x64u));
            cur_light_in_.light0_dir[2] = f24(ge.reg(0x65u));
            cur_light_in_.has_light0 = true;
            cur_light_in_.light0_world = false;
        }
        if (!clear && (ge.reg(kFogEnable) & 1u) != 0) {
            const bool translucent = (ge.reg(kAlphaBlendEnable) & 1u) != 0;
            auto f24 = [](std::uint32_t v) noexcept -> float {
                std::uint32_t bits = (v & 0xFFFFFFu) << 8u;
                float f = 0.0f;
                std::memcpy(&f, &bits, 4);
                return f;
            };
            const float fog1 = std::fabs(f24(ge.reg(0xCDu)));
            const float fog2 = std::fabs(f24(ge.reg(0xCEu)));
            // Exact PSP GE formula (ge.cpp): v_fog = clamp((view_z + fog1) * fog2, 0, 1).
            // Evaluate fog opacity at 2600 cm AND pull-in of fog_end so both normal Swamp mist (fog_end ~3500)
            // and surging white Swamp fog (fog_end < 2000) are detected reliably across all areas!
            if (fog1 > 10.0f && fog1 < 30000.0f && fog2 > 1e-6f) {
                const float v_far = std::clamp((-2600.0f + fog1) * fog2, 0.0f, 1.0f);
                const float pull_in = std::clamp((5500.0f - fog1) / 3800.0f, 0.0f, 1.0f);
                const float dens = std::max(1.0f - v_far, pull_in * 0.75f);
                if (translucent) {
                    if ((ge.reg(kZTestEnable) & 1u) != 0 && !setup_.is_additive_vfx) {
                        float rgb[3]{};
                        unpack_rgb(ge.reg(kFogColor), rgb);
                        const float neutral = std::min({rgb[0], rgb[1], rgb[2]});
                        const float signal = std::clamp((neutral - 0.35f) / 0.35f, 0.0f, 1.0f) * dens;
                        cur_light_in_.translucent_fog_signal = std::max(cur_light_in_.translucent_fog_signal, signal);
                    }
                } else if (!cur_light_in_.has_psp_fog || dens > cur_light_in_.psp_fog_intensity) {
                    unpack_rgb(ge.reg(kFogColor), cur_light_in_.psp_fog_rgb);
                    cur_light_in_.psp_fog_intensity = dens;
                    cur_light_in_.has_psp_fog = true;
                }
            } else if (!translucent && !cur_light_in_.has_psp_fog) {
                unpack_rgb(ge.reg(kFogColor), cur_light_in_.psp_fog_rgb);
                cur_light_in_.has_psp_fog = true;
            }
        }
    }

    if (textured) resolve_texture(ge);
    const auto RS = [&](std::uint32_t reg) { return key_reg(setup_.key, reg); };
    setup_.soft_billboard = soft_billboard;
    {
        const auto &wm = ge.world_matrix().m;
        const bool rot_identity =
            std::fabs(wm[0] - 1.0f) < 1e-3f && std::fabs(wm[4] - 1.0f) < 1e-3f && std::fabs(wm[8] - 1.0f) < 1e-3f &&
            std::fabs(wm[1]) < 1e-3f && std::fabs(wm[2]) < 1e-3f && std::fabs(wm[3]) < 1e-3f &&
            std::fabs(wm[5]) < 1e-3f && std::fabs(wm[6]) < 1e-3f && std::fabs(wm[7]) < 1e-3f;
        setup_rt_world_identity_ = rot_identity &&
            std::fabs(wm[9]) < 1e-3f && std::fabs(wm[10]) < 1e-3f && std::fabs(wm[11]) < 1e-3f;
    }
    const bool opaque_3d = !setup_.through && (RS(kClearMode) & 1u) == 0 && (RS(kZTestEnable) & 1u) != 0 &&
                           (RS(kAlphaBlendEnable) & 1u) == 0 && (RS(kZWriteDisable) & 1u) == 0 &&
                           is_shown_target(setup_.target);
    const bool want_rt = rt_shadows_.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing);
    setup_is_rt_caster_ = want_rt && opaque_3d;
    // MHFU draws its whole world (terrain, rocks, trees) with blending on but still writing depth: solid to a GI ray.
    // It goes into the static BVH, which shadow rays leave out (instance mask), so RT shadows see what they always did.
    const bool is_static_world_3d = !setup_.through && !setup_.is_skinned && (RS(kClearMode) & 1u) == 0 &&
                                    (RS(kZTestEnable) & 1u) != 0 && (RS(kZWriteDisable) & 1u) == 0 &&
                                    is_shown_target(setup_.target);
    setup_is_rt_static_ = want_rt && is_static_world_3d;
    setup_is_static_terrain_ = is_static_world_3d && setup_rt_world_identity_;
    const auto mat_cls = static_cast<MaterialClass>(setup_.material_id);
    const bool is_water = mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater ||
                          mat_cls == MaterialClass::CutoutPuddle;
    setup_is_scenery_ = is_static_world_3d;
    setup_track_aabb_ = setup_is_scenery_ || (!setup_.through && !setup_.is_skinned && (RS(kClearMode) & 1u) == 0 &&
                                              is_shown_target(setup_.target) && is_water);
    setup_rt_world_identity_ = setup_is_rt_static_ && setup_rt_world_identity_;
    setup_is_shadow_caster_ = !want_rt && sun_shadows_.ready() && want_vk_effect(LiveSettings::kVkEffectSunShadows) &&
                              !active_lighting().active_is_cave() && opaque_3d;
    const bool moonlit_haze_candidate =
        setup_.soft_billboard && !setup_.is_additive_vfx &&
        (RS(kAlphaBlendEnable) & 1u) != 0 && (RS(kZWriteDisable) & 1u) != 0 && lit_moonlit_;
    setup_skip_batch_verts_ =
        !clear && !setup_.through && is_shown_target(setup_.target) && !setup_.self_sampled &&
        !moonlit_haze_candidate && native_presents_guest_scenes();
}

void VkBackend::fill_ge_draw_params(const DrawSetup &setup, std::uint32_t rt_w, std::uint32_t rt_h,
                                    bool is_soft_particle, bool hdr_3d, float jitter_ndc_x, float jitter_ndc_y,
                                    float mip_lod_bias, VkDeviceAddress water_params_addr, bool reflection_replay,
                                    vk::DrawParams &dp) {
    const auto R = [&](std::uint32_t reg) { return key_reg(setup.key, reg); };
    const bool clear = (R(kClearMode) & 1u) != 0;
    const bool textured = !clear && (R(kTextureMapEnable) & 1u) != 0;
    const bool fog = !clear && !setup.through && (R(kFogEnable) & 1u) != 0;
    const bool alpha_test = !clear && (R(kAlphaTestEnable) & 1u) != 0;
    const std::uint32_t minz = R(kMinZ) & 0xFFFFu, maxz = R(kMaxZ) & 0xFFFFu;
    const bool zrange = !clear && !setup.through && maxz != 0 && (minz != 0 || maxz != 0xFFFFu);

    const bool linear = ((R(kTexFilter) & 0x100u) != 0) ||
                        (live_->smooth_textures.load(std::memory_order_relaxed) && !setup.through) ||
                        setup.linear_override;
    const bool clamp_s = setup.is_killcam || ((R(kTexWrap) & 1u) != 0);
    const bool clamp_t = setup.is_killcam || ((R(kTexWrap) & 0x100u) != 0);
    const int aniso = std::clamp(live_->texture_pack_anisotropy.load(std::memory_order_relaxed), 1, 16);

    dp = vk::DrawParams{};
    std::copy_n(setup.uv_xform, 4, dp.uv_xform);
    unpack_rgb(R(kTexEnvColor), dp.env_and_flags);
    dp.env_and_flags[3] = active_native_sample_
                              ? std::fmod(active_visual_time_sec_, 1000.0f)
                              : (static_cast<float>(frame_number_ % 30000u) + active_anim_phase_) * (1.0f / 30.0f);
    unpack_rgb(R(kFogColor), dp.fog_and_zmin);
    dp.fog_and_zmin[3] = static_cast<float>(minz);
    dp.target_size[0] = static_cast<float>(rt_w);
    dp.target_size[1] = static_cast<float>(rt_h);
    dp.zmax_pad[0] = static_cast<float>(maxz);
    if (setup.is_skinned && hdr_3d && !reflection_replay) {
        const float *pr = (recording_native_ && blend_older_.light_in.proj[0] != 0.0f)
                              ? blend_older_.light_in.proj
                              : (has_cur_view_mat_ ? cur_light_in_.proj : last_light_in_.proj);
        const std::uint32_t p00_u = static_cast<std::uint32_t>(
            std::clamp(std::lround(std::fabs(pr[0]) * 4096.0f), 0l, 65535l));
        const std::uint32_t p11_u = static_cast<std::uint32_t>(
            std::clamp(std::lround(std::fabs(pr[5]) * 4096.0f), 0l, 65535l));
        const std::uint32_t packed_proj = p00_u | (p11_u << 16u);
        dp.zmax_pad[1] = std::bit_cast<float>(packed_proj);
    } else {
        dp.zmax_pad[1] = 0.0f;
    }
    dp.tex_idx = textured ? setup.tex_slot : 0u;
    dp.sampler_idx = vk::BindlessDescriptors::sampler_index(linear, setup.texture_mips, clamp_s, clamp_t, aniso);

    const std::uint32_t func = R(kTexFunc);
    dp.tex_func_bits = (func & 7u) | ((func & 0x100u) ? 8u : 0u) | ((func & 0x10000u) ? 16u : 0u) |
                       (clear ? 32u : 0u) | (textured ? 64u : 0u) | (fog ? 128u : 0u) | (zrange ? 256u : 0u) |
                       (setup.is_skinned ? 2048u : 0u);
    apply_draw_fx_bits(dp, is_soft_particle, setup.is_killcam, R(kBlendMode));
    std::uint32_t reactive = 0u;
    if (hdr_3d && !clear && !setup.through) {
        const auto cls = static_cast<MaterialClass>(setup.material_id);
        const bool overlay = (R(kAlphaBlendEnable) & 1u) != 0 && (R(kZWriteDisable) & 1u) != 0;
        if (setup.is_additive_vfx || cls == MaterialClass::Fire || cls == MaterialClass::FireBall ||
            cls == MaterialClass::WaterSparkle)
            reactive = 0x80u | 114u;
        else if (is_soft_particle || overlay || cls == MaterialClass::WeatherSheet || cls == MaterialClass::HazeIgnore)
            reactive = 114u;
        else if (cls == MaterialClass::Water || cls == MaterialClass::ShallowWater)
            reactive = 38u;
    }
    dp.alpha_bits = (alpha_test ? (R(kAlphaTest) & 0xFFFFFFu) : 1u) | (reactive << 24u);
    dp.jitter_and_lod[0] = jitter_ndc_x;
    dp.jitter_and_lod[1] = jitter_ndc_y;
    dp.jitter_and_lod[2] = mip_lod_bias;
    dp.jitter_and_lod[3] = (fog && want_vk_effect(LiveSettings::kVkEffectFroxelFog) &&
                            want_vk_effect(LiveSettings::kVkEffectVolumetricFog))
                               ? 1.0f
                               : 0.0f;
    const bool use_forward_water = (water_params_addr != 0u) && !clear && !setup.through;
    dp.material[3] = (!clear && !setup.through)
                         ? (static_cast<std::uint32_t>(setup.material_id) |
                            (static_cast<std::uint32_t>(setup.audit_tint) << 16))
                         : 0u;
    if (!reflection_replay && !clear && !setup.through && textured &&
        setup.material_id == static_cast<std::uint8_t>(MaterialClass::SplashAtlas) &&
        (R(kAlphaBlendEnable) & 1u) != 0 && (R(kBlendMode) & 0xFFFu) == 0x32u &&
        (R(kZTestEnable) & 1u) != 0 && (R(kZWriteDisable) & 1u) != 0 &&
        want_vk_effect(LiveSettings::kVkEffectWaterReflections)) {
        dp.material[3] |= 0x200u;
    }
    if (use_forward_water) {
        dp.material[0] = static_cast<std::uint32_t>(water_params_addr & 0xFFFFFFFFull);
        dp.material[1] = static_cast<std::uint32_t>(water_params_addr >> 32u);
        const auto mcls = static_cast<MaterialClass>(setup.material_id);
        dp.material[2] = ((mcls == MaterialClass::ShallowWater || mcls == MaterialClass::CutoutPuddle) ? 1u : 0u) |
                          ((mcls == MaterialClass::CutoutPuddle) ? 2u : 0u) | (setup.poison_water ? 4u : 0u);
    }
}

bool VkBackend::bind_ge_draw_state(VkCommandBuffer cmd, const DrawSetup &setup, std::uint32_t rt_w, std::uint32_t rt_h,
                                   bool is_soft_particle, bool hdr_3d, float jitter_ndc_x,
                                   float jitter_ndc_y, float mip_lod_bias, VkDeviceAddress &out_params_addr,
                                   PassStateCache &cache, VkDeviceAddress water_params_addr, bool reflection_replay,
                                   VkExtent2D fsr_extent, bool skip_params_alloc, bool target_10bit) {
    FrameSlice &f = recording_frame();
    const auto R = [&](std::uint32_t reg) { return key_reg(setup.key, reg); };
    const bool clear = (R(kClearMode) & 1u) != 0;
    const bool textured = !clear && (R(kTextureMapEnable) & 1u) != 0;
    const bool alpha_test = !clear && (R(kAlphaTestEnable) & 1u) != 0;
    const std::uint32_t minz = R(kMinZ) & 0xFFFFu, maxz = R(kMaxZ) & 0xFFFFu;
    const bool zrange = !clear && !setup.through && maxz != 0 && (minz != 0 || maxz != 0xFFFFu);

    // Every block a draw points at must live in the ring being recorded; anything else would be read by the GPU
    // after its ring was reset (GPU page fault). Drop it and report instead.
    if (water_params_addr != 0u && !f.params.holds(water_params_addr, sizeof(vk::WaterFrameParams))) {
        if (stale_ring_refs_++ < 8u) {
            const auto owner = [&]() -> const char * {
                const auto in = [&](const vk::MappedRingBuffer &ring) {
                    return ring.owns(water_params_addr);
                };
                if (in(frames_[0].params)) return &f == &frames_[0] ? "guest0-current" : "guest0";
                if (in(frames_[1].params)) return &f == &frames_[1] ? "guest1-current" : "guest1";
                if (in(native_frames_[0].params)) return &f == &native_frames_[0] ? "native0-current" : "native0";
                if (in(native_frames_[1].params)) return &f == &native_frames_[1] ? "native1-current" : "native1";
                return "unknown";
            }();
            std::fprintf(stderr, "[vk][stale-ring] water params %llx outside the recording ring (scene=%llu native=%d "
                                 "owner=%s reflection=%d used=%zu)\n",
                         static_cast<unsigned long long>(water_params_addr),
                         static_cast<unsigned long long>(frame_number_), recording_native_, owner, reflection_replay,
                         f.params.used());
        }
        water_params_addr = 0u;
    }
    if (!skip_params_alloc) {
        auto pslice = f.params.allocate(sizeof(vk::DrawParams), 16);
        if (!pslice.ptr) return false;
        out_params_addr = pslice.address;
        vk::DrawParams dp{};
        fill_ge_draw_params(setup, rt_w, rt_h, is_soft_particle, hdr_3d, jitter_ndc_x, jitter_ndc_y, mip_lod_bias,
                            water_params_addr, reflection_replay, dp);
        std::memcpy(pslice.ptr, &dp, sizeof(dp));
    }
    const bool use_forward_water = (water_params_addr != 0u) && !clear && !setup.through;

    vk::GePipelineKey pkey{};
    pkey.spec_clear = clear ? 1u : 0u;
    pkey.spec_textured = textured ? 1u : 0u;
    const auto mat_cls_draw = static_cast<MaterialClass>(setup.material_id);
    const bool is_water_mat = (mat_cls_draw == MaterialClass::Water || mat_cls_draw == MaterialClass::ShallowWater);
    pkey.spec_alpha_test = (alpha_test || is_water_mat) ? 1u : 0u;
    pkey.spec_zrange = zrange ? 1u : 0u;
    pkey.hdr_3d = hdr_3d ? 1u : 0u;
    pkey.color_10bit = (!hdr_3d && target_10bit) ? 1u : 0u;
    pkey.obj_motion = hdr_3d && obj_motion_pass_ && !reflection_replay ? 1u : 0u;

    VkBool32 blend_en = VK_FALSE;
    VkColorBlendEquationEXT blend_eq{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                     VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
    float blend_const[4]{1.0f, 1.0f, 1.0f, 1.0f};
    VkColorComponentFlags write_mask = 0xFu;

    if (clear) {
        const std::uint32_t cm = R(kClearMode);
        const bool rgb = (cm & 0x100u) != 0, alpha = (cm & 0x200u) != 0;
        write_mask = (rgb ? (VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT) : 0u) |
                     (alpha ? VK_COLOR_COMPONENT_A_BIT : 0u);
    } else {
        if ((R(kAlphaBlendEnable) & 1u) != 0) {
            blend_en = VK_TRUE;
            const std::uint32_t mode = R(kBlendMode);
            bool const_a = false, const_b = false;
            const std::uint32_t fix_a = R(kBlendFixedA), fix_b = R(kBlendFixedB);
            VkBlendFactor src = psp_blend_factor(mode & 0xFu, true, fix_a, const_a);
            VkBlendFactor dst = psp_blend_factor((mode >> 4u) & 0xFu, false, fix_b, const_b);
            std::uint32_t constant = const_a ? fix_a : fix_b;
            if (const_a && const_b && (fix_a & 0xFFFFFFu) != (fix_b & 0xFFFFFFu)) {
                dst = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR;
                constant = fix_a;
            }
            if (const_a || const_b) unpack_rgb(constant, blend_const);
            static constexpr VkBlendOp kOps[6] = {VK_BLEND_OP_ADD, VK_BLEND_OP_SUBTRACT, VK_BLEND_OP_REVERSE_SUBTRACT,
                                                  VK_BLEND_OP_MIN, VK_BLEND_OP_MAX, VK_BLEND_OP_MAX};
            blend_eq.srcColorBlendFactor = src;
            blend_eq.dstColorBlendFactor = dst;
            blend_eq.colorBlendOp = kOps[std::min<std::uint32_t>((mode >> 8u) & 0xFu, 5u)];
        }
        const std::uint32_t mask = R(kMaskRgb);
        const bool keep_alpha = (R(kStencilTestEnable) & 1u) != 0 || (R(kMaskAlpha) & 0xFFu) == 0xFFu;
        write_mask = ((mask & 0xFFu) != 0xFFu ? VK_COLOR_COMPONENT_R_BIT : 0u) |
                     (((mask >> 8u) & 0xFFu) != 0xFFu ? VK_COLOR_COMPONENT_G_BIT : 0u) |
                     (((mask >> 16u) & 0xFFu) != 0xFFu ? VK_COLOR_COMPONENT_B_BIT : 0u) |
                     (!keep_alpha ? VK_COLOR_COMPONENT_A_BIT : 0u);
        if (hud_layer_pass_ && ctx_.caps.extended_dynamic_state3) {
            // Accumulate premultiplied alpha into the transparent hud_layer_ (cleared to 0,0,0,0) so
            // overlay_pipe (ONE, ONE_MINUS_SRC_ALPHA) reproduces PSP blending after FSR4 and Frame Gen.
            write_mask |= VK_COLOR_COMPONENT_A_BIT;
            if (!blend_en) {
                blend_en = VK_TRUE;
                blend_const[3] = 1.0f;
                blend_eq = {VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                            VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
            } else if (blend_eq.colorBlendOp == VK_BLEND_OP_ADD && blend_eq.dstColorBlendFactor == VK_BLEND_FACTOR_ONE) {
                blend_eq.srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO;
                blend_eq.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blend_eq.alphaBlendOp = VK_BLEND_OP_ADD;
            } else if (blend_eq.colorBlendOp == VK_BLEND_OP_ADD &&
                       blend_eq.srcColorBlendFactor == VK_BLEND_FACTOR_CONSTANT_COLOR &&
                       blend_eq.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_COLOR) {
                blend_const[3] = (blend_const[0] + blend_const[1] + blend_const[2]) * (1.0f / 3.0f);
                blend_eq.srcAlphaBlendFactor = VK_BLEND_FACTOR_CONSTANT_ALPHA;
                blend_eq.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA;
                blend_eq.alphaBlendOp = VK_BLEND_OP_ADD;
            } else {
                // Standard Porter-Duff SOURCE_OVER (SRC_ALPHA / ONE, ONE_MINUS_SRC_ALPHA).
                blend_eq.srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
                blend_eq.dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
                blend_eq.alphaBlendOp = VK_BLEND_OP_ADD;
            }
        }
    }

    const auto mat_cls = static_cast<MaterialClass>(setup.material_id);
    const bool is_non_surface_mat = (mat_cls == MaterialClass::Fire || mat_cls == MaterialClass::FireBall ||
                                     mat_cls == MaterialClass::WeatherSheet ||
                                     mat_cls == MaterialClass::HazeIgnore || mat_cls == MaterialClass::WaterSparkle);
    const bool z_write = (R(kZWriteDisable) & 1u) == 0;
    // Every depth-writing 3D surface (terrain, sand, cliffs, trees, boats, characters — even when PSP has
    // alpha-blend enabled!) MUST write its own MaterialClass (0 for untagged terrain) so it cleanly overwrites
    // any water plane extending underneath it. Only non-depth-writing overlays/particles skip writing mat_id.
    const bool write_mat = !reflection_replay && hdr_3d && !clear && !setup.through && !is_soft_particle && !is_non_surface_mat &&
                           (z_write || mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater);
    const VkColorComponentFlags mat_write_mask = write_mat ? VK_COLOR_COMPONENT_R_BIT : 0u;
    if (write_mat && (mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater ||
                      mat_cls == MaterialClass::CutoutPuddle)) {
        main_has_water_ = true;
        if (setup.poison_water) main_has_poison_water_ = true;
    }

    pkey.mat_write = write_mat ? 1u : 0u;
    // Frame generation pairs object motion with depth: a surface that writes no depth (swamp puddle film) must
    // not replace the motion of the ground under it.
    const bool write_motion = write_mat && z_write;
    pkey.motion_write = write_motion ? 1u : 0u;
    pkey.is_water = use_forward_water ? 1u : 0u;
    pkey.spec_proc_mat = !use_forward_water && !clear && !setup.through && textured &&
                         mat_cls == MaterialClass::Lava && live_->enhanced_lighting.load(std::memory_order_relaxed);
    pkey.tessellated = (setup.is_skinned && hdr_3d && !reflection_replay && !use_forward_water && !clear &&
                        !setup.through && !setup.is_additive_vfx && z_write && ctx_.caps.tessellation &&
                        want_vk_effect(LiveSettings::kVkEffectTessellation))
                           ? 1u
                           : 0u;
    pkey.blend_enable = blend_en ? 1u : 0u;
    pkey.color_op = static_cast<std::uint8_t>(blend_eq.colorBlendOp);
    pkey.src_factor = static_cast<std::uint8_t>(blend_eq.srcColorBlendFactor);
    pkey.dst_factor = static_cast<std::uint8_t>(blend_eq.dstColorBlendFactor);
    pkey.color_mask = static_cast<std::uint8_t>(write_mask);

    VkPipeline pipe = pipelines_.get_ge_pipeline(ctx_, pkey);
    if (!pipe) return false;
    if (use_forward_water && prof_.enabled) ++prof_.water_batches;
    if (pipe != cache.pipe) {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipe);
        cache.pipe = pipe;
    }

    const std::uint32_t sx1 = R(kScissor1) & 0x3FFu, sy1 = (R(kScissor1) >> 10u) & 0x3FFu;
    const std::uint32_t sx2 = std::min(R(kScissor2) & 0x3FFu, rt_w - 1u);
    const std::uint32_t sy2 = std::min((R(kScissor2) >> 10u) & 0x3FFu, rt_h - 1u);
    VkRect2D scissor{{0, 0}, {0, 0}};
    if (sx1 <= sx2 && sy1 <= sy2) {
        if (fsr_extent.width && fsr_extent.height) {
            // Native 3D / FSR / reflection targets cover the visible 480x272 PSP rectangle with zero stride padding.
            const auto edge = [](std::uint32_t x, std::uint32_t pixels, std::uint32_t logical) {
                return (std::min(x, logical) * pixels + logical / 2u) / logical;
            };
            const auto x = edge(sx1, fsr_extent.width, 480u);
            const auto y = edge(sy1, fsr_extent.height, 272u);
            scissor.offset = {static_cast<std::int32_t>(x), static_cast<std::int32_t>(y)};
            scissor.extent = {edge(sx2 + 1u, fsr_extent.width, 480u) - x, edge(sy2 + 1u, fsr_extent.height, 272u) - y};
        } else if (reflection_replay) {
            scissor.offset = {static_cast<std::int32_t>(sx1) * scale_ / 2, static_cast<std::int32_t>(sy1) * scale_ / 2};
            scissor.extent = {std::max(1u, (sx2 - sx1 + 1u) * static_cast<std::uint32_t>(scale_) / 2u),
                              std::max(1u, (sy2 - sy1 + 1u) * static_cast<std::uint32_t>(scale_) / 2u)};
        } else {
            scissor.offset = {static_cast<std::int32_t>(sx1) * scale_, static_cast<std::int32_t>(sy1) * scale_};
            scissor.extent = {(sx2 - sx1 + 1u) * static_cast<std::uint32_t>(scale_),
                              (sy2 - sy1 + 1u) * static_cast<std::uint32_t>(scale_)};
        }
    }
    if (cache.area.extent.width != 0u) {
        const auto clip = [](std::int32_t &offset, std::uint32_t &extent, std::int32_t from, std::uint32_t size) {
            const auto end = std::min(offset + static_cast<std::int32_t>(extent), from + static_cast<std::int32_t>(size));
            offset = std::max(offset, from);
            extent = static_cast<std::uint32_t>(std::max(end - offset, 0));
        };
        clip(scissor.offset.x, scissor.extent.width, cache.area.offset.x, cache.area.extent.width);
        clip(scissor.offset.y, scissor.extent.height, cache.area.offset.y, cache.area.extent.height);
    }
    if (!cache.has_scissor || scissor.offset.x != cache.scissor.offset.x || scissor.offset.y != cache.scissor.offset.y ||
        scissor.extent.width != cache.scissor.extent.width || scissor.extent.height != cache.scissor.extent.height) {
        vkCmdSetScissor(cmd, 0, 1, &scissor);
        cache.scissor = scissor;
        cache.has_scissor = true;
    }

    VkBool32 depth_test = VK_FALSE;
    VkBool32 depth_write = VK_FALSE;
    VkCompareOp depth_op = VK_COMPARE_OP_ALWAYS;
    if (clear) {
        depth_test = VK_TRUE;
        depth_op = VK_COMPARE_OP_ALWAYS;
        depth_write = (R(kClearMode) & 0x400u) != 0 ? VK_TRUE : VK_FALSE;
    } else if ((R(kZTestEnable) & 1u) != 0) {
        static constexpr VkCompareOp kOpsFwd[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL,
                                                   VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_LESS, VK_COMPARE_OP_LESS_OR_EQUAL,
                                                   VK_COMPARE_OP_GREATER, VK_COMPARE_OP_GREATER_OR_EQUAL};
        static constexpr VkCompareOp kOpsRev[8] = {VK_COMPARE_OP_NEVER, VK_COMPARE_OP_ALWAYS, VK_COMPARE_OP_EQUAL,
                                                   VK_COMPARE_OP_NOT_EQUAL, VK_COMPARE_OP_GREATER,
                                                   VK_COMPARE_OP_GREATER_OR_EQUAL, VK_COMPARE_OP_LESS,
                                                   VK_COMPARE_OP_LESS_OR_EQUAL};
        depth_test = VK_TRUE;
        depth_op = (reversed_z_pass_ ? kOpsRev : kOpsFwd)[R(kZTest) & 7u];
        // A final blended haze layer can otherwise replace the whole scene depth
        // before lighting and motion reconstruction. Keep its colour and depth test.
        const bool haze_overlay = hdr_3d && !reflection_replay && !setup.through &&
                                  mat_cls == MaterialClass::HazeIgnore && blend_en &&
                                  (R(kBlendMode) & 0xFFFu) == 0xA2u;
        depth_write = z_write && !haze_overlay ? VK_TRUE : VK_FALSE;
    }
    if (!cache.has_depth || depth_test != cache.depth_test) {
        vkCmdSetDepthTestEnable(cmd, depth_test);
        cache.depth_test = depth_test;
    }
    if (!cache.has_depth || depth_op != cache.depth_op) {
        vkCmdSetDepthCompareOp(cmd, depth_op);
        cache.depth_op = depth_op;
    }
    if (!cache.has_depth || depth_write != cache.depth_write) {
        vkCmdSetDepthWriteEnable(cmd, depth_write);
        cache.depth_write = depth_write;
    }
    cache.has_depth = true;

    if (!cache.has_blend_const || std::memcmp(blend_const, cache.blend_const, sizeof(blend_const)) != 0) {
        vkCmdSetBlendConstants(cmd, blend_const);
        std::memcpy(cache.blend_const, blend_const, sizeof(blend_const));
        cache.has_blend_const = true;
    }
    if (ctx_.caps.extended_dynamic_state3) {
        const std::uint32_t att_n = hdr_3d ? (pkey.obj_motion ? 3u : 2u) : 1u;
        const bool mrt_changed = !cache.has_eds3 || att_n != cache.eds3_attachments;
        const bool mat_changed =
            hdr_3d && (mat_write_mask != cache.mat_write_mask || write_motion != cache.motion_write);
        // Attachment 2: depth-writing surfaces write motion + reactive; others only raise reactive (.w, MAX).
        const VkBool32 motion_blend = write_motion ? VK_FALSE : VK_TRUE;
        if (mrt_changed || mat_changed || blend_en != cache.blend_en) {
            const VkBool32 bens[3] = {blend_en, VK_FALSE, motion_blend};
            vkCmdSetColorBlendEnableEXT(cmd, 0, att_n, bens);
            cache.blend_en = blend_en;
        }
        if (mrt_changed || mat_changed || std::memcmp(&blend_eq, &cache.blend_eq, sizeof(blend_eq)) != 0) {
            const VkColorBlendEquationEXT id_eq{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                                                VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD};
            const VkColorBlendEquationEXT max_eq{VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX,
                                                 VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_MAX};
            const VkColorBlendEquationEXT eqs[3] = {blend_eq, id_eq, motion_blend ? max_eq : id_eq};
            vkCmdSetColorBlendEquationEXT(cmd, 0, att_n, eqs);
            cache.blend_eq = blend_eq;
        }
        if (mrt_changed || write_mask != cache.write_mask || mat_changed) {
            const VkColorComponentFlags motion_mask = write_motion ? (VK_COLOR_COMPONENT_R_BIT |
                VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT) : VK_COLOR_COMPONENT_A_BIT;
            const VkColorComponentFlags masks[3] = {write_mask, mat_write_mask, motion_mask};
            vkCmdSetColorWriteMaskEXT(cmd, 0, att_n, masks);
            cache.write_mask = write_mask;
            cache.mat_write_mask = mat_write_mask;
            cache.motion_write = write_motion;
        }
        cache.eds3_attachments = att_n;
        cache.has_eds3 = true;
    }
    return true;
}

void VkBackend::draw_batch() {
    if (graphics_failed_) {
        clear_batch();
        return;
    }
    if (batch_empty()) return;
    if (prof_.enabled) ++prof_.batches;
    ScopedTimer prof_scope(prof_.enabled, prof_.batch_ns);
    auto rt_it = targets_.find(setup_.target);
    if (rt_it == targets_.end()) {
        clear_batch();
        return;
    }
    RenderTarget &rt = rt_it->second;
    const auto R = [&](std::uint32_t reg) { return key_reg(setup_.key, reg); };
    const bool clear = (R(kClearMode) & 1u) != 0;

    if (!clear && is_shown_target(setup_.target)) {
        if (!setup_.through) {
            frame_had_3d_ = true;
        } else if (frame_had_3d_ && !setup_.self_sampled) {
            // Native rendering presents this scene with its own lighting, so the guest copy skips it. Its
            // framebuffer readers (killcam copies, VRAM readbacks) use the lit native snapshot instead.
            if (!lit_3d_this_frame_ && native_presents_guest_scenes()) {
                lit_3d_this_frame_ = true;
                guest_unlit_ = true;
            }
            if (!lit_3d_this_frame_) {
                const bool had_hdr = main_hdr_started_;
                end_render_pass();
                std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> vlights{};
                if (has_cur_view_mat_) {
                    if (rt_shadows_.ready() && want_vk_effect(LiveSettings::kVkEffectRayTracing)) {
                        if (!ensure_recording()) return clear_batch();
                        end_render_pass();
                        rt_shadows_.update_bvh(recording_cmd(), ctx_, effect_slot_, cur_rt_static_verts_,
                                               cur_rt_static_batches_, cur_rt_static_albedo_, cur_rt_dyn_verts_,
                                               cur_view_mat_.data(), nullptr);
                        sun_shadows_.invalidate();
                    } else {
                        rt_shadows_.invalidate();
                        render_sun_shadow_pass(cur_view_mat_, cur_light_in_, cur_shadow_verts_, cur_shadow_batches_);
                    }
                }
                const std::uint32_t vl_count = has_cur_view_mat_
                                                   ? build_view_lights(cur_view_mat_, cur_vfx_lights_, vlights)
                                                   : 0u;
                if (!apply_post_3d(rt, cur_light_in_, had_hdr, vlights.data(), vl_count,
                                   has_cur_view_mat_ ? &cur_view_mat_ : nullptr))
                    guest_incomplete_ = true;
                lit_3d_this_frame_ = true;
            }
            main_3d_finished_ = true;
            // An unlit guest frame must not replace the killcam snapshot; native rendering writes it.
            if (!captured_clean_3d_ && !guest_unlit_ && !guest_incomplete_) {
                capture_clean_3d_snapshot(rt);
            }
        }
    }

    // Observe guest batches once, before native interpolation or reflection replay.
    if (material_audit_.enabled() && setup_.tex_data_hash && !clear && !setup_.through) {
        const auto location = live_->lighting_location.load(std::memory_order_relaxed);
        const int mapped = static_cast<int>(location & 0xffffu) - 1;
        const int zone = mapped >= 0 ? mapped : lighting_.active_zone();
        const auto &names = live_->shadow_zone_names;
        const char *name = zone >= 0 && static_cast<std::size_t>(zone) < names.size() ? names[zone].c_str() : "unknown";
        const unsigned flags = (R(kAlphaBlendEnable) & 1u) | ((R(kAlphaTestEnable) & 1u) << 1) |
                               (((R(kZWriteDisable) & 1u) ^ 1u) << 2) | (setup_.is_skinned ? 8u : 0u) |
                               (setup_.pack_active ? 16u : 0u);
        const auto current = setup_.poison_water ? static_cast<unsigned>(MaterialClass::PoisonWater) : setup_.material_id;
        setup_.audit_tint = static_cast<std::uint16_t>(material_audit_.observe(
            frame_number_, location >> 16, zone, name, setup_.tex_data_hash, setup_.tex_clut_hash,
            static_cast<unsigned>(setup_.tex_width), static_cast<unsigned>(setup_.tex_height),
            R(kTexFormat) & 15u, flags, current));
    }
    const auto mat_cls = static_cast<MaterialClass>(setup_.material_id);
    const bool is_untex_rain_streak = !clear && active_lighting().active_weather_is_rain() &&
                                      !(R(kTextureMapEnable) & 1u) && (R(kAlphaBlendEnable) & 1u) &&
                                      (((R(kBlendMode) >> 8u) & 0xFu) == 0u) &&
                                      (R(kZWriteDisable) & 1u) && is_shown_target(setup_.target) &&
                                      setup_.through && batch_.size() >= 24u;
    if (!clear && (mat_cls == MaterialClass::WeatherSheet || is_untex_rain_streak) &&
        want_vk_effect(LiveSettings::kVkEffectWeather)) {
        clear_batch();
        cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
        cur_shadow_batch_start_ = static_cast<std::uint32_t>(cur_shadow_verts_.size());
        cur_rt_static_batch_start_ = static_cast<std::uint32_t>(cur_rt_static_verts_.size());
        return;
    }
    const std::uint32_t bm_raw = R(kBlendMode);
    const bool is_add_blend = is_water_overlay_blend(R(kAlphaBlendEnable), bm_raw, R(kBlendFixedB));
    const bool want_modern_water = want_vk_effect(LiveSettings::kVkEffectWaterReflections) &&
                                   !active_lighting().active_is_snowy_peak();
    const bool is_water_surf = !clear && !setup_.through && is_shown_target(setup_.target) &&
                               (mat_cls == MaterialClass::Water || mat_cls == MaterialClass::ShallowWater ||
                                mat_cls == MaterialClass::CutoutPuddle);
    const bool is_water_sparkle = !clear && !setup_.through && is_shown_target(setup_.target) &&
                                  mat_cls == MaterialClass::WaterSparkle && is_add_blend;
    // Only apply Soft Particles to unculled camera-facing billboards (MV col 2 aligned to view +-Z),
    // never to world-space terrain/floor/cave transition layers!
    const bool is_soft_particle = !clear && !setup_.through && is_shown_target(setup_.target) &&
                                  !is_water_surf && !is_water_sparkle && setup_.soft_billboard &&
                                  want_vk_effect(LiveSettings::kVkEffectSoftParticles);
    // A moonlit area's own haze (the game's screen-wide camera-facing sheets, a quad or two at low alpha) veils the
    // whole view: thin it to half, so the moonlit field keeps its contrast. Swamp area 8 at night.
    if (!clear && !setup_.through && is_shown_target(setup_.target) && setup_.soft_billboard &&
        !setup_.is_additive_vfx && (R(kAlphaBlendEnable) & 1u) && (R(kZWriteDisable) & 1u) && !batch_.empty() &&
        batch_.size() <= 12u && lit_moonlit_ &&
        want_vk_effect(LiveSettings::kVkEffectVolumetricFog)) {
        float x0 = 1e9f, y0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        for (const auto &v : batch_) {
            x0 = std::min(x0, v.x); x1 = std::max(x1, v.x); y0 = std::min(y0, v.y); y1 = std::max(y1, v.y);
        }
        if (x0 <= 24.0f && x1 >= 456.0f && y0 <= 14.0f && y1 >= 258.0f) { // covers the 480x272 screen
            for (auto &v : batch_) v.color[3] = static_cast<std::uint8_t>(v.color[3] / 2u);
            for (std::size_t i = cur_raw_batch_start_; i < cur_snap_.raw_verts.size(); ++i) {
                std::uint32_t &c = cur_snap_.raw_verts[i].color_rgba;
                c = (c & 0x00FFFFFFu) | (((c >> 24u) / 2u) << 24u);
            }
        }
    }
    const bool skip_guest_gpu_draw =
        is_shown_target(setup_.target) && !setup_.self_sampled && native_presents_guest_scenes();
    if (skip_guest_gpu_draw) guest_unlit_ = true;
    if (!skip_guest_gpu_draw && is_soft_particle && !main_depth_snapped_) {
        snapshot_soft_depth(rt);
        main_depth_snapped_ = true;
    }

    if (!clear && setup_.through && is_shown_target(setup_.target) && !frame_had_3d_) {
        // A menu (e.g. Character Select) can draw its 2D backdrop to the SDR framebuffer before a 3D model.
        // Starting a separate HDR color attachment for the model would discard that backdrop.
        main_backdrop_target_ = setup_.target;
        main_hdr_started_ = false;
    }

    const bool separate_3d_color = is_shown_target(setup_.target) &&
                                   setup_.target != main_backdrop_target_ &&
                                   !main_3d_finished_ && (!setup_.through || clear);
    const bool use_main_hdr = separate_3d_color && want_enhanced_3d_hdr();
    VkDeviceAddress water_params_addr = 0u;
    if (!skip_guest_gpu_draw && is_water_surf && want_modern_water && !main_3d_finished_) {
        if (!main_water_snapped_) {
            main_water_snapped_ = snapshot_water_bg(rt, use_main_hdr);
        }
        if (main_water_snapped_) {
            // Starting a command buffer resets its rings: begin it before allocating, not later in begin_target_pass.
            if (!ensure_recording()) return clear_batch();
            auto &params = recording_frame().params;
            water_params_addr = main_water_params_.in(params);
            if (water_params_addr == 0u) {
                auto wslice = params.allocate(sizeof(vk::WaterFrameParams), 16);
                if (wslice.ptr) {
                    vk::WaterFrameParams wp{};
                    const float vp_w = static_cast<float>(std::min(480u, rt.width) * static_cast<std::uint32_t>(scale_));
                    const float vp_h = static_cast<float>(std::min(272u, rt.height) * static_cast<std::uint32_t>(scale_));
                    const float elapsed_sec = static_cast<float>(frame_number_) * (1.0f / 30.0f);
                    const vk::LightingFrameInput &lin = has_cur_view_mat_ ? cur_light_in_ : last_light_in_;
                    active_lighting().fill_water_frame_params(wp, lin, has_cur_view_mat_ ? cur_view_mat_.data() : nullptr,
                                                      vp_w, vp_h, elapsed_sec,
                                                      scratch().water_bg_color.bindless_slot, scratch().water_bg_depth.bindless_slot);
                    std::memcpy(wslice.ptr, &wp, sizeof(wp));
                    main_water_params_ = {&params, params.generation, wslice.address};
                    water_params_addr = wslice.address;
                }
            }
        }
    }
    // Flat 2D crossed PSP flame quads are skipped when replaced by true 3D volumetric raymarched fire.
    const bool replace_2d_fire = !clear && !setup_.through && is_shown_target(setup_.target) &&
                                 mat_cls == MaterialClass::Fire && setup_.is_additive_vfx &&
                                 enhanced_lighting_active();
    const bool skip_gpu_draw = replace_2d_fire || skip_guest_gpu_draw;
    if (!skip_gpu_draw) {
        if (stall_trace_until_.time_since_epoch().count() != 0 && stall_trace_target_ == UINT32_MAX &&
            !recording_frame().recording && std::chrono::steady_clock::now() < stall_trace_until_ && !gpu_frame_slot_ready()) {
            stall_trace_target_ = setup_.target;
            std::fprintf(stderr,
                         "[vk][stall-draw] signal=%llu frame=%llu list_segment=%08x command=%08x "
                         "target=%06x size=%ux%u shown=%d through=%d clear=%d self_sampled=%d "
                         "vertices=%zu\n",
                         static_cast<unsigned long long>(guest_slot_signal()),
                         static_cast<unsigned long long>(frame_number_), stall_batch_list_, stall_batch_command_,
                         setup_.target, rt.width, rt.height, is_shown_target(setup_.target), setup_.through,
                         clear, setup_.self_sampled, batch_.size());
        }
        begin_target_pass(rt, use_main_hdr);
        if (graphics_failed_) return clear_batch();
    } else {
        rt.last_draw = frame_number_;
    }

    // Quest HUD detection, HUD scaling, and widescreen 2D aspect preservation (single tight pass).
    float hud_scale = 1.0f, hud_ax = 0.0f, hud_ay = 0.0f;
    float wide_scale = 1.0f, wide_ax = 240.0f;
    if (setup_.through && !clear && !setup_.self_sampled && is_shown_target(setup_.target)) {
        float x1 = 1e9f, y1 = 1e9f, x2 = -1e9f, y2 = -1e9f;
        for (const GpuVertex &v : batch_) {
            x1 = std::min(x1, v.x);
            y1 = std::min(y1, v.y);
            x2 = std::max(x2, v.x);
            y2 = std::max(y2, v.y);
        }
        const bool whole_screen = setup_.is_killcam || (x2 - x1 >= 448.0f && y2 - y1 >= 16.0f) || (y2 - y1 >= 256.0f);
        if (!whole_screen) {
            constexpr float kHudClock[4] = {8.0f, 8.0f, 60.0f, 56.0f};
            const bool is_clock = std::fabs(x1 - kHudClock[0]) < 1.5f && std::fabs(y1 - kHudClock[1]) < 1.5f &&
                                  x2 >= kHudClock[2] - 1.5f && y2 >= kHudClock[3] - 1.5f && y2 <= 160.0f;
            if (hud_layer_ == gpu::DrawInfo::kNoLayer && is_clock) {
                hud_layer_ = cur_layer_;
                quest_hud_this_flip_ = true;
            }
            const int hud_pct = std::clamp(live_->hud_size.load(std::memory_order_relaxed), 50, 100);
            if (hud_layer_ != gpu::DrawInfo::kNoLayer) {
                if (cur_layer_ == hud_layer_) {
                    hud_scale = static_cast<float>(hud_pct) / 100.0f;
                    hud_ax = 0.0f;
                    hud_ay = 0.0f;
                    if (frame_stretch_ > 1.0f) { wide_scale = 1.0f / frame_stretch_; wide_ax = 0.0f; }
                } else if (cur_layer_ == hud_layer_ + 1u && x1 >= 240.0f) {
                    hud_scale = static_cast<float>(hud_pct) / 100.0f;
                    hud_ax = 480.0f;
                    hud_ay = y1 < 180.0f ? 0.0f : 272.0f;
                    if (frame_stretch_ > 1.0f) { wide_scale = 1.0f / frame_stretch_; wide_ax = 480.0f; }
                } else if (frame_stretch_ > 1.0f) {
                    wide_scale = 1.0f / frame_stretch_;
                    wide_ax = 240.0f;
                }
            } else if (frame_stretch_ > 1.0f) {
                wide_scale = 1.0f / frame_stretch_;
                wide_ax = 240.0f;
            }
            if (hud_scale != 1.0f || wide_scale != 1.0f) {
                for (GpuVertex &v : batch_) {
                    const float hx = hud_ax + (v.x - hud_ax) * hud_scale;
                    const float hy = hud_ay + (v.y - hud_ay) * hud_scale;
                    v.x = wide_ax + (hx - wide_ax) * wide_scale;
                    v.y = hy;
                }
            }
        }
    }

    if (!skip_gpu_draw) {
        FrameSlice &f = recording_frame();
        const std::size_t vbytes = batch_.size() * sizeof(GpuVertex);
        auto vslice = f.vertices.allocate(vbytes, 16);
        if (!vslice.ptr) {
            if (prof_.enabled) ++prof_.dropped_vertex_batches;
            if (is_shown_target(setup_.target)) guest_incomplete_ = true;
            clear_batch();
            return;
        }
        std::memcpy(vslice.ptr, batch_.data(), vbytes);

        VkCommandBuffer cmd = recording_cmd();
        VkDeviceAddress params_addr = 0;
        if (!bind_ge_draw_state(cmd, setup_, rt.width, rt.height, is_soft_particle, recording_frame().pass_hdr,
                                0.0f, 0.0f, 0.0f, params_addr, main_pass_state_, water_params_addr)) {
            if (is_shown_target(setup_.target)) guest_incomplete_ = true;
            clear_batch();
            return;
        }

        const VkDeviceSize voff = vslice.offset;
        vkCmdBindVertexBuffers(cmd, 0, 1, &vslice.buffer, &voff);

        vk::DrawPush push{params_addr, 0u};
        vkCmdPushConstants(cmd, pipelines_.ge_layout, pipelines_.ge_push_stages, 0, sizeof(push), &push);
        vkCmdDraw(cmd, static_cast<std::uint32_t>(batch_.size()), 1, 0, 0);
        rt.content_scene = frame_number_ + 1u;
    }

    if (setup_.self_sampled || setup_.is_killcam) cur_snap_.unblendable = true;
    RecordedBatch rb{};
    rb.setup = setup_;
    const std::uint32_t raw_cnt = static_cast<std::uint32_t>(cur_snap_.raw_verts.size()) - cur_raw_batch_start_;
    if (cur_draw_eligible_ && !clear && !setup_.through && raw_cnt > 0) {
        rb.use_gpu_raw = true;
        rb.v_offset = cur_raw_batch_start_;
        rb.v_count = raw_cnt;
        rb.is_scenery = setup_is_scenery_;
        rb.in_world = cur_batch_in_world_;
        rb.aabb = cur_batch_aabb_;
    } else {
        rb.use_gpu_raw = false;
        rb.v_offset = static_cast<std::uint32_t>(cur_snap_.flat_verts.size());
        rb.v_count = static_cast<std::uint32_t>(batch_.size());
        cur_snap_.flat_verts.insert(cur_snap_.flat_verts.end(), batch_.begin(), batch_.end());
    }
    cur_batch_aabb_.reset();
    cur_batch_in_world_ = true;
    cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
    cur_snap_.batches.push_back(rb);
    if (!cur_snap_.unblendable && setup_.tex_slot != 0u) cur_snap_.texture_slots.set(setup_.tex_slot);

    if (cur_shadow_verts_.size() > cur_shadow_batch_start_) {
        vk::ShadowBatch sb{};
        sb.v_offset = cur_shadow_batch_start_;
        sb.v_count = static_cast<std::uint32_t>(cur_shadow_verts_.size()) - cur_shadow_batch_start_;
        const bool textured = (R(kTextureMapEnable) & 1u) != 0;
        const bool alpha_test = (R(kAlphaTestEnable) & 1u) != 0;
        const bool clamp_s = (R(kTexWrap) & 1u) != 0;
        const bool clamp_t = (R(kTexWrap) & 0x100u) != 0;
        sb.tex_slot = textured ? setup_.tex_slot : 0u;
        sb.sampler_idx = vk::BindlessDescriptors::sampler_index(false, false, clamp_s, clamp_t, 1);
        sb.alpha_bits = alpha_test ? (R(kAlphaTest) & 0xFFFFFFu) : 1u;
        sb.textured = textured ? 1u : 0u;
        std::copy_n(setup_.uv_xform, 4, sb.uv_xform);
        // Only compute pre-blend world AABB for static identity-world terrain: skinned characters/monsters
        // can have the camera folded into their world matrix and are placed into world space later by
        // blend_native_shadow_casters(), so they must never be culled by their raw captured coordinates.
        if (setup_is_static_terrain_) {
            for (std::uint32_t vi = cur_shadow_batch_start_; vi < cur_shadow_verts_.size(); ++vi) {
                const auto &sv = cur_shadow_verts_[vi];
                sb.aabb_min[0] = std::min(sb.aabb_min[0], sv.x);
                sb.aabb_min[1] = std::min(sb.aabb_min[1], sv.y);
                sb.aabb_min[2] = std::min(sb.aabb_min[2], sv.z);
                sb.aabb_max[0] = std::max(sb.aabb_max[0], sv.x);
                sb.aabb_max[1] = std::max(sb.aabb_max[1], sv.y);
                sb.aabb_max[2] = std::max(sb.aabb_max[2], sv.z);
            }
            sb.has_aabb = true;
        }
        cur_shadow_batches_.push_back(sb);
        cur_shadow_batch_start_ = static_cast<std::uint32_t>(cur_shadow_verts_.size());
    }

    if (setup_.is_additive_vfx && batch_world_cnt_ >= 12u && is_shown_target(setup_.target) &&
        cur_vfx_lights_.size() < 32u) {
        const float inv_n = 1.0f / static_cast<float>(batch_world_cnt_);
        const float cx = batch_world_sum_[0] * inv_n;
        const float cy = batch_world_sum_[1] * inv_n;
        const float cz = batch_world_sum_[2] * inv_n;
        float cr = std::clamp(batch_col_sum_[0] * inv_n / 255.0f, 0.0f, 1.0f);
        float cg = std::clamp(batch_col_sum_[1] * inv_n / 255.0f, 0.0f, 1.0f);
        float cb = std::clamp(batch_col_sum_[2] * inv_n / 255.0f, 0.0f, 1.0f);
        const float cmax = std::max({cr, cg, cb});
        const float cmin = std::min({cr, cg, cb});
        const float sat = cmax > 1e-4f ? (cmax - cmin) / cmax : 0.0f;
        // Require vivid chromatic VFX (fire, flames, lightning, elemental bursts) so neutral-white
        // water splashes and running dust puffs NEVER spawn strobing point lights at the hunter's feet!
        const bool is_fireball_light = (mat_cls == MaterialClass::FireBall);
        if (is_fireball_light || (cmax > 0.34f && sat > 0.18f)) {
            if (is_fireball_light) {
                cr = std::max(cr, 1.0f);
                cg = std::max(cg, 0.48f);
                cb = std::min(cb, 0.14f);
            }
            // Exclude hunter-attached status/charge auras (Poison bubbles, Hammer charge, Demon Mode) from
            // spawning dynamic point lights so they never flood the ground or air with a giant neon halo!
            bool near_hunter = false;
            if (!is_fireball_light && cur_light_in_.fog_camera.has_hunter_feet) {
                const float hx = cx - cur_light_in_.fog_camera.hunter_feet[0];
                const float hz = cz - cur_light_in_.fog_camera.hunter_feet[2];
                near_hunter = (hx * hx + hz * hz) < (145.0f * 145.0f);
            }
            if (!near_hunter) {
                const float intensity = is_fireball_light
                                            ? 0.42f
                                            : std::clamp(0.16f + cmax * 0.10f + sat * 0.06f, 0.16f, 0.32f);
                const float radius = (is_fireball_light ? 165.0f : 95.0f) +
                                     std::min<float>(static_cast<float>(batch_world_cnt_) * 0.45f, 60.0f);
                const float max_merged = 0.40f;
                bool merged = false;
                for (auto &ex : cur_vfx_lights_) {
                    const float dx = ex.world_pos[0] - cx;
                    const float dy = ex.world_pos[1] - cy;
                    const float dz = ex.world_pos[2] - cz;
                    if (dx * dx + dy * dy + dz * dz < 140.0f * 140.0f) {
                        ex.world_pos[0] = 0.5f * (ex.world_pos[0] + cx);
                        ex.world_pos[1] = 0.5f * (ex.world_pos[1] + cy);
                        ex.world_pos[2] = 0.5f * (ex.world_pos[2] + cz);
                        ex.color[0] = std::max(ex.color[0], cr);
                        ex.color[1] = std::max(ex.color[1], cg);
                        ex.color[2] = std::max(ex.color[2], cb);
                        ex.intensity = std::min(max_merged, std::max(ex.intensity, intensity) + 0.03f);
                        ex.radius = std::max(ex.radius, radius);
                        merged = true;
                        break;
                    }
                }
                if (!merged) {
                    SemanticPointLight pl{};
                    pl.world_pos[0] = cx;
                    pl.world_pos[1] = cy;
                    pl.world_pos[2] = cz;
                    pl.radius = radius;
                    pl.color[0] = cr;
                    pl.color[1] = cg;
                    pl.color[2] = cb;
                    pl.intensity = intensity;
                    cur_vfx_lights_.push_back(pl);
                }
            }
        }
    }
    if (mat_cls == MaterialClass::Fire && setup_.is_additive_vfx && batch_world_cnt_ >= 6u &&
        is_shown_target(setup_.target) && enhanced_lighting_active()) {
        const float fx = 0.5f * (batch_world_min_[0] + batch_world_max_[0]);
        const float fby = batch_world_min_[1];
        const float fz = 0.5f * (batch_world_min_[2] + batch_world_max_[2]);
        const float frad = std::clamp(0.5f * std::max(batch_world_max_[0] - batch_world_min_[0],
                                                      batch_world_max_[2] - batch_world_min_[2]),
                                      3.0f, 110.0f);
        const float fhgt = std::clamp(batch_world_max_[1] - batch_world_min_[1], 6.0f, 200.0f);
        bool merged = false;
        for (std::uint32_t fi = 0u; fi < cur_light_in_.fire_volume_count; ++fi) {
            auto &ex = cur_light_in_.fire_volumes[fi];
            const float dx = ex.x - fx;
            const float dz = ex.z - fz;
            // Scale merge radius to the flame's own size so nearby tiny candles stay separate!
            const float merge_r = std::min(30.0f, std::max(frad, ex.radius) * 0.85f);
            const float merge_y = std::min(55.0f, std::max(fhgt, ex.height) * 0.90f);
            if (dx * dx + dz * dz < merge_r * merge_r && std::fabs(ex.base_y - fby) < merge_y) {
                ex.x = 0.5f * (ex.x + fx);
                ex.z = 0.5f * (ex.z + fz);
                ex.base_y = std::min(ex.base_y, fby);
                ex.radius = std::max(ex.radius, frad);
                ex.height = std::max(ex.height, fhgt);
                merged = true;
                break;
            }
        }
        if (!merged && cur_light_in_.fire_volume_count < vk::LightingFrameInput::kMaxFireVolumes) {
            cur_light_in_.fire_volumes[cur_light_in_.fire_volume_count++] = {fx, fby, fz, frad, fhgt};
        }
    }
    batch_world_sum_[0] = batch_world_sum_[1] = batch_world_sum_[2] = 0.0f;
    batch_world_min_[0] = batch_world_min_[1] = batch_world_min_[2] = 1e20f;
    batch_world_max_[0] = batch_world_max_[1] = batch_world_max_[2] = -1e20f;
    batch_col_sum_[0] = batch_col_sum_[1] = batch_col_sum_[2] = 0.0f;
    batch_world_cnt_ = 0u;
    if (setup_.is_skinned && batch_skin_cnt_ >= 6u && is_shown_target(setup_.target)) {
        const float acx = 0.5f * (batch_skin_min_[0] + batch_skin_max_[0]);
        const float afy = batch_skin_min_[1];
        const float acz = 0.5f * (batch_skin_min_[2] + batch_skin_max_[2]);
        const float arad = std::clamp(0.5f * std::max(batch_skin_max_[0] - batch_skin_min_[0],
                                                      batch_skin_max_[2] - batch_skin_min_[2]) + 35.0f,
                                      68.0f, 240.0f);
        bool merged = false;
        for (std::uint32_t ai = 0u; ai < cur_light_in_.fog_actor_count; ++ai) {
            auto &ex = cur_light_in_.fog_actors[ai];
            const float dx = ex.x - acx;
            const float dz = ex.z - acz;
            if (dx * dx + dz * dz < 115.0f * 115.0f) {
                ex.x = 0.5f * (ex.x + acx);
                ex.z = 0.5f * (ex.z + acz);
                ex.foot_y = std::min(ex.foot_y, afy);
                ex.radius = std::max(ex.radius, arad);
                merged = true;
                break;
            }
        }
        if (!merged && cur_light_in_.fog_actor_count < vk::FroxelFog::kMaxActors) {
            cur_light_in_.fog_actors[cur_light_in_.fog_actor_count++] = {acx, afy, acz, arad};
        }
    }
    batch_skin_min_[0] = batch_skin_min_[1] = batch_skin_min_[2] = 1e20f;
    batch_skin_max_[0] = batch_skin_max_[1] = batch_skin_max_[2] = -1e20f;
    batch_skin_cnt_ = 0u;
    clear_batch();
}

void VkBackend::make_static_draw_room(std::size_t verts) {
    if (static_draw_cache_verts_ + verts <= kMaxStaticCacheVerts) return;
    found_static_draw_ = nullptr;
    // Wiping everything would decode the whole view again in one display list, a hitch of half a scene.
    std::erase_if(static_draw_cache_, [&](auto &item) {
        item.second.next = nullptr;
        const bool old = item.second.last_scene + 30u < frame_number_;
        if (old) static_draw_cache_verts_ -= item.second.verts.size();
        return old;
    });
    if (static_draw_cache_verts_ + verts <= kMaxStaticCacheVerts * 3u / 4u) return;
    static_draw_cache_.clear(); // all of it in use: do not search it again for every draw
    static_draw_cache_verts_ = 0u;
}

// Ends the static RT chunk of the draw just emitted (called when the next draw starts and at the end of the frame,
// never on a batch flush, whose place depends on what reached the screen): the zone cache keys chunks by their
// vertices, so one draw's whole mesh, unclipped, must be the same chunk every frame it is drawn.
void VkBackend::close_rt_static_batch() {
    if (cur_static_cache_key_ != 0u) {
        const std::uint64_t key = cur_static_cache_key_;
        cur_static_cache_key_ = 0u;
        if (setup_skip_batch_verts_ && !setup_.is_skinned && !setup_.is_additive_vfx && cur_draw_eligible_ &&
            cur_snap_.raw_verts.size() > cur_static_raw_start_) {
            const std::size_t n = cur_snap_.raw_verts.size() - cur_static_raw_start_;
            if (n >= 3u && n == cur_static_verts_.size() && n <= kMaxStaticCacheVerts / 4u) {
                make_static_draw_room(n);
                StaticDrawEntry entry{};
                entry.last_scene = frame_number_;
                entry.verts = cur_static_verts_;
                if (cur_rt_static_albedo_.size() > cur_static_rt_albedo_start_) {
                    entry.rt_albedo.assign(
                        cur_rt_static_albedo_.begin() + static_cast<std::ptrdiff_t>(cur_static_rt_albedo_start_),
                        cur_rt_static_albedo_.end());
                    entry.rt_tex_mean = setup_.tex_mean;
                    entry.rt_material_id = setup_.material_id;
                }
                if (auto [it, inserted] = static_draw_cache_.emplace(key, std::move(entry)); inserted) {
                    static_draw_cache_verts_ += n;
                }
            }
        }
    }
    if (cur_rt_static_verts_.size() > cur_rt_static_batch_start_) {
        const std::uint32_t v_off = cur_rt_static_batch_start_;
        const std::uint32_t v_cnt = static_cast<std::uint32_t>(cur_rt_static_verts_.size()) - v_off;
        if (setup_is_rt_caster_ && !setup_rt_world_identity_ && v_cnt >= 3u && !native_presents_guest_scenes()) {
            float minx = cur_rt_static_verts_[v_off].x, maxx = minx;
            float miny = cur_rt_static_verts_[v_off].y, maxy = miny;
            float minz = cur_rt_static_verts_[v_off].z, maxz = minz;
            for (std::uint32_t i = v_off + 1u; i < v_off + v_cnt; ++i) {
                const auto &p = cur_rt_static_verts_[i];
                if (p.x < minx) minx = p.x; else if (p.x > maxx) maxx = p.x;
                if (p.y < miny) miny = p.y; else if (p.y > maxy) maxy = p.y;
                if (p.z < minz) minz = p.z; else if (p.z > maxz) maxz = p.z;
            }
            const float ext = std::max({maxx - minx, maxy - miny, maxz - minz});
            // A small non-identity rigid caster (weapon, shield, prop) also goes to the dynamic BLAS, so shadows
            // follow it. It stays a static chunk as well: the ground is drawn as small placed tiles too, and the
            // zone only takes a chunk that keeps still (a moving prop never does).
            if (ext < 220.0f && cur_rt_dyn_verts_.size() + v_cnt <= 150000u) {
                cur_rt_dyn_verts_.insert(cur_rt_dyn_verts_.end(), cur_rt_static_verts_.begin() + v_off,
                                         cur_rt_static_verts_.end());
            }
        }
        if (v_cnt >= 3u) cur_rt_static_batches_.push_back({v_off, v_cnt});
        cur_rt_static_batch_start_ = static_cast<std::uint32_t>(cur_rt_static_verts_.size());
    }
}

void VkBackend::draw_started(const gpu::DrawInfo &draw) {
    if (graphics_failed_) return;
    close_rt_static_batch();
    if (pace_trace_ && draw.actor_tag != 0u) ++pace_tagged_draws_;
    if (prof_.enabled) ++prof_.draws;
    ScopedTimer prof_scope(prof_.enabled, prof_.draw_start_ns);
    cur_layer_ = draw.layer;
    const auto sum = interpolation::summarize(draw);
    if (!draw.through && !draw.clear && sum.perspective &&
        std::fabs(draw.viewport[0]) >= 100.0f && std::fabs(draw.viewport[1]) >= 50.0f) {
        // The first 3D perspective draw of a frame is often the skybox (translation == 0,0,0).
        // Always upgrade cur_view_mat_ once the first real world-space draw (with non-zero camera translation) arrives!
        const float cur_vtx = has_cur_view_mat_
            ? (std::fabs(cur_view_mat_[12]) + std::fabs(cur_view_mat_[13]) + std::fabs(cur_view_mat_[14]))
            : 0.0f;
        const float new_vtx = std::fabs(sum.view[12]) + std::fabs(sum.view[13]) + std::fabs(sum.view[14]);
        const bool need_proj = (cur_light_in_.proj[0] == 0.0f);
        const bool upgrade_from_sky = has_cur_view_mat_ && (cur_vtx < 1.0f) && (new_vtx >= 1.0f);
        if (need_proj || upgrade_from_sky) {
            {
                std::lock_guard<std::mutex> lock(live_->semantic_mutex);
                cur_light_in_.fog_camera = live_->scene_camera;
            }
            std::copy_n(sum.projection.data(), 16, cur_light_in_.proj);
            cur_light_in_.vz_scale = std::fabs(draw.viewport[2]);
            cur_light_in_.vz_center = draw.viewport[5];
            cur_view_mat_ = sum.view;
            has_cur_view_mat_ = true;
            // Capture orthonormalized 3x3 world -> view rotation from the real camera draw so sun direction,
            // contact shadows, and sky/ground hemisphere bounce stay 100% world-locked as the camera rotates.
            const auto eye = interpolation::multiply(sum.view, sum.world);
            float c0[3]{eye[0], eye[1], eye[2]};
            float c1[3]{eye[4], eye[5], eye[6]};
            float c2[3]{eye[8], eye[9], eye[10]};
            auto norm3 = [](float v[3]) {
                const float l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                if (l > 1e-4f) { v[0] /= l; v[1] /= l; v[2] /= l; return true; }
                return false;
            };
            if (norm3(c0) && norm3(c1) && norm3(c2)) {
                cur_light_in_.view_rot[0] = c0[0]; cur_light_in_.view_rot[1] = c1[0]; cur_light_in_.view_rot[2] = c2[0];
                cur_light_in_.view_rot[3] = c0[1]; cur_light_in_.view_rot[4] = c1[1]; cur_light_in_.view_rot[5] = c2[1];
                cur_light_in_.view_rot[6] = c0[2]; cur_light_in_.view_rot[7] = c1[2]; cur_light_in_.view_rot[8] = c2[2];
                cur_light_in_.has_view_rot = true;
            }
        }
    }
    const bool next_eligible = !draw.through && !draw.clear && sum.perspective;
    // Only flush batch_ on eligibility transitions (keeps full draw-call batching across identical-state draws!),
    // and discard any orphaned raw_verts from fully frustum-clipped draws when batch_ is empty.
    if (next_eligible != cur_draw_eligible_) {
        draw_batch();
        cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
    } else if (batch_empty()) {
        cur_raw_batch_start_ = static_cast<std::uint32_t>(cur_snap_.raw_verts.size());
    }
    cur_draw_index_ = static_cast<std::uint32_t>(cur_snap_.summaries.size());
    cur_snap_.summaries.push_back(sum);
    cur_snap_.viewports.push_back(draw.viewport);
    cur_snap_.draw_raw_start.push_back(static_cast<std::uint32_t>(cur_snap_.raw_verts.size()));
    cur_snap_.draw_raw_count.push_back(0u);
    cur_snap_.draw_rt_flags.push_back(0u);
    if (draw.bone_count > 0u) {
        cur_snap_.draw_palette.push_back(static_cast<std::uint32_t>(cur_snap_.bone_palettes.size()));
        auto &bp = cur_snap_.bone_palettes.emplace_back();
        bp.count = std::min<std::uint8_t>(draw.bone_count, 8u);
        for (std::uint8_t bi = 0; bi < bp.count; ++bi) bp.matrices[bi] = draw.bones[bi];
    } else {
        cur_snap_.draw_palette.push_back(InterpSnapshot::kNoPalette);
    }
    cur_snap_.draw_skin_start.push_back(static_cast<std::uint32_t>(cur_snap_.skin_verts.size()));
    cur_draw_eligible_ = next_eligible;
    // A skybox's view has no translation: it follows the camera instead of standing in the world.
    cur_draw_in_world_ = sum.view[12] * sum.view[12] + sum.view[13] * sum.view[13] + sum.view[14] * sum.view[14] > 1.0f;
    for (std::size_t i = 0; i < sum.world.size(); ++i)
        cur_draw_in_world_ &= std::fabs(sum.world[i] - (i % 5u == 0u ? 1.0f : 0.0f)) < 1e-3f;
    cur_static_cache_key_ = 0u;
    cur_static_verts_.clear();
    if (const auto key = draw.static_cache_key; key != 0u) {
        ++static_cache_misses_;
        if (std::exchange(static_draw_missed_[key & (static_draw_missed_.size() - 1u)], key) == key)
            cur_static_cache_key_ = key;
    }
    cur_static_raw_start_ = cur_snap_.raw_verts.size();
    cur_static_rt_albedo_start_ = cur_rt_static_albedo_.size();
}

// Scenes repeat their draws in nearly the same order. Searching the map for each of some 6000 took a fifth of the
// display list's time, nearly all of it waiting for memory.
bool VkBackend::find_static_draw(std::uint64_t key) noexcept {
    StaticDraw *draw = found_static_draw_ ? found_static_draw_->second.next : nullptr;
    if (!draw || draw->first != key) {
        const auto it = static_draw_cache_.find(key);
        if (it == static_draw_cache_.end()) return false;
        draw = &*it;
        if (found_static_draw_) found_static_draw_->second.next = draw;
    }
    found_static_draw_ = draw;
    return true;
}

bool VkBackend::replay_static_draw(const gpu::Ge &ge, const gpu::DrawInfo &draw, std::uint64_t key) {
    if (graphics_failed_ || draw.through || draw.clear || !native_presents_guest_scenes() ||
        !is_shown_target(draw.target) || (draw.texture_address != 0u && draw.texture_address == draw.target)) {
        return false;
    }
    if (draw.projection[11] == 0.0f && draw.projection[15] == 1.0f) return false; // orthographic
    // Stores the draw before it, which can make room and drop the one just found.
    close_rt_static_batch();
    if (!found_static_draw_ || found_static_draw_->first != key || found_static_draw_->second.verts.empty()) return false;
    found_static_draw_->second.last_scene = frame_number_;
    const StaticDrawEntry &entry = found_static_draw_->second;

    draw_started(draw);
    apply_state(ge);
    if (!cur_draw_eligible_ || !setup_skip_batch_verts_ || cur_snap_.summaries.empty()) return true;

    const std::size_t n = entry.verts.size();
    const std::size_t raw_base = cur_snap_.raw_verts.size();
    cur_snap_.raw_verts.resize(raw_base + n);
    vk::RawGpuVertex *const dst = cur_snap_.raw_verts.data() + raw_base;
    const std::uint32_t draw_idx = cur_draw_index_;
    const bool fog_on = (ge.reg(kFogEnable) & 1u) != 0u;
    const float fog1 = fog_on ? gpu::float24(ge.reg(0xCDu)) : 0.0f;
    const float fog2 = fog_on ? gpu::float24(ge.reg(0xCEu)) : 0.0f;
    const auto &vm = ge.view_matrix().m;
    auto &sum = cur_snap_.summaries.back();
    for (std::size_t i = 0u; i < n; ++i) {
        // The same operations as Ge::transform, so a cached draw is the same to the bit.
        vk::RawGpuVertex v = entry.verts[i];
        gpu::mul43(ge.world_matrix(), entry.verts[i].world_pos, v.world_pos);
        float normal[3];
        gpu::mul43(ge.world_matrix(), entry.verts[i].world_normal, normal, 0.0f);
        const float length = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1] + normal[2] * normal[2]);
        for (std::size_t axis = 0u; axis < 3u; ++axis) {
            v.world_normal[axis] = length > 1e-6f ? normal[axis] * (1.0f / length) : 0.0f;
            sum.world_sum[axis] += v.world_pos[axis];
        }
        v.draw_idx = draw_idx;
        v.fog = 1.0f;
        if (fog_on) {
            const float vz = vm[2] * v.world_pos[0] + vm[5] * v.world_pos[1] + vm[8] * v.world_pos[2] + vm[11];
            v.fog = std::clamp((vz + fog1) * fog2, 0.0f, 1.0f);
        }
        if (setup_track_aabb_) expand_batch_aabb(v.world_pos);
        dst[i] = v;
    }
    sum.world_points += static_cast<std::uint32_t>(n);
    cur_snap_.draw_raw_count.back() += static_cast<std::uint32_t>(n);
    batch_skipped_verts_ += static_cast<std::uint32_t>(n);

    if (setup_is_rt_caster_ && !cur_snap_.draw_rt_flags.empty()) {
        cur_snap_.draw_rt_flags.back() |=
            static_cast<std::uint8_t>(1u | ((setup_.is_skinned || !setup_rt_world_identity_) ? 2u : 0u));
    }
    if (setup_is_rt_static_ && cur_rt_static_verts_.size() < 150000u) {
        const std::size_t max_add = std::min<std::size_t>(n, (150000u - cur_rt_static_verts_.size() + 2u) / 3u * 3u);
        const std::size_t tri_add = max_add / 3u;
        if (tri_add > 0u) {
            const std::size_t v_add = tri_add * 3u;
            const std::size_t rt_base = cur_rt_static_verts_.size();
            cur_rt_static_verts_.resize(rt_base + v_add);
            for (std::size_t i = 0u; i < v_add; ++i) {
                cur_rt_static_verts_[rt_base + i] = {dst[i].world_pos[0], dst[i].world_pos[1], dst[i].world_pos[2]};
            }
            if (entry.rt_albedo.size() >= tri_add && entry.rt_tex_mean == setup_.tex_mean &&
                entry.rt_material_id == setup_.material_id) {
                cur_rt_static_albedo_.insert(cur_rt_static_albedo_.end(), entry.rt_albedo.begin(),
                                             entry.rt_albedo.begin() + static_cast<std::ptrdiff_t>(tri_add));
            } else {
                const std::size_t abase = cur_rt_static_albedo_.size();
                cur_rt_static_albedo_.resize(abase + tri_add);
                for (std::size_t t = 0u; t < tri_add; ++t) {
                    const auto unpack_v = [](std::uint32_t rgba) {
                        gpu::Vertex v{};
                        v.r = static_cast<float>(rgba & 0xFFu);
                        v.g = static_cast<float>((rgba >> 8u) & 0xFFu);
                        v.b = static_cast<float>((rgba >> 16u) & 0xFFu);
                        return v;
                    };
                    cur_rt_static_albedo_[abase + t] = rt_hit_albedo(unpack_v(entry.verts[t * 3u].color_rgba),
                                                                     unpack_v(entry.verts[t * 3u + 1u].color_rgba),
                                                                     unpack_v(entry.verts[t * 3u + 2u].color_rgba));
                }
            }
        }
    }
    if (setup_is_shadow_caster_ && cur_shadow_verts_.size() < 180000u) {
        const std::size_t shadow_begin = cur_shadow_verts_.size();
        const std::size_t max_add = std::min<std::size_t>(n, 180000u - shadow_begin);
        if (max_add > 0u) {
            cur_shadow_verts_.resize(shadow_begin + max_add);
            for (std::size_t i = 0u; i < max_add; ++i) {
                const auto &rv = dst[i];
                cur_shadow_verts_[shadow_begin + i] = {rv.world_pos[0], rv.world_pos[1], rv.world_pos[2], rv.uv[0],
                                                       rv.uv[1]};
            }
            const std::size_t shadow_end = cur_shadow_verts_.size();
            if (cur_draw_index_ < cur_snap_.summaries.size()) {
                const std::uint32_t raw_start = (max_add == n) ? static_cast<std::uint32_t>(raw_base) : UINT32_MAX;
                cur_shadow_sources_.push_back({static_cast<std::uint32_t>(shadow_begin),
                                               static_cast<std::uint32_t>(shadow_end), draw_idx, raw_start});
            }
        }
    }
    ++static_cache_hits_;
    return true;
}

bool VkBackend::triangle_unclipped(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) {
    if (!cur_draw_eligible_ || cur_snap_.summaries.empty()) return false;
    apply_state(ge);
    if (setup_is_rt_caster_ && !cur_snap_.draw_rt_flags.empty()) {
        cur_snap_.draw_rt_flags.back() |=
            static_cast<std::uint8_t>(1u | ((setup_.is_skinned || !setup_rt_world_identity_) ? 2u : 0u));
    }
    // The static (GI) BVH takes the whole triangle before clipping and guard-band culling, which vary per frame.
    if (setup_is_rt_static_ && a.has_world && b.has_world && c.has_world && cur_rt_static_verts_.size() < 150000u) {
        cur_rt_static_verts_.push_back({a.world[0], a.world[1], a.world[2]});
        cur_rt_static_verts_.push_back({b.world[0], b.world[1], b.world[2]});
        cur_rt_static_verts_.push_back({c.world[0], c.world[1], c.world[2]});
        cur_rt_static_albedo_.push_back(rt_hit_albedo(a, b, c));
    }
    auto &sum = cur_snap_.summaries.back();
    auto push_raw = [&](const gpu::Vertex &v) {
        if (v.has_world) {
            sum.world_sum[0] += v.world[0];
            sum.world_sum[1] += v.world[1];
            sum.world_sum[2] += v.world[2];
            ++sum.world_points;
            if (setup_track_aabb_) expand_batch_aabb(v.world);
        }
        vk::RawGpuVertex rv{};
        rv.world_pos[0] = v.world[0];
        rv.world_pos[1] = v.world[1];
        rv.world_pos[2] = v.world[2];
        rv.draw_idx = cur_draw_index_;
        rv.uv[0] = v.u;
        rv.uv[1] = v.v;
        const std::uint32_t r = static_cast<std::uint32_t>(std::clamp(v.r, 0.0f, 255.0f));
        const std::uint32_t g = static_cast<std::uint32_t>(std::clamp(v.g, 0.0f, 255.0f));
        const std::uint32_t bl = static_cast<std::uint32_t>(std::clamp(v.b, 0.0f, 255.0f));
        const std::uint32_t al = static_cast<std::uint32_t>(std::clamp(v.a, 0.0f, 255.0f));
        rv.color_rgba = r | (g << 8u) | (bl << 16u) | (al << 24u);
        const std::uint32_t sr = static_cast<std::uint32_t>(std::clamp(v.sr, 0.0f, 255.0f));
        const std::uint32_t sg = static_cast<std::uint32_t>(std::clamp(v.sg, 0.0f, 255.0f));
        const std::uint32_t sb = static_cast<std::uint32_t>(std::clamp(v.sb, 0.0f, 255.0f));
        rv.spec_rgba = sr | (sg << 8u) | (sb << 16u) | (255u << 24u);
        rv.fog = v.fog;
        if (v.has_normal) {
            rv.world_normal[0] = v.normal[0];
            rv.world_normal[1] = v.normal[1];
            rv.world_normal[2] = v.normal[2];
        }
        cur_snap_.raw_verts.push_back(rv);
        if (cur_static_cache_key_ != 0u) {
            std::copy(v.bind_pos, v.bind_pos + 3, rv.world_pos);
            std::copy(v.bind_normal, v.bind_normal + 3, rv.world_normal);
            cur_static_verts_.push_back(rv);
        }
        if (v.weight_count > 0u) {
            vk::SkinGpuVertex sv{};
            sv.bind_pos[0] = v.bind_pos[0];
            sv.bind_pos[1] = v.bind_pos[1];
            sv.bind_pos[2] = v.bind_pos[2];
            if (v.has_normal) {
                const float l1 = std::fabs(v.bind_normal[0]) + std::fabs(v.bind_normal[1]) + std::fabs(v.bind_normal[2]);
                if (l1 >= 1e-5f) {
                    float ox = v.bind_normal[0] / l1;
                    float oy = v.bind_normal[1] / l1;
                    if (v.bind_normal[2] < 0.0f) {
                        const float tx = (1.0f - std::fabs(oy)) * (ox >= 0.0f ? 1.0f : -1.0f);
                        const float ty = (1.0f - std::fabs(ox)) * (oy >= 0.0f ? 1.0f : -1.0f);
                        ox = tx;
                        oy = ty;
                    }
                    const auto snorm16 = [](float x) noexcept -> std::uint16_t {
                        return static_cast<std::uint16_t>(
                            static_cast<std::int16_t>(std::lround(std::clamp(x, -1.0f, 1.0f) * 32767.0f)));
                    };
                    const std::uint32_t packed = static_cast<std::uint32_t>(snorm16(ox)) |
                                                 (static_cast<std::uint32_t>(snorm16(oy)) << 16u);
                    sv.bind_normal_oct = packed == 0u ? 1u : packed;
                }
            }
            const unsigned wc = std::min<unsigned>(v.weight_count, 8u);
            for (unsigned wi = 0; wi < wc; ++wi) {
                sv.weights[wi] = static_cast<std::uint16_t>(
                    std::clamp(std::lround(v.weights[wi] * 32768.0f), 0l, 65535l));
            }
            cur_snap_.skin_verts.push_back(sv);
        }
    };
    push_raw(a);
    push_raw(b);
    push_raw(c);
    cur_snap_.draw_raw_count.back() += 3u;

    // Fast native-only 3D path: consume the unclipped world-space triangle directly so Ge skips
    // redundant view/proj/clip/to_screen/triangle() on all ~72K native 3D vertices per tick!
    if (!setup_skip_batch_verts_) return false;
    batch_skipped_verts_ += 3u;
    const auto shadow_begin = cur_shadow_verts_.size();
    const auto accum_meta = [&](const gpu::Vertex &v) {
        if (setup_.is_additive_vfx && v.has_world) {
            batch_world_sum_[0] += v.world[0];
            batch_world_sum_[1] += v.world[1];
            batch_world_sum_[2] += v.world[2];
            float wx = v.world[0], wy = v.world[1], wz = v.world[2];
            if (cur_light_in_.fog_camera.valid) {
                const auto &vm = ge.view_matrix().m;
                const float ex = vm[0] * wx + vm[3] * wy + vm[6] * wz + vm[9];
                const float ey = vm[1] * wx + vm[4] * wy + vm[7] * wz + vm[10];
                const float ez = vm[2] * wx + vm[5] * wy + vm[8] * wz + vm[11];
                const auto &m = cur_light_in_.fog_camera.world_to_eye;
                const float dx = ex - m[12], dy = ey - m[13], dz = ez - m[14];
                wx = m[0] * dx + m[1] * dy + m[2] * dz;
                wy = m[4] * dx + m[5] * dy + m[6] * dz;
                wz = m[8] * dx + m[9] * dy + m[10] * dz;
            }
            batch_world_min_[0] = std::min(batch_world_min_[0], wx);
            batch_world_min_[1] = std::min(batch_world_min_[1], wy);
            batch_world_min_[2] = std::min(batch_world_min_[2], wz);
            batch_world_max_[0] = std::max(batch_world_max_[0], wx);
            batch_world_max_[1] = std::max(batch_world_max_[1], wy);
            batch_world_max_[2] = std::max(batch_world_max_[2], wz);
            batch_col_sum_[0] += std::clamp(v.r, 0.0f, 255.0f);
            batch_col_sum_[1] += std::clamp(v.g, 0.0f, 255.0f);
            batch_col_sum_[2] += std::clamp(v.b, 0.0f, 255.0f);
            ++batch_world_cnt_;
        }
        if (setup_.is_skinned && v.has_world) {
            if (v.world[0] < batch_skin_min_[0]) batch_skin_min_[0] = v.world[0];
            if (v.world[1] < batch_skin_min_[1]) batch_skin_min_[1] = v.world[1];
            if (v.world[2] < batch_skin_min_[2]) batch_skin_min_[2] = v.world[2];
            if (v.world[0] > batch_skin_max_[0]) batch_skin_max_[0] = v.world[0];
            if (v.world[1] > batch_skin_max_[1]) batch_skin_max_[1] = v.world[1];
            if (v.world[2] > batch_skin_max_[2]) batch_skin_max_[2] = v.world[2];
            ++batch_skin_cnt_;
        }
        if (setup_is_shadow_caster_ && v.has_world && cur_shadow_verts_.size() < 180000u) {
            cur_shadow_verts_.push_back({v.world[0], v.world[1], v.world[2], v.u, v.v});
        }
    };
    accum_meta(a);
    accum_meta(b);
    accum_meta(c);
    const auto shadow_end = cur_shadow_verts_.size();
    if (shadow_end > shadow_begin && cur_draw_index_ < cur_snap_.summaries.size()) {
        const std::uint32_t raw_start = (shadow_end - shadow_begin == 3u)
                                            ? static_cast<std::uint32_t>(cur_snap_.raw_verts.size() - 3u)
                                            : UINT32_MAX;
        const auto draw = static_cast<std::uint32_t>(cur_draw_index_);
        if (!cur_shadow_sources_.empty()) {
            auto &last = cur_shadow_sources_.back();
            const bool adjacent_raw = last.raw_start == UINT32_MAX
                                          ? raw_start == UINT32_MAX
                                          : last.raw_start + (last.end - last.begin) == raw_start;
            if (last.draw == draw && last.end == shadow_begin && adjacent_raw) {
                last.end = static_cast<std::uint32_t>(shadow_end);
                return true;
            }
        }
        cur_shadow_sources_.push_back({static_cast<std::uint32_t>(shadow_begin),
                                       static_cast<std::uint32_t>(shadow_end), draw, raw_start});
    }
    return true;
}

// The colour a ray sees where it hits this triangle (RGBA8, sRGB): the texture's average colour times the hue of the
// vertex colours. Their brightness is the PSP's baked lighting, so it is divided out, as RTX Remix does.
std::uint32_t VkBackend::rt_hit_albedo(const gpu::Vertex &a, const gpu::Vertex &b,
                                       const gpu::Vertex &c) const noexcept {
    constexpr float kHueStrength = 0.6f; // RTX Remix's vertexColorStrength
    constexpr float kUntextured = 0.5f;
    const float vc[3]{a.r + b.r + c.r, a.g + b.g + c.g, a.b + b.b + c.b};
    const float vmax = std::max({vc[0], vc[1], vc[2]});
    std::uint32_t packed = 0xFF000000u;
    for (int i = 0; i < 3; ++i) {
        const float hue = vmax > 3.0f ? std::clamp(vc[i] / vmax, 0.0f, 1.0f) : 1.0f;
        const float base = (setup_.tex_mean >> 24u) != 0u
                               ? static_cast<float>((setup_.tex_mean >> (8 * i)) & 0xFFu) / 255.0f
                               : kUntextured;
        const float v = std::clamp(base * (1.0f - kHueStrength + kHueStrength * hue), 0.0f, 1.0f);
        packed |= static_cast<std::uint32_t>(std::lround(v * 255.0f)) << (8 * i);
    }
    // Alpha marks a surface that glows (probe GI rays pick up its light): lava.
    if (static_cast<MaterialClass>(setup_.material_id) == MaterialClass::Lava) {
        packed = (packed & 0x00FFFFFFu) | 0x40000000u;
    }
    return packed;
}

void VkBackend::triangle(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b, const gpu::Vertex &c) {
    apply_state(ge);
    if (stall_trace_until_.time_since_epoch().count() != 0 && batch_empty()) {
        stall_batch_list_ = ge.list_segment_address();
        stall_batch_command_ = ge.command_address();
    }
    // When native rendering replaces guest 3D draws and raw_verts already captured this batch, skip packing
    // unused GpuVertex + oct-normal data on the GE thread while holding render_access_mutex_.
    const bool skip_batch_verts =
        setup_skip_batch_verts_ && cur_draw_eligible_ && cur_snap_.raw_verts.size() > cur_raw_batch_start_;
    const bool collect_rt_dyn =
        setup_is_rt_caster_ && setup_.is_skinned && !native_presents_guest_scenes();
    const auto shadow_begin = cur_shadow_verts_.size();
    auto push_v = [&](const gpu::Vertex &v) {
        if (!skip_batch_verts) {
            GpuVertex g{};
            g.x = v.x;
            g.y = v.y;
            g.z = v.z;
            g.inv_w = setup_.through ? 1.0f : v.w;
            g.u = setup_.through ? v.u / setup_.tex_width : v.u;
            g.v = setup_.through ? v.v / setup_.tex_height : v.v;
            g.color[0] = static_cast<std::uint8_t>(std::clamp(v.r, 0.0f, 255.0f));
            g.color[1] = static_cast<std::uint8_t>(std::clamp(v.g, 0.0f, 255.0f));
            g.color[2] = static_cast<std::uint8_t>(std::clamp(v.b, 0.0f, 255.0f));
            g.color[3] = static_cast<std::uint8_t>(std::clamp(v.a, 0.0f, 255.0f));
            g.spec[0] = static_cast<std::uint8_t>(std::clamp(v.sr, 0.0f, 255.0f));
            g.spec[1] = static_cast<std::uint8_t>(std::clamp(v.sg, 0.0f, 255.0f));
            g.spec[2] = static_cast<std::uint8_t>(std::clamp(v.sb, 0.0f, 255.0f));
            g.spec[3] = 255u;
            g.fog = v.fog;
            g.normal_oct = 0u;
            if (!setup_.through && v.has_normal) {
                const auto &vm = ge.view_matrix().m;
                const float vnx = vm[0] * v.normal[0] + vm[3] * v.normal[1] + vm[6] * v.normal[2];
                const float vny = vm[1] * v.normal[0] + vm[4] * v.normal[1] + vm[7] * v.normal[2];
                const float vnz = vm[2] * v.normal[0] + vm[5] * v.normal[1] + vm[8] * v.normal[2];
                g.normal_oct = pack_oct_normal(vnx, vny, vnz);
            }
            batch_.push_back(g);
        } else {
            ++batch_skipped_verts_;
        }
        if (setup_.is_additive_vfx && v.has_world) {
            batch_world_sum_[0] += v.world[0];
            batch_world_sum_[1] += v.world[1];
            batch_world_sum_[2] += v.world[2];
            // Convert GE world -> PSP eye -> true scene world space (matches fog_view / inv_view).
            // Use cur_light_in_.fog_camera (safely snapshotted under semantic_mutex in draw_started()).
            float wx = v.world[0], wy = v.world[1], wz = v.world[2];
            if (cur_light_in_.fog_camera.valid) {
                const auto &vm = ge.view_matrix().m;
                const float ex = vm[0] * wx + vm[3] * wy + vm[6] * wz + vm[9];
                const float ey = vm[1] * wx + vm[4] * wy + vm[7] * wz + vm[10];
                const float ez = vm[2] * wx + vm[5] * wy + vm[8] * wz + vm[11];
                const auto &m = cur_light_in_.fog_camera.world_to_eye;
                const float dx = ex - m[12];
                const float dy = ey - m[13];
                const float dz = ez - m[14];
                wx = m[0] * dx + m[1] * dy + m[2] * dz;
                wy = m[4] * dx + m[5] * dy + m[6] * dz;
                wz = m[8] * dx + m[9] * dy + m[10] * dz;
            }
            batch_world_min_[0] = std::min(batch_world_min_[0], wx);
            batch_world_min_[1] = std::min(batch_world_min_[1], wy);
            batch_world_min_[2] = std::min(batch_world_min_[2], wz);
            batch_world_max_[0] = std::max(batch_world_max_[0], wx);
            batch_world_max_[1] = std::max(batch_world_max_[1], wy);
            batch_world_max_[2] = std::max(batch_world_max_[2], wz);
            batch_col_sum_[0] += std::clamp(v.r, 0.0f, 255.0f);
            batch_col_sum_[1] += std::clamp(v.g, 0.0f, 255.0f);
            batch_col_sum_[2] += std::clamp(v.b, 0.0f, 255.0f);
            ++batch_world_cnt_;
        }
        if (setup_.is_skinned && v.has_world) {
            if (v.world[0] < batch_skin_min_[0]) batch_skin_min_[0] = v.world[0];
            if (v.world[1] < batch_skin_min_[1]) batch_skin_min_[1] = v.world[1];
            if (v.world[2] < batch_skin_min_[2]) batch_skin_min_[2] = v.world[2];
            if (v.world[0] > batch_skin_max_[0]) batch_skin_max_[0] = v.world[0];
            if (v.world[1] > batch_skin_max_[1]) batch_skin_max_[1] = v.world[1];
            if (v.world[2] > batch_skin_max_[2]) batch_skin_max_[2] = v.world[2];
            ++batch_skin_cnt_;
        }
        if (setup_is_shadow_caster_ && v.has_world && cur_shadow_verts_.size() < 180000u) {
            cur_shadow_verts_.push_back({v.world[0], v.world[1], v.world[2], v.u, v.v});
        }
        if (collect_rt_dyn && v.has_world && cur_rt_dyn_verts_.size() < 150000u) {
            cur_rt_dyn_verts_.push_back({v.world[0], v.world[1], v.world[2]});
        }
    };
    push_v(a);
    push_v(b);
    push_v(c);
    const auto shadow_end = cur_shadow_verts_.size();
    if (shadow_end == shadow_begin || cur_draw_index_ >= cur_snap_.summaries.size()) return;
    std::uint32_t raw_start = UINT32_MAX;
    if (shadow_end - shadow_begin == 3u && cur_snap_.draw_raw_count[cur_draw_index_] >= 3u) {
        // The GE can clip a triangle before casting it. Only an exact match with the raw triangle captured just
        // before it lets the shadow follow that triangle's vertices.
        const auto start = cur_snap_.raw_verts.size() - 3u;
        bool matches = true;
        for (std::size_t i = 0; i < 3u; ++i) {
            const auto &shadow = cur_shadow_verts_[shadow_begin + i];
            const auto &raw = cur_snap_.raw_verts[start + i];
            matches &= raw.draw_idx == cur_draw_index_ && shadow.x == raw.world_pos[0] &&
                       shadow.y == raw.world_pos[1] && shadow.z == raw.world_pos[2];
        }
        if (matches) raw_start = static_cast<std::uint32_t>(start);
    }
    const auto draw = static_cast<std::uint32_t>(cur_draw_index_);
    if (!cur_shadow_sources_.empty()) {
        auto &last = cur_shadow_sources_.back();
        const bool adjacent_raw = last.raw_start == UINT32_MAX ? raw_start == UINT32_MAX
                                    : last.raw_start + (last.end - last.begin) == raw_start;
        if (last.draw == draw && last.end == shadow_begin && adjacent_raw) {
            last.end = static_cast<std::uint32_t>(shadow_end);
            return;
        }
    }
    cur_shadow_sources_.push_back({static_cast<std::uint32_t>(shadow_begin), static_cast<std::uint32_t>(shadow_end),
                                   draw, raw_start});
}

void VkBackend::sprite(const gpu::Ge &ge, const gpu::Vertex &a, const gpu::Vertex &b) {
    gpu::Vertex v0 = a, v1 = b, v2 = b, v3 = b;
    v0.z = b.z; v0.w = b.w; v0.r = b.r; v0.g = b.g; v0.b = b.b; v0.a = b.a;
    v0.sr = b.sr; v0.sg = b.sg; v0.sb = b.sb; v0.fog = b.fog;
    v1.x = b.x; v1.y = a.y; v1.u = b.u; v1.v = a.v;
    v2.x = a.x; v2.y = b.y; v2.u = a.u; v2.v = b.v;
    triangle(ge, v0, v1, v3);
    triangle(ge, v0, v3, v2);
}

void VkBackend::block_transfer(std::uint32_t src, std::uint32_t /*src_stride*/, std::uint32_t sx, std::uint32_t sy,
                               std::uint32_t dst, std::uint32_t dst_stride, std::uint32_t dx, std::uint32_t dy,
                               std::uint32_t width, std::uint32_t height, std::uint32_t bytes_per_pixel) {
    if (graphics_failed_) return;
    draw_batch();
    frame_tex_cache_.clear();
    have_state_ = false;
    last_state_gen_ = 0;
    cur_snap_.unblendable = true;
    const std::uint32_t src_vram = src & 0x1FFFFFFFu;
    const std::uint32_t dst_vram = dst & 0x1FFFFFFFu;
    const bool src_in_vram = src_vram >= 0x04000000u && src_vram < 0x04800000u;
    const bool dst_in_vram = dst_vram >= 0x04000000u && dst_vram < 0x04800000u;
    if (!src_in_vram) return;

    const std::uint32_t src_off = src_vram & 0x001FFFFFu;
    auto sit = targets_.find(src_off);
    if (sit == targets_.end()) {
        // Also check if `src_off` lies inside an existing render target (sub-rect transfer).
        for (auto it = targets_.begin(); it != targets_.end(); ++it) {
            const std::uint32_t span = it->second.stride * it->second.height * it->second.bytes_per_pixel();
            if (src_off >= it->first && src_off < it->first + span) {
                sit = it;
                break;
            }
        }
    }
    if (sit == targets_.end()) return;
    trace_stalled_target_use(dst_in_vram ? "vram-copy" : "guest-readback", sit->first, dst_vram);

    if (!dst_in_vram) {
        // VRAM -> RAM readback (used by quest-end killcam capture when the game copies out of VRAM).
        // Games often transfer a 16-bit framebuffer using 32-bit GE block_transfer (bpp=4, half width/stride),
        // so normalize coordinates into the render target's native pixel units.
        const std::uint32_t rt_bpp = sit->second.bytes_per_pixel();
        if (rt_bpp == bytes_per_pixel) {
            copy_target_to_ram(sit->second, src, sx, sy, dst, dst_stride, dx, dy, width, height);
        } else if (rt_bpp != 0u) {
            const std::uint32_t px_sx = (sx * bytes_per_pixel) / rt_bpp;
            const std::uint32_t px_w = (width * bytes_per_pixel) / rt_bpp;
            const std::uint32_t px_dx = (dx * bytes_per_pixel) / rt_bpp;
            const std::uint32_t px_dst_stride = (dst_stride * bytes_per_pixel) / rt_bpp;
            copy_target_to_ram(sit->second, src, px_sx, sy, dst, px_dst_stride, px_dx, dy, px_w, height);
        }
        return;
    }

    const std::uint32_t dst_off = dst_vram & 0x001FFFFFu;
    // References into std::unordered_map survive rehashing from ensure_target(), iterators do not.
    RenderTarget &src_rt = sit->second;
    const std::uint32_t fmt = bytes_per_pixel == 4u ? 3u : src_rt.format;
    RenderTarget &dst_rt = ensure_target(dst_off, dst_stride > 0 ? dst_stride : src_rt.stride, fmt, dy + height);
    if (src_rt.color.empty() || dst_rt.color.empty() || !ensure_recording()) return;

    end_render_pass();
    VkImageLayout src_layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    VkImageLayout dst_layout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
    if (&src_rt == &dst_rt) {
        if (src_rt.color.layout == VK_IMAGE_LAYOUT_GENERAL) {
            const VkImageMemoryBarrier2 bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                            VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                            VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, src_rt.color.image,
                                            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &bar};
            vkCmdPipelineBarrier2(recording_cmd(), &dep);
        } else {
            transition_resource(src_rt.color, VK_IMAGE_LAYOUT_GENERAL, VK_PIPELINE_STAGE_2_TRANSFER_BIT,
                                VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }
        src_layout = dst_layout = VK_IMAGE_LAYOUT_GENERAL;
    } else {
        transition_resource(src_rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        if (dst_rt.color.layout == VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL) {
            const VkImageMemoryBarrier2 bar{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                                            VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                            VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, dst_rt.color.image,
                                            {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, 1, &bar};
            vkCmdPipelineBarrier2(recording_cmd(), &dep);
        } else {
            transition_resource(dst_rt.color, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        }
    }

    VkImageBlit region{};
    region.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.srcOffsets[0] = {static_cast<std::int32_t>(sx) * scale_, static_cast<std::int32_t>(sy) * scale_, 0};
    region.srcOffsets[1] = {static_cast<std::int32_t>(sx + width) * scale_, static_cast<std::int32_t>(sy + height) * scale_, 1};
    region.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.dstOffsets[0] = {static_cast<std::int32_t>(dx) * scale_, static_cast<std::int32_t>(dy) * scale_, 0};
    region.dstOffsets[1] = {static_cast<std::int32_t>(dx + width) * scale_, static_cast<std::int32_t>(dy + height) * scale_, 1};
    vkCmdBlitImage(recording_cmd(), src_rt.color.image, src_layout,
                   dst_rt.color.image, dst_layout, 1, &region, VK_FILTER_NEAREST);
    dst_rt.last_draw = frame_number_;
    dst_rt.content_scene = frame_number_ + 1u;
}

void VkBackend::trace_stalled_target_use(const char *kind, std::uint32_t source, std::uint32_t destination) {
    if (source != stall_trace_target_ || stall_trace_uses_ >= 24 ||
        std::chrono::steady_clock::now() >= stall_trace_until_) return;
    ++stall_trace_uses_;
    std::fprintf(stderr, "[vk][stall-target-use] frame=%llu kind=%s source=%06x destination=%08x\n",
                 static_cast<unsigned long long>(frame_number_), kind, source, destination);
}

void VkBackend::capture_clean_3d_snapshot(RenderTarget &rt) {
    if (rt.width < 480u || rt.height < 272u) return;
    capture_killcam_image(rt.color, 480u * scale_, 272u * scale_, rt.address);
}

bool VkBackend::capture_killcam_image(vk::Image &source, std::uint32_t sw, std::uint32_t sh, std::uint32_t target) {
    if (!killcam_wanted()) return false;
    killcam_clean_valid_ = false;
    killcam_clean_native_ = false;
    captured_clean_3d_ = false;
    if (!source.image || !sw || !sh || sw > source.width || sh > source.height) return false;
    const std::uint32_t cw = 480u * killcam_scale();
    const std::uint32_t ch = 272u * killcam_scale();

    if (!ensure_recording()) return false;
    end_render_pass();

    if (killcam_clean_.image == VK_NULL_HANDLE || killcam_clean_.width != cw || killcam_clean_.height != ch) {
        retire_image(killcam_clean_);
        killcam_clean_target_ = UINT32_MAX;
        killcam_clean_.create(ctx_, &descriptors_, "killcam", cw, ch, VK_FORMAT_R8G8B8A8_UNORM,
                              VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                              VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (killcam_clean_.image == VK_NULL_HANDLE) return false;

    transition_resource(source, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(killcam_clean_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(sw), static_cast<std::int32_t>(sh), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(cw), static_cast<std::int32_t>(ch), 1};
    vkCmdBlitImage(recording_cmd(), source.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, killcam_clean_.image,
                   VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    killcam_clean_target_ = target;
    killcam_clean_valid_ = true;
    captured_clean_3d_ = true;
    return true;
}

void VkBackend::copy_shown_to_vram(RenderTarget *shown) {
    constexpr std::uint32_t kW = 480u, kH = 272u;

    // 1. Harvest previous async readback if the GPU has finished (zero stalls).
    if (pending_vram_rb_.active && ctx_.query_timeline(ctx_.graphics_timeline) >= pending_vram_rb_.timeline_value) {
        const PendingVramReadback p = pending_vram_rb_;
        pending_vram_rb_.active = false;
        if (vram_rb_buf_.mapped != nullptr) {
            vmaInvalidateAllocation(ctx_.allocator, vram_rb_buf_.alloc, 0, VK_WHOLE_SIZE);
            // A clean snapshot's alpha holds renderer data; the game's copy of a shown frame is opaque.
            if (p.has_killcam_hires) {
                auto *px = static_cast<std::uint8_t *>(vram_rb_buf_.mapped);
                for (std::uint32_t i = 0; i < kW * kH; ++i) px[i * 4u + 3u] = 255u;
            }
            const auto *rgba = static_cast<const std::uint8_t *>(vram_rb_buf_.mapped);
            const std::uint32_t bpp = p.format == 3u ? 4u : 2u;
            for (std::uint32_t y = 0; y < p.height; ++y) {
                std::uint8_t *row = memory_.raw_pointer(0x04000000u + p.address + y * p.stride * bpp, p.width * bpp);
                if (!row) continue;
                const std::uint8_t *line = rgba + static_cast<std::size_t>(y) * kW * 4u;
                if (p.format == 3u) {
                    std::memcpy(row, line, p.width * 4u);
                } else {
                    for (std::uint32_t x = 0; x < p.width; ++x) pack_pixel(line + x * 4u, p.format, row + x * bpp);
                }
            }
            if (p.has_killcam_hires && killcam_staging_.image != VK_NULL_HANDLE) {
                // Only promote bright frames into the rolling ring; dark fade-to-black / loading frames
                // leave all 12 bright 3D snapshots completely intact!
                std::uint64_t luma_sum = 0;
                for (std::uint32_t sy = 16; sy < kH; sy += 32) {
                    for (std::uint32_t sx = 16; sx < kW; sx += 32) {
                        const std::uint8_t *px = rgba + (static_cast<std::size_t>(sy) * kW + sx) * 4u;
                        luma_sum += static_cast<std::uint64_t>(px[0]) + px[1] + px[2];
                    }
                }
                const std::uint64_t avg_ch = luma_sum / (8u * 15u * 3u);
                if (avg_ch >= 18u) {
                    auto &ks = killcam_slots_[killcam_next_slot_];
                    killcam_next_slot_ = (killcam_next_slot_ + 1u) % kKillcamSlots;
                    std::swap(ks.image, killcam_staging_);
                    ks.thumb.resize(static_cast<std::size_t>(kW) * kH);
                    std::memcpy(ks.thumb.data(), rgba, static_cast<std::size_t>(kW) * kH * 4u);
                    ks.valid = true;
                    ks.frame = frame_number_;
                }
            }
        }
    }

    // 2. Schedule a new async 480x272 readback at most every 4th flip per render target.
    if (pending_vram_rb_.active || !shown || shown->color.image == VK_NULL_HANDLE) return;
    if (shown->last_vram_copy != 0 && frame_number_ - shown->last_vram_copy < 4u) return;
    shown->last_vram_copy = frame_number_;

    if (vram_rb_img_.image == VK_NULL_HANDLE) {
        vram_rb_img_.create(ctx_, nullptr, "vram readback", kW, kH, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT,
                            VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (vram_rb_buf_.empty())
        vram_rb_buf_.create(ctx_, "vram readback", VkDeviceSize{kW} * kH * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                            vk::readback_memory());
    if (vram_rb_img_.image == VK_NULL_HANDLE || vram_rb_buf_.empty()) return;

    // Prefer the HUD-free clean 3D snapshot when available so the killcam never bakes in the HUD!
    // A guest frame replaced by native rendering skipped its lighting: read the lit native snapshot.
    const bool use_clean = (captured_clean_3d_ || (guest_unlit_ && killcam_clean_native_ && killcam_clean_valid_)) &&
                           killcam_clean_.image != VK_NULL_HANDLE;
    vk::Image &src_img = use_clean ? killcam_clean_ : shown->color;
    const std::uint32_t src_w = use_clean ? killcam_clean_.width : std::min(kW, shown->width) * static_cast<std::uint32_t>(scale_);
    const std::uint32_t src_h = use_clean ? killcam_clean_.height : std::min(kH, shown->height) * static_cast<std::uint32_t>(scale_);

    if (!ensure_recording()) return;
    end_render_pass();

    bool saved_hires = false;
    if (use_clean) {
        if (killcam_staging_.image == VK_NULL_HANDLE || killcam_staging_.width != src_w || killcam_staging_.height != src_h) {
            retire_image(killcam_staging_);
            killcam_staging_.create(ctx_, &descriptors_, "killcam", src_w, src_h, VK_FORMAT_R8G8B8A8_UNORM,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                                    VK_IMAGE_ASPECT_COLOR_BIT, 1u, VK_SAMPLE_COUNT_1_BIT, true);
        }
        if (killcam_staging_.image != VK_NULL_HANDLE) {
            transition_resource(killcam_clean_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            transition_resource(killcam_staging_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageCopy cp{};
            cp.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            cp.extent = {src_w, src_h, 1};
            vkCmdCopyImage(recording_cmd(), killcam_clean_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           killcam_staging_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &cp);
            transition_resource(killcam_staging_, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            saved_hires = true;
        }
    }

    transition_resource(src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(vram_rb_img_, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);

    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.srcOffsets[0] = {0, 0, 0};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(src_w), static_cast<std::int32_t>(src_h), 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {0, 0, 0};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(kW), static_cast<std::int32_t>(kH), 1};
    vkCmdBlitImage(recording_cmd(), src_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   vram_rb_img_.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);

    transition_resource(vram_rb_img_, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {kW, kH, 1};
    vkCmdCopyImageToBuffer(recording_cmd(), vram_rb_img_.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           vram_rb_buf_.buffer, 1, &region);

    // Restore shown->color back to shader-read layout if we transitioned it.
    if (!use_clean) {
        transition_resource(shown->color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    }

    pending_vram_rb_.active = true;
    pending_vram_rb_.timeline_value = vk::after_recording(ctx_);
    pending_vram_rb_.address = shown->address;
    pending_vram_rb_.stride = shown->stride;
    pending_vram_rb_.format = shown->format;
    pending_vram_rb_.width = std::min(kW, shown->width);
    pending_vram_rb_.height = std::min(kH, shown->height);
    pending_vram_rb_.has_killcam_hires = saved_hires;
}

void VkBackend::copy_target_to_ram(RenderTarget &from, std::uint32_t src, std::uint32_t sx, std::uint32_t sy,
                                   std::uint32_t dst, std::uint32_t dst_stride, std::uint32_t dx, std::uint32_t dy,
                                   std::uint32_t width, std::uint32_t height) {
    const std::uint32_t bpp = from.bytes_per_pixel();
    const std::uint32_t src_offset = ((src & 0x001FFFFFu) - from.address) / bpp;
    const std::uint32_t fx = src_offset % from.stride + sx, fy = src_offset / from.stride + sy;
    if (fx >= from.width || fy >= from.height) return;
    width = std::min(width, from.width - fx);
    height = std::min(height, from.height - fy);
    if (width == 0 || height == 0) return;

    // A native snapshot stands for whichever of the game's two display buffers the copy reads.
    const bool have_clean = killcam_clean_valid_ && killcam_clean_.image != VK_NULL_HANDLE &&
                            (captured_clean_3d_ || killcam_clean_target_ == from.address ||
                             (killcam_clean_native_ && is_shown_target(from.address)));
    const bool use_clean = is_shown_target(from.address) && have_clean && fx < 480u && fy < 272u;
    if (pace_trace_ && is_shown_target(from.address))
        std::fprintf(stderr, "[vk][killcam-copy] scene=%llu from=%x size=%ux%u use_clean=%d valid=%d native=%d "
                             "target=%x captured_this_frame=%d guest_unlit=%d\n",
                     static_cast<unsigned long long>(frame_number_), from.address, width, height, use_clean,
                     killcam_clean_valid_, killcam_clean_native_, killcam_clean_target_, captured_clean_3d_, guest_unlit_);
    if (use_clean) {
        width = std::min(width, 480u - fx);
        height = std::min(height, 272u - fy);
    }
    vk::Image &src_img = use_clean ? killcam_clean_ : from.color;

    vk::Image tmp_img;
    tmp_img.create(ctx_, nullptr, "framebuffer readback", width, height, VK_FORMAT_R8G8B8A8_UNORM,
                   VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    vk::Buffer rb_buf;
    if (tmp_img.image == VK_NULL_HANDLE ||
        !rb_buf.create(ctx_, "framebuffer readback", VkDeviceSize{width} * height * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                       vk::readback_memory())) {
        tmp_img.destroy_now(ctx_, nullptr);
        return;
    }
    if (!ensure_recording()) {
        rb_buf.destroy_now(ctx_);
        tmp_img.destroy_now(ctx_, nullptr);
        return;
    }
    end_render_pass();

    // If this is a full-screen or top-left strip killcam readback, pin the viewport snapshot at the killcam scale
    // in a dedicated slot that the rolling VRAM readback ring can never evict during long post-quest countdowns.
    bool pinned_killcam = false;
    // The clean snapshot is already at the killcam scale; a guest target is scaled down to it.
    const std::uint32_t src_scale = use_clean ? killcam_clean_.width / 480u : static_cast<std::uint32_t>(scale_);
    const std::uint32_t pin_w = 480u * killcam_scale();
    const std::uint32_t pin_h = 272u * killcam_scale();
    if (killcam_wanted() && is_shown_target(from.address) && fx == 0u && fy == 0u && (width >= 480u || height >= 256u) &&
        480u * src_scale <= src_img.width && 272u * src_scale <= src_img.height) {
        auto &ks = killcam_pinned_;
        if (ks.image.image == VK_NULL_HANDLE || ks.image.width != pin_w || ks.image.height != pin_h) {
            retire_image(ks.image);
            ks.image.create(ctx_, &descriptors_, "killcam", pin_w, pin_h, VK_FORMAT_R8G8B8A8_UNORM,
                            VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT,
                            1u, VK_SAMPLE_COUNT_1_BIT, true);
        }
        if (ks.image.image != VK_NULL_HANDLE) {
            transition_resource(src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
            transition_resource(ks.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
            VkImageBlit pin{};
            pin.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            pin.srcOffsets[1] = {static_cast<std::int32_t>(480u * src_scale), static_cast<std::int32_t>(272u * src_scale), 1};
            pin.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
            pin.dstOffsets[1] = {static_cast<std::int32_t>(pin_w), static_cast<std::int32_t>(pin_h), 1};
            vkCmdBlitImage(recording_cmd(), src_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, ks.image.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &pin, VK_FILTER_LINEAR);
            transition_resource(ks.image, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
            killcam_ram_stride_ = dst_stride >= 480u ? dst_stride : 512u;
            killcam_ram_addr_ = (dst + (dy * killcam_ram_stride_ + dx) * bpp) & 0x1FFFFFFFu;
            killcam_ram_bpp_ = bpp;
            ks.valid = true;
            ks.frame = frame_number_;
            pinned_killcam = true;
        }
    }

    transition_resource(src_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    transition_resource(tmp_img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
    VkImageBlit blit{};
    blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    const auto ss = static_cast<std::int32_t>(src_scale);
    blit.srcOffsets[0] = {static_cast<std::int32_t>(fx) * ss, static_cast<std::int32_t>(fy) * ss, 0};
    blit.srcOffsets[1] = {static_cast<std::int32_t>(fx + width) * ss, static_cast<std::int32_t>(fy + height) * ss, 1};
    blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    blit.dstOffsets[0] = {0, 0, 0};
    blit.dstOffsets[1] = {static_cast<std::int32_t>(width), static_cast<std::int32_t>(height), 1};
    vkCmdBlitImage(recording_cmd(), src_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                   tmp_img.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &blit, VK_FILTER_LINEAR);
    transition_resource(tmp_img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {width, height, 1};
    vkCmdCopyImageToBuffer(recording_cmd(), tmp_img.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           rb_buf.buffer, 1, &region);

    if (!finish_recording()) {
        rb_buf.destroy_now(ctx_);
        tmp_img.destroy_now(ctx_, nullptr);
        return;
    }
    const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;
    VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
    VkSemaphoreSubmitInfo ssi{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
                              VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbsi, 1, &ssi};
    {
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        if (!submit_graphics(si, sig)) {
            rb_buf.destroy_now(ctx_);
            tmp_img.destroy_now(ctx_, nullptr);
            return;
        }
    }
    if (!wait_gpu(ctx_.graphics_timeline, sig, "framebuffer readback wait")) {
        // The copy may still be running: both live until shutdown drains the retirer.
        retirer_.retire(rb_buf, sig);
        retirer_.retire(tmp_img, nullptr, sig);
        return;
    }

    vmaInvalidateAllocation(ctx_.allocator, rb_buf.alloc, 0, VK_WHOLE_SIZE);
    if (use_clean) {
        auto *px = static_cast<std::uint8_t *>(rb_buf.mapped);
        for (std::uint32_t i = 0; i < width * height; ++i) px[i * 4u + 3u] = 255u;
    }
    const auto *rgba = static_cast<const std::uint8_t *>(rb_buf.mapped);
    for (std::uint32_t y = 0; y < height; ++y) {
        std::uint8_t *row = memory_.raw_pointer(dst + ((dy + y) * dst_stride + dx) * bpp, width * bpp);
        if (!row) continue;
        const std::uint8_t *line = rgba + static_cast<std::size_t>(y) * width * 4u;
        if (from.format == 3u) {
            std::memcpy(row, line, width * 4u);
        } else {
            for (std::uint32_t x = 0; x < width; ++x) pack_pixel(line + x * 4u, from.format, row + x * bpp);
        }
    }
    if (pinned_killcam) {
        auto &ks = killcam_pinned_;
        ks.thumb.assign(480u * 272u, 0xFF000000u);
        const std::uint32_t copy_w = std::min(width, 480u);
        const std::uint32_t copy_h = std::min(height, 272u);
        for (std::uint32_t y = 0; y < copy_h; ++y) {
            std::memcpy(ks.thumb.data() + static_cast<std::size_t>(y) * 480u,
                        rgba + static_cast<std::size_t>(y) * width * 4u, copy_w * 4u);
        }
    } else if (is_shown_target(from.address) && killcam_pinned_.valid && killcam_pinned_.thumb.size() >= 480u * 272u &&
               frame_number_ <= killcam_pinned_.frame + 2u && fx < 480u && fy < 272u) {
        const std::uint32_t copy_w = std::min(width, 480u - fx);
        const std::uint32_t copy_h = std::min(height, 272u - fy);
        for (std::uint32_t y = 0; y < copy_h; ++y) {
            std::memcpy(killcam_pinned_.thumb.data() + static_cast<std::size_t>(fy + y) * 480u + fx,
                        rgba + static_cast<std::size_t>(y) * width * 4u, copy_w * 4u);
        }
    }
    // The readback waited for its submit above, so the GPU is done with both.
    rb_buf.destroy_now(ctx_);
    tmp_img.destroy_now(ctx_, nullptr);
    (void)ensure_recording();
}

std::uint32_t VkBackend::match_killcam_hires(std::uint32_t tex_addr, std::uint32_t tex_stride,
                                             std::uint32_t tex_w, std::uint32_t tex_h, std::uint32_t tex_fmt,
                                             bool swizzled, const std::uint32_t *rgba_pixels,
                                             std::uint32_t &out_ox, std::uint32_t &out_oy) noexcept {
    out_ox = 0;
    out_oy = 0;
    if (tex_fmt > 3u) return 0u;
    const std::uint32_t addr = tex_addr & 0x1FFFFFFFu;
    const std::uint32_t bpp = (tex_fmt == 3u) ? 4u : 2u;

    // 1. Direct base/strip address match against the pinned killcam slot, verified with an O(1) 8-pixel
    //    content check so reused RAM buffers can never falsely hijack an unrelated texture.
    if (killcam_ram_addr_ != 0 && bpp == killcam_ram_bpp_ && killcam_pinned_.valid &&
        killcam_pinned_.image.bindless_slot != 0) {
        const std::uint32_t row_stride = killcam_ram_stride_ >= 480u ? killcam_ram_stride_ : 512u;
        const std::uint32_t span = row_stride * 272u * killcam_ram_bpp_;
        if (addr >= killcam_ram_addr_ && addr < killcam_ram_addr_ + span &&
            (tex_stride == row_stride || addr == killcam_ram_addr_)) {
            const std::uint32_t px_off = (addr - killcam_ram_addr_) / killcam_ram_bpp_;
            const std::uint32_t ox = px_off % row_stride;
            const std::uint32_t oy = px_off / row_stride;
            if (ox < 480u && oy < 272u) {
                bool verified = (killcam_ram_verified_frame_ == frame_number_);
                if (!verified) {
                    if (swizzled && !rgba_pixels) {
                        // Defer swizzled verification until decoded pixels are available on the second call.
                        return 0u;
                    }
                    if (killcam_pinned_.thumb.size() >= 480u * 272u) {
                        const std::uint32_t cw = std::min(tex_w, 480u - ox);
                        const std::uint32_t ch = std::min(tex_h, 272u - oy);
                        const std::uint32_t eff_stride = tex_stride >= cw ? tex_stride : row_stride;
                        std::uint32_t err = 0u;
                        std::uint32_t samples = 0u;
                        for (std::uint32_t gy = 0; gy < 2u; ++gy) {
                            const std::uint32_t sy = (ch * (gy * 2u + 1u)) / 4u;
                            for (std::uint32_t gx = 0; gx < 4u; ++gx) {
                                const std::uint32_t sx = (cw * (gx * 2u + 1u)) / 8u;
                                std::uint32_t a = 0u;
                                if (rgba_pixels) {
                                    a = rgba_pixels[static_cast<std::size_t>(sy) * tex_w + sx];
                                } else {
                                    const std::uint32_t paddr = addr + (sy * eff_stride + sx) * bpp;
                                    const std::uint8_t *raw = memory_.raw_pointer(paddr, bpp);
                                    if (!raw) continue;
                                    a = framebuffer_pixel(raw, tex_fmt);
                                }
                                const std::uint32_t b = killcam_pinned_.thumb[static_cast<std::size_t>(oy + sy) * 480u + (ox + sx)];
                                const int ar = static_cast<int>(a & 0xFFu), ag = static_cast<int>((a >> 8u) & 0xFFu),
                                          ab = static_cast<int>((a >> 16u) & 0xFFu);
                                const int br = static_cast<int>(b & 0xFFu), bg = static_cast<int>((b >> 8u) & 0xFFu),
                                          bb = static_cast<int>((b >> 16u) & 0xFFu);
                                err += static_cast<std::uint32_t>(std::abs(ar - br) + std::abs(ag - bg) + std::abs(ab - bb));
                                ++samples;
                            }
                        }
                        verified = (samples > 0u) && (err <= 24u * 3u * samples);
                    } else {
                        verified = true;
                    }
                }
                if (verified) {
                    killcam_ram_verified_frame_ = frame_number_;
                    out_ox = ox;
                    out_oy = oy;
                    return killcam_pinned_.image.bindless_slot;
                }
                if (addr == killcam_ram_addr_) {
                    killcam_ram_addr_ = 0;
                }
            }
        }
    }
    if (!rgba_pixels || tex_w < 32u || tex_h < 64u) return 0u;

    // 2. Perceptual 16-sample match against saved 480x272 HUD-free captures (checks pinned slot first, then
    //    rolling ring slots for games that snapshot VRAM via CPU memcpy instead of block_transfer).
    const std::uint32_t cmp_w = std::min(tex_w, 480u);
    const std::uint32_t cmp_h = std::min(tex_h, 272u);
    auto score_slot = [&](const KillcamSlot &ks, std::uint32_t &out_err) -> bool {
        if (!ks.valid || ks.image.bindless_slot == 0 || ks.thumb.size() < 480u * 272u) return false;
        std::uint32_t err = 0u;
        std::uint32_t non_black = 0u;
        for (std::uint32_t gy = 0; gy < 4u; ++gy) {
            const std::uint32_t sy = (cmp_h * (gy * 2u + 1u)) / 8u;
            for (std::uint32_t gx = 0; gx < 4u; ++gx) {
                const std::uint32_t sx = (cmp_w * (gx * 2u + 1u)) / 8u;
                const std::uint32_t a = rgba_pixels[static_cast<std::size_t>(sy) * tex_w + sx];
                const std::uint32_t b = ks.thumb[static_cast<std::size_t>(sy) * 480u + sx];
                const int ar = static_cast<int>(a & 0xFFu), ag = static_cast<int>((a >> 8u) & 0xFFu),
                          ab = static_cast<int>((a >> 16u) & 0xFFu);
                const int br = static_cast<int>(b & 0xFFu), bg = static_cast<int>((b >> 8u) & 0xFFu),
                          bb = static_cast<int>((b >> 16u) & 0xFFu);
                if (ar > 10 || ag > 10 || ab > 10) ++non_black;
                err += static_cast<std::uint32_t>(std::abs(ar - br) + std::abs(ag - bg) + std::abs(ab - bb));
            }
        }
        if (non_black < 6u) return false;
        out_err = err;
        return true;
    };

    std::size_t best_idx = kKillcamSlots + 1u; // kKillcamSlots == pinned slot, < kKillcamSlots == rolling slot
    std::uint32_t best_err = 18u * 3u * 16u;
    std::uint64_t best_frame = 0u;
    std::uint32_t pin_err = 0u;
    if (score_slot(killcam_pinned_, pin_err) && pin_err < best_err) {
        best_err = pin_err;
        best_frame = killcam_pinned_.frame;
        best_idx = kKillcamSlots;
    }
    for (std::size_t idx = 0; idx < kKillcamSlots; ++idx) {
        std::uint32_t err = 0u;
        if (score_slot(killcam_slots_[idx], err) &&
            (err < best_err || (err == best_err && killcam_slots_[idx].frame > best_frame))) {
            best_err = err;
            best_frame = killcam_slots_[idx].frame;
            best_idx = idx;
        }
    }
    if (best_idx <= kKillcamSlots) {
        if (best_idx < kKillcamSlots) {
            std::swap(killcam_pinned_, killcam_slots_[best_idx]);
            killcam_slots_[best_idx].valid = false;
        }
        // Lock this RAM base address so all remaining strips/tiles of the killcam hit in O(1)!
        killcam_ram_addr_ = addr;
        killcam_ram_bpp_ = bpp;
        killcam_ram_stride_ = tex_stride >= 480u ? tex_stride : 512u;
        killcam_ram_verified_frame_ = frame_number_;
        return killcam_pinned_.image.bindless_slot;
    }
    return 0u;
}

void VkBackend::flush() {
    draw_batch();
    frame_tex_cache_.clear();
    static const bool readback = [] {
        const char *v = std::getenv("MHF_VK_READBACK");
        return v != nullptr && v[0] == '1';
    }();
    if (readback) read_back();
}

void VkBackend::read_back() {
    if (!recording_frame().recording) return;
    end_render_pass();
    // Synchronous diagnostic readback when MHF_VK_READBACK=1 (matches MHF_GL_READBACK=1 for pixel tests).
    for (auto &[addr, rt] : targets_) {
        if (rt.last_draw != frame_number_) continue;
        vk::Buffer rb_buf;
        if (!rb_buf.create(ctx_, "framebuffer readback", VkDeviceSize{rt.color.width} * rt.color.height * 4u,
                           VK_BUFFER_USAGE_TRANSFER_DST_BIT, vk::readback_memory()))
            continue;

        transition_resource(rt.color, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                            VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
        region.imageExtent = {rt.color.width, rt.color.height, 1};
        vkCmdCopyImageToBuffer(recording_cmd(), rt.color.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                               rb_buf.buffer, 1, &region);

        if (!finish_recording()) {
            rb_buf.destroy_now(ctx_);
            return;
        }

        const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;
        VkCommandBufferSubmitInfo cbsi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
        VkSemaphoreSubmitInfo ssi{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
                                  VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
        VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cbsi, 1, &ssi};
        {
            std::lock_guard lock(ctx_.graphics_queue_mutex);
            if (!submit_graphics(si, sig)) {
                rb_buf.destroy_now(ctx_);
                return;
            }
        }
        if (!wait_gpu(ctx_.graphics_timeline, sig, "framebuffer readback wait")) {
            retirer_.retire(rb_buf, sig); // the copy may still be running
            return;
        }

        vmaInvalidateAllocation(ctx_.allocator, rb_buf.alloc, 0, VK_WHOLE_SIZE);
        const auto *rgba = static_cast<const std::uint8_t *>(rb_buf.mapped);
        const std::uint32_t bpp = rt.bytes_per_pixel();
        for (std::uint32_t y = 0; y < rt.height; ++y) {
            std::uint8_t *row = memory_.raw_pointer(0x04000000u + rt.address + y * rt.stride * bpp, rt.width * bpp);
            if (!row) continue;
            for (std::uint32_t x = 0; x < rt.width; ++x) {
                const std::uint8_t *p = rgba + (static_cast<std::size_t>(y) * scale_ * rt.color.width +
                                                static_cast<std::size_t>(x) * scale_) * 4u;
                pack_pixel(p, rt.format, row + x * bpp);
            }
        }
        rb_buf.destroy_now(ctx_); // the submit above completed
        if (!ensure_recording()) return;
    }
    have_state_ = false;
    last_state_gen_ = 0;
}

// The pictures go straight from the publisher's buffer to the staging ring; a window-sized one is 8 MB at 1080p.
void VkBackend::upload_overlay_if_needed() {
    upload_perf_panel_if_needed();
    if (!overlay_) return;
    std::lock_guard lock(overlay_->mutex);
    const bool now_visible = overlay_->visible && overlay_->width > 0 && overlay_->height > 0;
    if (now_visible && !overlay_visible_) overlay_shown_at_ms_ = SDL_GetTicks();
    overlay_visible_ = now_visible;
    overlay_continuous_ = overlay_->continuous;
    overlay_aspect_ = overlay_->aspect;
    if (now_visible && upload_overlay_image(overlay_tex_, *overlay_, overlay_gen_)) overlay_gen_ = overlay_->generation;
}

void VkBackend::upload_perf_panel_if_needed() {
    OverlayImage &panel = live_->perf.panel;
    std::lock_guard lock(panel.mutex);
    perf_visible_ = panel.visible && panel.width > 0 && panel.height > 0;
    if (perf_visible_ && upload_overlay_image(perf_tex_, panel, perf_gen_)) perf_gen_ = panel.generation;
}

bool VkBackend::upload_overlay_image(vk::Image &dst, const OverlayImage &src, std::uint64_t uploaded_generation) {
    return src.generation != uploaded_generation && !src.pixels.empty() &&
           upload_texture_2d(dst, static_cast<std::uint32_t>(src.width), static_cast<std::uint32_t>(src.height),
                             src.pixels.data());
}

void VkBackend::build_menu_blur(std::uint32_t src_slot, float uv_max_x, float uv_max_y) {
    constexpr std::uint32_t kBw = 480u, kBh = 272u;
    if (blur_a_.empty()) {
        blur_a_.create(ctx_, &descriptors_, "menu blur", kBw, kBh, VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (blur_b_.empty()) {
        blur_b_.create(ctx_, &descriptors_, "menu blur", kBw, kBh, VK_FORMAT_R8G8B8A8_UNORM,
                       VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (blur_a_.empty() || blur_b_.empty()) return;

    auto run_pass = [&](vk::Image &dst, std::uint32_t in_slot, float u_scale, float v_scale,
                        float dx, float dy, float dim, std::uint32_t hud_slot) {
        transition_resource(dst, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
                            VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT);
        VkRenderingAttachmentInfo att{};
        att.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        att.imageView = dst.view;
        att.imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        att.loadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        att.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO, nullptr, 0, {{0, 0}, {kBw, kBh}}, 1, 0, 1, &att, nullptr, nullptr};
        VkCommandBuffer cmd = recording_cmd();
        vkCmdBeginRendering(cmd, &ri);
        VkViewport vp{0.0f, 0.0f, static_cast<float>(kBw), static_cast<float>(kBh), 0.0f, 1.0f};
        VkRect2D sc{{0, 0}, {kBw, kBh}};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        VkDescriptorSet set0 = descriptors_.set();
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.blur_pipe);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipelines_.blur_layout, 0, 1, &set0, 0, nullptr);
        vk::BlurPush bp{{0.0f, 0.0f}, {u_scale, v_scale}, {dx, dy}, dim, in_slot,
                        vk::BindlessDescriptors::sampler_index(true, false, true, true, 1), hud_slot,
                        {pending_hud_uv_[0] / uv_max_x, pending_hud_uv_[1] / uv_max_y}};
        vkCmdPushConstants(cmd, pipelines_.blur_layout, VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT,
                           0, sizeof(bp), &bp);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRendering(cmd);
        transition_resource(dst, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                            VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    };

    run_pass(blur_a_, src_slot, uv_max_x, uv_max_y, uv_max_x / static_cast<float>(kBw), 0.0f, 1.0f,
             pending_hud_slot_);
    run_pass(blur_b_, blur_a_.bindless_slot, 1.0f, 1.0f, 0.0f, 1.0f / static_cast<float>(kBh), 0.55f, 0u);
    blur_src_slot_ = blur_b_.bindless_slot;
}

void VkBackend::fail_graphics(const char *operation, VkResult result) {
    if (graphics_failed_) return;
    std::fprintf(stderr, "[vk] %s failed (%d); stopping renderer\n", operation, static_cast<int>(result));
    if (result == VK_ERROR_DEVICE_LOST) {
        std::fprintf(stderr, "[vk][device-lost] area=%u render=%ux%u display=%ux%u effects=0x%x\n",
                     static_cast<unsigned>(native_lighting_area_), interp_rt_.color.width, interp_rt_.color.height,
                     swapchain_.extent.width, swapchain_.extent.height,
                     live_->vulkan_effects_mask.load(std::memory_order_relaxed));
        ctx_.report_checkpoints();
        std::fflush(stderr);
    }
    graphics_failed_ = true;
    pending_present_.reset();
    live_->gpu_failed.store(true, std::memory_order_release);
}

bool VkBackend::submit_graphics(const VkSubmitInfo2 &info, std::uint64_t signal, const VkSubmitInfo2 *before,
                                std::uint64_t before_signal) {
    // before: a batch submitted ahead of info in the same call, signalling before_signal. The recorded work is done
    // at that value; info only presents it (frame generation blits), so the slots wait for that one.
    const std::array<VkSubmitInfo2, 2> both{before ? *before : info, info};
    const auto result = vkQueueSubmit2(ctx_.graphics_queue, before ? 2u : 1u, before ? both.data() : &info,
                                       VK_NULL_HANDLE);
    if (result != VK_SUCCESS) {
        fail_graphics("graphics submit", result);
        return false;
    }
    ctx_.graphics_timeline_value = signal;
    if (before) signal = before_signal;
    last_render_timeline_ = signal;
    if (recording_native_ || active_native_sample_) {
        submitted_native_textures_[native_slot_] = blend_older_.texture_slots;
        native_texture_timeline_[native_slot_] = signal;
    }
    auto &frame = recording_frame();
    frame.timeline_value = signal;
    const int placement_output = std::exchange(frame.placement_output, -1);
    if (placement_output >= 0) placement_output_until_[placement_output] = signal;
    if (!native_has_own_slots()) frames_[frame_slot_].timeline_value = signal;
    return true;
}

bool VkBackend::submit_async_rt() {
    FrameSlice &f = recording_frame();
    const std::uint64_t signal = ctx_.compute_timeline_value + 1u;
    // The structures only read this frame's own data, so their batch does not wait. Probe GI orders after the previous
    // frame's lighting, which reads the probes.
    const VkSemaphoreSubmitInfo previous{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline,
                                         last_render_timeline_, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
    const VkSemaphoreSubmitInfo done{
        VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.compute_timeline, signal,
        VK_PIPELINE_STAGE_2_ACCELERATION_STRUCTURE_BUILD_BIT_KHR | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
    const VkCommandBufferSubmitInfo bvh{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, f.async_bvh_cmd, 0};
    const VkCommandBufferSubmitInfo gi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, f.async_cmd, 0};
    const std::array batches{
        VkSubmitInfo2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &bvh, 0, nullptr},
        VkSubmitInfo2{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, last_render_timeline_ > 0u ? 1u : 0u, &previous, 1, &gi,
                      1, &done}};
    std::lock_guard lock(ctx_.compute_mutex());
    if (const auto r = vkQueueSubmit2(ctx_.compute_queue, 2, batches.data(), VK_NULL_HANDLE); r != VK_SUCCESS) {
        fail_graphics("async compute submit", r);
        return false;
    }
    ctx_.compute_timeline_value = f.async_timeline_value = f.pending_compute_wait = signal;
    return true;
}

bool VkBackend::submit_before_async_wait() {
    FrameSlice &f = recording_frame();
    if (f.pending_compute_wait == 0u) return true;
    // RADV holds back the whole submission that waits for a semaphore, not only the stages it names.
    if (const auto r = vkEndCommandBuffer(f.cmd); r != VK_SUCCESS) {
        fail_graphics("vkEndCommandBuffer(before async wait)", r);
        return false;
    }
    std::swap(f.cmd, f.pre_cmd);
    const VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr,
                                         VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, nullptr};
    if (const auto r = vkBeginCommandBuffer(f.cmd, &begin); r != VK_SUCCESS) {
        fail_graphics("vkBeginCommandBuffer(after async wait)", r);
        return false;
    }
    // No signal: the rest of the frame follows on the same queue, and its barriers order after this.
    const VkCommandBufferSubmitInfo cmd{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, f.pre_cmd, 0};
    const VkSubmitInfo2 info{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, 0, nullptr, 1, &cmd, 0, nullptr};
    std::lock_guard lock(ctx_.graphics_queue_mutex);
    if (const auto r = vkQueueSubmit2(ctx_.graphics_queue, 1, &info, VK_NULL_HANDLE); r != VK_SUCCESS) {
        fail_graphics("scene submit", r);
        return false;
    }
    return true;
}

bool VkBackend::finish_recording() {
    if (graphics_failed_ || !waits_ok()) return false;
    end_guest_gpu_timing();
    const auto result = vkEndCommandBuffer(recording_cmd());
    recording_frame().recording = false;
    if (result == VK_SUCCESS) return true;
    fail_graphics("vkEndCommandBuffer", result);
    return false;
}

void VkBackend::submit_recorded_without_present() {
    if (graphics_failed_ || !recording_frame().recording) return;
    end_render_pass();
    if (!finish_recording()) return;

    FrameSlice &f = recording_frame();
    const std::uint64_t sig = ctx_.graphics_timeline_value + 1u;
    VkSemaphoreSubmitInfo wait_info{};
    std::uint32_t wait_count = 0u;
    if (const std::uint64_t compute_wait = std::exchange(f.pending_compute_wait, 0u); compute_wait != 0u) {
        wait_info = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.compute_timeline, compute_wait,
                     VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0};
        wait_count = 1u;
    }
    VkCommandBufferSubmitInfo cmd_info{VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, recording_cmd(), 0};
    VkSemaphoreSubmitInfo sig_info{VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, ctx_.graphics_timeline, sig,
                                   VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, 0};
    VkSubmitInfo2 si{VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr, 0, wait_count, wait_count ? &wait_info : nullptr,
                     1, &cmd_info, 1, &sig_info};
    {
        std::lock_guard lock(ctx_.graphics_queue_mutex);
        if (!submit_graphics(si, sig)) return;
    }
    if (native_lock_trace_) {
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[vk][offscreen-submit] scene=%llu signal=%llu host_us=%lld native_cmd=%d\n",
                     static_cast<unsigned long long>(frame_number_), static_cast<unsigned long long>(sig),
                     static_cast<long long>(host_us), recording_native_);
    }
    advance_submission_slots();
}

void VkBackend::maybe_save_vk_snapshot(vk::Image &src, std::uint32_t vis_w, std::uint32_t vis_h) {
    if (!live_) return;
    const std::uint64_t req = live_->snap_request_frame.exchange(0u, std::memory_order_relaxed);
    if (req == 0u || src.image == VK_NULL_HANDLE) return;

    const std::uint32_t w = std::min(vis_w, src.width);
    const std::uint32_t h = std::min(vis_h, src.height);
    if (w == 0u || h == 0u) return;

    const char *dir_env = std::getenv("MHF_SNAP_DIR");
    const std::filesystem::path dir = (dir_env && dir_env[0] != '\0') ? std::filesystem::path(dir_env)
                                                                      : std::filesystem::path("snaps");
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    vk::Buffer stage_buf;
    if (!stage_buf.create(ctx_, "snapshot readback", VkDeviceSize{w} * h * 4u, VK_BUFFER_USAGE_TRANSFER_DST_BIT,
                          vk::readback_memory()))
        return;
    if (stage_buf.mapped == nullptr) {
        stage_buf.destroy_now(ctx_);
        return;
    }
    if (!ensure_recording()) {
        stage_buf.destroy_now(ctx_);
        return;
    }
    end_render_pass();
    transition_resource(src, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                        VK_PIPELINE_STAGE_2_TRANSFER_BIT, VK_ACCESS_2_TRANSFER_READ_BIT);
    VkBufferImageCopy reg{};
    reg.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    reg.imageExtent = {w, h, 1};
    vkCmdCopyImageToBuffer(recording_cmd(), src.image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                           stage_buf.buffer, 1, &reg);
    transition_resource(src, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                        VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    submit_recorded_without_present();
    if (graphics_failed_) {
        stage_buf.destroy_now(ctx_);
        return;
    }
    if (!wait_gpu(ctx_.graphics_timeline, ctx_.graphics_timeline_value, "snapshot wait")) {
        retirer_.retire(stage_buf, ctx_.graphics_timeline_value); // the copy may still be running
        return;
    }

    vmaInvalidateAllocation(ctx_.allocator, stage_buf.alloc, 0, VK_WHOLE_SIZE);
    std::vector<std::uint32_t> rgba(static_cast<std::size_t>(w) * h);
    std::memcpy(rgba.data(), stage_buf.mapped, rgba.size() * 4u);
    stage_buf.destroy_now(ctx_);
    for (std::uint32_t &px : rgba) px |= 0xFF000000u; // opaque, as the screen shows it

    char fname[64];
    std::snprintf(fname, sizeof(fname), "snap_%06llu.png", static_cast<unsigned long long>(req));
    const std::filesystem::path out_path = dir / fname;
    if (textures::write_png(out_path, w, h, rgba.data())) {
        std::fprintf(stderr, "[vk][snap] saved %s (%ux%u)\n", out_path.string().c_str(), w, h);
    }
}

void VkBackend::reset_main_raster_state() {
    frame_had_3d_ = false;
    captured_clean_3d_ = false;
    lit_3d_this_frame_ = false;
    guest_unlit_ = false;
    guest_incomplete_ = false;
    main_depth_snapped_ = false;
    main_water_snapped_ = false;
    main_water_params_ = {};
    main_hdr_started_ = false;
    main_backdrop_target_ = UINT32_MAX;
    main_3d_finished_ = false;
}

void VkBackend::reset_resolution_history() noexcept {
    native_history_valid_ = false;
    native_prev_from_curr_.reset();
    native_motion_scene_ = 0;
    native_motion_phase_ = 1.0f;
    obj_motion_slot_ = 0;
    fsr_jitter_idx_ = 0;
    fsr_need_reset_ = true;
    native_fsr_last_ = {};
    reset_frame_gen();
    if (native_lighting_) native_lighting_->reset_display_history();
}

void VkBackend::apply_live_scale() {
    const int req = live_->scale.exchange(0, std::memory_order_relaxed);
    if (req >= 1 && req <= 10 && req != scale_) {
        submit_recorded_without_present();
        std::fprintf(stderr, "[vk][render-scale] previous=%d current=%d\n", scale_, req);
        scale_ = req;
        reset_interp_state();
        for (auto &[addr, rt] : targets_) {
            retire_image(rt.color);
            retire_image(rt.depth);
        }
        targets_.clear();
        retire_image(interp_rt_.color);
        retire_image(interp_rt_.depth);
        retire_image(copy_tex_);
        for (auto *image : guest_scratch_.images()) retire_image(*image);
        for (auto *image : native_scratch_.images()) retire_image(*image);
        release_killcam();
        lighting_.reset_display_history();
        reset_resolution_history();
    }
}

void VkBackend::release_killcam() {
    retire_image(killcam_clean_);
    retire_image(killcam_staging_);
    retire_image(killcam_pinned_.image);
    killcam_pinned_.valid = false;
    killcam_native_scene_ = 0;
    killcam_clean_native_ = false;
    killcam_pinned_.thumb.clear();
    for (auto &ks : killcam_slots_) {
        retire_image(ks.image);
        ks.valid = false;
        ks.thumb.clear();
    }
    killcam_clean_valid_ = false;
    killcam_clean_target_ = UINT32_MAX;
}

void VkBackend::apply_live_fps() {
    bool changed = false;
    const int fg_req = live_->frame_gen.exchange(-2, std::memory_order_relaxed);
    if (fg_req != -2) {
        if (fg_req == 0) submit_recorded_without_present();
        set_frame_gen_mode(fg_req);
        changed = true;
    }
    const int fps_req = live_->fps.exchange(-1, std::memory_order_relaxed);
    if (fps_req == 0 || fps_req == FramePacer::kAutoFps ||
        (fps_req >= FramePacer::kMinFpsLimit && fps_req <= FramePacer::kMaxFpsLimit)) {
        target_fps_ = fps_req;
        pacer_.set_fps_limit(fps_req);
        apply_display_pacing();
        changed = true;
    }
    if (changed) {
        discard_native_scene();
        reset_interp_state();
        if (native_lighting_) native_lighting_->reset_display_history();
    }
}

void VkBackend::apply_display_pacing() {
    const auto &t = swapchain_.timing;
    const bool vrr = t.vrr == 1;
    pacer_.set_display(vrr, t.refresh_ns ? 1e9 / static_cast<double>(t.refresh_ns) : 0.0);
    // Uncapped, and Auto without VRR: MAILBOX renders past the refresh and shows the newest frame, without tearing.
    // Auto under VRR and a set cap: FIFO_LATEST_READY where offered, else MAILBOX too (no new swapchain then).
    const int setting = pacer_.fps_limit();
    const bool mailbox = setting == FramePacer::kUncappedFps || (setting == FramePacer::kAutoFps && !vrr);
    if (swapchain_.prefer_mailbox != mailbox) {
        swapchain_.prefer_mailbox = mailbox;
        if (ctx_.caps.present_fifo_latest_ready) swapchain_dirty_ = true;
        std::fprintf(stderr, "[vk][pace-mode] limit=%d vrr=%s cap=%.1f fps -> %s\n", setting,
                     t.vrr == 1 ? "yes" : t.vrr == 0 ? "no" : "unknown", pacer_.cap_fps(),
                     mailbox ? "mailbox" : "fifo_latest_ready or mailbox");
    }
    if (frame_gen_active() && swapchain_.prefer_fifo != fg_wants_fifo()) {
        swapchain_.prefer_fifo = fg_wants_fifo();
        swapchain_dirty_ = true;
    }
}

void VkBackend::present(std::uint32_t address, std::uint32_t stride, std::uint32_t pixel_format,
                        std::uint64_t guest_flip) {
    begin_list_recording();
    if (native_lock_trace_ && native_render_worker_.joinable()) ge_lock_is_flip_ = true;
    struct ReleaseRecording {
        VkBackend &backend;
        ~ReleaseRecording() { backend.end_list_recording(); }
    } release{*this};
    present_ready_image(std::chrono::steady_clock::now());
    if (graphics_failed_) return;
    pending_present_.reset();
    draw_batch();
    const bool is_vram_addr = (address & 0x0F000000u) == 0x04000000u;
    const std::uint32_t off = (address & 0x1FFFFFFFu) & 0x001FFFFFu;
    have_state_ = false;
    last_state_gen_ = 0;
    ++frame_number_;
    if (frame_trace_) {
        const auto host_us = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count();
        std::fprintf(stderr, "[vk][scene] scene=%llu guest_flip=%llu host_us=%lld\n",
                     static_cast<unsigned long long>(frame_number_), static_cast<unsigned long long>(guest_flip),
                     static_cast<long long>(host_us));
    }
    active_visual_time_sec_ = static_cast<float>(frame_number_) / 30.0f;
    active_render_seq_ = pacer_.render_seq_id();

    // Publish quest HUD detection for Better Sharpness, Gathering Assistance, and Hunting Horn Songs.
    live_->quest_hud.store(quest_hud_this_flip_, std::memory_order_relaxed);
    if (quest_hud_this_flip_) {
        killcam_quest_frame_ = frame_number_;
    } else if (killcam_quest_frame_ != 0u && !killcam_wanted()) {
        release_killcam();
        killcam_quest_frame_ = 0u;
        if (pace_trace_) std::fprintf(stderr, "[vk][killcam] released frame=%llu\n", static_cast<unsigned long long>(frame_number_));
    }
    quest_hud_this_flip_ = false;
    hud_layer_ = gpu::DrawInfo::kNoLayer;
    const float wide = live_->wide_aspect.load(std::memory_order_relaxed);
    frame_stretch_ = wide > 0.0f ? (wide / (480.0f / 272.0f)) : 1.0f;

    if (is_vram_addr && off != shown_addrs_[0]) {
        shown_addrs_[1] = shown_addrs_[0];
        shown_addrs_[0] = off;
    }
    auto it = is_vram_addr ? targets_.find(off) : targets_.end();
    bool have_gpu_frame = (it != targets_.end() && it->second.color.image != VK_NULL_HANDLE && it->second.last_draw + 4 >= frame_number_);
    if (have_gpu_frame) {
        RenderTarget &rt = it->second;
        if (frame_had_3d_ && !lit_3d_this_frame_ && native_presents_guest_scenes()) {
            lit_3d_this_frame_ = true;
            guest_unlit_ = true;
        }
        if (frame_had_3d_ && !lit_3d_this_frame_) {
            const bool had_hdr = main_hdr_started_;
            end_render_pass();
            std::array<vk::ViewPointLight, vk::LightingFrameInput::kMaxViewLights> vlights{};
            const std::uint32_t vl_count = has_cur_view_mat_
                                               ? build_view_lights(cur_view_mat_, cur_vfx_lights_, vlights)
                                               : 0u;
            if (!apply_post_3d(rt, cur_light_in_, had_hdr, vlights.data(), vl_count)) guest_incomplete_ = true;
            lit_3d_this_frame_ = true;
        }
        if (frame_had_3d_ && !captured_clean_3d_ && !guest_unlit_ && !guest_incomplete_) capture_clean_3d_snapshot(rt);
        end_render_pass();
        if (!guest_incomplete_) copy_shown_to_vram(&rt);
        if (!guest_incomplete_ && !guest_unlit_ && rt.color.layout != VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL &&
            ensure_recording()) {
            transition_resource(rt.color, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
        }
        if (!guest_incomplete_ && rt.color.layout == VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL) {
            last_shown_slot_ = rt.color.bindless_slot;
            last_shown_scene_ = rt.content_scene;
            // The first 3D-less frame of an area exit arrives while the native window is open; it shows the game's
            // bare transition image (a white haze under the HUD), so it counts as unlit too.
            last_shown_unlit_ = guest_unlit_ || (!frame_had_3d_ && native_camera_window_.has_value());
            last_shown_uv_[0] = std::min(1.0f, 480.0f / static_cast<float>(rt.width));
            last_shown_uv_[1] = std::min(1.0f, 272.0f / static_cast<float>(rt.height));
            last_shown_linear_ = true;
        }
    } else {
        copy_shown_to_vram(nullptr);
        // CPU-drawn screen (boot logos, PSMF intro videos in VRAM 0x04xxxxxx OR main RAM 0x08xxxxxx).
        const std::uint32_t bpp = pixel_format == 3u ? 4u : 2u;
        const std::uint32_t min_stride =
            ((address & 0x0F000000u) == 0x04000000u || (address & 0x0F000000u) == 0x08000000u) ? 480u : 512u;
        const std::uint32_t s = std::max(stride, min_stride);
        const std::size_t needed = static_cast<std::size_t>(s) * 271u * bpp + 480u * bpp;
        decode_buf_.assign(480u * 272u, 0xFF000000u);
        if (memory_.contains(address, needed)) {
            const std::uint8_t *base = memory_.raw_pointer(address, needed);
            if (base) {
                for (std::uint32_t y = 0; y < 272u; ++y) {
                    const std::uint8_t *row = base + static_cast<std::size_t>(y) * s * bpp;
                    for (std::uint32_t x = 0; x < 480u; ++x) {
                        decode_buf_[y * 480u + x] = framebuffer_pixel(row + x * bpp, pixel_format);
                    }
                }
            }
        }
        if (upload_texture_2d(cpu_display_tex_, 480u, 272u, decode_buf_.data())) {
            last_shown_slot_ = cpu_display_tex_.bindless_slot;
            last_shown_scene_ = frame_number_;
            last_shown_unlit_ = false;
            last_shown_uv_[0] = 1.0f;
            last_shown_uv_[1] = 1.0f;
            last_shown_linear_ = true;
        }
    }

    const auto now = std::chrono::steady_clock::now();
    const PresentSource shown_source{
        last_shown_scene_ == frame_number_ ? SampleKind::Guest : SampleKind::Repeat, last_shown_scene_};

    cur_snap_.scene = frame_number_;
    cur_snap_.shown_addr = off;
    std::swap(cur_snap_.shadow_verts, cur_shadow_verts_);
    std::swap(cur_snap_.shadow_batches, cur_shadow_batches_);
    std::swap(cur_snap_.shadow_sources, cur_shadow_sources_);
    close_rt_static_batch();
    std::swap(cur_snap_.rt_static_verts, cur_rt_static_verts_);
    std::swap(cur_snap_.rt_static_batches, cur_rt_static_batches_);
    std::swap(cur_snap_.rt_static_albedo, cur_rt_static_albedo_);
    cur_snap_.rt_static_view = cur_view_mat_;
    std::swap(cur_snap_.rt_dyn_verts, cur_rt_dyn_verts_);
    cur_snap_.view_mat = cur_view_mat_;
    cur_snap_.has_view_mat = has_cur_view_mat_;
    cur_snap_.light_in = cur_light_in_;
    // Native frames replace view_rot with the sampled camera: fix light 0 in the world with this frame's own.
    vk::to_world_light0(cur_snap_.light_in);
    std::swap(cur_snap_.vfx_lights, cur_vfx_lights_);
    cur_vfx_lights_.clear();
    cur_shadow_verts_.clear();
    cur_shadow_batches_.clear();
    cur_rt_static_verts_.clear();
    cur_rt_static_batches_.clear();
    cur_rt_static_albedo_.clear();
    cur_rt_dyn_verts_.clear();
    cur_shadow_batch_start_ = 0u;
    cur_rt_static_batch_start_ = 0u;
    if (it != targets_.end()) {
        cur_snap_.width = it->second.width;
        cur_snap_.height = it->second.height;
    }
    interpolation::mark_eligible(cur_snap_.summaries, off);
    const bool vote_before_native = native_lighting_ != nullptr;
    if (vote_before_native) lighting_.end_frame_zone_vote();
    pacer_.on_sim_tick(now);
    ++pace_sim_ticks_;
    pace_raw_verts_peak_ = std::max(pace_raw_verts_peak_, cur_snap_.raw_verts.size());
    if (prof_.enabled) {
        prof_.raw_verts += cur_snap_.raw_verts.size();
        prof_.flat_verts += cur_snap_.flat_verts.size();
    }
    if (have_gpu_frame && frame_had_3d_ && !guest_incomplete_) {
        publish_native_scene(guest_flip, now);
    } else {
        // These ticks bypass publish_native_scene and its rejection counters.
        if (pace_trace_) {
            const char *reason = guest_incomplete_ ? "incomplete" : (have_gpu_frame ? "no_3d" : "no_gpu_frame");
            count_pace_fallback(reason);
        }
        discard_native_scene();
    }
    cur_snap_.clear();
    cur_raw_batch_start_ = 0;
    const bool stall_active = test_render_stall_ms_ > 0 && last_present_wall_.time_since_epoch().count() != 0 &&
                              (now - last_present_wall_) < std::chrono::milliseconds(test_render_stall_ms_);
    if (guest_incomplete_) {
        last_shown_slot_ = 0;
        if (incomplete_frames_++ < 8u)
            std::fprintf(stderr, "[vk] discarded incomplete guest scene %llu\n",
                         static_cast<unsigned long long>(frame_number_));
    } else if (stall_active) {
        ++pace_stall_skips_;
    } else if (native_scene_pending_) {
        // The consumer activates the scene on its next render opportunity.
    } else if ((guest_unlit_ || last_shown_unlit_) && unlit_holds_ < 4) {
        // The native renderer was to replace this frame's 3D, so its lighting was skipped, but the scene could not
        // be published (or the frame only redraws the HUD over it): keep the last native frame on screen rather
        // than show the unlit guest copy. Capped, so a screen that never clears still appears.
        ++unlit_holds_;
    } else {
        unlit_holds_ = 0;
        if (it != targets_.end()) {
            maybe_save_vk_snapshot(it->second.color,
                                   std::min(480u, it->second.width) * static_cast<std::uint32_t>(scale_),
                                   std::min(272u, it->second.height) * static_cast<std::uint32_t>(scale_));
        }
        present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_, shown_source);
    }


    submit_recorded_without_present();
    last_menu_draw_ = now;
    if (frame_had_3d_) {
        last_light_in_ = cur_light_in_;
    } else {
        // Loading screen / area transition (e.g. Swamp Area 5 -> Area 6): reset static ground-mist floor!
        lighting_.reset_froxel_history();
        if (native_lighting_) native_lighting_->reset_display_history();
        native_shadows_.area = 0u;
    }
    cur_vfx_lights_.clear();
    cur_shadow_verts_.clear();
    cur_shadow_batches_.clear();
    cur_shadow_sources_.clear();
    cur_rt_static_verts_.clear();
    cur_rt_static_batches_.clear();
    cur_rt_static_albedo_.clear();
    cur_rt_dyn_verts_.clear();
    cur_shadow_batch_start_ = 0u;
    cur_rt_static_batch_start_ = 0u;
    has_cur_view_mat_ = false;
    if (!vote_before_native) lighting_.end_frame_zone_vote();
    reset_main_raster_state();
    cur_light_in_ = vk::LightingFrameInput{};
    frame_tex_cache_.clear();
    if ((frame_number_ % 60u) == 0u) {
        if (pack_streamer_.trim_vram(ctx_, descriptors_, frame_number_,
                                     leased_scene_textures())) {
            pack_cache_.clear();
        }
    }
    apply_live_scale();
    apply_live_fps();

    if (pace_trace_ && pace_sim_ticks_ >= 30u) {
        const auto pnow = std::chrono::steady_clock::now();
        const double sec = std::chrono::duration<double>(pnow - pace_window_start_).count();
        auto &gaps = pace_gaps_us_;
        const auto gap_at = [&gaps](double q) -> std::uint32_t {
            if (gaps.empty()) return 0u;
            const auto nth = gaps.begin() + static_cast<std::ptrdiff_t>(q * static_cast<double>(gaps.size() - 1u));
            std::nth_element(gaps.begin(), nth, gaps.end());
            return *nth;
        };
        // Share of intervals within 0.8 ms of one or two 59.94 Hz refreshes: a sign of vsync-locked cadence.
        const auto locked = std::count_if(gaps.begin(), gaps.end(), [](std::uint32_t gap) {
            return (gap > 15883u && gap < 17483u) || (gap > 32567u && gap < 34167u);
        });
        const double harmonic = gaps.empty() ? 0.0 : static_cast<double>(locked) / static_cast<double>(gaps.size());
        auto &scan = pace_scanout_gaps_us_;
        const auto scan_at = [&scan](double q) -> std::uint32_t {
            if (scan.empty()) return 0u;
            const auto nth = scan.begin() + static_cast<std::ptrdiff_t>(q * static_cast<double>(scan.size() - 1u));
            std::nth_element(scan.begin(), nth, scan.end());
            return *nth;
        };
        const auto abs_p95 = [](std::vector<std::int32_t> &v) -> std::uint32_t {
            if (v.empty()) return 0u;
            const auto mid = v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2u);
            std::nth_element(v.begin(), mid, v.end());
            const auto median = *mid;
            for (auto &x : v) x = std::abs(x - median);
            const auto nth = v.begin() + static_cast<std::ptrdiff_t>(0.95 * static_cast<double>(v.size() - 1u));
            std::nth_element(v.begin(), nth, v.end());
            return static_cast<std::uint32_t>(*nth);
        };
        // Spread (p95 distance from the median) of display minus content time.
        const auto content_spread = abs_p95(pace_content_us_);
        // How far each content step on screen is from the time it was shown for.
        auto &steps = pace_step_error_us_;
        for (auto &x : steps) x = std::abs(x);
        const auto step_at = [&steps](double q) -> std::int32_t {
            if (steps.empty()) return 0;
            const auto nth = steps.begin() + static_cast<std::ptrdiff_t>(q * static_cast<double>(steps.size() - 1u));
            std::nth_element(steps.begin(), nth, steps.end());
            return *nth;
        };
        std::string fallbacks; // why scenes were not drawn natively: reason:count,...
        for (const auto &[name, count] : pace_fallbacks_) {
            if (name) (fallbacks += fallbacks.empty() ? "" : ",").append(name).append(":").append(std::to_string(count));
        }
        std::fprintf(stderr,
                     "[vk][pace] guestSceneFPS=%.2f queuedFPS=%.2f guestScenes=%llu presents=%llu "
                     "stallSkips=%llu taggedDraws=%llu target=%d frame_gen=%d guest_presents=%u native_presents=%u "
                     "native_camera_presents=%u interp_presents=%u repeats=%u overlays=%u "
                     "acquire_retries=%u present_retries=%u raw_bytes=%zu flat_bytes=%zu "
                     "area=%u gap_p50_us=%u gap_p95_us=%u gap_p99_us=%u harmonic=%.2f fallbacks=%s "
                     "scanouts=%zu scanout_p50_us=%u scanout_p95_us=%u scanout_p99_us=%u unlit_guest=%u "
                     "content_spread_us=%u step_error_p50_us=%d step_error_p95_us=%d step_error_p99_us=%d "
                     "steps=%zu steps_back=%u steps_held=%u display_latency_us=%lld "
                     "wait_shared=%u wait_native=%u wait_other=%u guest_gpu_ms=%.1f "
                     "pair_eligible=%u pair_matched=%u pair_vertex=%u pair_bone=%u pair_late=%u "
                     "raw_verts_peak=%zu\n",
                     sec > 0.0 ? static_cast<double>(pace_sim_ticks_) / sec : 0.0,
                     sec > 0.0 ? static_cast<double>(pace_presents_) / sec : 0.0,
                     static_cast<unsigned long long>(pace_sim_ticks_),
                     static_cast<unsigned long long>(pace_presents_),
                     static_cast<unsigned long long>(pace_stall_skips_),
                     static_cast<unsigned long long>(pace_tagged_draws_),
                     pacer_.fps_limit(), native_fg_,
                     pace_samples_[static_cast<std::size_t>(SampleKind::Guest)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Native)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::NativeCamera)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Interpolated)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Repeat)],
                     pace_samples_[static_cast<std::size_t>(SampleKind::Overlay)],
                     pace_acquire_retries_, pace_present_retries_,
                     pace_raw_bytes_, pace_flat_bytes_, pace_area_,
                     gap_at(0.50), gap_at(0.95), gap_at(0.99), harmonic, fallbacks.empty() ? "none" : fallbacks.c_str(),
                     scan.size(), scan_at(0.50), scan_at(0.95), scan_at(0.99), pace_unlit_guest_,
                     content_spread, step_at(0.50), step_at(0.95), step_at(0.99), steps.size(), pace_steps_back_,
                     pace_steps_held_, static_cast<long long>(native_display_latency_ns_ / 1000),
                     pace_wait_shared_, pace_wait_native_, pace_wait_other_, guest_gpu_ms_,
                     pace_pair_eligible_, pace_pair_matched_, pace_pair_vertex_, pace_pair_bone_, pace_pair_late_,
                     pace_raw_verts_peak_);
        pace_raw_verts_peak_ = 0;
        pace_pair_eligible_ = pace_pair_matched_ = pace_pair_vertex_ = pace_pair_bone_ = pace_pair_late_ = 0;
        guest_gpu_ms_ = 0.0;
        pace_wait_shared_ = pace_wait_native_ = pace_wait_other_ = 0;
        pace_content_us_.clear();
        steps.clear();
        pace_steps_back_ = pace_steps_held_ = 0;
        pace_unlit_guest_ = 0;
        std::fflush(stderr);
        pace_gaps_us_.clear();
        pace_scanout_gaps_us_.clear();
        pace_fallbacks_.fill({});
        pace_sim_ticks_ = 0;
        pace_presents_ = 0;
        pace_stall_skips_ = 0;
        pace_tagged_draws_ = 0;
        pace_samples_.fill(0);
        pace_acquire_retries_ = pace_present_retries_ = 0;
        pace_raw_bytes_ = pace_flat_bytes_ = 0;
        pace_window_start_ = pnow;
    }

    if (prof_.enabled) {
        ++prof_.frames;
        if (want_vk_effect(LiveSettings::kVkEffectWaterReflections)) ++prof_.water_enabled_frames;
        if (prof_.frames >= 30u) {
            const auto pnow = std::chrono::steady_clock::now();
            const double sec = std::chrono::duration<double>(pnow - prof_.window_start).count();
            const double inv_f = 1.0 / static_cast<double>(prof_.frames);
            const double ms = 1e-6 * inv_f;
            std::fprintf(stderr,
                "[vk][prof] gameFPS=%.1f draws=%.0f batches=%.0f rawV=%.0f flatV=%.0f texHit=%.0f texMiss=%.0f packQ=%.0f staticHit=%llu staticMiss=%llu | "
                "apply=%.2fms batch=%.2fms drawStart=%.2fms match=%.2fms upRaw=%.2fms interp=%.2fms(%.1fx) light=%.2fms waitGPU=%.2fms acq=%.2fms pres=%.2fms waterFrames=%u/%u waterBatches=%u reflectReplay=%u reflectSkinned=%u\n",
                sec > 0.0 ? static_cast<double>(prof_.frames) / sec : 0.0,
                static_cast<double>(prof_.draws) * inv_f,
                static_cast<double>(prof_.batches) * inv_f,
                static_cast<double>(prof_.raw_verts) * inv_f,
                static_cast<double>(prof_.flat_verts) * inv_f,
                static_cast<double>(prof_.tex_hits) * inv_f,
                static_cast<double>(prof_.tex_misses) * inv_f,
                static_cast<double>(prof_.pack_queries) * inv_f,
                static_cast<unsigned long long>(static_cache_hits_),
                static_cast<unsigned long long>(static_cache_misses_),
                static_cast<double>(prof_.apply_ns) * ms,
                static_cast<double>(prof_.batch_ns) * ms,
                static_cast<double>(prof_.draw_start_ns) * ms,
                static_cast<double>(prof_.match_ns) * ms,
                static_cast<double>(prof_.up_raw_ns) * ms,
                static_cast<double>(prof_.interp_ns) * ms,
                static_cast<double>(prof_.interp_calls) * inv_f,
                static_cast<double>(prof_.light_ns) * ms,
                static_cast<double>(prof_.wait_gpu_ns) * ms,
                static_cast<double>(prof_.acq_ns) * ms,
                static_cast<double>(prof_.pres_ns) * ms,
                prof_.water_enabled_frames, static_cast<unsigned>(prof_.frames), prof_.water_batches,
                prof_.reflection_replay_batches, prof_.reflection_replay_skinned);
            auto report_ring = [](auto &frames, const char *name, vk::MappedRingBuffer FrameSlice::*member) {
                std::size_t peak = 0;
                std::size_t capacity = 0;
                unsigned failures = 0;
                for (auto &frame : frames) {
                    auto &ring = frame.*member;
                    peak = std::max(peak, ring.peak);
                    capacity = std::max(capacity, ring.total_capacity());
                    failures += ring.failures;
                    ring.peak = ring.used();
                    ring.failures = 0;
                }
                std::fprintf(stderr, " %s=%zu/%zu failures=%u", name, peak, capacity, failures);
            };
            std::fprintf(stderr, "[vk][rings] droppedVertexBatches=%u repeatedTransformFrames=%u",
                         prof_.dropped_vertex_batches, prof_.repeated_transform_frames);
            report_ring(frames_, "vertices", &FrameSlice::vertices);
            report_ring(frames_, "params", &FrameSlice::params);
            report_ring(frames_, "staging", &FrameSlice::staging);
            std::fprintf(stderr, "\n[vk][native-rings] incompleteFrames=%u", incomplete_frames_);
            report_ring(native_frames_, "vertices", &FrameSlice::vertices);
            report_ring(native_frames_, "params", &FrameSlice::params);
            report_ring(native_frames_, "staging", &FrameSlice::staging);
            std::fputc('\n', stderr);
            std::fflush(stderr);
            prof_ = ProfStats{};
            prof_.enabled = true;
            prof_.window_start = pnow;
        }
    }
}

} // namespace vkimpl

using vkimpl::VkBackend;

std::unique_ptr<gpu::Backend> make_vk_backend(SDL_Window *window, int scale, psprecomp::GuestMemory &memory,
                                              bool smooth_textures, OverlayImage *overlay, int target_fps,
                                              LiveSettings *live) {
    auto backend = std::make_unique<VkBackend>(window, scale, memory, smooth_textures, overlay, target_fps, live);
    if (!backend->init()) return nullptr;
    return backend;
}

} // namespace mhf::psp
