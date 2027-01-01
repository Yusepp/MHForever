// Native render clock: retained scene publication, sampling and the native render worker.

#include "vk_backend_impl.hpp"

namespace mhf::psp::vkimpl {

void VkBackend::prepare_native_draws(const InterpSnapshot &scene, PreparedScene &prepared, bool trace) {
    const auto &summaries = scene.summaries;
    const auto &starts = scene.draw_raw_start;
    const auto &counts = scene.draw_raw_count;
    auto &shared = prepared.shared;
    prepared.draws.resize(summaries.size());
    prepared.transform_of.assign(summaries.size(), 0u);
    shared.clear();
    prepared.shared_by_hash.clear();
    prepared.terrain_draw = UINT32_MAX;
    std::size_t active = 0, camera_eligible = 0;
    const auto shared_deform_bits = std::bit_cast<std::uint32_t>(kMaxDeformShared);
    const auto same_transform = [&](std::size_t a, std::size_t b) {
        const auto &x = summaries[a], &y = summaries[b];
        return x.eligible == y.eligible && x.view == y.view && x.projection == y.projection &&
               scene.viewports[a] == scene.viewports[b];
    };
    const auto hash_transform = [&](std::size_t i) {
        const auto bytes = [](const auto &values) {
            return std::hash<std::string_view>{}({reinterpret_cast<const char *>(values.data()), sizeof(values)});
        };
        std::uint64_t hash = bytes(summaries[i].view) + summaries[i].eligible;
        hash = hash * 0x9E3779B97F4A7C15ull ^ bytes(summaries[i].projection);
        return hash * 0x9E3779B97F4A7C15ull ^ bytes(scene.viewports[i]);
    };
    std::uint32_t transform = UINT32_MAX;
    for (std::size_t i = 0; i < summaries.size(); ++i) {
        auto &draw = prepared.draws[i];
        draw = PreparedDraw{};
        draw.active = i < counts.size() && counts[i] != 0u;
        if (!draw.active) continue;
        if (trace) {
            ++active;
            camera_eligible += summaries[i].eligible;
        }
        draw.old_start = i < starts.size() ? starts[i] : 0u;
        draw.max_deform_bits = shared_deform_bits;
        if (transform == UINT32_MAX || !same_transform(shared[transform], i)) { // usually the draw before's
            const auto [it, added] =
                prepared.shared_by_hash.try_emplace(hash_transform(i), static_cast<std::uint32_t>(shared.size()));
            transform = it->second;
            if (added || !same_transform(shared[transform], i)) { // a hash collision only costs another transform
                transform = static_cast<std::uint32_t>(shared.size());
                shared.push_back(static_cast<std::uint32_t>(i));
            }
        }
        prepared.transform_of[i] = transform;
        const auto &vp = scene.viewports[i];
        const auto &view = summaries[i].view;
        // The view's translation tells the world from a skybox or a draw already relative to the camera.
        if (!summaries[i].skinned && summaries[i].perspective && std::fabs(vp[0]) >= 100.0f &&
            std::fabs(vp[1]) >= 50.0f && view[12] * view[12] + view[13] * view[13] + view[14] * view[14] > 1.0f &&
            (prepared.terrain_draw == UINT32_MAX || counts[i] > counts[prepared.terrain_draw])) {
            // Exact invertibility test matching interpolation::affine_inverse() without computing the full adjugate.
            const auto &m = summaries[i].world;
            const float det = m[0] * (m[5] * m[10] - m[9] * m[6]) +
                              m[4] * (m[9] * m[2] - m[1] * m[10]) +
                              m[8] * (m[1] * m[6] - m[5] * m[2]);
            if (std::fabs(det) > 1e-12f) prepared.terrain_draw = static_cast<std::uint32_t>(i);
        }
    }
    if (trace)
        std::fprintf(stderr,
                     "[vk][native-transform-scan] scene=%llu summaries=%zu inactive=%zu "
                     "camera_eligible=%zu other_active=%zu\n",
                     static_cast<unsigned long long>(scene.scene), summaries.size(), summaries.size() - active,
                     camera_eligible, active - camera_eligible);
}

// Once the active scene's pairs are known: which batches a native frame can cull, and what goes into its dynamic BLAS.
void VkBackend::finish_prepared_scene() {
    auto &scene = blend_older_;
    const auto &draws = prepared_.draws;
    std::size_t next = 0; // raw vertices are in drawing order, in both lists
    for (auto &rb : scene.batches) {
        rb.placement = UINT32_MAX;
        if (!rb.use_gpu_raw || !rb.aabb.valid) continue;
        const auto end = rb.v_offset + rb.v_count;
        while (next < draws.size() && (!draws[next].active || draws[next].old_start + scene.draw_raw_count[next] <= rb.v_offset))
            ++next;
        bool first = true;
        for (std::size_t i = next; i < draws.size() && (!draws[i].active || draws[i].old_start < end); ++i) {
            if (!draws[i].active) continue;
            const auto transform = prepared_.transform_of[i];
            if (first) rb.placement = transform;
            else if (rb.placement != transform) rb.placement = UINT32_MAX;
            first = false;
            if (rb.placement >= prepared_.shared.size()) { // a paired draw moves on its own; the rest cannot change that
                rb.placement = UINT32_MAX;
                break;
            }
        }
    }

    rt_place_chunks_.clear();
    rt_place_triangles_ = 0u;
    for (std::size_t i = 0; i < draws.size(); ++i) {
        if (!draws[i].active || (scene.draw_rt_flags[i] & 3u) != 3u) continue;
        const std::uint32_t triangles = scene.draw_raw_count[i] / 3u;
        const auto *raw = scene.raw_verts.data() + draws[i].old_start;
        if (!scene.summaries[i].skinned) {
            // Small rigid props and weapons stay dynamic even when they stand still; houses and trees are in the zone.
            cull::Aabb box;
            const std::uint32_t step = std::max(1u, triangles * 3u / 16u);
            for (std::uint32_t k = 0; k < triangles * 3u; k += step)
                box.expand(raw[k].world_pos[0], raw[k].world_pos[1], raw[k].world_pos[2]);
            if (std::max({box.max[0] - box.min[0], box.max[1] - box.min[1], box.max[2] - box.min[2]}) >= 220.0f) continue;
        }
        for (std::uint32_t t = 0; t < triangles; t += 64u) {
            const auto count = std::min(triangles - t, 64u);
            rt_place_chunks_.push_back({draws[i].old_start + t * 3u, count, rt_place_triangles_ * 3u});
            rt_place_triangles_ += count;
        }
    }
}

// Pairs each eligible draw with the same draw in the active scene, the guest frame before it, so a native frame
// can draw it between the two: rigid parts by their blended transform, equal-sized skinned meshes vertex by
// vertex. Draws without a believable partner (spawned, swapped, teleported, resized) hold at the newest frame.
// Runs as a background job (native_pair_job_) between staging and activation; only the job touches the matcher.
std::uint64_t VkBackend::pair_native_draws(const InterpSnapshot &scene, const NativeCameraWindow &window) {
    const auto &previous = native_pair_active_;
    native_pair_counts_ = {};
    native_pair_results_.clear();
    native_pair_bone_results_.clear();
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
    native_pair_result_camera_ = camera;
    interpolation::CutThresholds thresholds{};
    thresholds.known_camera = &camera;
    const auto &matching = native_matcher_.match(previous.summaries, scene.summaries, thresholds);
    if (matching.cut) return 0;

    // One skinned instance of a mesh in both frames (monsters, the hunter, weapons) may deform further in a
    // tick than instanced herds, which keep the tighter guard against pairing neighbours.
    native_key_counts_.clear();
    auto add_key = [&](std::uint64_t key, std::uint32_t delta) {
        native_key_counts_.push_back({key, delta});
    };
    for (const auto &draw : previous.summaries)
        if (draw.skinned) add_key(draw.key_hash, 1u);
    for (const auto &draw : scene.summaries)
        if (draw.skinned) add_key(draw.key_hash, 0x10000u);
    std::sort(native_key_counts_.begin(), native_key_counts_.end(),
              [](const NativeKeyCount &a, const NativeKeyCount &b) { return a.key < b.key; });
    if (!native_key_counts_.empty()) {
        std::size_t out_idx = 0;
        for (std::size_t k = 1; k < native_key_counts_.size(); ++k) {
            if (native_key_counts_[k].key == native_key_counts_[out_idx].key) {
                native_key_counts_[out_idx].count += native_key_counts_[k].count;
            } else {
                native_key_counts_[++out_idx] = native_key_counts_[k];
            }
        }
        native_key_counts_.resize(out_idx + 1u);
    }
    const auto same_bones = [](const bones::BonePalette &a, const bones::BonePalette &b) {
        return a.count == b.count && std::equal(a.matrices.begin(), a.matrices.begin() + a.count, b.matrices.begin());
    };
    std::size_t last_skinned = SIZE_MAX; // the newest pair with bones
    for (std::size_t old = 0; old < matching.newer_of.size(); ++old) {
        const auto partner = matching.newer_of[old];
        if (partner < 0 || static_cast<std::size_t>(partner) >= scene.summaries.size()) continue;
        const auto i = static_cast<std::size_t>(partner);
        const auto &current = scene.summaries[i];
        const auto &prior = previous.summaries[old];
        if (scene.draw_raw_count[i] == 0u || !current.eligible || current.skip_interp || prior.skip_interp) continue;
        ++native_pair_counts_[1];
        const auto count = scene.draw_raw_count[i];
        // Placed at the eye and squarely before it, the same in both scenes: whatever stands in the world is seen at the
        // camera's angle, even while the camera is still. The game places it through the camera, which rounds a little.
        const auto faces_eye = [](const interpolation::Matrix &eye) {
            for (std::size_t column = 0; column < 3u; ++column)
                for (std::size_t row = 0; row < 3u; ++row)
                    if (row != column && std::fabs(eye[column * 4u + row]) > 1e-5f * std::fabs(eye[column * 5u]))
                        return false;
            return true;
        };
        const auto within = [](const std::array<float, 3> &a, const std::array<float, 3> &b, float most) {
            return std::ranges::equal(a, b, [most](float x, float y) { return std::fabs(x - y) <= most; });
        };
        if (!current.skinned && within(current.eye_translation, {}, 1e-2f) && within(prior.eye_translation, {}, 1e-2f) &&
            within(current.world_sum, prior.world_sum, 1e-2f * static_cast<float>(current.world_points)) &&
            faces_eye(interpolation::multiply(current.view, current.world))) {
            auto &pair = native_pair_results_.emplace_back();
            pair.draw = static_cast<std::uint32_t>(i);
            pair.prior_draw = static_cast<std::uint32_t>(old);
            pair.eye_fixed = true;
            continue;
        }
        const bool vertex_pair = current.skinned && old < previous.draw_raw_count.size() &&
                                 previous.draw_raw_count[old] == count;
        const auto prev_view = interpolation::multiply(camera, prior.view);
        const auto eye_new = interpolation::multiply(prev_view, prior.world);
        const auto eye_old = interpolation::multiply(current.view, current.world);
        if (!vertex_pair && interpolation::same_pose(eye_old, eye_new)) continue;
        auto &pair = native_pair_results_.emplace_back();
        pair.draw = static_cast<std::uint32_t>(i);
        pair.prior_draw = static_cast<std::uint32_t>(old);
        pair.eye_old = eye_old;
        pair.eye_new = eye_new;
        pair.prev_view = prev_view;
        pair.has_rigid = interpolation::rigid_between(pair.eye_old, pair.eye_new, pair.rm);
        pair.has_inv_world_old = interpolation::affine_inverse(current.world, pair.inv_world_old);
        if (vertex_pair) {
            pair.new_start = previous.draw_raw_start[old];
            pair.has_vertex_pair = true;
            ++native_pair_counts_[2];
            const auto it = std::lower_bound(
                native_key_counts_.begin(), native_key_counts_.end(), current.key_hash,
                [](const NativeKeyCount &entry, std::uint64_t key) { return entry.key < key; });
            pair.unique_skin = it != native_key_counts_.end() && it->key == current.key_hash &&
                               it->count == 0x00010001u;
            // Pre-decompose eye-space bone palettes in this background worker so the 120/240 Hz native render
            // loop can SLERP every monster/hunter/NPC skeleton in microseconds with zero chord shrinkage.
            if (scene.draw_palette[i] != InterpSnapshot::kNoPalette &&
                previous.draw_palette[old] != InterpSnapshot::kNoPalette) {
                const auto &cb = scene.bone_palettes[scene.draw_palette[i]];
                const auto &pb = previous.bone_palettes[previous.draw_palette[old]];
                const std::uint32_t sstart = scene.draw_skin_start[i];
                if (cb.count > 0u && cb.count == pb.count &&
                    static_cast<std::uint64_t>(sstart) + count <= scene.skin_verts_count) {
                    if (last_skinned != SIZE_MAX) {
                        const auto &last = native_pair_results_[last_skinned];
                        if (pair.eye_old == last.eye_old && pair.eye_new == last.eye_new &&
                            same_bones(cb, scene.bone_palettes[scene.draw_palette[last.draw]]) &&
                            same_bones(pb, previous.bone_palettes[previous.draw_palette[last.prior_draw]]))
                            pair.bones = last.bones;
                    }
                    if (pair.bones == PreparedDraw::kUnpaired) {
                        PairBones both{.count = cb.count};
                        bool all_ok = true;
                        float probe[12]{};
                        for (std::uint8_t b = 0; all_ok && b < cb.count; ++b) {
                            both.older[b] = bones::decompose_4x3(bones::mul_4x4_4x3(pair.eye_old, cb.matrices[b]));
                            both.newer[b] = bones::decompose_4x3(bones::mul_4x4_4x3(pair.eye_new, pb.matrices[b]));
                            all_ok = bones::slerp_bone_row_major(both.older[b], both.newer[b], 0.5f, probe);
                        }
                        if (all_ok) {
                            pair.bones = static_cast<std::uint32_t>(native_pair_bone_results_.size());
                            native_pair_bone_results_.push_back(both);
                        }
                    }
                    if (pair.bones != PreparedDraw::kUnpaired) {
                        last_skinned = native_pair_results_.size() - 1u;
                        pair.skin_start = sstart;
                        ++native_pair_counts_[3];
                    }
                }
            }
        }
    }
    return previous.scene;
}

// Monotone cubic Hermite (Fritsch-Carlson) interpolation between p1 (t=0) and p2 (t=1), using optional neighbors
// p0 and p3 for C1-continuous velocity across 30 Hz ticks without overshoot on ease-in/ease-out camera moves.
static float hermite_sample(float p0, float p1, float p2, float p3, bool has_p0, bool has_p3, float t) {
    t = std::clamp(t, 0.0f, 1.0f);
    const float d = p2 - p1;
    if (std::fabs(d) < 1e-6f) return std::lerp(p1, p2, t);
    const auto tangent = [d](float d_adj, bool has_adj) {
        if (!has_adj) return d;
        if (d * d_adj <= 0.0f) return 0.0f; // reversal or stop: clamp tangent to prevent overshoot
        // Weighted harmonic mean preserves monotonicity and smooth ease-out deceleration.
        return 2.0f * (d_adj * d) / (d_adj + d);
    };
    const float m1 = tangent(has_p0 ? (p1 - p0) : 0.0f, has_p0);
    const float m2 = tangent(has_p3 ? (p3 - p2) : 0.0f, has_p3);
    const float t2 = t * t;
    const float t3 = t2 * t;
    return (2.0f * t3 - 3.0f * t2 + 1.0f) * p1 + (t3 - 2.0f * t2 + t) * m1 +
           (-2.0f * t3 + 3.0f * t2) * p2 + (t3 - t2) * m2;
}

// The view between two cameras. `turn_from` and `turn_to`, if given: around the same target, but turned as between those
// two instead. When `before`/`after` are given (without `turn_from`), interpolates with monotone cubic Hermite for
// C1-smooth ease-out zooms (e.g. village dialog framing). Validate its endpoints against the game camera before
// applying it to a GE scene.
static std::optional<interpolation::Matrix> evaluate_render_camera(
    const RenderCameraInput &older, const RenderCameraInput &newer, float phase,
    const RenderCameraInput *turn_from = nullptr, const RenderCameraInput *turn_to = nullptr,
    const RenderCameraInput *before = nullptr, const RenderCameraInput *after = nullptr) {
    using Vec3 = std::array<float, 3>;
    const auto sample = [phase](const Vec3 &a, const Vec3 &b) {
        return Vec3{std::lerp(a[0], b[0], phase), std::lerp(a[1], b[1], phase), std::lerp(a[2], b[2], phase)};
    };
    const auto sample_smooth = [phase](const Vec3 *p0, const Vec3 &p1, const Vec3 &p2, const Vec3 *p3) {
        if (!p0 && !p3) return Vec3{std::lerp(p1[0], p2[0], phase), std::lerp(p1[1], p2[1], phase), std::lerp(p1[2], p2[2], phase)};
        return Vec3{
            hermite_sample(p0 ? (*p0)[0] : 0.0f, p1[0], p2[0], p3 ? (*p3)[0] : 0.0f, p0 != nullptr, p3 != nullptr, phase),
            hermite_sample(p0 ? (*p0)[1] : 0.0f, p1[1], p2[1], p3 ? (*p3)[1] : 0.0f, p0 != nullptr, p3 != nullptr, phase),
            hermite_sample(p0 ? (*p0)[2] : 0.0f, p1[2], p2[2], p3 ? (*p3)[2] : 0.0f, p0 != nullptr, p3 != nullptr, phase),
        };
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
    const auto &from = turn_from ? *turn_from : older;
    const auto &to = turn_to ? *turn_to : newer;
    const bool use_hermite = !turn_from && (before != nullptr || after != nullptr);
    const auto target = use_hermite
                            ? sample_smooth(before ? &before->target : nullptr, older.target, newer.target,
                                            after ? &after->target : nullptr)
                            : sample(older.target, newer.target);
    auto eye = use_hermite
                   ? sample_smooth(before ? &before->eye : nullptr, from.eye, to.eye, after ? &after->eye : nullptr)
                   : sample(from.eye, to.eye);
    if (turn_from) {
        const auto around = sample(from.target, to.target);
        for (std::size_t i = 0; i < eye.size(); ++i) eye[i] += target[i] - around[i];
    }
    Vec3 back{eye[0] - target[0], eye[1] - target[1], eye[2] - target[2]};
    if (!normalize(back)) return std::nullopt;
    auto right = cross(use_hermite ? sample_smooth(before ? &before->up : nullptr, from.up, to.up,
                                                   after ? &after->up : nullptr)
                                   : sample(from.up, to.up),
                       back);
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

// The game's dialog framing zooms by changing the perspective scale between ticks. Such a pair
// stays interpolable: everything but the x/y scale matches and the scale changes moderately.
static bool perspective_zoom_between(const std::array<float, 16> &older, const std::array<float, 16> &newer) {
    const auto perspective = [](const std::array<float, 16> &m) {
        return std::fabs(m[11] + 1.0f) < 1e-4f && std::fabs(m[15]) < 1e-4f && m[0] > 0.0f && m[5] > 0.0f;
    };
    if (!perspective(older) || !perspective(newer)) return false;
    for (std::size_t i = 0; i < newer.size(); ++i) {
        if (i == 0u || i == 5u) continue;
        if (!(std::fabs(older[i] - newer[i]) <= 1e-4f * std::max(1.0f, std::fabs(newer[i])))) return false;
    }
    const float x = newer[0] / older[0], y = newer[5] / older[5];
    return x > 0.8f && x < 1.25f && y > 0.8f && y < 1.25f;
}

void VkBackend::discard_native_scene() noexcept {
    if (native_scene_pending_) blend_newer_.clear();
    native_scene_pending_.reset();
    native_camera_window_.reset();
    native_test_deadline_ = {};
    reset_frame_gen();
}

std::optional<RenderCameraInput> VkBackend::newest_turn(const NativeCameraWindow &window) const {
    // The game has chosen the next update's camera about when this window starts, a whole update before its scene is
    // drawn. The turn around the hunter can show at once; the hunter and the world keep their own time.
    if (!early_turn_ || window.endpoint_only || !window.current.steered) return std::nullopt;
    RenderCameraInput next;
    {
        std::lock_guard<std::mutex> lock(live_->semantic_mutex);
        next = live_->render_cameras[(window.current.flip + 1u) % live_->render_cameras.size()];
    }
    interpolation::RigidMotion motion{};
    // Not there yet, or a cut: the turn waits where the last one ended.
    if (next.flip != window.current.flip + 1u || !next.steered || !next.has_look_at ||
        next.camera != window.current.camera || next.area != window.current.area ||
        !interpolation::rigid_between(window.current.view, next.view, motion) ||
        interpolation::rotation_angle_degrees(window.current.view, next.view) >
            interpolation::CutThresholds{}.max_camera_angle_degrees)
        return window.current;
    return next;
}

void VkBackend::publish_native_scene(std::uint64_t guest_flip, std::chrono::steady_clock::time_point now) {
    // Real frames slower than usual can miss a whole scene. Dropped, it would leave this one without the scene before
    // it: its objects could not be paired and would jump, under a smooth camera.
    if (native_scene_pending_ && native_raw_ready_ && native_raw_scene_ == blend_newer_.scene) activate_native_scene(true);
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
        if (pace_trace_) count_pace_fallback(reason);
        if (pace_trace_ && guest_flip % 30u == 0u) {
            std::fprintf(stderr, "[vk][native-camera-check] flip=%llu world_list=%llu skipped=%s\n",
                         static_cast<unsigned long long>(guest_flip),
                         static_cast<unsigned long long>(world_list_flip_), reason);
        }
    };
    if (!guest_flip || !interpolator_.ready()) return reject("mode");
    if (cur_snap_.unblendable) return reject("feedback");
    if (cur_snap_.raw_verts.empty()) return reject("no_geometry");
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
        if (source >= 2u) {
            window.before = cameras[(source - 2u) % cameras.size()];
            window.has_before = window.before.flip + 2u == source && window.before.has_look_at &&
                                window.before.area == window.current.area &&
                                window.before.camera == window.current.camera;
        }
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
    window.projection_blend = current.projection != previous.projection &&
                              perspective_zoom_between(previous.projection, current.projection);
    const bool continuous = current.has_look_at && previous.has_look_at && previous.flip + 1u == source &&
                            current.area == previous.area && current.camera == previous.camera &&
                            (current.projection == previous.projection || window.projection_blend) &&
                            view_matches(previous);
    if (pace_trace_ && guest_flip % 30u == 0u) {
        std::fprintf(stderr, "[vk][native-camera-check] flip=%llu area=%u endpoint=%d projection=%d look_at=%d continuous=%d\n",
                     static_cast<unsigned long long>(guest_flip), static_cast<unsigned>(current.area),
                     endpoint_ok, scene_ok, current.has_look_at, continuous);
    }
    if (frame_trace_ && (!continuous || window.projection_blend)) {
        unsigned changed = 0u;
        for (std::size_t i = 0; i < current.projection.size(); ++i)
            if (current.projection[i] != previous.projection[i]) changed |= 1u << i;
        std::fprintf(stderr, "[vk][native-camera-break] flip=%llu continuous=%d look_at=%d/%d adjacent=%d area=%d "
                             "camera=%d projection_changed=%04x zoom=%d previous_view=%d target_dist=%.1f\n",
                     static_cast<unsigned long long>(guest_flip), continuous, current.has_look_at,
                     previous.has_look_at, previous.flip + 1u == source, current.area == previous.area,
                     current.camera == previous.camera, changed, window.projection_blend, view_matches(previous),
                     std::hypot(previous.eye[0] - previous.target[0], previous.eye[1] - previous.target[1],
                                previous.eye[2] - previous.target[2]));
    }
    if (!endpoint_ok) return reject("camera_mismatch");
    if (!scene_ok) return reject("no_camera_draw");
    if (!interpolation::affine_inverse(current.view, window.inverse_current)) return reject("camera_singular");
    window.endpoint_only = !continuous;
    if (continuous) {
        interpolation::RigidMotion motion{};
        if (!interpolation::rigid_between(previous.view, current.view, motion)) return reject("camera_motion");
        const auto angle = interpolation::rotation_angle_degrees(previous.view, current.view);
        const auto distance = std::hypot(motion.translation[0], motion.translation[1], motion.translation[2]);
        const interpolation::CutThresholds cut{};
        if (frame_trace_ && (angle > cut.max_camera_angle_degrees || distance > cut.max_camera_distance))
            std::fprintf(stderr, "[vk][native-camera-cut] flip=%llu angle=%.2f distance=%.1f\n",
                         static_cast<unsigned long long>(guest_flip), angle, distance);
        if (angle > cut.max_camera_angle_degrees || distance > cut.max_camera_distance) {
            // A cut is drawn at the new camera only, like a camera switch. Rejecting it would show this guest
            // frame, whose lighting was already skipped because the native window was still open: a
            // blown-out flash at every fall or knockback cut.
            window.endpoint_only = true;
        } else {
            window.stationary = angle < 0.005f && distance < 0.05f;
        }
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
    window.expires = std::chrono::steady_clock::time_point::max();
    cur_snap_.lighting_zone = lighting_.active_zone();
    if (native_camera_window_) {
        auto &active = *native_camera_window_;
        if (active.current.flip + 1u == current.flip &&
            active.current.area == current.area && active.current.camera == current.camera &&
            (active.current.projection == current.projection || window.projection_blend) &&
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

// `superseded`: the next scene is here before a native frame took this one, which the worker has staged.
bool VkBackend::activate_native_scene(bool superseded) {
    const bool staged = recording_on_native_worker_ || superseded;
    // The active scene's endpoint is where the pending one starts: keep drawing it while the pairing job finishes
    // (staging usually precedes activation by about a millisecond), up to a few milliseconds.
    // Once the next window starts, deferring activation would spread a held endpoint over an
    // entire xN bundle. Collect the pending pair below before sampling the new window instead.
    if (!superseded && recording_on_native_worker_ && native_pair_job_.valid() && native_camera_window_ &&
        (native_fg_ < 2 || std::chrono::steady_clock::now() < native_scene_pending_->window.start) &&
        std::chrono::steady_clock::now() < native_camera_window_->expires &&
        std::chrono::steady_clock::now() - native_pair_launched_ < std::chrono::milliseconds(3) &&
        !native_pair_job_.is_ready()) {
        if (pace_trace_ && native_pair_deferred_ != native_pair_launched_) ++pace_pair_late_;
        native_pair_deferred_ = native_pair_launched_;
        return false;
    }
    // Frame generation samples a little behind (fg_sample_ns): the active scene still covers that until the pending one
    // starts.
    if (const auto now = std::chrono::steady_clock::now();
        !superseded && frame_gen_active() && native_camera_window_ && now < native_camera_window_->expires &&
        fg_sample_ns(steady_ns(now)) < steady_ns(native_scene_pending_->window.start)) return false;
    const int slot = staged ? -1 : pick_ready_raw_slot(native_camera_window_ ? raw_old_slot_ : -1, -1);
    if (staged ? native_raw_scene_ != blend_newer_.scene : slot < 0) return false;
    const auto publication = std::exchange(native_scene_pending_, std::nullopt);
    const bool ready = staged ? native_raw_ready_
                              : upload_snap_raw(raw_ring_[slot], blend_newer_.raw_verts, blend_newer_.skin_verts);
    if (!ready) {
        blend_newer_.clear();
        native_camera_window_.reset();
        if (last_shown_slot_ != 0 && !last_shown_unlit_)
            present_ordinary(last_shown_slot_, last_shown_uv_[0], last_shown_uv_[1], last_shown_linear_,
                             {SampleKind::Guest, last_shown_scene_});
        return false;
    }
    raw_old_slot_ = slot;
    if (slot >= 0) raw_next_slot_ = (slot + 1) % 3;
    std::uint64_t paired_scene = 0u;
    if (native_pair_job_.valid()) {
        paired_scene = native_pair_job_.get();
        if (native_pair_staged_.scene != blend_newer_.scene) paired_scene = 0u;
        if (paired_scene && pace_trace_) {
            pace_pair_eligible_ += native_pair_counts_[0];
            pace_pair_matched_ += native_pair_counts_[1];
            pace_pair_vertex_ += native_pair_counts_[2];
            pace_pair_bone_ += native_pair_counts_[3];
        }
    }
    if (staged) {
        // Rotate: the active raw buffer becomes the previous scene's, the staged one active, and the oldest one
        // (no longer read once its last frame retires) the next staging buffer.
        std::swap(native_raw_prev_, native_raw_);
        std::swap(native_raw_, native_raw_staging_);
        native_raw_prev_scene_ = native_pair_active_.scene;
        std::swap(native_pair_active_, native_pair_staged_);
        if (native_pair_active_.scene != blend_newer_.scene) native_pair_active_.scene = 0u;
    }
    std::swap(blend_older_, blend_newer_);
    if (staged) {
        // The outgoing scene's vertices are the CPU side of native_raw_prev_ (no copy).
        native_pair_prior_raw_.swap(blend_newer_.raw_verts);
        native_pair_prior_scene_ = blend_newer_.scene;
    }
    blend_newer_.clear();
    native_camera_window_ = publication->window;
    auto &retained = *native_camera_window_;
    // Drawable once its pairing job is done, about a millisecond after its launch.
    if (const auto late = steady_ns(native_pair_launched_) + 1'500'000 - steady_ns(retained.start); late < 12'000'000)
        native_handover_ns_ = std::max<std::int64_t>({late, native_handover_ns_ + (late - native_handover_ns_) / 64, 0});
    const auto guest_flip = publication->guest_flip;
    const auto &scene = blend_older_;
    if (staged) {
        std::swap(prepared_, pending_prepared_);
        native_pair_scene_ = paired_scene;
        std::swap(native_prior_pairs_, native_pairs_);
        std::swap(native_prior_pair_bones_, native_pair_bones_);
        native_pairs_.clear();
        if (paired_scene) {
            std::swap(native_pair_bones_, native_pair_bone_results_);
            native_pair_camera_ = native_pair_result_camera_;
            const auto &prior_draws = pending_prepared_.draws; // just swapped out
            const auto shared = std::bit_cast<std::uint32_t>(kMaxDeformShared);
            const auto unique = std::bit_cast<std::uint32_t>(600.0f); // as frame generation's unique skinned meshes
            for (const auto &pair : native_pair_results_) {
                if (pair.draw >= prepared_.draws.size() || !prepared_.draws[pair.draw].active) continue;
                auto &draw = prepared_.draws[pair.draw];
                draw.pair = static_cast<std::uint32_t>(native_pairs_.size());
                prepared_.transform_of[pair.draw] = static_cast<std::uint32_t>(prepared_.shared.size()) + draw.pair;
                native_pairs_.push_back(pair);
                if (pair.prior_draw < prior_draws.size()) native_pairs_.back().prior = prior_draws[pair.prior_draw].pair;
                if (pair.has_vertex_pair) {
                    draw.new_start = pair.new_start;
                    draw.max_deform_bits = pair.unique_skin ? unique : shared;
                }
            }
        }
    } else {
        prepare_native_draws(scene, prepared_);
        native_pair_scene_ = 0u;
        native_pairs_.clear();
        native_prior_pairs_.clear();
    }
    finish_prepared_scene();
    if (native_shadows_.area != retained.current.area) {
        // A new area can have a similar camera transform but has no matching prior surfaces.
        native_history_valid_ = false;
        fsr_need_reset_ = true;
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


std::int64_t VkBackend::fg_sample_ns(std::int64_t start) const noexcept {
    // Stay the hand-over time behind: samples between a scene's end and the next one's arrival would repeat the end and
    // then leap.
    const auto latest = start - native_handover_ns_;
    if (native_fg_ < 2 || fg_last_sample_ns_ == 0) return latest;
    // xN shows its frames evenly whatever the real frames' start times, so their content advances evenly too: by the
    // mean interval, drifting toward the start times (less a margin for late ones).
    const auto period = std::max<std::int64_t>(native_rate_period_ns_, fg_real_cap_period().count());
    const auto even = fg_last_sample_ns_ + period;
    const auto off = latest - 1'500'000 - even;
    if (std::abs(off) >= period / 2) return latest;
    return std::min(latest, even + std::clamp(off / 8, -period / 32, period / 32));
}

void VkBackend::note_gpu_passes(const std::array<double, kGpuPasses.size()> &pass_us, const NativeFrameWork &work) {
    const auto now = steady_ns(std::chrono::steady_clock::now());
    const double gap_us = work.gap_us, period_us = static_cast<double>(native_rate_period_ns_) / 1000.0;
    // Slow on the GPU, or a late start that the GPU does not explain.
    const bool slow = gpu_pass_mean_us_[0] > 0.0 &&
                      (pass_us[0] > std::max(gpu_pass_mean_us_[0] * 1.5, gpu_pass_mean_us_[0] + 2000.0) ||
                       (gap_us > std::max(period_us * 1.5, period_us + 4000.0) && gap_us < 1e6));
    if (slow && now - slow_frame_log_ns_ >= 250'000'000) {
        slow_frame_log_ns_ = now;
        std::string passes;
        char text[64];
        for (std::size_t i = 0; i < kGpuPasses.size(); ++i) {
            if (pass_us[i] < 50.0 && gpu_pass_mean_us_[i] < 50.0) continue;
            std::snprintf(text, sizeof(text), " %s=%.0f/%.0f", kGpuPasses[i].name, pass_us[i], gpu_pass_mean_us_[i]);
            passes += text;
        }
        std::fprintf(stderr, "[vk][slow-frame] area=%u gap_us=%u cpu_us=%u ge_us=%u slot_wait_us=%u batches=%u "
                             "raw_verts=%u rt_tris=%u rt_static_tris=%u textures=%u texture_kb=%u pack_textures=%u "
                             "pack_kb=%u pipelines=%u pipeline_us=%u gpu_us/mean:%s\n",
                     pace_area_, work.gap_us, work.cpu_us, work.ge_us, work.slot_wait_us, work.batches, work.raw_verts,
                     work.rt_triangles, work.rt_static_triangles, work.textures, work.texture_bytes / 1024u,
                     work.pack_textures, work.pack_bytes / 1024u, work.pipelines, work.pipeline_us, passes.c_str());
    }
    for (std::size_t i = 0; i < pass_us.size(); ++i) {
        gpu_pass_sum_us_[i] += pass_us[i];
        auto &mean = gpu_pass_mean_us_[i];
        mean = mean == 0.0 ? pass_us[i] : mean + (pass_us[i] - mean) / 128.0;
    }
    ++gpu_pass_frames_;
    gpu_pass_static_tris_ += work.rt_static_triangles;
    if (now - gpu_pass_log_ns_ < 1'000'000'000) return;
    gpu_pass_log_ns_ = now;
    std::fprintf(stderr, "[vk][gpu-passes] area=%u frames=%u batches=%u rt_tris=%u rt_static_tris=%u gpu_mhz=%d "
                         "gpu_w=%.1f cpu_w=%.1f us:",
                 pace_area_, gpu_pass_frames_, work.batches, work.rt_triangles, gpu_pass_static_tris_,
                 live_->perf.gpu_mhz.load(std::memory_order_relaxed),
                 static_cast<double>(live_->perf.gpu_watts.load(std::memory_order_relaxed)),
                 static_cast<double>(live_->perf.cpu_watts.load(std::memory_order_relaxed)));
    for (std::size_t i = 0; i < pass_us.size(); ++i)
        std::fprintf(stderr, " %s=%.0f", kGpuPasses[i].name, gpu_pass_sum_us_[i] / gpu_pass_frames_);
    std::fputc('\n', stderr);
    gpu_pass_sum_us_.fill(0.0);
    gpu_pass_frames_ = 0;
    gpu_pass_static_tris_ = 0;
}

void VkBackend::render_native_camera(std::chrono::steady_clock::time_point now) {
    if (!native_camera_window_ || now >= native_camera_window_->expires || now < present_retry_ ||
        !gpu_frame_slot_ready(true)) return;
    // Check present backpressure BEFORE recording & raytracing a full native frame so Gamescope/compositor
    // backlog never causes us to render a full frame only for show_to_swapchain() to discard it on VK_TIMEOUT.
    if (!fg_render_ahead()) {
        const auto wait = wait_present_backlog();
        if (wait == VK_TIMEOUT) {
            if (pace_trace_) ++pace_present_retries_;
            present_retry_ = now + std::chrono::microseconds(500);
            return;
        }
        if (wait == VK_ERROR_OUT_OF_DATE_KHR) swapchain_dirty_ = true;
    }
    const auto cpu_start = std::chrono::steady_clock::now();
    if (native_frames_[0].cmd != VK_NULL_HANDLE) native_slot_ = native_next_slot();
    if (recording_on_native_worker_ && native_gpu_sample_seq_[native_slot_] != 0u) {
        // The slot's last frame has retired (gpu_frame_slot_ready), so its timestamps are there.
        struct Timestamp { std::uint64_t ticks, available; };
        std::array<Timestamp, kGpuQueryCount> times{};
        const auto result = vkGetQueryPoolResults(ctx_.device, native_gpu_queries_, native_gpu_query_base(),
                                                  native_gpu_query_count(),
                                                  sizeof(times), times.data(), sizeof(Timestamp),
                                                  VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if ((result == VK_SUCCESS || result == VK_NOT_READY) &&
            times[kGpuFrameBegin].available && times[kGpuFrameEnd].available) {
            const auto elapsed_us = [&](std::uint32_t begin, std::uint32_t end) -> double {
                if (!times[begin].available || !times[end].available) return -1.0;
                const auto ticks = (times[end].ticks - times[begin].ticks) & native_gpu_mask_;
                if (ticks > native_gpu_mask_ / 2u) return -1.0; // passes in another order this frame
                return ticks * native_gpu_ns_per_tick_ / 1000.0;
            };
            const auto seq = static_cast<unsigned long long>(native_gpu_sample_seq_[native_slot_]);
            const double draw_us = elapsed_us(kGpuFrameBegin, kGpuFrameEnd);
            if (draw_us > 0.0 && draw_us < 100'000.0) {
                native_gpu_busy_us_ = native_gpu_busy_us_ == 0.0 ? draw_us : native_gpu_busy_us_ * 0.9 + draw_us * 0.1;
                note_native_render_cost(std::chrono::nanoseconds(
                    static_cast<std::int64_t>((native_cpu_busy_us_ + draw_us) * 1000.0)));
                const float slot_scale = native_gpu_sample_drs_scale_[native_slot_];
                const bool drs_on = live_->dynamic_res.load(std::memory_order_relaxed);
                if (drs_on != drs_last_enabled_) {
                    drs_last_enabled_ = drs_on;
                    drs_.reset();
                    drs_last_update_ = {};
                    native_gpu_sample_drs_scale_.fill(0.0f);
                } else if (drs_on && slot_scale > 0.0f) {
                    // Skip stale retiring frames rendered at a higher resolution than the current scale so in-flight
                    // pipeline latency does not trigger cascading downscales before the new resolution finishes.
                    if (slot_scale <= drs_.scale() + 0.001f) {
                        const float dt_sec =
                            drs_last_update_.time_since_epoch().count() != 0
                                ? static_cast<float>(std::clamp(
                                      std::chrono::duration<double>(cpu_start - drs_last_update_).count(),
                                      0.0005, 0.25))
                                : 0.016f;
                        drs_last_update_ = cpu_start;
                        const double total_gpu_us = draw_us + (frame_gen_active() ? fg_gpu_busy_us_ : 0.0);
                        const double target_us = drs_target_frame_us();
                        const float min_scale =
                            static_cast<float>(LiveSettings::normalize_dynamic_res_min(
                                live_->dynamic_res_min.load(std::memory_order_relaxed))) * 0.01f;
                        const float prev_scale = drs_.scale();
                        const bool changed = drs_.update(total_gpu_us, target_us, dt_sec, min_scale);
                        if ((pace_trace_ || frame_trace_) && changed) {
                            std::fprintf(stderr, "[vk][drs] scale=%.3f->%.3f gpu_us=%.0f target_us=%.0f util=%.2f\n",
                                         prev_scale, drs_.scale(), total_gpu_us, target_us,
                                         target_us > 0.0 ? total_gpu_us / target_us : 0.0);
                        }
                    }
                }
            }
            if (frame_trace_)
                std::fprintf(stderr, "[vk][native-gpu] seq=%llu draw_us=%.2f placement_us=%.2f\n",
                             seq, draw_us, elapsed_us(kGpuPlacementBegin, kGpuPlacementEnd));
            if (native_pass_timing_) {
                std::array<double, kGpuPasses.size()> pass_us{};
                for (std::size_t i = 0; i < pass_us.size(); ++i)
                    pass_us[i] = std::max(elapsed_us(kGpuPasses[i].begin, kGpuPasses[i].end), 0.0);
                if (pass_us[0] < 100'000.0) note_gpu_passes(pass_us, native_frame_work_[native_slot_]);
            }
            if (native_pass_trace_) {
                const auto post_end = elapsed_us(kGpuFrameBegin, kGpuPostEnd);
                const auto scene_end = elapsed_us(kGpuFrameBegin, kGpuSceneEnd);
                const bool post_in_scene = post_end >= 0.0 && scene_end >= post_end;
                std::fprintf(stderr, "[vk][native-gpu-passes] seq=%llu shadow_us=%.2f scene_span_us=%.2f "
                                     "water_us=%.2f soft_depth_us=%.2f post_us=%.2f upscale_us=%.2f post_in_scene=%d scene_tail_us=%.2f\n",
                             seq, elapsed_us(kGpuShadowBegin, kGpuSceneBegin), elapsed_us(kGpuSceneBegin, kGpuSceneEnd),
                             elapsed_us(kGpuWaterBegin, kGpuWaterEnd), elapsed_us(kGpuSoftDepthBegin, kGpuSoftDepthEnd),
                             elapsed_us(kGpuPostBegin, kGpuPostEnd), elapsed_us(kGpuUpscaleBegin, kGpuUpscaleEnd),
                             post_in_scene,
                             post_in_scene ? scene_end - post_end : -1.0);
            }
            if (native_lighting_trace_) {
                using Timing = vk::LightingGpuTiming;
                const Timing timing{native_gpu_queries_, kGpuTimestampCount}; // indices into times[]
                const auto pass_us = [&](Timing::Pass pass) {
                    return elapsed_us(timing.index(pass, false), timing.index(pass, true));
                };
                std::fprintf(stderr, "[vk][native-gpu-lighting] seq=%llu froxel_us=%.2f gather_us=%.2f exposure_us=%.2f "
                                     "denoise_us=%.2f composite_us=%.2f weather_vfx_us=%.2f fire_us=%.2f "
                                     "weather_particles_us=%.2f aa_us=%.2f\n",
                             seq, pass_us(Timing::Froxel), pass_us(Timing::Gather), pass_us(Timing::Exposure),
                             pass_us(Timing::Denoise), pass_us(Timing::Composite), pass_us(Timing::Weather),
                             pass_us(Timing::Fire), pass_us(Timing::WeatherParticles), pass_us(Timing::Aa));
                std::fprintf(stderr, "[vk][native-gpu-gather] seq=%llu gtao_us=%.2f "
                                     "bloom_extract_us=%.2f ssgi_us=%.2f\n",
                             seq, pass_us(Timing::Gtao),
                             pass_us(Timing::BloomExtract), pass_us(Timing::Ssgi));
                std::fprintf(stderr, "[vk][native-gpu-rt] seq=%llu rt_shadows_us=%.2f rt_gi_us=%.2f gi_lights=%u\n",
                             seq, pass_us(Timing::RtShadows), pass_us(Timing::RtGi),
                             active_rt_shadows().gi_light_count());
            }
        }
        native_gpu_sample_seq_[native_slot_] = 0;
    }
    auto &window = *native_camera_window_;
    const auto start_ns = steady_ns(now), gpu_ns = native_gpu_cost_ns();
    const bool gpu_idle = ctx_.query_timeline(ctx_.graphics_timeline) >= native_frame_signal();
    native_gpu_free_ns_ = gpu_idle ? start_ns : std::clamp(native_gpu_free_ns_, start_ns, start_ns + gpu_ns);
    std::int64_t sample_ns = start_ns; // never later: that content may not exist yet
    if (frame_gen_active()) {
        sample_ns = fg_sample_ns(start_ns);
    } else {
        // Sample for when the frame will show (native_show_lead_ns_): the GPU spaces the frames, or the cap does.
        const auto recorded_ns = start_ns + static_cast<std::int64_t>(native_cpu_busy_us_ * 1000.0);
        const auto lead_ns = std::max(std::max(recorded_ns, native_gpu_free_ns_) + gpu_ns,
                                      steady_ns(pacer_.present_deadline(now))) - start_ns;
        native_show_lead_ns_ = std::max(lead_ns, native_show_lead_ns_ + (lead_ns - native_show_lead_ns_) / 64);
        sample_ns -= std::min<std::int64_t>(native_show_lead_ns_ - lead_ns, 8'000'000);
        // The prediction jitters by a millisecond or two and the screen does not: advance by the mean interval, a
        // quarter of the way toward it. After a pause it starts again; it never goes back.
        const auto even = native_last_sample_ns_ + native_rate_period_ns_;
        if (const auto off = sample_ns - even; off < native_rate_period_ns_)
            sample_ns = std::min(start_ns, even + std::max(off, -native_rate_period_ns_) / 4);
        native_last_sample_ns_ = sample_ns;
    }
    const auto sample_time = std::clamp(std::chrono::steady_clock::time_point(std::chrono::nanoseconds(sample_ns)),
                                        window.start, window.end);
    const auto delay = now - sample_time;
    native_frame_timing_ = {.start_ns = start_ns, .sample_ns = steady_ns(sample_time)};
    {
        // The real frame rate for the log and the refresh for the menu (a long gap is a pause, not a rate).
        const auto dt = start_ns - native_rate_last_ns_;
        native_rate_last_ns_ = start_ns;
        frame_work_.gap_us = static_cast<std::uint32_t>(std::clamp<std::int64_t>(dt / 1000, 0, 1'000'000));
        if (dt >= 2'000'000 && dt <= 100'000'000) {
            native_rate_period_ns_ = native_rate_period_ns_ == 0 ? dt : (native_rate_period_ns_ * 15 + dt) / 16;
            live_->display_hz.store(static_cast<int>((1'000'000'000LL + fg_refresh_ns() / 2) / fg_refresh_ns()),
                                    std::memory_order_relaxed);
        }
        if (start_ns - pace_log_ns_ >= 10'000'000'000LL && native_rate_period_ns_ > 0) {
            // Every ten seconds: the native rate against the refresh, and whether the display is what holds it.
            pace_log_ns_ = start_ns;
            const double fps = 1e9 / static_cast<double>(native_rate_period_ns_);
            const double hz = 1e9 / static_cast<double>(fg_refresh_ns());
            const auto mode = swapchain_.present_mode;
            const bool waits_for_refresh = mode != VK_PRESENT_MODE_MAILBOX_KHR && mode != VK_PRESENT_MODE_IMMEDIATE_KHR;
            const int limit = pacer_.fps_limit();
            std::fprintf(stderr, "[vk][rate] native %.1f fps, display %.1f Hz, present=%s vrr=%s limit=%s cap=%.1f "
                                 "render=%.2f ms gpu=%.2f ms cpu=%.2f ms (can reach %.0f fps)%s\n",
                         fps, hz, vk::present_mode_name(mode),
                         swapchain_.timing.vrr == 1 ? "yes" : swapchain_.timing.vrr == 0 ? "no" : "unknown",
                         limit == FramePacer::kAutoFps ? "auto" : limit == 0 ? "uncapped" : std::to_string(limit).c_str(),
                         pacer_.cap_fps(), std::chrono::duration<double, std::milli>(native_render_cost_).count(),
                         native_gpu_busy_us_ / 1000.0, native_cpu_busy_us_ / 1000.0,
                         std::max(native_gpu_busy_us_, native_cpu_busy_us_) > 0.0
                             ? 1e6 / std::max(native_gpu_busy_us_, native_cpu_busy_us_) : 0.0,
                         pacer_.capped() && fps >= pacer_.cap_fps() * 0.95 ? " (at the cap)"
                         : waits_for_refresh && fps >= hz * 0.9          ? " (held at the refresh rate)"
                                                                          : "");
        }
    }
    const float phase = std::chrono::duration<float>(sample_time - window.start).count() /
                        std::chrono::duration<float>(window.end - window.start).count();
    native_frame_timing_.tick = static_cast<double>(blend_older_.scene - 1u) + phase;
    const auto turn = newest_turn(window);
    const bool turning = turn && interpolation::rotation_angle_degrees(window.current.view, turn->view) >= 0.005f;
    const bool at_endpoint = window.endpoint_only || (!turning && (window.stationary || phase >= 1.0f));
    // The first turn of the player's own catches up from the last scripted view.
    const auto *turn_from = !turn ? nullptr : window.previous.steered ? &window.current : &window.previous;
    // Peek the next camera flip when continuous so ease-out zooms get symmetric C1 Hermite tangents at zero latency.
    std::optional<RenderCameraInput> after_cam;
    if (!window.endpoint_only && !turning) {
        RenderCameraInput next{};
        {
            std::lock_guard<std::mutex> lock(live_->semantic_mutex);
            next = live_->render_cameras[(window.current.flip + 1u) % live_->render_cameras.size()];
        }
        if (next.flip == window.current.flip + 1u && next.has_look_at &&
            next.area == window.current.area && next.camera == window.current.camera) {
            after_cam = next;
        }
    }
    const RenderCameraInput *before_ptr = (window.has_before && !turning) ? &window.before : nullptr;
    const RenderCameraInput *after_ptr = after_cam ? &*after_cam : nullptr;
    const auto view = at_endpoint ? std::optional{window.current.view}
                                  : evaluate_render_camera(window.previous, window.current, phase, turn_from,
                                                           turn ? &*turn : nullptr, before_ptr, after_ptr);
    if (!view) {
        window.expires = now;
        return;
    }
    NativeRenderSample sample{
        at_endpoint ? interpolation::identity() : interpolation::multiply(*view, window.inverse_current),
        native_frame_timing_.tick / FramePacer::kNativeFps,
        window.inverse_current,
        *view,
    };
    if (window.projection_blend && !at_endpoint) {
        sample.current_projection = &window.current.projection;
        sample.sampled_projection = window.current.projection;
        const bool has_p0 = before_ptr &&
                            (before_ptr->projection == window.previous.projection ||
                             perspective_zoom_between(before_ptr->projection, window.previous.projection));
        const bool has_p3 = after_ptr &&
                            (after_ptr->projection == window.current.projection ||
                             perspective_zoom_between(window.current.projection, after_ptr->projection));
        // Interpolate reciprocal x/y perspective scale (tan(fov/2)) with monotone Hermite so zoom speed stays even.
        for (const std::size_t idx : {std::size_t{0}, std::size_t{5}}) {
            const float p1 = 1.0f / window.previous.projection[idx];
            const float p2 = 1.0f / window.current.projection[idx];
            const float p0 = has_p0 ? (1.0f / before_ptr->projection[idx]) : 0.0f;
            const float p3 = has_p3 ? (1.0f / after_ptr->projection[idx]) : 0.0f;
            sample.sampled_projection[idx] = 1.0f / hermite_sample(p0, p1, p2, p3, has_p0, has_p3, phase);
        }
    }
    if (native_frames_[0].cmd != VK_NULL_HANDLE) {
        submit_recorded_without_present();
        if (graphics_failed_) return;
        recording_native_ = true;
    }
    const bool rendered = render_scene_sample(phase, sample);
    if (recording_native_) {
        submit_recorded_without_present();
        recording_native_ = false;
    }
    if (rendered) {
        if (native_actor_motion_trace_) trace_native_object_motion(sample);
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
        const bool held = (window.stationary && !turning) || phase == window.last_phase;
        window.last_phase = phase;
        if (const double record_us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() -
                                                                               cpu_start).count();
            record_us > 0.0 && record_us < 100'000.0) {
            native_cpu_busy_us_ = native_cpu_busy_us_ == 0.0 ? record_us : native_cpu_busy_us_ * 0.9 + record_us * 0.1;
            frame_work_.cpu_us = static_cast<std::uint32_t>(record_us);
        }
        if (recording_on_native_worker_ && native_gpu_queries_) {
            native_gpu_sample_seq_[native_slot_] = submit_sequence_;
            native_gpu_sample_drs_scale_[native_slot_] =
                live_->dynamic_res.load(std::memory_order_relaxed) ? drs_.scale() : 1.0f;
            frame_work_.batches = static_cast<std::uint32_t>(blend_older_.batches.size());
            frame_work_.raw_verts = static_cast<std::uint32_t>(blend_older_.raw_verts.size());
            frame_work_.rt_triangles = rt_place_triangles_;
            frame_work_.pack_bytes = static_cast<std::uint32_t>(pack_streamer_.take_uploaded_bytes());
            frame_work_.pipelines = std::exchange(pipelines_.compiled, 0u);
            frame_work_.pipeline_us = std::exchange(pipelines_.compile_us, 0u);
            native_frame_work_[native_slot_] = std::exchange(frame_work_, {});
        }
        if (frame_trace_) {
            std::fprintf(stderr, "[vk][native-camera] seq=%llu scene=%llu source_flip=%llu phase=%.5f held=%d "
                                 "past_window=%d visual_sec=%.6f sample_age_us=%lld visual_delay_us=%lld "
                                 "view_z=(%.6f,%.6f,%.6f) view_t=(%.3f,%.3f,%.3f) cpu_record_us=%lld pending_scene=%llu "
                                 "request_us=%lld back=%.3f\n",
                         static_cast<unsigned long long>(submit_sequence_),
                         static_cast<unsigned long long>(blend_older_.scene),
                         static_cast<unsigned long long>(window.current.flip), static_cast<double>(phase), held,
                         now >= window.end, sample.visual_time_sec,
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             now - window.start).count()),
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(delay).count()),
                         (*view)[2], (*view)[6], (*view)[10], (*view)[12], (*view)[13], (*view)[14],
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             std::chrono::steady_clock::now() - cpu_start).count()),
                         static_cast<unsigned long long>(native_scene_pending_ ? blend_newer_.scene : 0u),
                         static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(
                             now.time_since_epoch()).count()),
                         static_cast<double>(native_back_));
        }
    }
}

void VkBackend::blend_native_shadow_casters(std::span<const vk::ShadowVertex> vertices, vk::ShadowVertex *out,
                                            const NativeRenderSample &native) const {
    // Some draws (characters drawn with the camera folded into their world matrix) give their "world" positions in
    // eye space; draw.view takes them to eye space either way. So every caster goes through its draw's view and the
    // camera, blended or not: left as captured, those shadows fall near the origin and vanish on unblended frames.
    const bool blend = native_back_ > 0.0f && native_pair_scene_ != 0u;
    const auto &scene = blend_older_;
    const bool prior = native_prior_ready();
    const float back = native_back_;
    const auto &to_world = native.inverse_camera; // the newest scene's eye space to the world
    const auto place = [](const interpolation::Matrix &m, const float *p) {
        std::array<float, 3> out;
        for (std::size_t axis = 0; axis < 3u; ++axis)
            out[axis] = m[axis] * p[0] + m[4u + axis] * p[1] + m[8u + axis] * p[2] + m[12u + axis];
        return out;
    };
    const auto set = [out](std::size_t i, const vk::ShadowVertex &v, const std::array<float, 3> &p) {
        out[i] = {p[0], p[1], p[2], v.u, v.v};
    };
    // Equal-sized skinned meshes vertex by vertex, where the shadow triangle is an unclipped raw triangle.
    const auto blend_vertices = [&](const ShadowSource &source, const PreparedDraw &pd, const NativePair &pair,
                                    const interpolation::DrawSummary &draw) {
        if (!pair.has_vertex_pair || !prior || source.raw_start == UINT32_MAX || source.raw_start < pd.old_start)
            return false;
        const std::size_t first = pd.new_start + (source.raw_start - pd.old_start);
        if (first + (source.end - source.begin) > native_pair_prior_raw_.size()) return false;
        constexpr float kMaxStep = 600.0f; // place_v2's guard for unique skinned meshes
        for (auto i = source.begin; i < source.end; ++i) {
            const auto &v = vertices[i];
            const float p[3]{v.x, v.y, v.z};
            auto eye = place(draw.view, p);
            const auto then = place(pair.prev_view, native_pair_prior_raw_[first + i - source.begin].world_pos);
            const float dx = then[0] - eye[0], dy = then[1] - eye[1], dz = then[2] - eye[2];
            if (dx * dx + dy * dy + dz * dz < kMaxStep * kMaxStep)
                for (std::size_t axis = 0; axis < 3u; ++axis) eye[axis] = std::lerp(eye[axis], then[axis], back);
            set(i, v, place(to_world, eye.data()));
        }
        return true;
    };
    // Clipped shadow triangles and rigid parts follow the draw's own motion (one matrix per draw).
    std::uint32_t cached_draw = UINT32_MAX;
    interpolation::Matrix m;
    const auto blend_transform = [&](const ShadowSource &source, const NativePair &pair,
                                     const interpolation::DrawSummary &draw) -> bool {
        if (cached_draw != source.draw) {
            interpolation::Matrix eye;
            if (pair.has_rigid) eye = interpolation::multiply(interpolation::rigid_at(pair.rm, back), draw.view);
            else if (pair.has_inv_world_old)
                eye = interpolation::multiply(interpolation::blend_affine(pair.eye_old, pair.eye_new, back),
                                              pair.inv_world_old);
            else return false;
            m = interpolation::multiply(to_world, eye);
            cached_draw = source.draw;
        }
        for (auto i = source.begin; i < source.end; ++i) {
            const auto &v = vertices[i];
            const float p[3]{v.x, v.y, v.z};
            set(i, v, place(m, p));
        }
        return true;
    };
    // Unblended: the newest scene's own placement.
    std::uint32_t settled_draw = UINT32_MAX;
    interpolation::Matrix settled;
    const auto settle = [&](const ShadowSource &source, const interpolation::DrawSummary &draw) {
        if (settled_draw != source.draw) {
            settled = interpolation::multiply(to_world, draw.view);
            settled_draw = source.draw;
        }
        for (auto i = source.begin; i < source.end; ++i) {
            const auto &v = vertices[i];
            const float p[3]{v.x, v.y, v.z};
            set(i, v, place(settled, p));
        }
    };
    std::uint64_t traced_object = 0;
    unsigned traced = 0;
    for (const auto &source : scene.shadow_sources) {
        if (source.draw >= scene.summaries.size() || source.end > vertices.size()) continue;
        const auto &draw = scene.summaries[source.draw];
        const bool prepared = blend && source.draw < prepared_.draws.size() && prepared_.draws[source.draw].active;
        const NativePair *pair = prepared ? native_pair(prepared_.draws[source.draw]) : nullptr;
        if (pair == nullptr || (!blend_vertices(source, prepared_.draws[source.draw], *pair, draw) &&
                                !blend_transform(source, *pair, draw))) {
            settle(source, draw);
            continue;
        }
        if (native_actor_motion_trace_ && pair->unique_skin && traced < 24u && draw.key_hash != traced_object) {
            traced_object = draw.key_hash;
            ++traced;
            const auto v = out[source.begin]; // trace only: reads back upload memory
            std::fprintf(stderr, "[vk][native-shadow-motion] seq=%llu scene=%llu object=%llx back=%.3f "
                                 "world=(%.4f,%.4f,%.4f)\n",
                         static_cast<unsigned long long>(submit_sequence_), static_cast<unsigned long long>(scene.scene),
                         static_cast<unsigned long long>(draw.key_hash), static_cast<double>(back), v.x, v.y, v.z);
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
    for (std::size_t i = 0; i < scene.summaries.size() && i < prepared_.draws.size() && traced < 24u; ++i) {
        const auto &pd = prepared_.draws[i];
        const auto &draw = scene.summaries[i];
        if (!pd.active || !draw.eligible || !draw.skinned) continue;
        const NativePair *pair = native_pair(pd);
        if (pair == nullptr || !pair->unique_skin) continue;
        const auto &raw = scene.raw_verts[pd.old_start];
        const auto apply = [](const interpolation::Matrix &m, const float *p) {
            std::array<float, 3> out;
            for (std::size_t axis = 0; axis < 3u; ++axis)
                out[axis] = m[axis] * p[0] + m[4u + axis] * p[1] + m[8u + axis] * p[2] + m[12u + axis];
            return out;
        };
        auto eye = apply(draw.view, raw.world_pos);
        if (blend && pair->has_vertex_pair && pd.new_start < native_pair_prior_raw_.size()) {
            const auto prior = apply(pair->prev_view, native_pair_prior_raw_[pd.new_start].world_pos);
            for (std::size_t axis = 0; axis < 3u; ++axis) eye[axis] = std::lerp(eye[axis], prior[axis], native_back_);
        } else if (blend && pair->has_rigid) {
            eye = apply(interpolation::rigid_at(pair->rm, native_back_), eye.data());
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

bool VkBackend::try_yield_vertex_decode() {
    // Let one handoff render the active capture without starving pending preparation.
    if (!native_ge_yield_due_ || !native_camera_window_ ||
        (native_scene_pending_ && native_scene_pending_->used_active_handoff) ||
        !native_worker_has_scene() || graphics_failed_ || swapchain_dirty_ ||
        test_pack_trim_pending_ || test_texture_trim_pending_ ||
        (!batch_.empty() && setup_.self_sampled) || (lighting_.ready() && !native_lighting_)) return false;

    const auto now = std::chrono::steady_clock::now();
    if (now < *native_ge_yield_due_ || now < present_retry_ || now >= native_camera_window_->expires) return false;
    // Throttle host polling while the guest still owns the mutex.
    native_ge_yield_due_ = now + std::chrono::microseconds(200);
    // Guest work comes first: the GE waits for a native frame only when the GPU would otherwise run dry. With one
    // still on it, the next waits for the GE to finish its list (a handoff per list held the GE back so long that
    // the game slowed to a few scenes a second). Waiting until the GPU had already run dry cost a frame per list.
    if (!gpu_frame_slot_ready(true) || native_gpu_start_due(now) > now) return false;
    const auto [width, height] = window_size();
    if (width <= 0 || height <= 0 || static_cast<std::uint32_t>(width) != swapchain_.extent.width ||
        static_cast<std::uint32_t>(height) != swapchain_.extent.height) return false;
    if (fg_backlogged()) return false;
    if (submitted_image_ && !frame_gen_active()) { // frame generation renders beside its presents
        if (!submitted_image_->queued_to_worker) return false;
        std::lock_guard lock(present_worker_mutex_);
        if (present_completions_.empty() || present_completions_.front().result != VK_SUCCESS) return false;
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
    if (native_lock_trace_ || pace_trace_) {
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
    const auto released = native_lock_trace_ || pace_trace_ ? std::chrono::steady_clock::now()
                                                            : std::chrono::steady_clock::time_point{};
    if (pace_trace_)
        frame_work_.ge_us += static_cast<std::uint32_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(released - acquired).count());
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

bool VkBackend::native_worker_has_scene() const noexcept {
    return (native_scene_pending_ || native_camera_window_) && !pending_present_;
}

void VkBackend::native_render_worker_main(std::stop_token stop) {
    set_thread_name("mhf-render");
    using Clock = std::chrono::steady_clock;
    struct WaitSpan {
        std::string_view reason;
        Clock::time_point begin, end;
        long long slept_us{};
        unsigned polls{};
        std::uint64_t scene{}, guest_signal{}, native_signal{}, wait_signal{};
    } wait;
    const auto trace_wait = [&] {
        if (wait.polls == 0) return;
        std::fprintf(stderr, "[vk][native-wait] reason=%.*s scene=%llu begin_us=%lld end_us=%lld "
                             "wait_us=%lld polls=%u guest_signal=%llu native_signal=%llu wait_signal=%llu\n",
                     static_cast<int>(wait.reason.size()), wait.reason.data(), static_cast<unsigned long long>(wait.scene),
                     render_trace_us(wait.begin), render_trace_us(wait.end), wait.slept_us, wait.polls,
                     static_cast<unsigned long long>(wait.guest_signal), static_cast<unsigned long long>(wait.native_signal),
                     static_cast<unsigned long long>(wait.wait_signal));
        wait = {};
    };
    const auto raw_idle = [this](const SnapRawBuf &raw) {
        return raw.last_gpu_timeline == 0u || ctx_.query_timeline(ctx_.graphics_timeline) >= raw.last_gpu_timeline;
    };
    std::unique_lock lock(render_access_mutex_);
    auto requested = native_lock_trace_ ? Clock::now() : Clock::time_point{};
    auto acquired = requested;
    while (!stop.stop_requested()) {
        const auto generation = display_work_generation_;
        const auto changed = [this, generation] {
            return generation != display_work_generation_ ||
                   native_wake_pending_.exchange(false, std::memory_order_acq_rel);
        };
        // The GE lets one ready native service pass before reclaiming priority.
        const bool handoff = std::exchange(native_ge_handoff_, false);
        if (handoff) native_ge_handoff_done_.notify_one();
        const bool ge_priority = !handoff && ge_waiting_for_render_.load(std::memory_order_relaxed);
        const bool has_scene = native_worker_has_scene();
        if (has_scene && !ge_priority && !handoff && native_scene_pending_ &&
            native_raw_scene_ != blend_newer_.scene && !graphics_failed_ &&
            live_->window_pixels.load(std::memory_order_relaxed) != 0u &&
            (raw_idle(native_raw_staging_) || raw_idle(native_raw_spare_))) {
            if (!raw_idle(native_raw_staging_)) std::swap(native_raw_staging_, native_raw_spare_);
            (void)stage_native_vertices(lock);
            if (native_lock_trace_) requested = acquired = Clock::now();
            continue;
        }
        const char *reason = "scene";
        const auto schedule = has_scene ? display_wakeup(native_lock_trace_ ? &reason : nullptr) : std::nullopt;
        native_ge_yield_due_ = native_camera_window_ ? schedule : std::nullopt;
        const auto due = ge_priority ? std::nullopt : schedule;
        if (ge_priority) reason = "ge_priority";
        if (!due || *due > Clock::now()) {
            const bool measure = native_lock_trace_ && has_scene;
            const auto begin = measure ? Clock::now() : Clock::time_point{};
            if (measure && (wait.reason != reason || wait.scene != frame_number_ ||
                            wait.guest_signal != guest_slot_signal() ||
                            wait.native_signal != native_frame_signal() || wait.wait_signal != native_wait_signal())) {
                trace_wait();
                wait = {reason, begin, {}, 0, 0, frame_number_, guest_slot_signal(),
                        native_frame_signal(), native_wait_signal()};
            }
            if (!measure) trace_wait();
            if (due) {
                if (const std::uint64_t value = native_gpu_wait_value(); value != 0u) {
                    {
                        std::lock_guard watch(gpu_watch_mutex_);
                        gpu_watch_value_ = value;
                    }
                    gpu_watch_wake_.notify_one();
                }
            }
#ifdef _WIN32
            bool updated = false;
            if (due) {
                constexpr auto kSpinMargin = std::chrono::microseconds(1500);
                const auto cur = Clock::now();
                const auto sleep_to = (*due - cur > kSpinMargin) ? (*due - kSpinMargin) : cur;
                updated = sleep_to > cur && native_render_wake_.wait_until(lock, stop, sleep_to, changed);
                if (!updated && !changed() && !stop.stop_requested()) {
                    lock.unlock();
                    while (Clock::now() < *due && !stop.stop_requested()) std::this_thread::yield();
                    lock.lock();
                    updated = changed();
                }
            } else {
                updated = native_render_wake_.wait(lock, stop, changed);
            }
#else
            const bool updated = due ? native_render_wake_.wait_until(lock, stop, *due, changed)
                                     : native_render_wake_.wait(lock, stop, changed);
#endif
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
        const auto seq = submit_sequence_;
        recording_on_native_worker_ = true;
        service_display(true);
        // Enqueue the present before a GE list can delay the next service pass.
        if (submit_sequence_ != seq && may_queue_native_present_early())
            present_ready_image(Clock::now());
        recording_on_native_worker_ = false;
        const auto scene = frame_number_;
        const auto new_seq = submit_sequence_;
        // A display list takes the lock now: let it hand over again when the next frame is due.
        native_ge_yield_due_ = native_camera_window_ ? display_wakeup(nullptr) : std::nullopt;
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

bool VkBackend::stage_native_vertices(std::unique_lock<std::mutex> &lock) {
    const auto scene = blend_newer_.scene;
    if (native_raw_scene_ == scene) return true;
    const auto stage_begin = (native_lock_trace_ || native_admission_trace_) ? std::chrono::steady_clock::now()
                                                                           : std::chrono::steady_clock::time_point{};
    const auto raw_bytes = blend_newer_.raw_verts.size() * sizeof(vk::RawGpuVertex);
    const auto skin_bytes = blend_newer_.skin_verts.size() * sizeof(vk::SkinGpuVertex);
    const auto bytes = raw_bytes + skin_bytes;
    // The active raw slot stays immutable even if the GE replaces the pending scene during the copy.
    auto &dst = native_raw_staging_;
    const bool gpu_busy = frame_trace_ && native_raw_.last_gpu_timeline != 0u &&
                          ctx_.query_timeline(ctx_.graphics_timeline) < native_raw_.last_gpu_timeline;
    native_raw_scene_ = scene;
    native_raw_ready_ = false;
    if (!prepare_snap_raw(dst, bytes)) return true;
    dst.skin_address = skin_bytes > 0u ? (dst.buffer.address + raw_bytes) : 0u;

    // Keep the CPU inputs on the worker while the GE may replace the publication.
    // Scene identity and texture leases stay in the shared pending snapshot.
    auto &source = native_stage_inputs_;
    source.scene = scene;
    const NativeCameraWindow window = native_scene_pending_->window;
    const bool log_endpoint = pace_trace_ && native_scene_pending_->guest_flip % 30u == 0u;
    const bool log_sample = log_endpoint || frame_trace_;
    const auto swap_inputs = [&] {
        source.raw_verts.swap(blend_newer_.raw_verts);
        source.skin_verts.swap(blend_newer_.skin_verts);
        source.summaries.swap(blend_newer_.summaries);
        source.draw_raw_start.swap(blend_newer_.draw_raw_start);
        source.draw_raw_count.swap(blend_newer_.draw_raw_count);
        source.bone_palettes.swap(blend_newer_.bone_palettes);
        source.draw_palette.swap(blend_newer_.draw_palette);
        source.viewports.swap(blend_newer_.viewports);
        source.draw_skin_start.swap(blend_newer_.draw_skin_start);
    };
    swap_inputs();
    const auto stage_release = native_lock_trace_ ? std::chrono::steady_clock::now() : stage_begin;
    lock.unlock();
    if (native_lock_trace_ && stage_release - stage_begin >= std::chrono::microseconds(100)) {
        std::fprintf(stderr, "[vk][native-lock] owner=native_stage scene=%llu begin_us=%lld end_us=%lld\n",
                     static_cast<unsigned long long>(scene), render_trace_us(stage_begin), render_trace_us(stage_release));
    }
    // Launch pairing BEFORE the vertex memcpy + prepare_native_draws so it overlaps with staging work on
    // another core rather than starting microseconds before activate_native_scene() checks is_ready().
    if (native_pair_job_.valid()) native_pair_job_.wait(); // it reads the staged draws being replaced
    if (native_object_blend_) {
        native_pair_staged_.scene = scene;
        native_pair_staged_.summaries = source.summaries;
        native_pair_staged_.draw_raw_start = source.draw_raw_start;
        native_pair_staged_.draw_raw_count = source.draw_raw_count;
        native_pair_staged_.bone_palettes = source.bone_palettes;
        native_pair_staged_.draw_palette = source.draw_palette;
        native_pair_staged_.draw_skin_start = source.draw_skin_start;
        native_pair_staged_.skin_verts_count = static_cast<std::uint32_t>(source.skin_verts.size());
        native_pair_launched_ = std::chrono::steady_clock::now();
        native_pair_job_.start([this, window] {
            return pair_native_draws(native_pair_staged_, window);
        });
    }
    const auto start = log_sample ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    std::memcpy(dst.buffer.mapped, source.raw_verts.data(), raw_bytes);
    if (skin_bytes > 0u) {
        std::memcpy(static_cast<std::uint8_t *>(dst.buffer.mapped) + raw_bytes, source.skin_verts.data(), skin_bytes);
    }
    const auto copied = log_sample ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    prepare_native_draws(source, pending_prepared_, log_endpoint && native_admission_trace_);
    const auto staged = (pace_trace_ || native_lock_trace_ || native_admission_trace_)
                            ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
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
    if (current) {
        swap_inputs();
        native_raw_ready_ = true;
    }
    if (native_admission_trace_)
        std::fprintf(stderr, "[vk][native-admission] event=stage scene=%llu host_us=%lld start_us=%lld "
                             "cpu_done_us=%lld lock_us=%lld current=%d\n",
                     static_cast<unsigned long long>(scene), render_trace_us(std::chrono::steady_clock::now()),
                     render_trace_us(stage_begin), render_trace_us(staged), render_trace_us(resumed),
                     current);
    source.clear();
    if (pace_trace_) pace_raw_bytes_ += bytes;
    if (log_sample || (frame_trace_ && !current)) {
        const auto us = std::chrono::duration_cast<std::chrono::microseconds>(copied - start).count();
        const auto prep_us = std::chrono::duration_cast<std::chrono::microseconds>(staged - copied).count();
        std::fprintf(stderr, "[vk][native-raw-stage] scene=%llu bytes=%zu unlocked_copy_us=%lld superseded=%d "
                             "gpu_busy=%d raw_capacity=%zu unlocked_prep_us=%lld\n",
                     static_cast<unsigned long long>(scene), bytes, static_cast<long long>(us), !current,
                     gpu_busy, native_raw_.buffer.size + native_raw_staging_.buffer.size,
                     static_cast<long long>(prep_us));
    }
    return current && !ge_waiting_for_render_.load(std::memory_order_relaxed);
}

} // namespace mhf::psp::vkimpl
