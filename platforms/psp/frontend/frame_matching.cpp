// Ported from Yakumo (TeamGDB/Yakumo, profiles/mhp3rd/host/gpu/frame_interpolation.cpp), MIT licence:
// Copyright (c) 2026 PSPRecomp contributors, Copyright (c) 2026 Yakumo contributors. See THIRD_PARTY.md. The matching,
// the camera, the cut thresholds and the blends are theirs; what a draw is comes from our GE (gpu::DrawInfo).

#include "frame_matching.hpp"

#include <algorithm>
#include <bit>
#include <cmath>

namespace mhf::psp::interpolation {
namespace {

constexpr float kPi = 3.14159265358979f;

float length3(const float *v) noexcept {
    return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
}

} // namespace

Matrix identity() noexcept {
    Matrix m{};
    m[0] = m[5] = m[10] = m[15] = 1.0f;
    return m;
}

Matrix from_4x3(const std::array<float, 12> &m) noexcept {
    Matrix out{};
    for (std::size_t column = 0; column < 4u; ++column) {
        for (std::size_t row = 0; row < 3u; ++row) out[column * 4u + row] = m[column * 3u + row];
    }
    out[15] = 1.0f;
    return out;
}

DrawSummary summarize(const gpu::DrawInfo &call) {
    DrawSummary draw{};
    draw.vertex_address = call.vertex_address;
    draw.index_address = call.index_address;
    draw.vertex_type = call.vertex_type;
    draw.texture_address = call.texture_address;
    draw.count = call.count;
    draw.primitive = call.primitive;
    draw.target = call.target;
    draw.actor_tag = call.actor_tag;
    draw.skip_interp = call.skip_interp;
    draw.world = from_4x3(call.world);
    draw.view = from_4x3(call.view);
    draw.projection = call.projection;
    draw.perspective = !call.through && !call.clear && !is_orthographic(draw.projection);
    // Vertex type bits 9..10 give the weight format: the vertices are blended by bone matrices.
    draw.skinned = ((call.vertex_type >> 9u) & 3u) != 0u && !call.through;
    draw.key_hash = Matcher::hash_of(draw);
    draw.eye_translation = Matcher::eye_translation_of(draw);
    return draw;
}

void mark_eligible(std::vector<DrawSummary> &draws, std::uint32_t displayed) noexcept {
    for (DrawSummary &draw : draws) draw.eligible = draw.perspective && draw.target == displayed && !draw.skip_interp;
}

bool is_orthographic(const Matrix &projection) noexcept {
    // A perspective projection copies -z into w: row 3 is (0, 0, -1, 0).
    return std::fabs(projection[11]) < 1e-6f;
}

namespace {

std::uint64_t hash_key(std::uint64_t actor_tag, std::uint32_t a, std::uint32_t b, std::uint32_t c, std::uint32_t d,
                       std::uint32_t e, std::uint8_t primitive) noexcept {
    std::uint64_t hash = 1469598103934665603ull;
    const auto mix = [&](std::uint32_t value) {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    if (actor_tag != 0u) {
        mix(static_cast<std::uint32_t>(actor_tag & 0xFFFFFFFFu));
        mix(static_cast<std::uint32_t>(actor_tag >> 32u));
    }
    for (const std::uint32_t value : {a, b, c, d, e, std::uint32_t{primitive}}) mix(value);
    return hash;
}

} // namespace

std::uint64_t Matcher::hash_of(const DrawSummary &draw) noexcept {
    const Key k = key_of(draw);
    return hash_key(k.actor_tag, k.vertex_address, k.index_address, k.vertex_type, k.texture_address, k.count, k.primitive);
}

std::array<float, 3> Matcher::eye_translation_of(const DrawSummary &draw) noexcept {
    // Column 3 of multiply(view, world), term for term as multiply() sums it.
    std::array<float, 3> column{};
    for (std::uint32_t row = 0; row < 3u; ++row) {
        float sum = 0.0f;
        for (std::uint32_t k = 0; k < 4u; ++k) sum += draw.view[k * 4u + row] * draw.world[12u + k];
        column[row] = sum;
    }
    return column;
}

Matcher::Key Matcher::key_of(const DrawSummary &draw) noexcept {
    return Key{draw.actor_tag, draw.vertex_address, draw.index_address, draw.vertex_type, draw.texture_address,
        draw.count, static_cast<std::uint8_t>(draw.primitive)};
}

const Matching &Matcher::match(
    const std::vector<DrawSummary> &older, const std::vector<DrawSummary> &newer, const CutThresholds &thresholds) {
    Matching &out = result_;
    // The vector keeps its capacity from one frame to the next.
    std::vector<std::int32_t> newer_of = std::move(out.newer_of);
    out = Matching{};
    out.newer_of = std::move(newer_of);
    out.newer_of.assign(older.size(), -1);

    // The newer frame's eligible draws by key, in an open-addressed table
    // rebuilt each frame: each key's draws are chained in drawing order, and
    // the chain's cursor hands them to the older frame's draws of that key
    // one after another.
    std::size_t eligible = 0u;
    for (const DrawSummary &draw : newer) eligible += draw.eligible ? 1u : 0u;
    std::size_t capacity = 64u;
    while (capacity < eligible * 2u) capacity *= 2u;
    slots_.assign(capacity, Slot{});
    next_.assign(newer.size(), -1);
    const std::size_t mask = capacity - 1u;
    const auto slot_for = [&](const Key &key, const DrawSummary &draw) -> Slot & {
        std::size_t at = static_cast<std::size_t>(draw.key_hash) & mask;
        while (slots_[at].first >= 0 && !(slots_[at].key == key)) at = (at + 1u) & mask;
        return slots_[at];
    };
    for (std::size_t i = 0; i < newer.size(); ++i) {
        if (!newer[i].eligible) continue;
        ++out.eligible_newer;
        const Key key = key_of(newer[i]);
        Slot &slot = slot_for(key, newer[i]);
        const auto index = static_cast<std::int32_t>(i);
        if (slot.first < 0) {
            slot.key = key;
            slot.first = slot.cursor = index;
        } else {
            next_[static_cast<std::size_t>(slot.last)] = index;
        }
        slot.last = index;
        ++slot.newer_count;
    }
    shared_.assign(older.size(), 0u);
    older_slot_.assign(older.size(), -1);
    older_next_.assign(older.size(), -1);
    for (std::size_t i = 0; i < older.size(); ++i) {
        if (!older[i].eligible) continue;
        ++out.eligible_older;
        Slot &slot = slot_for(key_of(older[i]), older[i]);
        if (slot.first < 0) continue;
        const auto index = static_cast<std::int32_t>(i);
        older_slot_[i] = static_cast<std::int32_t>(&slot - slots_.data());
        if (slot.older_first < 0)
            slot.older_first = index;
        else
            older_next_[static_cast<std::size_t>(slot.older_last)] = index;
        slot.older_last = index;
        ++slot.older_count;
        if (slot.cursor < 0) continue;
        out.newer_of[i] = slot.cursor;
        shared_[i] = slot.first != slot.last ? 1u : 0u;
        slot.cursor = next_[static_cast<std::size_t>(slot.cursor)];
        ++out.matched;
    }

    if (thresholds.known_camera != nullptr) {
        // The caller knows how the camera moved (the native render clock reads the game's camera): no vote.
        out.camera_found = true;
        out.camera = *thresholds.known_camera;
        out.camera_angle_degrees = rotation_angle_degrees(identity(), out.camera);
        out.camera_distance = std::sqrt(out.camera[12] * out.camera[12] + out.camera[13] * out.camera[13] +
                                        out.camera[14] * out.camera[14]);
    } else {
        // How the camera moved: the game keeps the view matrix almost fixed and puts the camera into every world matrix,
        // so the camera shows in how each matched draw moved in eye space (view times world). Yakumo takes the median turn
        // of the pairs; MHFU draws its ground as one mesh many times, and those draws, paired in drawing order before
        // pair_nearest_instances, all turn alike but many are shifted, so the median could be one of them. As pokke does
        // (theguyser/pokke, profiles/mhp2g/host/gpu/frame_interpolation.cpp, MIT): the candidates are the motions of
        // meshes drawn once in both frames (they pair for certain) when there are enough, else of all pairs, plus no
        // motion at all; every object (one pair of eye matrices) votes for each candidate that moves points in front of
        // the eye where its own motion does, with as many votes as it has pairs of draws; the most votes win and, with as
        // many, the one nearest the previous camera's motion (a camera does not stop and start between two frames), else
        // the smaller one.
        const auto eye = [](const DrawSummary &d) { return multiply(d.view, d.world); };
        const auto single = [&](std::size_t i) {
            const std::int32_t at = older_slot_[i];
            return at >= 0 && slots_[static_cast<std::size_t>(at)].newer_count == 1u &&
                   slots_[static_cast<std::size_t>(at)].older_count == 1u;
        };
        // An object is one pair of eye matrices, however many draws share it (a character or a piece of ground is drawn
        // in many pieces under one matrix): each is asked once, so the cost follows the objects, not the draws. Its vote
        // weighs the square root of its pairs of draws: a town drawn as a few objects of thousands of draws outweighs the
        // walking hunters and the hunter's own pieces, which with one vote each could choose a camera that moves the town off
        // its path; and no single object outweighs a room of them. In a house or the village cave one object of 1144 draws
        // (stuck to the view outdoors) moves its own way, and counting every draw it outvoted the room's 967 in four objects.
        objects_.clear();
        std::size_t pairs = 0;
        {
            std::size_t cap = 64u;
            const std::size_t need = std::max<std::size_t>(16u, older.size() * 2u);
            while (cap < need) cap <<= 1u;
            seen_table_.assign(cap, SeenSlot{});
            const std::size_t seen_mask = cap - 1u;
            for (std::size_t i = 0; i < older.size(); ++i) {
                if (out.newer_of[i] < 0) continue;
                ++pairs;
                const DrawSummary &to = newer[static_cast<std::size_t>(out.newer_of[i])];
                const Matrix before = eye(older[i]), after = eye(to);
                std::uint64_t h = 1469598103934665603ull;
                for (const Matrix *m : {&before, &after}) {
                    for (const float f : *m) h = (h ^ std::bit_cast<std::uint32_t>(f)) * 1099511628211ull;
                }
                std::size_t slot = static_cast<std::size_t>(h ^ (h >> 32u)) & seen_mask;
                bool found = false;
                while (seen_table_[slot].used) {
                    if (seen_table_[slot].hash == h) {
                        const std::int32_t o = seen_table_[slot].object;
                        if (o >= 0) ++objects_[static_cast<std::size_t>(o)].draws;
                        found = true;
                        break;
                    }
                    slot = (slot + 1u) & seen_mask;
                }
                if (found) continue;
                seen_table_[slot].used = true;
                seen_table_[slot].hash = h;
                Matrix before_inverse{};
                if (!affine_inverse(before, before_inverse)) {
                    seen_table_[slot].object = -1;
                    continue;
                }
                seen_table_[slot].object = static_cast<std::int32_t>(objects_.size());
                objects_.push_back({multiply(after, before_inverse), single(i), 1u});
            }
        }
        // Objects drawn once in both frames pair for certain; the instances of a mesh drawn many times (MHFU's ground) are
        // paired in drawing order at this point, and when the game draws another piece first they are all shifted alike,
        // a crowd agreeing on a wrong motion. So the candidates and the voters are the objects drawn once when there are
        // enough of them (else every object), plus no motion at all and the change of the view matrix (where a game keeps
        // its camera's turn).
        motion_candidates_.clear();
        voters_.clear();
        {
            singles_.clear();
            all_objects_.clear();
            for (const Object &o : objects_) {
                all_objects_.push_back(&o);
                if (o.single) singles_.push_back(&o);
            }
            const std::vector<const Object *> &trusted = singles_.size() >= 3u ? singles_ : all_objects_;
            for (std::size_t k = 0, step = std::max<std::size_t>(1u, trusted.size() / 63u); k < trusted.size(); k += step) {
                motion_candidates_.push_back(trusted[k]->motion);
            }
            motion_candidates_.push_back(identity());
            for (std::size_t i = 0; i < older.size(); ++i) {
                if (out.newer_of[i] < 0) continue;
                Matrix view_inverse{};
                if (affine_inverse(older[i].view, view_inverse)) {
                    motion_candidates_.push_back(multiply(newer[static_cast<std::size_t>(out.newer_of[i])].view, view_inverse));
                }
                break;
            }
            for (std::size_t k = 0, step = std::max<std::size_t>(1u, trusted.size() / 512u); k < trusted.size(); k += step) {
                const auto weight = static_cast<std::uint32_t>(std::lround(std::sqrt(static_cast<double>(trusted[k]->draws))));
                voters_.push_back({trusted[k]->motion, std::max(weight, 1u)});
            }
            out.objects = static_cast<std::uint32_t>(objects_.size());
        }
        const auto &candidates = motion_candidates_;
        const auto &voters = voters_;
        if (pairs != 0u && !voters.empty()) {
            static constexpr std::array<std::array<float, 3>, 5> kProbes{{{0, 0, -150}, {-200, 0, -400}, {200, 0, -400},
                                                                          {0, -150, -300}, {0, 150, -800}}};
            static const std::array<float, 5> kProbeTolSq = [] {
                std::array<float, 5> out_sq{};
                for (std::size_t k = 0; k < 5u; ++k) {
                    const auto &p = kProbes[k];
                    const float tol = 0.5f + 0.002f * std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
                    out_sq[k] = tol * tol;
                }
                return out_sq;
            }();
            const auto apply = [](const Matrix &m, const std::array<float, 3> &p) noexcept {
                return std::array<float, 3>{m[0] * p[0] + m[4] * p[1] + m[8] * p[2] + m[12],
                                            m[1] * p[0] + m[5] * p[1] + m[9] * p[2] + m[13],
                                            m[2] * p[0] + m[6] * p[1] + m[10] * p[2] + m[14]};
            };
            const auto apart_sq = [](const std::array<float, 3> &a, const std::array<float, 3> &b) noexcept {
                const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
                return dx * dx + dy * dy + dz * dz;
            };
            const auto apart = [](const std::array<float, 3> &a, const std::array<float, 3> &b) noexcept {
                const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
                return std::sqrt(dx * dx + dy * dy + dz * dz);
            };

            // Precompute transformed probes once per voter (and once for previous_camera_) so the
            // candidate x voter loop avoids ~65x redundant matrix-vector products and ~330k sqrt()s.
            voter_probes_.resize(voters.size());
            for (std::size_t v = 0; v < voters.size(); ++v) {
                for (std::size_t k = 0; k < 5u; ++k) voter_probes_[v][k] = apply(voters[v].motion, kProbes[k]);
            }
            std::array<std::array<float, 3>, 5> prev_pts{};
            if (has_previous_camera_) {
                for (std::size_t k = 0; k < 5u; ++k) prev_pts[k] = apply(previous_camera_, kProbes[k]);
            }

            const Matrix *best = nullptr;
            std::size_t best_votes = 0;
            float best_size = 0;
            for (const Matrix &candidate : candidates) {
                std::array<std::array<float, 3>, 5> cand_pts{};
                for (std::size_t k = 0; k < 5u; ++k) cand_pts[k] = apply(candidate, kProbes[k]);
                std::size_t votes = 0;
                for (std::size_t v = 0; v < voters.size(); ++v) {
                    const auto &vp = voter_probes_[v];
                    bool agrees = true;
                    for (std::size_t k = 0; k < 5u; ++k) {
                        if (apart_sq(cand_pts[k], vp[k]) > kProbeTolSq[k]) {
                            agrees = false;
                            break;
                        }
                    }
                    votes += agrees ? voters[v].votes : 0u;
                }
                float size = 0;
                if (has_previous_camera_) {
                    for (std::size_t k = 0; k < 5u; ++k) size += apart(cand_pts[k], prev_pts[k]);
                } else {
                    size = rotation_angle_degrees(identity(), candidate) +
                           std::sqrt(candidate[12] * candidate[12] + candidate[13] * candidate[13] + candidate[14] * candidate[14]);
                }
                if (best == nullptr || votes > best_votes || (votes == best_votes && size < best_size)) {
                    best = &candidate;
                    best_votes = votes;
                    best_size = size;
                }
            }
            if (thresholds.diagnose) {
                // Every object asked (instances too): which candidate the crowd follows, and how many follow the chosen one.
                const auto crowd = [&](const Matrix &candidate) {
                    std::array<std::array<float, 3>, 5> cand_pts{};
                    for (std::size_t k = 0; k < 5u; ++k) cand_pts[k] = apply(candidate, kProbes[k]);
                    std::uint32_t votes = 0;
                    for (std::size_t k = 0, step = std::max<std::size_t>(1u, objects_.size() / 512u); k < objects_.size(); k += step) {
                        bool agrees = true;
                        for (std::size_t p = 0; p < 5u; ++p) {
                            if (apart_sq(cand_pts[p], apply(objects_[k].motion, kProbes[p])) > kProbeTolSq[p]) {
                                agrees = false;
                                break;
                            }
                        }
                        votes += agrees ? 1u : 0u;
                    }
                    return votes;
                };
                out.crowd_voters = static_cast<std::uint32_t>((objects_.size() + std::max<std::size_t>(1u, objects_.size() / 512u) - 1u) /
                                                              std::max<std::size_t>(1u, objects_.size() / 512u));
                out.camera_crowd_votes = crowd(*best);
                out.crowd_votes = out.camera_crowd_votes;
                for (const Matrix &candidate : candidates) out.crowd_votes = std::max(out.crowd_votes, crowd(candidate));
                out.camera_off_crowd = out.crowd_votes > out.camera_crowd_votes;
            }
            out.camera_found = true;
            out.camera = *best;
            out.camera_votes = static_cast<std::uint32_t>(best_votes);
            out.camera_voters = 0;
            for (const Voter &voter : voters) out.camera_voters += voter.votes;
            out.camera_angle_degrees = rotation_angle_degrees(identity(), out.camera);
            out.camera_distance = std::sqrt(out.camera[12] * out.camera[12] + out.camera[13] * out.camera[13] +
                                            out.camera[14] * out.camera[14]);
            previous_camera_ = out.camera;
            has_previous_camera_ = true;
        }
    }

    if (out.camera_found && thresholds.nearest_instances) pair_nearest_instances(older, newer, thresholds);

    // Each pair's own motion: where the camera's motion would have taken the
    // older draw against where the newer one is, in eye space.
    if (out.camera_found && thresholds.max_own_motion > 0.0f) {
        const Matrix &c = out.camera;
        const float max_own_sq = thresholds.max_own_motion * thresholds.max_own_motion;
        const float unique_lim = std::max(thresholds.max_own_motion, thresholds.max_unique_own_motion);
        const float max_unique_sq = unique_lim * unique_lim;
        float max_own_found_sq = 0.0f;
        float max_rej_found_sq = 0.0f;
        // Only the translation column of view times world is used; summarize()
        // stores it (eye_translation_of, the same sums as multiply()).
        for (std::size_t i = 0; i < older.size(); ++i) {
            const std::int32_t partner = out.newer_of[i];
            if (partner < 0) continue;
            const DrawSummary &from = older[i];
            const DrawSummary &to = newer[static_cast<std::size_t>(partner)];
            const std::array<float, 3> before_column = from.eye_translation;
            const std::array<float, 3> after_column = to.eye_translation;
            float distance_sq = 0.0f;
            for (std::size_t row = 0; row < 3u; ++row) {
                const float predicted = c[row] * before_column[0] + c[4u + row] * before_column[1] +
                    c[8u + row] * before_column[2] + c[12u + row];
                const float d = after_column[row] - predicted;
                distance_sq += d * d;
            }
            const float limit_sq = shared_[i] != 0u ? max_own_sq : max_unique_sq;
            if (distance_sq > limit_sq) {
                out.newer_of[i] = Matching::kFollowCamera;
                ++out.rejected;
                if (distance_sq > max_rej_found_sq) max_rej_found_sq = distance_sq;
                if (shared_[i] != 0u) ++out.rejected_shared;
            } else if (distance_sq > max_own_found_sq) {
                max_own_found_sq = distance_sq;
            }
        }
        if (max_own_found_sq > 0.0f) out.max_own_motion = std::max(out.max_own_motion, std::sqrt(max_own_found_sq));
        if (max_rej_found_sq > 0.0f) out.max_rejected_motion = std::max(out.max_rejected_motion, std::sqrt(max_rej_found_sq));
    }

    float max_angle = thresholds.max_camera_angle_degrees;
    float max_distance = thresholds.max_camera_distance;
    if (previous_blended_) {
        max_angle = std::clamp(
            previous_angle_degrees_ * thresholds.continuous_growth + thresholds.continuous_angle_margin_degrees,
            max_angle, std::max(max_angle, thresholds.max_continuous_angle_degrees));
        max_distance =
            std::clamp(previous_distance_ * thresholds.continuous_growth + thresholds.continuous_distance_margin,
                max_distance, std::max(max_distance, thresholds.max_continuous_distance));
    }
    if (out.eligible_newer == 0u || out.matched == 0u) {
        out.cut = "nothing to blend";
    } else if (static_cast<float>(out.matched) <
        thresholds.min_matched_fraction * static_cast<float>(std::max(out.eligible_newer, out.eligible_older))) {
        out.cut = "few draws match";
    } else if (out.camera_found && out.camera_angle_degrees > max_angle) {
        out.cut = "camera turned";
    } else if (out.camera_found && out.camera_distance > max_distance) {
        out.cut = "camera moved";
    }
    if (out.cut != nullptr) has_previous_camera_ = false;
    previous_blended_ = out.cut == nullptr;
    previous_angle_degrees_ = out.camera_found ? out.camera_angle_degrees : 0.0f;
    previous_distance_ = out.camera_found ? out.camera_distance : 0.0f;
    return out;
}

namespace {

// How far a pair of instances may be apart, once the camera's motion is taken
// out, and still count as standing still: a unit, squared.
constexpr float kStillSquared = 1.0f;

// The squared distance between where the camera's motion `c` takes the older
// draw and where the newer one is, in eye space.
// Where a draw is in eye space: the center of its geometry when its triangles were seen, else its matrix's translation.
std::array<float, 3> eye_position(const DrawSummary &d) noexcept {
    if (d.world_points == 0u) return d.eye_translation;
    const float n = static_cast<float>(d.world_points);
    const float w[3] = {d.world_sum[0] / n, d.world_sum[1] / n, d.world_sum[2] / n};
    std::array<float, 3> out{};
    for (std::size_t row = 0; row < 3u; ++row)
        out[row] = d.view[row] * w[0] + d.view[4u + row] * w[1] + d.view[8u + row] * w[2] + d.view[12u + row];
    return out;
}

float distance_squared(const Matrix &c, const DrawSummary &from, const DrawSummary &to) noexcept {
    // Both by their geometry when both have it (instances that share a matrix differ only there), else by translation.
    const bool geometry = from.world_points != 0u && to.world_points != 0u;
    const std::array<float, 3> before = geometry ? eye_position(from) : from.eye_translation;
    const std::array<float, 3> after = geometry ? eye_position(to) : to.eye_translation;
    float sum = 0.0f;
    for (std::size_t row = 0; row < 3u; ++row) {
        const float d =
            after[row] - (c[row] * before[0] + c[4u + row] * before[1] + c[8u + row] * before[2] + c[12u + row]);
        sum += d * d;
    }
    return sum;
}

} // namespace

void Matcher::pair_nearest_instances(
    const std::vector<DrawSummary> &older, const std::vector<DrawSummary> &newer, const CutThresholds &thresholds) {
    Matching &out = result_;
    const Matrix &c = out.camera;
    done_slot_.assign(slots_.size(), 0u);
    for (std::size_t i = 0; i < older.size(); ++i) {
        const std::int32_t at = older_slot_[i];
        if (at < 0 || done_slot_[static_cast<std::size_t>(at)] != 0u) continue;
        done_slot_[static_cast<std::size_t>(at)] = 1u;
        const Slot &slot = slots_[static_cast<std::size_t>(at)];
        if (slot.newer_count < 2u && slot.older_count < 2u) continue;
        // Meshes with more instances than the cap stay in drawing order.
        if (slot.newer_count > thresholds.max_nearest_instances || slot.older_count > thresholds.max_nearest_instances) continue;
        // Most instances are scenery that stands still, drawn in the same
        // order every frame: when every pair in drawing order is where the
        // camera's motion puts it, that order is kept without a search.
        if (slot.older_count == slot.newer_count) {
            bool still = true;
            for (std::int32_t k = slot.older_first; k >= 0 && still; k = older_next_[static_cast<std::size_t>(k)]) {
                const std::int32_t partner = out.newer_of[static_cast<std::size_t>(k)];
                still = partner >= 0 &&
                    distance_squared(c, older[static_cast<std::size_t>(k)], newer[static_cast<std::size_t>(partner)]) <=
                        kStillSquared;
            }
            if (still) continue;
        }
        instance_older_.clear();
        instance_newer_.clear();
        for (std::int32_t k = slot.older_first; k >= 0; k = older_next_[static_cast<std::size_t>(k)])
            instance_older_.push_back(k);
        for (std::int32_t k = slot.first; k >= 0; k = next_[static_cast<std::size_t>(k)]) instance_newer_.push_back(k);
        // Every pair's distance in the newer frame's eye space, with the
        // older instance carried there by the camera's motion; the nearest
        // pairs are taken first. Precompute predicted older and actual newer positions once outside the O(A*B) loop.
        instance_predicted_.resize(instance_older_.size());
        for (std::size_t a = 0; a < instance_older_.size(); ++a) {
            const auto p = eye_position(older[static_cast<std::size_t>(instance_older_[a])]);
            instance_predicted_[a] = {c[0] * p[0] + c[4] * p[1] + c[8] * p[2] + c[12],
                                      c[1] * p[0] + c[5] * p[1] + c[9] * p[2] + c[13],
                                      c[2] * p[0] + c[6] * p[1] + c[10] * p[2] + c[14]};
        }
        instance_newer_pos_.resize(instance_newer_.size());
        for (std::size_t b = 0; b < instance_newer_.size(); ++b) {
            instance_newer_pos_[b] = eye_position(newer[static_cast<std::size_t>(instance_newer_[b])]);
        }
        candidates_.clear();
        const bool limit_dist = thresholds.max_own_motion > 0.0f;
        const float max_d2 = limit_dist ? (thresholds.max_own_motion * 2.0f) * (thresholds.max_own_motion * 2.0f) : 0.0f;
        for (std::size_t a = 0; a < instance_older_.size(); ++a) {
            const auto &pred = instance_predicted_[a];
            for (std::size_t b = 0; b < instance_newer_.size(); ++b) {
                const auto &q = instance_newer_pos_[b];
                const float dx = pred[0] - q[0], dy = pred[1] - q[1], dz = pred[2] - q[2];
                const float d2 = dx * dx + dy * dy + dz * dz;
                if (limit_dist && d2 > max_d2) continue;
                candidates_.push_back({d2, static_cast<std::int32_t>(a), static_cast<std::int32_t>(b)});
            }
        }
        // Ties keep drawing order, so instances that stand still pair as before.
        std::sort(candidates_.begin(), candidates_.end(), [](const Candidate &x, const Candidate &y) {
            if (x.distance != y.distance) return x.distance < y.distance;
            if (x.older != y.older) return x.older < y.older;
            return x.newer < y.newer;
        });
        std::vector<std::int32_t> &partner = instance_partner_;
        std::vector<std::uint8_t> &taken = instance_taken_;
        partner.assign(instance_older_.size(), Matching::kNoPartner);
        taken.assign(instance_newer_.size(), 0u);
        std::size_t left = std::min(instance_older_.size(), instance_newer_.size());
        for (const Candidate &candidate : candidates_) {
            if (left == 0u) break;
            const auto a = static_cast<std::size_t>(candidate.older);
            const auto b = static_cast<std::size_t>(candidate.newer);
            if (partner[a] != Matching::kNoPartner || taken[b] != 0u) continue;
            partner[a] = instance_newer_[b];
            taken[b] = 1u;
            --left;
        }
        for (std::size_t a = 0; a < instance_older_.size(); ++a) {
            std::int32_t &was = out.newer_of[static_cast<std::size_t>(instance_older_[a])];
            if (was == partner[a]) continue;
            if (was >= 0) --out.matched;
            if (partner[a] >= 0) ++out.matched;
            was = partner[a];
            ++out.repaired;
        }
    }
}

namespace {

struct Quat {
    float x, y, z, w;
};

bool decompose_trs_ortho(const Matrix &m, std::array<float, 3> &scale, Quat &q) noexcept {
    const float sx = length3(m.data() + 0);
    const float sy = length3(m.data() + 4);
    const float sz = length3(m.data() + 8);
    if (sx < 1e-6f || sy < 1e-6f || sz < 1e-6f) return false;
    const float r00 = m[0] / sx, r10 = m[1] / sx, r20 = m[2] / sx;
    const float r01 = m[4] / sy, r11 = m[5] / sy, r21 = m[6] / sy;
    const float r02 = m[8] / sz, r12 = m[9] / sz, r22 = m[10] / sz;
    // Require positive-determinant orthogonal rotation (no mirror or heavy shear).
    const float dot01 = std::fabs(r00 * r01 + r10 * r11 + r20 * r21);
    const float dot02 = std::fabs(r00 * r02 + r10 * r12 + r20 * r22);
    const float dot12 = std::fabs(r01 * r02 + r11 * r12 + r21 * r22);
    if (dot01 > 0.02f || dot02 > 0.02f || dot12 > 0.02f) return false;
    const float det = r00 * (r11 * r22 - r12 * r21) - r01 * (r10 * r22 - r12 * r20) + r02 * (r10 * r21 - r11 * r20);
    if (det < 0.95f) return false;

    scale = {sx, sy, sz};
    const float trace = r00 + r11 + r22;
    if (trace > 0.0f) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        q = {(r21 - r12) / s, (r02 - r20) / s, (r10 - r01) / s, 0.25f * s};
    } else if (r00 > r11 && r00 > r22) {
        const float s = std::sqrt(std::max(1.0f + r00 - r11 - r22, 1e-12f)) * 2.0f;
        q = {0.25f * s, (r01 + r10) / s, (r02 + r20) / s, (r21 - r12) / s};
    } else if (r11 > r22) {
        const float s = std::sqrt(std::max(1.0f + r11 - r00 - r22, 1e-12f)) * 2.0f;
        q = {(r01 + r10) / s, 0.25f * s, (r12 + r21) / s, (r02 - r20) / s};
    } else {
        const float s = std::sqrt(std::max(1.0f + r22 - r00 - r11, 1e-12f)) * 2.0f;
        q = {(r02 + r20) / s, (r12 + r21) / s, 0.25f * s, (r10 - r01) / s};
    }
    const float inv_len = 1.0f / std::sqrt(std::max(q.x * q.x + q.y * q.y + q.z * q.z + q.w * q.w, 1e-12f));
    q.x *= inv_len;
    q.y *= inv_len;
    q.z *= inv_len;
    q.w *= inv_len;
    return true;
}

Quat slerp_shortest_arc(Quat a, Quat b, float t) noexcept {
    // Antipodal sign-flip guard: ensure shortest path on the 4D unit hypersphere.
    float dot = a.x * b.x + a.y * b.y + a.z * b.z + a.w * b.w;
    if (dot < 0.0f) {
        b = {-b.x, -b.y, -b.z, -b.w};
        dot = -dot;
    }
    dot = std::clamp(dot, 0.0f, 1.0f);
    Quat out{};
    if (dot > 0.9995f) {
        out = {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t, a.w + (b.w - a.w) * t};
    } else {
        const float theta = std::acos(dot);
        const float sin_theta = std::sin(theta);
        const float w0 = std::sin((1.0f - t) * theta) / sin_theta;
        const float w1 = std::sin(t * theta) / sin_theta;
        out = {a.x * w0 + b.x * w1, a.y * w0 + b.y * w1, a.z * w0 + b.z * w1, a.w * w0 + b.w * w1};
    }
    const float inv_len = 1.0f / std::sqrt(std::max(out.x * out.x + out.y * out.y + out.z * out.z + out.w * out.w, 1e-12f));
    return {out.x * inv_len, out.y * inv_len, out.z * inv_len, out.w * inv_len};
}

} // namespace

Matrix blend_affine(const Matrix &a, const Matrix &b, float t) noexcept {
    std::array<float, 3> sa{}, sb{};
    Quat qa{}, qb{};
    if (decompose_trs_ortho(a, sa, qa) && decompose_trs_ortho(b, sb, qb)) {
        const Quat q = slerp_shortest_arc(qa, qb, t);
        const float sx = sa[0] + (sb[0] - sa[0]) * t;
        const float sy = sa[1] + (sb[1] - sa[1]) * t;
        const float sz = sa[2] + (sb[2] - sa[2]) * t;
        const float xx = q.x * q.x, yy = q.y * q.y, zz = q.z * q.z;
        const float xy = q.x * q.y, xz = q.x * q.z, yz = q.y * q.z;
        const float wx = q.w * q.x, wy = q.w * q.y, wz = q.w * q.z;
        Matrix out{};
        out[0] = (1.0f - 2.0f * (yy + zz)) * sx;
        out[1] = (2.0f * (xy + wz)) * sx;
        out[2] = (2.0f * (xz - wy)) * sx;
        out[4] = (2.0f * (xy - wz)) * sy;
        out[5] = (1.0f - 2.0f * (xx + zz)) * sy;
        out[6] = (2.0f * (yz + wx)) * sy;
        out[8] = (2.0f * (xz + wy)) * sz;
        out[9] = (2.0f * (yz - wx)) * sz;
        out[10] = (1.0f - 2.0f * (xx + yy)) * sz;
        out[12] = a[12] + (b[12] - a[12]) * t;
        out[13] = a[13] + (b[13] - a[13]) * t;
        out[14] = a[14] + (b[14] - a[14]) * t;
        out[15] = 1.0f;
        return out;
    }
    Matrix out = blend_linear(a, b, t);
    for (std::uint32_t column = 0; column < 3u; ++column) {
        float *axis = out.data() + column * 4u;
        const float length = length3(axis);
        if (length < 1e-12f) continue;
        const float wanted = length3(a.data() + column * 4u) * (1.0f - t) + length3(b.data() + column * 4u) * t;
        const float scale = wanted / length;
        for (std::uint32_t row = 0; row < 3u; ++row) axis[row] *= scale;
    }
    return out;
}

Matrix multiply(const Matrix &a, const Matrix &b) noexcept {
    Matrix out{};
    for (std::uint32_t column = 0; column < 4u; ++column) {
        for (std::uint32_t row = 0; row < 4u; ++row) {
            float sum = 0.0f;
            for (std::uint32_t k = 0; k < 4u; ++k) sum += a[k * 4u + row] * b[column * 4u + k];
            out[column * 4u + row] = sum;
        }
    }
    return out;
}

bool same_pose(const Matrix &a, const Matrix &b) noexcept {
    // A stationary pivot can still turn or scale. Check the basis as well as the origin,
    // allowing for the game's rounded camera transforms at large scene coordinates.
    for (std::size_t i = 0; i < 15; ++i) {
        const float floor = i < 12 ? 1e-3f : 1e-2f;
        const float tolerance = std::max(floor, 1e-3f * std::max(std::fabs(a[i]), std::fabs(b[i])));
        if (!(std::fabs(a[i] - b[i]) <= tolerance)) return false;
    }
    return true;
}

Matrix blend_linear(const Matrix &a, const Matrix &b, float t) noexcept {
    Matrix out{};
    for (std::size_t i = 0; i < out.size(); ++i) out[i] = a[i] + (b[i] - a[i]) * t;
    return out;
}

float rotation_angle_degrees(const Matrix &a, const Matrix &b) noexcept {
    // trace(Ra^T Rb) = 1 + 2 cos(angle) for two rotations; the columns are
    // normalised first so a uniform scale does not read as a turn.
    float trace = 0.0f;
    for (std::uint32_t column = 0; column < 3u; ++column) {
        const float *x = a.data() + column * 4u;
        const float *y = b.data() + column * 4u;
        const float lengths = length3(x) * length3(y);
        if (lengths < 1e-12f) return 180.0f;
        trace += (x[0] * y[0] + x[1] * y[1] + x[2] * y[2]) / lengths;
    }
    const float cosine = std::clamp((trace - 1.0f) * 0.5f, -1.0f, 1.0f);
    return std::acos(cosine) * 180.0f / kPi;
}

bool affine_inverse(const Matrix &m, Matrix &out) noexcept {
    // The 3x3 part by its adjugate; column-major, element (row, column) at
    // column * 4 + row.
    const auto at = [&](int row, int column) { return m[static_cast<std::size_t>(column * 4 + row)]; };
    const float c00 = at(1, 1) * at(2, 2) - at(1, 2) * at(2, 1);
    const float c01 = at(1, 2) * at(2, 0) - at(1, 0) * at(2, 2);
    const float c02 = at(1, 0) * at(2, 1) - at(1, 1) * at(2, 0);
    const float determinant = at(0, 0) * c00 + at(0, 1) * c01 + at(0, 2) * c02;
    if (!(std::fabs(determinant) > 1e-12f)) return false;
    const float f = 1.0f / determinant;
    Matrix r{};
    const auto set = [&](int row, int column, float value) { r[static_cast<std::size_t>(column * 4 + row)] = value; };
    set(0, 0, c00 * f);
    set(1, 0, c01 * f);
    set(2, 0, c02 * f);
    set(0, 1, (at(0, 2) * at(2, 1) - at(0, 1) * at(2, 2)) * f);
    set(1, 1, (at(0, 0) * at(2, 2) - at(0, 2) * at(2, 0)) * f);
    set(2, 1, (at(0, 1) * at(2, 0) - at(0, 0) * at(2, 1)) * f);
    set(0, 2, (at(0, 1) * at(1, 2) - at(0, 2) * at(1, 1)) * f);
    set(1, 2, (at(0, 2) * at(1, 0) - at(0, 0) * at(1, 2)) * f);
    set(2, 2, (at(0, 0) * at(1, 1) - at(0, 1) * at(1, 0)) * f);
    for (int row = 0; row < 3; ++row) {
        float sum = 0.0f;
        for (int k = 0; k < 3; ++k)
            sum += r[static_cast<std::size_t>(k * 4 + row)] * m[static_cast<std::size_t>(12 + k)];
        set(row, 3, -sum);
    }
    r[15] = 1.0f;
    out = r;
    return true;
}

namespace {

using Vec3 = std::array<float, 3>;

Vec3 cross(const Vec3 &a, const Vec3 &b) noexcept {
    return {a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]};
}
float dot(const Vec3 &a, const Vec3 &b) noexcept {
    return a[0] * b[0] + a[1] * b[1] + a[2] * b[2];
}

// The rotation by `angle` radians about the unit `axis`, as a 3x3 inside a
// column-major 4x4.
void put_rotation(Matrix &m, const Vec3 &u, float angle) noexcept {
    const float c = std::cos(angle), s = std::sin(angle), k = 1.0f - c;
    m[0] = c + u[0] * u[0] * k;
    m[1] = u[1] * u[0] * k + u[2] * s;
    m[2] = u[2] * u[0] * k - u[1] * s;
    m[4] = u[0] * u[1] * k - u[2] * s;
    m[5] = c + u[1] * u[1] * k;
    m[6] = u[2] * u[1] * k + u[0] * s;
    m[8] = u[0] * u[2] * k + u[1] * s;
    m[9] = u[1] * u[2] * k - u[0] * s;
    m[10] = c + u[2] * u[2] * k;
}

} // namespace

RigidMotion rigid_motion(const Matrix &m, bool compute_inverse) noexcept {
    RigidMotion motion{};
    if (compute_inverse && !affine_inverse(m, motion.inverse)) return motion;
    // The nearest rotation's quaternion, from the columns normalised.
    std::array<Vec3, 3> column{};
    for (std::size_t c = 0; c < 3u; ++c) {
        const float length = length3(m.data() + c * 4u);
        if (length < 1e-12f) return motion;
        for (std::size_t r = 0; r < 3u; ++r) column[c][r] = m[c * 4u + r] / length;
    }
    const float trace = column[0][0] + column[1][1] + column[2][2];
    float w = 0.0f, x = 0.0f, y = 0.0f, z = 0.0f;
    if (trace > 0.0f) {
        const float rad = trace + 1.0f;
        if (rad <= 1e-12f) return motion;
        const float s = std::sqrt(rad) * 2.0f;
        w = 0.25f * s;
        x = (column[1][2] - column[2][1]) / s;
        y = (column[2][0] - column[0][2]) / s;
        z = (column[0][1] - column[1][0]) / s;
    } else if (column[0][0] > column[1][1] && column[0][0] > column[2][2]) {
        const float rad = 1.0f + column[0][0] - column[1][1] - column[2][2];
        if (rad <= 1e-12f) return motion;
        const float s = std::sqrt(rad) * 2.0f;
        w = (column[1][2] - column[2][1]) / s;
        x = 0.25f * s;
        y = (column[1][0] + column[0][1]) / s;
        z = (column[2][0] + column[0][2]) / s;
    } else if (column[1][1] > column[2][2]) {
        const float rad = 1.0f + column[1][1] - column[0][0] - column[2][2];
        if (rad <= 1e-12f) return motion;
        const float s = std::sqrt(rad) * 2.0f;
        w = (column[2][0] - column[0][2]) / s;
        x = (column[1][0] + column[0][1]) / s;
        y = 0.25f * s;
        z = (column[2][1] + column[1][2]) / s;
    } else {
        const float rad = 1.0f + column[2][2] - column[0][0] - column[1][1];
        if (rad <= 1e-12f) return motion;
        const float s = std::sqrt(rad) * 2.0f;
        w = (column[0][1] - column[1][0]) / s;
        x = (column[2][0] + column[0][2]) / s;
        y = (column[2][1] + column[1][2]) / s;
        z = 0.25f * s;
    }
    if (w < 0.0f) {
        w = -w;
        x = -x;
        y = -y;
        z = -z;
    }
    const float sine = std::sqrt(x * x + y * y + z * z);
    motion.translation = {m[12], m[13], m[14]};
    motion.angle = 2.0f * std::atan2(sine, w);
    motion.valid = true;
    if (sine < 1e-6f) {
        motion.angle = 0.0f;
        motion.slide = motion.translation;
        return motion;
    }
    motion.axis = {x / sine, y / sine, z / sine};
    const Vec3 &u = motion.axis;
    const Vec3 &p = motion.translation;
    const float along = dot(p, u);
    motion.slide = {u[0] * along, u[1] * along, u[2] * along};
    const Vec3 across{p[0] - motion.slide[0], p[1] - motion.slide[1], p[2] - motion.slide[2]};
    // The point the turn leaves in place: (I - R) c = across, with c on the
    // plane through the origin across the axis.
    const float cotangent = 1.0f / std::tan(0.5f * motion.angle);
    const Vec3 side = cross(u, across);
    motion.centre = {0.5f * (across[0] + cotangent * side[0]), 0.5f * (across[1] + cotangent * side[1]),
        0.5f * (across[2] + cotangent * side[2])};
    return motion;
}

Matrix rigid_at(const RigidMotion &motion, float t) noexcept {
    Matrix out{};
    out[0] = out[5] = out[10] = out[15] = 1.0f;
    if (!motion.valid) return out;
    put_rotation(out, motion.axis, motion.angle * t);
    // x -> R_t (x - c) + c + t * slide
    const Vec3 &c = motion.centre;
    for (std::size_t row = 0; row < 3u; ++row) {
        const float turned = out[row] * c[0] + out[4u + row] * c[1] + out[8u + row] * c[2];
        out[12u + row] = c[row] - turned + t * motion.slide[row];
    }
    return out;
}

Matrix blend_eye(const Matrix &older, const Matrix &newer, const RigidMotion &camera, float t) noexcept {
    if (older == newer) return older;
    if (!camera.valid) return blend_affine(older, newer, t);
    // The newer transform as the older camera would have seen it, then the
    // camera's own motion a fraction of the way.
    const Matrix own = multiply(camera.inverse, newer);
    return multiply(rigid_at(camera, t), blend_affine(older, own, t));
}

bool rigid_between(const Matrix &older, const Matrix &newer, RigidMotion &out) noexcept {
    Matrix older_inverse{};
    if (!affine_inverse(older, older_inverse)) return false;
    const Matrix m = multiply(newer, older_inverse);
    // A rotation: unit columns at right angles, turning the right way round.
    constexpr float kTolerance = 2e-3f;
    for (std::size_t a = 0; a < 3u; ++a) {
        for (std::size_t b = a; b < 3u; ++b) {
            const float d = m[a * 4u] * m[b * 4u] + m[a * 4u + 1u] * m[b * 4u + 1u] + m[a * 4u + 2u] * m[b * 4u + 2u];
            if (std::fabs(d - (a == b ? 1.0f : 0.0f)) > kTolerance) return false;
        }
    }
    const float det = m[0] * (m[5] * m[10] - m[9] * m[6]) - m[4] * (m[1] * m[10] - m[9] * m[2]) + m[8] * (m[1] * m[6] - m[5] * m[2]);
    if (det <= 0.0f) return false;
    out = rigid_motion(m, /*compute_inverse=*/false);
    return out.valid;
}

Matrix follow_rigid(const Matrix &older, const RigidMotion &motion, float t) noexcept {
    return multiply(rigid_at(motion, t), older);
}

} // namespace mhf::psp::interpolation
