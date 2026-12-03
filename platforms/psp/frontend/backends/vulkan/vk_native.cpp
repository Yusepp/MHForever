// Native render clock: retained scene publication, sampling and the native render worker.

#include "vk_backend_impl.hpp"

namespace mhf::psp::vkimpl {

void VkBackend::prepare_native_draws(const InterpSnapshot &scene, std::vector<PreparedDraw> &draws, bool trace) {
    const auto &summaries = scene.summaries;
    const auto &starts = scene.draw_raw_start;
    const auto &counts = scene.draw_raw_count;
    draws.resize(summaries.size());
    std::uint32_t shared_deform_bits;
    std::size_t active = 0, camera_eligible = 0;
    std::memcpy(&shared_deform_bits, &kMaxDeformShared, sizeof(float));
    for (std::size_t i = 0; i < summaries.size(); ++i) {
        auto &draw = draws[i];
        draw.active = i < counts.size() && counts[i] != 0u;
        if (!draw.active) continue;
        if (trace) {
            ++active;
            camera_eligible += summaries[i].eligible;
        }
        draw.old_start = i < starts.size() ? starts[i] : 0u;
        draw.new_start = 0u;
        draw.max_deform_bits = shared_deform_bits;
        draw.has_partner = draw.has_rigid = draw.follow_cam = draw.has_vertex_pair = draw.proj_differs = false;
        // Native samples already have a camera transform and never match a second draw.
        draw.has_inv_world_old = interpolation::affine_inverse(summaries[i].world, draw.inv_world_old);
    }
    if (trace)
        std::fprintf(stderr,
                     "[vk][native-transform-scan] scene=%llu summaries=%zu inactive=%zu "
                     "camera_eligible=%zu other_active=%zu\n",
                     static_cast<unsigned long long>(scene.scene), summaries.size(), summaries.size() - active,
                     camera_eligible, active - camera_eligible);
}

// Pairs each eligible draw with the same draw in the active scene, the guest frame before it, so a native frame
// can draw it between the two: rigid parts by their blended transform, equal-sized skinned meshes vertex by
// vertex. Draws without a believable partner (spawned, swapped, teleported, resized) hold at the newest frame.
// Runs as a background job (native_pair_job_) between staging and activation; only the job touches the matcher.
std::uint64_t VkBackend::pair_native_draws(const InterpSnapshot &scene, const NativeCameraWindow &window) {
    const auto &previous = native_pair_active_;
    native_pair_counts_ = {};
    native_pair_results_.clear();
    if (!native_object_blend_ || window.endpoint_only || previous.scene + 1u != scene.scene ||
        previous.summaries.empty()) {
        native_matcher_.forget_motion();
        return 0;
    }
    for (std::size_t i = 0; i < scene.summaries.size(); ++i)
        native_pair_counts_[0] += scene.draw_raw_count[i] != 0u && scene.summaries[i].eligible;
    interpolation::Matrix inverse_previous;
    if (!interpolation::affine_inverse(window.previous.view, inverse_previous)) return 0;
    // Carries the previous frame's eye space into the current one.
    const auto camera = interpolation::multiply(window.current.view, inverse_previous);
    interpolation::CutThresholds thresholds{};
    thresholds.known_camera = &camera;
    const auto &matching = native_matcher_.match(previous.summaries, scene.summaries, thresholds);
    if (matching.cut) return 0;

    // One skinned instance of a mesh in both frames (monsters, the hunter, weapons) may deform further in a
    // tick than instanced herds, which keep the tighter guard against pairing neighbours.
    native_key_counts_.clear();
    for (const auto &draw : previous.summaries)
        if (draw.skinned) native_key_counts_[draw.key_hash] += 1u;
    for (const auto &draw : scene.summaries)
        if (draw.skinned) native_key_counts_[draw.key_hash] += 0x10000u;
    for (std::size_t old = 0; old < matching.newer_of.size(); ++old) {
        const auto partner = matching.newer_of[old];
        if (partner < 0 || static_cast<std::size_t>(partner) >= scene.summaries.size()) continue;
        const auto i = static_cast<std::size_t>(partner);
        const auto &current = scene.summaries[i];
        const auto &prior = previous.summaries[old];
        if (scene.draw_raw_count[i] == 0u || !current.eligible || current.skip_interp || prior.skip_interp) continue;
        ++native_pair_counts_[1];
        const auto count = scene.draw_raw_count[i];
        const bool vertex_pair = current.skinned && old < previous.draw_raw_count.size() &&
                                 previous.draw_raw_count[old] == count;
        // Scenery that stood still already follows the sampled camera; its origin shows it cheaply.
        if (!vertex_pair) {
            const auto &from = prior.eye_translation;
            bool still = true;
            for (std::size_t row = 0; still && row < 3u; ++row) {
                const float predicted = camera[row] * from[0] + camera[4u + row] * from[1] +
                                        camera[8u + row] * from[2] + camera[12u + row];
                still = std::fabs(predicted - current.eye_translation[row]) <= 1e-2f;
            }
            if (still) continue;
        }
        const auto prev_view = interpolation::multiply(camera, prior.view);
        const auto eye_new = interpolation::multiply(prev_view, prior.world);
        const auto eye_old = interpolation::multiply(current.view, current.world);
        if (!vertex_pair && std::ranges::equal(eye_old, eye_new, [](float a, float b) {
                return std::fabs(a - b) <= 1e-3f * std::max(1.0f, std::fabs(b));
            })) continue;
        auto &draw = native_pair_results_.emplace_back(static_cast<std::uint32_t>(i), PreparedDraw{}).second;
        draw.partner = old;
        draw.has_partner = true;
        draw.eye_old = eye_old;
        draw.eye_new = eye_new;
        draw.prev_view = prev_view;
        draw.has_rigid = interpolation::rigid_between(draw.eye_old, draw.eye_new, draw.rm);
        if (vertex_pair) {
            draw.new_start = previous.draw_raw_start[old];
            draw.has_vertex_pair = true;
            ++native_pair_counts_[2];
            const auto keys = native_key_counts_.find(current.key_hash);
            draw.unique_skin = keys != native_key_counts_.end() && keys->second == 0x00010001u;
        }
    }
    return previous.scene;
}

// A view evaluation from immutable eye, target and up inputs. Validate its
// endpoints against the game camera before applying it to a GE scene.
static std::optional<interpolation::Matrix> evaluate_render_camera(
    const RenderCameraInput &older, const RenderCameraInput &newer, float phase) {
    using Vec3 = std::array<float, 3>;
    const auto sample = [phase](const Vec3 &a, const Vec3 &b) {
        return Vec3{std::lerp(a[0], b[0], phase), std::lerp(a[1], b[1], phase), std::lerp(a[2], b[2], phase)};
    };
    const auto cross = [](const Vec3 &a, const Vec3 &b) {
        return Vec3{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
    };
    const auto normalize = [](Vec3 &v) {
        const float length = std::hypot(v[0], v[1], v[2]);
        if (!std::isfinite(length) || length < 1e-5f) return false;
        for (float &component : v) component /= length;
        return true;
    };
    const auto eye = sample(older.eye, newer.eye);
    const auto target = sample(older.target, newer.target);
    Vec3 back{eye[0] - target[0], eye[1] - target[1], eye[2] - target[2]};
    if (!normalize(back)) return std::nullopt;
    auto right = cross(sample(older.up, newer.up), back);
    if (!normalize(right)) return std::nullopt;
    const std::array basis{right, cross(back, right), back};
    auto view = interpolation::identity();
    for (std::size_t row = 0; row < basis.size(); ++row) {
        for (std::size_t column = 0; column < eye.size(); ++column) {
            view[column * 4u + row] = basis[row][column];
            view[12u + row] -= eye[column] * basis[row][column];
        }
    }
    return view;
}

void VkBackend::discard_native_scene() noexcept {
    if (native_scene_pending_) blend_newer_.clear();
    native_scene_pending_.reset();
    native_camera_window_.reset();
    native_test_deadline_ = {};
}

void VkBackend::publish_native_scene(std::uint64_t guest_flip, std::chrono::steady_clock::time_point now) {
    const auto previous_window = native_scene_pending_ ? std::optional{native_scene_pending_->window}
                                                       : native_camera_window_;
    const auto replaced = native_scene_pending_ ? blend_newer_.scene : 0u;
    const auto reject = [&](const char *reason) {
        native_last_publish_ok_ = false;
        discard_native_scene();
        // The newest guest frame cannot be drawn natively (cut, area change, loading, feedback...), so the
        // retained scene is outdated: it ends with its own window instead of staying drawable, with its texture
        // and buffer leases, while the guest moves on.
        if (native_camera_window_)
            native_camera_window_->expires = std::min(native_camera_window_->expires,
                                                      std::max(native_camera_window_->end, now));
        if (reason && pace_trace_) count_pace_fallback(reason);
        if (reason && native_camera_probe_ && pace_trace_ && guest_flip % 30u == 0u) {
            std::fprintf(stderr, "[vk][native-camera-check] flip=%llu world_list=%llu skipped=%s\n",
                         static_cast<unsigned long long>(guest_flip),
                         static_cast<unsigned long long>(world_list_flip_), reason);
        }
    };
    if (!native_camera_capture_ || !guest_flip || !interpolator_.ready()) return reject("mode");
    if (cur_snap_.unblendable) return reject("feedback");
    if (cur_snap_.raw_verts.empty() || cur_snap_.raw_verts.size() > interpolator_.max_in_vertices())
        return reject("geometry");
    if (effective_aa_mode() == LiveSettings::kAaTaa || live_->fsr_mode.load(std::memory_order_relaxed) != 0)
        return reject("post_settings");
    if (overlay_) {
        std::lock_guard lock(overlay_->mutex);
        if (overlay_->visible && overlay_->continuous) return reject("overlay");
    }
    NativeCameraWindow window{};
    const auto source = world_list_flip_;
    if (source == 0 || source + 1u != guest_flip) {
        reject("list_source");
        return;
    }
    {
        std::lock_guard lock(live_->semantic_mutex);
        const auto &cameras = live_->render_cameras;
        window.current = cameras[source % cameras.size()];
        window.previous = cameras[(source - 1u) % cameras.size()];
        const auto &roots = live_->render_actor_roots;
        window.current_root = roots[source % roots.size()];
        window.previous_root = roots[(source - 1u) % roots.size()];
        cur_snap_.scene_lights = live_->semantic_frame;
    }
    const auto &current = window.current;
    const auto &previous = window.previous;
    if (current.flip != source) return reject("camera_source");

    const auto view_matches = [](const RenderCameraInput &sample) {
        const auto view = evaluate_render_camera(sample, sample, 0.0f);
        if (!view) return false;
        for (std::size_t i = 0; i < view->size(); ++i) {
            const float tolerance = i >= 12u ? 0.1f : 0.002f;
            if (!(std::fabs((*view)[i] - sample.view[i]) <= tolerance)) return false;
        }
        return true;
    };
    const auto projection_matches = [&](const interpolation::DrawSummary &draw) {
        return draw.eligible && draw.actor_tag != 0 && std::equal(draw.projection.begin(), draw.projection.end(),
            current.projection.begin(), [](float a, float b) {
                return std::fabs(a - b) <= 0.0001f * std::max(1.0f, std::fabs(b));
            });
    };
    const bool endpoint_ok = !current.has_look_at || view_matches(current);
    const bool scene_ok = std::any_of(cur_snap_.summaries.begin(), cur_snap_.summaries.end(), projection_matches);
    const bool continuous = current.has_look_at && previous.has_look_at && previous.flip + 1u == source &&
                            current.area == previous.area && current.camera == previous.camera &&
                            current.projection == previous.projection && view_matches(previous);
    if (pace_trace_ && guest_flip % 30u == 0u) {
        std::fprintf(stderr, "[vk][native-camera-check] flip=%llu area=%u endpoint=%d projection=%d look_at=%d continuous=%d\n",
                     static_cast<unsigned long long>(guest_flip), static_cast<unsigned>(current.area),
                     endpoint_ok, scene_ok, current.has_look_at, continuous);
    }
    if (!endpoint_ok || !scene_ok || !interpolation::affine_inverse(current.view, window.inverse_current))
        return reject(nullptr);
    const auto &root = window.current_root;
    if (root.flip == source && root.area == current.area && root.actor) {
        window.root_draws = std::count_if(cur_snap_.summaries.begin(), cur_snap_.summaries.end(), [&](const auto &draw) {
            return draw.eligible && draw.skin_actor == root.actor;
        });
    }

    window.endpoint_only = !continuous;
    if (continuous) {
        interpolation::RigidMotion motion{};
        if (!interpolation::rigid_between(previous.view, current.view, motion)) return reject("camera_motion");
        const auto angle = interpolation::rotation_angle_degrees(previous.view, current.view);
        const auto distance = std::hypot(motion.translation[0], motion.translation[1], motion.translation[2]);
        const interpolation::CutThresholds cut{};
        if (angle > cut.max_camera_angle_degrees || distance > cut.max_camera_distance) return reject("cut");
        window.stationary = angle < 0.005f && distance < 0.05f;
    }

    const auto period = std::chrono::microseconds(pacer_.tick_period_us());
    window.start = now;
    if (previous_window && previous_window->current.flip + 1u == current.flip &&
        previous_window->current.area == current.area && previous_window->current.camera == current.camera) {
        // Keep the camera clock continuous across normal publication jitter. Reset on
        // large delays so recovery does not keep sampling an outdated timeline.
        const auto offset = std::chrono::duration_cast<std::chrono::microseconds>(now - previous_window->end);
        if (offset > -period / 2 && offset < period / 2) {
            window.start = previous_window->end + std::clamp(offset, std::chrono::microseconds(-500),
                                                            std::chrono::microseconds(500));
        }
    }
    window.end = window.start + period;
    // Camera phase can reach its endpoint while the retained scene remains drawable.
    window.expires = native_retain_scene_ ? std::chrono::steady_clock::time_point::max()
                                         : std::max(window.end, now + period) + period / 2;
    cur_snap_.lighting_zone = lighting_.active_zone();
    if (native_camera_window_) {
        auto &active = *native_camera_window_;
        if (native_retain_scene_ && active.current.flip + 1u == current.flip &&
            active.current.area == current.area && active.current.camera == current.camera &&
            active.current.projection == current.projection &&
            blend_older_.width == cur_snap_.width && blend_older_.height == cur_snap_.height &&
            blend_older_.lighting_zone == cur_snap_.lighting_zone) {
            // Hold at most through the adjacent window. Superseding that pending
            // scene cannot extend the lifetime of the active capture.
            active.expires = std::min(active.expires, window.end);
        } else {
            native_camera_window_.reset();
        }
    }
    if (native_scene_pending_) blend_newer_.clear();
    std::swap(blend_newer_, cur_snap_);
    native_scene_pending_ = NativeScenePublication{std::move(window), now, guest_flip};
    pace_area_ = native_scene_pending_->window.current.area;
    native_last_publish_ok_ = true;
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-admission] event=publish scene=%llu host_us=%lld area=%u\n",
                     static_cast<unsigned long long>(blend_newer_.scene), render_trace_us(std::chrono::steady_clock::now()),
                     static_cast<unsigned>(native_scene_pending_->window.current.area));
    if (pace_trace_ && (guest_flip % 30u == 0u || replaced))
        std::fprintf(stderr, "[vk][native-scene-publish] scene=%llu flip=%llu replaced=%llu textures=%zu active=%llu\n",
                     static_cast<unsigned long long>(blend_newer_.scene), static_cast<unsigned long long>(guest_flip),
                     static_cast<unsigned long long>(replaced), blend_newer_.texture_slots.count(),
                     static_cast<unsigned long long>(native_camera_window_ ? blend_older_.scene : 0u));
}

VkBackend::NativePoseEndpoint::NativePoseEndpoint(const NativeCameraWindow &window, const InterpSnapshot &scene) {
    const auto &root = window.current_root;
    if (root.pose && scene.skin_palette_actor == root.actor && !scene.skin_palette_conflict &&
        !scene.skin_triangles.empty()) {
        pose = root.pose;
        palette_nodes = scene.skin_palette_nodes;
    }
}

void VkBackend::NativePoseEndpoint::sample() {
    if (!pose) return;
    for (unsigned node = 0; node < nodes.size(); ++node) {
        if (palette_nodes.test(node)) nodes[count++] = static_cast<std::uint8_t>(node);
    }
    sampled = pose->sample(1.0f, std::span(nodes).first(count), std::span(matrices).first(count));
}

void VkBackend::NativePoseEndpoint::apply(NativeCameraWindow &window, const InterpSnapshot &scene, bool trace) const {
    if (!pose) return;
    bool matches = sampled;
    for (unsigned i = 0; matches && i < count; ++i)
        matches = matrices[i] == scene.skin_palette[nodes[i]].m;
    if (matches) {
        std::copy_n(nodes.data(), count, window.pose_nodes.data());
        window.pose_node_count = count;
    }
    if (trace)
        std::fprintf(stderr, "[vk][native-pose-source] scene=%llu nodes=%u endpoint_ok=%d\n",
                     static_cast<unsigned long long>(scene.scene), count, matches);
}

void VkBackend::check_native_actor_coverage(NativeCameraWindow &window, const InterpSnapshot &scene, bool trace) {
    const auto &root = window.current_root;
    if (!root.actor || !root.draw_tag) return;
    std::size_t covered = 0, unbound_skin = 0, unbound_rigid = 0;
    auto triangle = scene.skin_triangles.begin();
    for (std::size_t i = 0; i < scene.summaries.size(); ++i) {
        const auto &draw = scene.summaries[i];
        if (!draw.eligible || (draw.actor_tag != root.draw_tag && draw.skin_actor != root.actor)) continue;
        const auto count = scene.draw_raw_count[i];
        if (count == 0u && draw.primitive >= 3u && draw.primitive <= 5u) continue;
        const auto start = scene.draw_raw_start[i];
        while (triangle != scene.skin_triangles.end() && triangle->raw_start < start) ++triangle;
        const auto first = triangle;
        while (triangle != scene.skin_triangles.end() && triangle->raw_start < start + count) ++triangle;
        const bool full = first != triangle && static_cast<std::size_t>(triangle - first) * 3u == count &&
                          first->raw_start == start && (triangle - 1)->raw_start == start + count - 3u;
        bool has_palette = draw.skin_slots != 0u;
        for (unsigned slot = 0; has_palette && slot < draw.skin_nodes.size(); ++slot) {
            if ((draw.skin_slots & (1u << slot)) != 0u)
                has_palette = scene.skin_palette_nodes.test(draw.skin_nodes[slot]);
        }
        if (draw.skinned && draw.skin_actor == root.actor && draw.actor_tag == root.draw_tag && full && has_palette) {
            ++covered;
        } else if (draw.skinned) {
            ++unbound_skin;
        } else {
            ++unbound_rigid;
        }
    }
    window.actor_coverage = covered != 0u && unbound_skin == 0u && unbound_rigid == 0u;
    window.shadow_coverage = std::ranges::none_of(scene.actor_shadow_ranges, [&](const auto &range) {
        if (range.actor != root.actor) return false;
        if (range.raw_start == UINT32_MAX || range.draw >= scene.summaries.size() ||
            !scene.summaries[range.draw].eligible) return true;
        const auto start = scene.draw_raw_start[range.draw];
        const auto count = scene.draw_raw_count[range.draw];
        return range.raw_start < start || range.raw_start - start + range.end - range.begin > count;
    });
    if (trace)
        std::fprintf(stderr, "[vk][native-actor-scope] scene=%llu covered=%zu unbound_skin=%zu unbound_rigid=%zu "
                             "complete=%d shadow_complete=%d\n",
                     static_cast<unsigned long long>(scene.scene), covered, unbound_skin, unbound_rigid,
                     window.actor_coverage, window.shadow_coverage);
}

bool VkBackend::activate_native_scene() {
    // The active scene's endpoint is where the pending one starts: keep drawing it while the pairing job finishes
    // (staging usually precedes activation by about a millisecond), up to a few milliseconds.
    if (recording_on_native_worker_ && native_pair_job_.valid() && native_camera_window_ &&
        std::chrono::steady_clock::now() < native_camera_window_->expires &&
        std::chrono::steady_clock::now() - native_pair_launched_ < std::chrono::milliseconds(3) &&
        native_pair_job_.wait_for(std::chrono::seconds(0)) != std::future_status::ready) {
        if (pace_trace_ && native_pair_deferred_ != native_pair_launched_) ++pace_pair_late_;
        native_pair_deferred_ = native_pair_launched_;
        return false;
    }
    const int slot = recording_on_native_worker_ ? -1
                                                : pick_ready_raw_slot(native_camera_window_ ? raw_old_slot_ : -1, -1);
    if (recording_on_native_worker_ ? native_raw_scene_ != blend_newer_.scene : slot < 0) return false;
    const auto publication = std::exchange(native_scene_pending_, std::nullopt);
    const bool ready = recording_on_native_worker_ ? native_raw_ready_
                                                   : upload_snap_raw(raw_ring_[slot], blend_newer_.raw_verts, true);
    if (!ready) {
        blend_newer_.clear();
        native_camera_window_.reset();
        if (ready_displays_.empty() && last_shown_slot_ != 0)
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                             {SampleKind::Guest, last_shown_scene_});
        return false;
    }
    raw_old_slot_ = slot;
    raw_new_slot_ = -1;
    if (slot >= 0) raw_next_slot_ = (slot + 1) % 3;
    std::uint64_t paired_scene = 0u;
    if (native_pair_job_.valid()) {
        paired_scene = native_pair_job_.get();
        if (native_pair_staged_.scene != blend_newer_.scene) paired_scene = 0u;
        if (paired_scene && pace_trace_) {
            pace_pair_eligible_ += native_pair_counts_[0];
            pace_pair_matched_ += native_pair_counts_[1];
            pace_pair_vertex_ += native_pair_counts_[2];
        }
    }
    if (recording_on_native_worker_ && native_stage_ahead_) {
        // Rotate: the active raw buffer becomes the previous scene's, the staged one active, and the oldest one
        // (no longer read once its last frame retires) the next staging buffer.
        std::swap(native_raw_prev_, native_raw_);
        std::swap(native_raw_, native_raw_staging_);
        native_raw_prev_scene_ = native_pair_active_.scene;
        if (native_actor_motion_trace_) native_pair_prior_raw_.swap(native_pair_active_.raw_verts);
        std::swap(native_pair_active_, native_pair_staged_);
        if (native_pair_active_.scene != blend_newer_.scene) native_pair_active_.scene = 0u;
    } else if (recording_on_native_worker_ && native_retain_scene_) {
        std::swap(native_raw_, native_raw_staging_);
    }
    std::swap(blend_older_, blend_newer_);
    blend_newer_.clear();
    native_camera_window_ = publication->window;
    auto &retained = *native_camera_window_;
    const auto guest_flip = publication->guest_flip;
    const auto &scene = blend_older_;
    if (recording_on_native_worker_) {
        prepared_draws_.swap(pending_native_draws_);
        native_pair_scene_ = paired_scene;
        if (paired_scene) {
            const auto shared = std::bit_cast<std::uint32_t>(kMaxDeformShared);
            const auto unique = std::bit_cast<std::uint32_t>(600.0f); // as frame generation's unique skinned meshes
            for (auto &[index, pair] : native_pair_results_) {
                if (index >= prepared_draws_.size() || !prepared_draws_[index].active) continue;
                auto &draw = prepared_draws_[index];
                draw.partner = pair.partner;
                draw.has_partner = true;
                draw.has_rigid = pair.has_rigid;
                draw.rm = pair.rm;
                draw.eye_old = pair.eye_old;
                draw.eye_new = pair.eye_new;
                draw.prev_view = pair.prev_view;
                draw.has_vertex_pair = pair.has_vertex_pair;
                draw.unique_skin = pair.unique_skin;
                if (pair.has_vertex_pair) {
                    draw.new_start = pair.new_start;
                    draw.max_deform_bits = pair.unique_skin ? unique : shared;
                }
            }
        }
    } else {
        prepare_native_draws(scene, prepared_draws_);
        native_pair_scene_ = 0u;
        NativePoseEndpoint endpoint(retained, scene);
        endpoint.sample();
        endpoint.apply(retained, scene, pace_trace_ && guest_flip % 30u == 0u);
        if (native_skin_capture_) check_native_actor_coverage(retained, scene, pace_trace_ && guest_flip % 30u == 0u);
    }
    if (native_shadows_.area != retained.current.area) {
        native_shadows_.area = retained.current.area;
        native_shadows_.rt.reset_zone_cache();
        native_shadows_.rt.invalidate();
        native_shadows_.sun.invalidate();
        native_shadows_.rt_scene = native_shadows_.sun_scene = 0u;
    }
    if (native_lighting_) {
        if (native_lighting_area_ != retained.current.area) {
            native_lighting_->reset_display_history();
            native_lighting_area_ = retained.current.area;
        }
        native_lighting_->set_scene_environment(scene.lighting_zone, scene.light_in);
    }
    if (!recording_on_native_worker_ && pace_trace_ && native_skin_capture_ && guest_flip % 30u == 0u)
        trace_native_skin_parity(scene);
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-admission] event=activate scene=%llu host_us=%lld\n",
                     static_cast<unsigned long long>(scene.scene), render_trace_us(std::chrono::steady_clock::now()));
    if (pace_trace_ && guest_flip % 30u == 0u) {
        const auto age = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - publication->published_at);
        std::fprintf(stderr, "[vk][native-scene-activate] scene=%llu flip=%llu publication_age_us=%lld "
                             "lighting_isolated=%d zone=%d\n",
                     static_cast<unsigned long long>(scene.scene), static_cast<unsigned long long>(guest_flip),
                     static_cast<long long>(age.count()), native_lighting_ != nullptr, scene.lighting_zone);
    }
    return true;
}

void VkBackend::trace_native_skin_parity(const InterpSnapshot &scene) {
    unsigned matched = 0, mismatches = 0, missing = 0;
    float max_position_error = 0.0f;
    float max_normal_error = 0.0f;
    std::uint32_t last_draw = UINT32_MAX;
    gpu::Matrix43 world;
    std::array<const gpu::Matrix43 *, 8> bones{};
    bool bound = false;
    for (const auto &triangle : scene.skin_triangles) {
        const auto draw_index = scene.raw_verts[triangle.raw_start].draw_idx;
        if (draw_index != last_draw) {
            last_draw = draw_index;
            const auto &draw = scene.summaries[draw_index];
            bound = draw.skin_actor == scene.skin_palette_actor && !scene.skin_palette_conflict;
            for (unsigned column = 0; column < 4u; ++column) {
                std::copy_n(draw.world.begin() + column * 4u, 3u, world.m.begin() + column * 3u);
            }
            for (unsigned slot = 0; slot < bones.size(); ++slot) {
                const auto node = draw.skin_nodes[slot];
                bones[slot] = nullptr;
                if ((draw.skin_slots & (1u << slot)) == 0u) continue;
                if (scene.skin_palette_nodes.test(node)) bones[slot] = &scene.skin_palette[node];
                else bound = false;
            }
        }
        if (!bound) {
            missing += 3u;
            continue;
        }
        for (unsigned vertex = 0; vertex < 3u; ++vertex) {
            const auto &native = scene.raw_verts[triangle.raw_start + vertex];
            const auto pose = gpu::skin_world_vertex(triangle.vertices[vertex], world, bones);
            bool same = true;
            for (unsigned axis = 0; axis < 3u; ++axis) {
                const float position_error = std::abs(native.world_pos[axis] - pose.position[axis]);
                const float normal_error = std::abs(native.world_normal[axis] - pose.normal[axis]);
                same &= position_error <= 0.01f && normal_error <= 0.002f;
                max_position_error = std::max(max_position_error, position_error);
                max_normal_error = std::max(max_normal_error, normal_error);
            }
            if (same) ++matched;
            else ++mismatches;
        }
    }
    std::fprintf(stderr, "[vk][native-skin] scene=%llu bones=%zu matched=%u mismatches=%u missing=%u "
                         "position_error=%.6f normal_error=%.6f conflict=%d\n",
                 static_cast<unsigned long long>(scene.scene), scene.skin_palette_nodes.count(),
                 matched, mismatches, missing, static_cast<double>(max_position_error),
                 static_cast<double>(max_normal_error), scene.skin_palette_conflict);
}

const char *VkBackend::guest_recording_blocker() const {
    // A published scene holds immutable texture leases and rejects RTT/killcam inputs.
    // The guest may still own the next signal for staging, readback or retired resources.
    if (!native_keep_guest_recording_ || !native_camera_capture_ || pacer_.decoupled()) return "mode";
    if (const char *reason = frames_[frame_slot_].ordered_submit_reason) return reason;
    if (pending_vram_rb_.active && pending_vram_rb_.timeline_value > ctx_.graphics_timeline_value) return "readback";
    if (cur_snap_.unblendable || deferred_display_ || !ready_displays_.empty() || pending_present_) return "guest_fallback";
    if (swapchain_dirty_ || test_texture_trim_pending_ || test_pack_trim_pending_) return "maintenance";
    if ((lighting_.ready() && !native_lighting_) ||
        (sun_shadows_.ready() && !native_shadows_.sun.ready()) ||
        (rt_shadows_.ready() && !native_shadows_.rt.ready())) return "shared_effects";
    if (effective_aa_mode() == LiveSettings::kAaTaa ||
        live_->fsr_mode.load(std::memory_order_relaxed) != 0 ||
        live_->snap_request_frame.load(std::memory_order_relaxed) != 0) return "post_settings";
    if (overlay_) {
        std::lock_guard lock(overlay_->mutex);
        if (overlay_->visible && overlay_->continuous) return "menu_blur";
    }
    return nullptr;
}

void VkBackend::render_native_camera(std::chrono::steady_clock::time_point now) {
    if (!native_camera_window_ || now >= native_camera_window_->expires || now < present_retry_ ||
        !gpu_frame_slot_ready(true)) return;
    const auto cpu_start = frame_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (recording_on_native_worker_ && native_gpu_sample_seq_ != 0u) {
        struct Timestamp { std::uint64_t ticks, available; };
        std::array<Timestamp, kGpuTimestampCount + vk::LightingGpuTiming::query_count> times{};
        const auto result = vkGetQueryPoolResults(ctx_.device, native_gpu_queries_, 0, native_gpu_query_count(),
                                                  sizeof(times), times.data(), sizeof(Timestamp),
                                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if ((result == VK_SUCCESS || result == VK_NOT_READY) &&
            times[kGpuFrameBegin].available && times[kGpuFrameEnd].available) {
            const auto elapsed_us = [&](std::uint32_t begin, std::uint32_t end) -> double {
                if (!times[begin].available || !times[end].available) return -1.0;
                const auto ticks = (times[end].ticks - times[begin].ticks) & native_gpu_mask_;
                return ticks * native_gpu_ns_per_tick_ / 1000.0;
            };
            const auto seq = static_cast<unsigned long long>(native_gpu_sample_seq_);
            std::fprintf(stderr, "[vk][native-gpu] seq=%llu draw_us=%.2f placement_us=%.2f\n",
                         seq, elapsed_us(kGpuFrameBegin, kGpuFrameEnd), elapsed_us(kGpuPlacementBegin, kGpuPlacementEnd));
            if (native_pass_timing_) {
                const auto post_end = elapsed_us(kGpuFrameBegin, kGpuPostEnd);
                const auto scene_end = elapsed_us(kGpuFrameBegin, kGpuSceneEnd);
                const bool post_in_scene = post_end >= 0.0 && scene_end >= post_end;
                std::fprintf(stderr, "[vk][native-gpu-passes] seq=%llu shadow_us=%.2f scene_span_us=%.2f "
                                     "water_us=%.2f soft_depth_us=%.2f post_us=%.2f post_in_scene=%d scene_tail_us=%.2f\n",
                             seq, elapsed_us(kGpuShadowBegin, kGpuSceneBegin), elapsed_us(kGpuSceneBegin, kGpuSceneEnd),
                             elapsed_us(kGpuWaterBegin, kGpuWaterEnd), elapsed_us(kGpuSoftDepthBegin, kGpuSoftDepthEnd),
                             elapsed_us(kGpuPostBegin, kGpuPostEnd), post_in_scene,
                             post_in_scene ? scene_end - post_end : -1.0);
            }
            if (native_lighting_timing_) {
                using Timing = vk::LightingGpuTiming;
                const Timing timing{native_gpu_queries_, kGpuTimestampCount};
                const auto pass_us = [&](Timing::Pass pass) {
                    return elapsed_us(timing.index(pass, false), timing.index(pass, true));
                };
                std::fprintf(stderr, "[vk][native-gpu-lighting] seq=%llu froxel_us=%.2f gather_us=%.2f exposure_us=%.2f "
                                     "denoise_us=%.2f composite_us=%.2f weather_vfx_us=%.2f fire_us=%.2f "
                                     "weather_particles_us=%.2f fxaa_us=%.2f\n",
                             seq, pass_us(Timing::Froxel), pass_us(Timing::Gather), pass_us(Timing::Exposure),
                             pass_us(Timing::Denoise), pass_us(Timing::Composite), pass_us(Timing::Weather),
                             pass_us(Timing::Fire), pass_us(Timing::WeatherParticles), pass_us(Timing::Fxaa));
                std::fprintf(stderr, "[vk][native-gpu-gather] seq=%llu gtao_us=%.2f vol2d_us=%.2f "
                                     "bloom_extract_us=%.2f ssgi_us=%.2f\n",
                             seq, pass_us(Timing::Gtao), pass_us(Timing::Volumetric2d),
                             pass_us(Timing::BloomExtract), pass_us(Timing::Ssgi));
            }
        }
        native_gpu_sample_seq_ = 0;
    }
    auto &window = *native_camera_window_;
    // A fresh scene and its follow-up samples have different queue delays. Align
    // their visual time to the slower path without sampling ahead of the scene.
    const bool first = blend_older_.scene != last_native_queued_scene_;
    const auto slower = std::max(native_queue_delay_[0], native_queue_delay_[1]);
    const auto delay = native_queue_delay_[0].count() && native_queue_delay_[1].count()
                           ? std::min(slower - native_queue_delay_[first], std::chrono::microseconds(8000))
                           : std::chrono::microseconds::zero();
    // Sample for the refresh this frame is predicted to reach, shifted back by the learned latency so the
    // average phase is unchanged; samples then advance with the display instead of with render starts.
    const auto predicted_ns = predict_native_display(now);
    const auto sample_base = predicted_ns
        ? std::chrono::steady_clock::time_point{std::chrono::nanoseconds(predicted_ns - native_display_latency_ns_)}
        : now - delay;
    const auto sample_time = std::clamp(sample_base, window.start, window.end);
    native_frame_timing_ = {0, steady_ns(now), predicted_ns, steady_ns(sample_time)};
    const float phase = std::chrono::duration<float>(sample_time - window.start).count() /
                        std::chrono::duration<float>(window.end - window.start).count();
    const bool at_endpoint = window.endpoint_only || window.stationary || phase >= 1.0f;
    const auto view = at_endpoint ? std::optional{window.current.view}
                                  : evaluate_render_camera(window.previous, window.current, phase);
    if (!view) {
        window.expires = now;
        return;
    }
    NativeRenderSample sample{
        at_endpoint ? interpolation::identity() : interpolation::multiply(*view, window.inverse_current),
        (static_cast<double>(blend_older_.scene - 1u) + phase) / FramePacer::kNativeFps,
        window.inverse_current,
        *view,
    };
    const auto &root = window.current_root;
    const auto &prior_root = window.previous_root;
    const bool root_matches = root.flip == window.current.flip && root.area == window.current.area;
    const bool root_pair = !window.endpoint_only && root_matches && prior_root.flip == window.previous.flip &&
                           prior_root.area == root.area && prior_root.actor == root.actor;
    const float root_dx = prior_root.position[0] - root.position[0];
    const float root_dy = prior_root.position[1] - root.position[1];
    const float root_dz = prior_root.position[2] - root.position[2];
    const float root_distance = std::hypot(root_dx, root_dz);
    // Verified contact at both endpoints allows smooth travel along a slope.
    // Stationary height changes and steps steeper than 1:1 keep the old guard.
    const bool ground_follow = root_pair && native_root_motion_ && root.on_collision_ground &&
                               prior_root.on_collision_ground && root_distance > 0.0f &&
                               std::abs(root_dy) <= root_distance;
    const bool root_sample = root_pair && root_distance <= 120.0f &&
                             (ground_follow || std::abs(root_dy) <= 5.0f);
    const float root_offset = root_sample ? root_distance * (1.0f - phase) : 0.0f;
    std::array<RenderActorPose::Bone, 256> skin_pose;
    const char *pose_status;
    if (native_object_blend_ == 2) {
        pose_status = "generic"; // the hunter is paired like every other object
    } else if (!native_skin_capture_) {
        pose_status = "disabled";
    } else if (window.endpoint_only || phase >= 1.0f) {
        pose_status = "endpoint";
    } else if (!root_pair) {
        pose_status = "root_pair";
    } else if (!root_sample) {
        pose_status = "root_discontinuity";
    } else if (!root.pose) {
        pose_status = "pose_input";
    } else if (!window.pose_node_count) {
        pose_status = "palette";
    } else if (!window.actor_coverage) {
        pose_status = "draw_coverage";
    } else if (!window.shadow_coverage) {
        pose_status = "shadow_coverage";
    } else {
        pose_status = "evaluator";
        const auto nodes = std::span(window.pose_nodes).first(window.pose_node_count);
        std::array<RenderActorPose::Bone, 256> matrices;
        if (root.pose->sample(phase, nodes, std::span(matrices).first(nodes.size()))) {
            for (unsigned i = 0; i < nodes.size(); ++i) skin_pose[nodes[i]] = matrices[i];
            sample.skin_pose = skin_pose.data();
            sample.skin_actor = root.actor;
            pose_status = "sampled";
        }
    }
    // A held skeleton can still travel with the verified root as one actor.
    // Keep the entire actor held if any draw or shadow falls outside that scope.
    const bool root_coverage = !native_skin_capture_ || (window.actor_coverage && window.shadow_coverage);
    if (native_object_blend_ != 2 && native_root_motion_ && window.root_draws && root_offset > 0.0f && root_coverage) {
        sample.skin_actor = root.actor;
        sample.root_delta = {root_dx * (1.0f - phase), ground_follow ? root_dy * (1.0f - phase) : 0.0f,
                             root_dz * (1.0f - phase)};
        // A draw's GE view may also carry an actor-local rotation. Transform
        // the world-space root step with the sampled camera alone.
        for (unsigned row = 0; row < 3u; ++row)
            sample.eye_root_delta[row] = (*view)[row] * sample.root_delta[0] +
                                         (*view)[4u + row] * sample.root_delta[1] +
                                         (*view)[8u + row] * sample.root_delta[2];
    }
    auto &native_frame = native_frames_[native_frame_slot_];
    const auto previous_use = native_frame.timeline_value;
    if (native_frame.cmd != VK_NULL_HANDLE) {
        // Phase zero may write the shared killcam capture. Leave it on the ordered path.
        const bool guest_open = frames_[frame_slot_].recording;
        preserving_guest_recording_ = guest_open && recording_on_native_worker_ && phase > 0.0f &&
                                      native_raw_.buf != VK_NULL_HANDLE && !blend_older_.raw_verts.empty() &&
                                      !blend_older_.unblendable && !guest_recording_blocker();
        if (!preserving_guest_recording_) {
            submit_recorded_without_present();
            if (graphics_failed_) return;
        }
        recording_native_ = true;
    }
    const bool guest_had_water = main_has_water_;
    const std::array guest_jitter{active_jitter_ndc_[0], active_jitter_ndc_[1]};
    const float guest_lod_bias = active_lod_bias_;
    if (preserving_guest_recording_) main_has_water_ = false;
    const bool had_pose = sample.skin_pose != nullptr;
    const bool rendered = render_scene_sample(phase, true, &sample);
    if (preserving_guest_recording_) {
        main_has_water_ = guest_had_water;
        active_jitter_ndc_[0] = guest_jitter[0];
        active_jitter_ndc_[1] = guest_jitter[1];
        active_lod_bias_ = guest_lod_bias;
    }
    if (had_pose && !sample.skin_pose) pose_status = "upload_space";
    if (recording_native_) {
        submit_recorded_without_present();
        recording_native_ = false;
        preserving_guest_recording_ = false;
        if (native_frames_[1].cmd && native_frame.timeline_value != previous_use) native_frame_slot_ ^= 1u;
    }
    if (rendered) {
        if (native_actor_motion_trace_) {
            trace_native_actor_motion(sample);
            trace_native_object_motion(sample);
        }
        if (native_test_period_.count()) {
            const auto deadline = native_test_deadline_ == std::chrono::steady_clock::time_point{}
                                      ? now : native_test_deadline_;
            const auto late = now - deadline;
            const bool rebase = late > native_test_period_ / 4;
            // Advance on the absolute grid. A late frame restarts the grid
            // instead of trying to catch up with a short interval.
            native_test_deadline_ = (rebase ? now : deadline) + native_test_period_;
            if (frame_trace_) {
                std::fprintf(stderr, "[vk][native-deadline] seq=%llu late_us=%lld rebase=%d\n",
                             static_cast<unsigned long long>(submit_sequence_),
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(late).count()),
                             rebase);
            }
        }
        if (native_scene_pending_) native_scene_pending_->used_active_handoff = true;
        if (recording_on_native_worker_ && native_gpu_queries_) native_gpu_sample_seq_ = submit_sequence_;
        const bool held = window.stationary || phase == window.last_phase;
        window.last_phase = phase;
        if (frame_trace_) {
            std::fprintf(stderr, "[vk][native-camera] seq=%llu scene=%llu source_flip=%llu phase=%.5f held=%d "
                                 "retained=%d past_window=%d visual_sec=%.6f sample_age_us=%lld visual_delay_us=%lld "
                                 "root_match=%d root_sample=%d root_offset=%.3f root_draws=%zu root_applied=%d skin_triangles=%zu pose_sample=%d "
                                 "view_z=(%.6f,%.6f,%.6f) view_t=(%.3f,%.3f,%.3f) cpu_record_us=%lld pending_scene=%llu "
                                 "pose_status=%s request_us=%lld root_xz=(%.3f,%.3f) root_dy=%.3f ground_follow=%d root_y_offset=%.3f\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene),
                         static_cast<unsigned long long>(window.current.flip), static_cast<double>(phase), held,
                         native_retain_scene_, now >= window.end, sample.visual_time_sec,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             now - window.start).count()),
                         static_cast<long long>(delay.count()),
                         root_matches, root_sample, static_cast<double>(root_offset), window.root_draws,
                         sample.root_delta[0] != 0.0f || sample.root_delta[2] != 0.0f,
                         blend_older_.skin_triangles.size(), sample.skin_pose != nullptr,
                         (*view)[2], (*view)[6], (*view)[10], (*view)[12], (*view)[13], (*view)[14],
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - cpu_start).count()),
                         static_cast<unsigned long long>(native_scene_pending_ ? blend_newer_.scene : 0u),
                         pose_status,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             now.time_since_epoch()).count()),
                         root.position[0] + sample.root_delta[0], root.position[2] + sample.root_delta[2],
                         static_cast<double>(root_dy), ground_follow, static_cast<double>(sample.root_delta[1]));
        }
    }
}

// World positions of the first vertex of each unique paired object as this native frame draws it, with the
// camera taken out: a held object steps once per guest tick, a blended one moves on every native frame.
void VkBackend::trace_native_object_motion(const NativeRenderSample &sample) const {
    const auto &scene = blend_older_;
    const auto &previous = native_pair_active_.scene == scene.scene ? native_raw_prev_scene_ : 0u;
    const bool blend = native_back_ > 0.0f && previous != 0u;
    unsigned traced = 0;
    for (std::size_t i = 0; i < scene.summaries.size() && i < prepared_draws_.size() && traced < 24u; ++i) {
        const auto &pd = prepared_draws_[i];
        const auto &draw = scene.summaries[i];
        if (!pd.active || !draw.eligible || !draw.skinned || !pd.has_partner) continue;
        if (sample.skin_actor && draw.skin_actor == sample.skin_actor) continue;
        if (!pd.unique_skin) continue;
        const auto &raw = scene.raw_verts[pd.old_start];
        const auto apply = [](const interpolation::Matrix &m, const float *p) {
            std::array<float, 3> out;
            for (std::size_t axis = 0; axis < 3u; ++axis)
                out[axis] = m[axis] * p[0] + m[4u + axis] * p[1] + m[8u + axis] * p[2] + m[12u + axis];
            return out;
        };
        auto eye = apply(draw.view, raw.world_pos);
        if (blend && pd.has_vertex_pair && pd.new_start < native_pair_prior_raw_.size()) {
            const auto prior = apply(pd.prev_view, native_pair_prior_raw_[pd.new_start].world_pos);
            for (std::size_t axis = 0; axis < 3u; ++axis) eye[axis] = std::lerp(eye[axis], prior[axis], native_back_);
        } else if (blend && pd.has_rigid) {
            eye = apply(interpolation::rigid_at(pd.rm, native_back_), eye.data());
        }
        const auto world = apply(sample.inverse_camera, eye.data());
        std::fprintf(stderr, "[vk][native-object-motion] seq=%llu scene=%llu object=%llx back=%.3f "
                             "world=(%.4f,%.4f,%.4f)\n",
                     static_cast<unsigned long long>(submit_sequence_), static_cast<unsigned long long>(scene.scene),
                     static_cast<unsigned long long>(draw.key_hash), static_cast<double>(blend ? native_back_ : 0.0f),
                     world[0], world[1], world[2]);
        ++traced;
    }
}

void VkBackend::trace_native_actor_motion(const NativeRenderSample &sample) const {
    const auto &scene = blend_older_;
    const auto &triangles = scene.skin_triangles;
    if (triangles.empty()) return;
    interpolation::Matrix inverse_delta;
    if (!interpolation::affine_inverse(sample.camera_delta, inverse_delta)) return;
    const auto inverse_view = interpolation::multiply(sample.inverse_camera, inverse_delta);

    // Sample a spread of the actual placement inputs, including guest vertices
    // on held frames. Identity includes the mesh and the bind-space vertex.
    constexpr std::size_t kPoints = 16;
    const auto count = std::min(kPoints, triangles.size());
    for (std::size_t i = 0; i < count; ++i) {
        const auto &triangle = triangles[i * triangles.size() / count];
        const auto &raw = scene.raw_verts[triangle.raw_start];
        const auto &draw = scene.summaries[raw.draw_idx];
        if (!draw.eligible || draw.skin_actor != scene.skin_palette_actor) continue;

        auto id = draw.key_hash;
        const auto hash = [&id](float value) {
            id = (id ^ std::bit_cast<std::uint32_t>(value)) * 1099511628211ull;
        };
        for (auto v : triangle.vertices[0].position) hash(v);
        for (auto v : triangle.vertices[0].weights) hash(v);

        std::array<float, 3> pos{raw.world_pos[0], raw.world_pos[1], raw.world_pos[2]};
        if (sample.skin_pose && skin_draw_offsets_[raw.draw_idx]) {
            const auto idx = skin_draw_offsets_[raw.draw_idx] - 1u +
                             triangle.raw_start - scene.draw_raw_start[raw.draw_idx];
            pos = sampled_skin_cpu_[idx].position;
        }
        // Some equipment draws fold placement into the GE view matrix. Undo
        // the scene camera after applying that view to compare in world space.
        const auto world = interpolation::multiply(sample.inverse_camera, draw.view);
        const auto transform = [&world](const float *p) {
            std::array<float, 3> out;
            for (std::size_t axis = 0; axis < out.size(); ++axis)
                out[axis] = world[axis] * p[0] + world[4u + axis] * p[1] +
                            world[8u + axis] * p[2] + world[12u + axis];
            return out;
        };
        pos = transform(pos.data());
        if (draw.skin_actor == sample.skin_actor) {
            for (std::size_t axis = 0; axis < pos.size(); ++axis)
                pos[axis] += inverse_view[axis] * sample.eye_root_delta[0] +
                             inverse_view[4u + axis] * sample.eye_root_delta[1] +
                             inverse_view[8u + axis] * sample.eye_root_delta[2];
        }
        const auto guest = transform(raw.world_pos);
        std::fprintf(stderr, "[vk][native-actor-motion] seq=%llu actor=%llx point=%llx "
                             "world=(%.4f,%.4f,%.4f) guest=(%.4f,%.4f,%.4f)\n",
                     static_cast<unsigned long long>(submit_sequence_),
                     static_cast<unsigned long long>(draw.skin_actor), static_cast<unsigned long long>(id),
                     pos[0], pos[1], pos[2], guest[0], guest[1], guest[2]);
    }
}

bool VkBackend::try_yield_vertex_decode() {
    // Let one handoff render the active capture without starving pending preparation.
    if (!native_ge_yield_due_ || !native_retain_scene_ || !native_camera_window_ ||
        (native_scene_pending_ && (native_scene_pending_->used_active_handoff || !ready_displays_.empty())) ||
        !native_worker_has_scene() || graphics_failed_ || swapchain_dirty_ ||
        test_pack_trim_pending_ || test_texture_trim_pending_ ||
        (!batch_.empty() && setup_.self_sampled) || (lighting_.ready() && !native_lighting_)) return false;
    if (native_ge_idle_yield_ && !native_keep_guest_recording_ && frames_[frame_slot_].recording) return false;

    const auto now = std::chrono::steady_clock::now();
    if (now < *native_ge_yield_due_ || now < present_retry_ || now >= native_camera_window_->expires) return false;
    // Throttle host polling while the guest still owns the mutex.
    native_ge_yield_due_ = now + std::chrono::microseconds(500);
    if (!gpu_frame_slot_ready(true)) return false;
    if (native_ge_idle_yield_ && frames_[frame_slot_].recording) {
        if (const char *blocker = guest_recording_blocker()) {
            if (native_keep_guest_recording_ && pace_trace_ && guest_recording_trace_scene_ != frame_number_) {
                guest_recording_trace_scene_ = frame_number_;
                std::fprintf(stderr, "[vk][native-guest-open-blocked] scene=%llu reason=%s\n",
                             static_cast<unsigned long long>(frame_number_), blocker);
            }
            return false;
        }
    }
    const auto [width, height] = window_size();
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(width) != swapchain_.extent.width ||
        static_cast<std::uint32_t>(height) != swapchain_.extent.height) return false;
    if (submitted_image_) {
        if (!submitted_image_->queued_to_worker) return false;
        std::lock_guard lock(present_worker_mutex_);
        if (!present_completion_ || present_completion_->result != VK_SUCCESS) return false;
    }

    native_ge_yield_due_.reset();
    native_ge_handoff_ = true;
    return true;
}

void VkBackend::begin_list_recording() {
    if (!native_render_worker_.joinable()) return;
    const auto started = (frame_trace_ || native_lock_trace_) ? std::chrono::steady_clock::now()
                                                            : std::chrono::steady_clock::time_point{};
    ge_waiting_for_render_.store(true, std::memory_order_relaxed);
    std::unique_lock lock(render_access_mutex_);
    if (native_ge_handoff_ &&
        !native_ge_handoff_done_.wait_for(lock, std::chrono::milliseconds(1), [this] { return !native_ge_handoff_; })) {
        native_ge_handoff_ = false;
        if (native_lock_trace_)
            std::fprintf(stderr, "[vk][native-ge-handoff] scene=%llu pickup_timeout=1\n",
                         static_cast<unsigned long long>(frame_number_));
    }
    ge_waiting_for_render_.store(false, std::memory_order_relaxed);
    lock.release();
    if (native_lock_trace_) {
        ge_lock_requested_ = started;
        ge_lock_acquired_ = std::chrono::steady_clock::now();
        ge_lock_is_flip_ = false;
    }
    if (frame_trace_) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
            std::chrono::steady_clock::now() - started);
        if (elapsed >= std::chrono::milliseconds(1))
            std::fprintf(stderr, "[vk][native-ge-wait] wait_us=%lld\n", static_cast<long long>(elapsed.count()));
    }
}

void VkBackend::end_list_recording() {
    if (!native_render_worker_.joinable()) return;
    ++display_work_generation_;
    const auto scene = frame_number_;
    const auto requested = ge_lock_requested_;
    const auto acquired = ge_lock_acquired_;
    const auto released = native_lock_trace_ ? std::chrono::steady_clock::now()
                                             : std::chrono::steady_clock::time_point{};
    const char *owner = ge_lock_is_flip_ ? "ge_flip" : "ge_list";
    render_access_mutex_.unlock();
    native_render_wake_.notify_one();
    if (native_lock_trace_ && (released - acquired >= std::chrono::microseconds(100) ||
                               acquired - requested >= std::chrono::microseconds(100))) {
        std::fprintf(stderr, "[vk][native-lock] owner=%s scene=%llu request_us=%lld begin_us=%lld end_us=%lld\n",
                     owner, static_cast<unsigned long long>(scene), render_trace_us(requested),
                     render_trace_us(acquired), render_trace_us(released));
    }
}

bool VkBackend::holds_guest_fallback() const noexcept {
    if (!native_defer_guest_post_ || ready_displays_.empty() ||
        !std::ranges::all_of(ready_displays_, &DeferredDisplay::native_trial)) return false;
    const auto scene = ready_displays_.back().frame + 1u;
    return (native_scene_pending_ && blend_newer_.scene == scene) ||
           (native_camera_window_ && blend_older_.scene == scene);
}

bool VkBackend::native_worker_has_scene() const noexcept {
    return (native_scene_pending_ || native_camera_window_) && !deferred_display_ &&
           (ready_displays_.empty() || holds_guest_fallback()) && !pending_present_;
}

void VkBackend::native_render_worker_main(std::stop_token stop) {
    using Clock = std::chrono::steady_clock;
    struct WaitSpan {
        std::string_view reason;
        Clock::time_point begin, end;
        long long slept_us{};
        unsigned polls{};
        std::uint64_t scene{}, guest_signal{}, native_signal{}, optional_signal{};
    } wait;
    const auto trace_wait = [&] {
        if (wait.polls == 0) return;
        std::fprintf(stderr, "[vk][native-wait] reason=%.*s scene=%llu begin_us=%lld end_us=%lld "
                             "wait_us=%lld polls=%u guest_signal=%llu native_signal=%llu optional_signal=%llu\n",
                     static_cast<int>(wait.reason.size()), wait.reason.data(), static_cast<unsigned long long>(wait.scene),
                     render_trace_us(wait.begin), render_trace_us(wait.end), wait.slept_us, wait.polls,
                     static_cast<unsigned long long>(wait.guest_signal), static_cast<unsigned long long>(wait.native_signal),
                     static_cast<unsigned long long>(wait.optional_signal));
        wait = {};
    };
    std::unique_lock lock(render_access_mutex_);
    auto requested = native_lock_trace_ ? Clock::now() : Clock::time_point{};
    auto acquired = requested;
    while (!stop.stop_requested()) {
        const auto generation = display_work_generation_;
        const auto changed = [this, generation] { return generation != display_work_generation_; };
        // The GE lets one ready native service pass before reclaiming priority.
        const bool handoff = std::exchange(native_ge_handoff_, false);
        if (handoff) native_ge_handoff_done_.notify_one();
        const bool ge_priority = !handoff && ge_waiting_for_render_.load(std::memory_order_relaxed);
        const bool has_scene = native_worker_has_scene();
        if (native_frames_[1].cmd && has_scene && !ge_priority && !handoff && !graphics_failed_ &&
            live_->window_pixels.load(std::memory_order_relaxed) != 0u)
            prepare_native_commands();
        if (native_stage_ahead_ && has_scene && !ge_priority && !handoff && native_scene_pending_ &&
            native_raw_scene_ != blend_newer_.scene && !graphics_failed_ &&
            live_->window_pixels.load(std::memory_order_relaxed) != 0u &&
            (native_raw_staging_.last_gpu_timeline == 0u ||
             ctx_.query_timeline(ctx_.graphics_timeline) >= native_raw_staging_.last_gpu_timeline)) {
            (void)stage_native_vertices(lock);
            if (native_lock_trace_) requested = acquired = Clock::now();
            continue;
        }
        const char *reason = "scene";
        const auto schedule = has_scene && (!ge_priority || native_ge_decode_yield_)
                                  ? display_wakeup(native_lock_trace_ ? &reason : nullptr) : std::nullopt;
        if (native_ge_decode_yield_)
            native_ge_yield_due_ = native_camera_window_ ? schedule : std::nullopt;
        const auto due = ge_priority ? std::nullopt : schedule;
        if (ge_priority) reason = "ge_priority";
        if (!due || *due > Clock::now()) {
            const bool measure = native_lock_trace_ && has_scene;
            const auto begin = measure ? Clock::now() : Clock::time_point{};
            if (measure && (wait.reason != reason || wait.scene != frame_number_ ||
                            wait.guest_signal != guest_slot_signal() ||
                            wait.native_signal != native_frame_signal() || wait.optional_signal != optional_submission_)) {
                trace_wait();
                wait = {reason, begin, {}, 0, 0, frame_number_, guest_slot_signal(),
                        native_frame_signal(), optional_submission_};
            }
            if (!measure) trace_wait();
            const bool updated = due ? native_render_wake_.wait_until(lock, stop, *due, changed)
                                     : native_render_wake_.wait(lock, stop, changed);
            if (native_lock_trace_) {
                acquired = Clock::now();
                requested = acquired;
                if (measure) {
                    wait.end = acquired;
                    wait.slept_us += render_trace_us(acquired) - render_trace_us(begin);
                    ++wait.polls;
                }
            }
            if (!due || updated) continue;
        }
        if (stop.stop_requested() || (!handoff && ge_waiting_for_render_.load(std::memory_order_relaxed))) continue;
        // A ready raw buffer can be staged while the present worker owns the previous image.
        const bool may_stage = !submitted_image_ ||
                               (may_queue_native_present_early() && submitted_image_->queued_to_worker);
        if (!native_stage_ahead_ && !handoff && native_scene_pending_ && may_stage && gpu_frame_slot_ready(true)) {
            const bool will_stage = native_raw_scene_ != blend_newer_.scene;
            if (!stage_native_vertices(lock) || stop.stop_requested() || !native_worker_has_scene()) continue;
            if (native_lock_trace_ && will_stage) requested = acquired = Clock::now();
        }
        const auto seq = submit_sequence_;
        recording_on_native_worker_ = true;
        service_display(true);
        // Enqueue the present before a GE list can delay the next service pass.
        if (submit_sequence_ != seq && may_queue_native_present_early())
            present_ready_image(Clock::now());
        recording_on_native_worker_ = false;
        const auto scene = frame_number_;
        const auto new_seq = submit_sequence_;
        const auto released = native_lock_trace_ ? Clock::now() : Clock::time_point{};
        lock.unlock();
        if (handoff && native_lock_trace_)
            std::fprintf(stderr, "[vk][native-ge-handoff] scene=%llu seq=%llu submitted=%d pickup_timeout=0\n",
                         static_cast<unsigned long long>(scene), static_cast<unsigned long long>(new_seq),
                         new_seq != seq);
        if (native_lock_trace_ && (new_seq != seq || released - acquired >= std::chrono::microseconds(100) ||
                                   acquired - requested >= std::chrono::microseconds(100))) {
            trace_wait();
            std::fprintf(stderr, "[vk][native-lock] owner=native_service scene=%llu seq=%llu submitted=%d "
                                 "request_us=%lld begin_us=%lld end_us=%lld\n",
                         static_cast<unsigned long long>(scene), static_cast<unsigned long long>(new_seq),
                         new_seq != seq, render_trace_us(requested), render_trace_us(acquired),
                         render_trace_us(released));
        }
        if (native_lock_trace_) requested = Clock::now();
        lock.lock();
        if (native_lock_trace_) acquired = Clock::now();
    }
    native_ge_handoff_ = false;
    native_ge_yield_due_.reset();
    lock.unlock();
    native_ge_handoff_done_.notify_one();
    trace_wait();
}

void VkBackend::prepare_native_commands() {
    auto &frame = native_frames_[native_frame_slot_];
    if (frame.prepared || frame.recording) return;
    const auto previous_signal = native_frame_signal();
    std::uint64_t completed = 0;
    if (previous_signal == 0u ||
        vkGetSemaphoreCounterValue(ctx_.device, ctx_.graphics_timeline, &completed) != VK_SUCCESS ||
        completed >= previous_signal || completed < frame.timeline_value) return;

    // Begin an empty buffer in the idle pool. Shared effects and swapchain
    // resources still enter the command stream only after normal admission.
    const auto start = frame_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const auto result = frame.begin(ctx_);
    if (result != VK_SUCCESS) {
        fail_graphics("native command preparation", result);
        return;
    }
    frame.prepared = true;
    if (frame_trace_) {
        const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start);
        std::fprintf(stderr, "[vk][native-command-ahead] slot=%u slot_signal=%llu previous_signal=%llu "
                             "completed=%llu prepare_us=%lld placement_signal=%llu\n",
                     native_frame_slot_, static_cast<unsigned long long>(frame.timeline_value),
                     static_cast<unsigned long long>(previous_signal), static_cast<unsigned long long>(completed),
                     static_cast<long long>(elapsed.count()),
                     static_cast<unsigned long long>(placement_output_until_[native_frame_slot_]));
    }
}

bool VkBackend::stage_native_vertices(std::unique_lock<std::mutex> &lock) {
    const auto scene = blend_newer_.scene;
    if (native_raw_scene_ == scene) return true;
    const auto stage_begin = (native_lock_trace_ || native_admission_trace_) ? std::chrono::steady_clock::now()
                                                                           : std::chrono::steady_clock::time_point{};
    const auto bytes = blend_newer_.raw_verts.size() * sizeof(vk::RawGpuVertex);
    // The active raw slot stays immutable even if the GE replaces the pending scene during the copy.
    auto &dst = (native_retain_scene_ || native_stage_ahead_) ? native_raw_staging_ : native_raw_;
    const bool gpu_busy = native_stage_ahead_ && frame_trace_ && native_raw_.last_gpu_timeline != 0u &&
                          ctx_.query_timeline(ctx_.graphics_timeline) < native_raw_.last_gpu_timeline;
    native_raw_scene_ = scene;
    native_raw_ready_ = false;
    if (!prepare_snap_raw(dst, bytes, true)) return true;

    // Keep the CPU inputs on the worker while the GE may replace the publication.
    // Scene identity and texture leases stay in the shared pending snapshot.
    auto &source = native_stage_inputs_;
    source.scene = scene;
    NativeCameraWindow coverage = native_scene_pending_->window;
    NativePoseEndpoint endpoint(coverage, blend_newer_);
    const bool log_endpoint = pace_trace_ && native_scene_pending_->guest_flip % 30u == 0u;
    const bool log_sample = log_endpoint || (frame_trace_ && native_stage_ahead_);
    const auto swap_inputs = [&] {
        source.raw_verts.swap(blend_newer_.raw_verts);
        source.summaries.swap(blend_newer_.summaries);
        source.draw_raw_start.swap(blend_newer_.draw_raw_start);
        source.draw_raw_count.swap(blend_newer_.draw_raw_count);
        if (native_skin_capture_) {
            source.skin_triangles.swap(blend_newer_.skin_triangles);
            source.actor_shadow_ranges.swap(blend_newer_.actor_shadow_ranges);
        }
    };
    swap_inputs();
    if (native_skin_capture_) {
        source.skin_palette_nodes = blend_newer_.skin_palette_nodes;
        if (log_endpoint) {
            source.skin_palette = blend_newer_.skin_palette;
            source.skin_palette_actor = blend_newer_.skin_palette_actor;
            source.skin_palette_conflict = blend_newer_.skin_palette_conflict;
        }
    }
    const auto stage_release = native_lock_trace_ ? std::chrono::steady_clock::now() : stage_begin;
    lock.unlock();
    if (native_lock_trace_ && stage_release - stage_begin >= std::chrono::microseconds(100)) {
        std::fprintf(stderr, "[vk][native-lock] owner=native_stage scene=%llu begin_us=%lld end_us=%lld\n",
                     static_cast<unsigned long long>(scene), render_trace_us(stage_begin), render_trace_us(stage_release));
    }
    const auto start = frame_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::memcpy(dst.mapped, source.raw_verts.data(), bytes);
    const auto copied = frame_trace_ ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    prepare_native_draws(source, pending_native_draws_, log_endpoint && native_admission_trace_);
    if (native_pair_job_.valid()) native_pair_job_.wait(); // it reads the staged draws being replaced
    if (native_object_blend_) {
        if (native_actor_motion_trace_) native_pair_staged_.raw_verts = source.raw_verts;
        native_pair_staged_.scene = scene;
        native_pair_staged_.summaries = source.summaries;
        native_pair_staged_.draw_raw_start = source.draw_raw_start;
        native_pair_staged_.draw_raw_count = source.draw_raw_count;
    }
    endpoint.sample();
    const auto prepared = (pace_trace_ || native_lock_trace_ || native_admission_trace_)
                              ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (native_skin_capture_) check_native_actor_coverage(coverage, source, log_endpoint);
    const auto covered = (log_endpoint || native_admission_trace_) && native_skin_capture_
                             ? std::chrono::steady_clock::now() : prepared;
    if (log_endpoint && native_skin_capture_) trace_native_skin_parity(source);
    const auto checked = log_endpoint && native_skin_capture_ ? std::chrono::steady_clock::now() : covered;
    const auto staged = checked;
    lock.lock();
    const auto resumed = (native_lock_trace_ || native_admission_trace_) ? std::chrono::steady_clock::now()
                                                                        : std::chrono::steady_clock::time_point{};
    if (native_lock_trace_) {
        if (resumed - staged >= std::chrono::microseconds(100)) {
            std::fprintf(stderr, "[vk][native-lock-wait] owner=native_stage scene=%llu begin_us=%lld end_us=%lld\n",
                         static_cast<unsigned long long>(scene), render_trace_us(staged), render_trace_us(resumed));
        }
    }

    const bool current = native_scene_pending_ && blend_newer_.scene == scene;
    // Pairing runs beside the worker; activation, about a guest tick later, collects it.
    if (current && native_object_blend_) native_pair_launched_ = std::chrono::steady_clock::now();
    if (current && native_object_blend_)
        native_pair_job_ = std::async(std::launch::async, [this, coverage] {
            return pair_native_draws(native_pair_staged_, coverage);
        });
    if (current) {
        swap_inputs();
        auto &window = native_scene_pending_->window;
        window.actor_coverage = coverage.actor_coverage;
        window.shadow_coverage = coverage.shadow_coverage;
        endpoint.apply(window, blend_newer_, log_endpoint);
        native_raw_ready_ = true;
    }
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-admission] event=stage scene=%llu host_us=%lld start_us=%lld "
                             "cpu_done_us=%lld lock_us=%lld current=%d ahead=%d\n",
                     static_cast<unsigned long long>(scene), render_trace_us(std::chrono::steady_clock::now()),
                     render_trace_us(stage_begin), render_trace_us(staged), render_trace_us(resumed),
                     current, native_stage_ahead_);
    source.clear();
    if (pace_trace_) pace_raw_bytes_ += bytes;
    if (log_sample || (frame_trace_ && !current)) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(copied - start).count();
        const auto prep_us = std::chrono::duration_cast<std::chrono::microseconds>(prepared - copied).count();
        std::fprintf(stderr, "[vk][native-raw-stage] scene=%llu bytes=%zu unlocked_copy_us=%lld superseded=%d "
                             "ahead=%d gpu_busy=%d raw_capacity=%zu unlocked_prep_us=%lld unlocked_coverage_us=%lld unlocked_parity_us=%lld\n",
                     static_cast<unsigned long long>(scene), bytes, static_cast<long long>(us), !current,
                     native_stage_ahead_, gpu_busy, native_raw_.cap + native_raw_staging_.cap,
                     static_cast<long long>(prep_us),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(covered - prepared).count()),
                     static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(checked - covered).count()));
    }
    return current && !ge_waiting_for_render_.load(std::memory_order_relaxed);
}

} // namespace mhf::psp::vkimpl
