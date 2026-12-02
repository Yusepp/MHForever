// Frame interpolation's matching (frontend/frame_matching.*): draws of one frame found again in the next, the camera's
// motion, instances of one mesh paired by where they are, and cuts. Frames are made up the way MHFU draws: the view
// matrix stays put and the camera is inside every world matrix.

#include "frame_matching.hpp"
#include "frame_pacer.hpp"

#include "check.hpp"

#include <chrono>
#include <cmath>
#include <vector>

namespace {

using namespace mhf::psp;
using namespace mhf::psp::interpolation;

constexpr float kPi = 3.14159265358979f;

// A camera at `eye`, turned `yaw` degrees about the vertical axis: what takes the world into eye space.
Matrix camera(float yaw, float x, float z) {
    const float a = yaw * kPi / 180.0f, c = std::cos(a), s = std::sin(a);
    Matrix turn = identity();
    turn[0] = c;
    turn[2] = -s;
    turn[8] = s;
    turn[10] = c;
    Matrix move = identity();
    move[12] = -x;
    move[14] = -z;
    return multiply(turn, move);
}

Matrix at(float x, float y, float z) {
    Matrix m = identity();
    m[12] = x;
    m[13] = y;
    m[14] = z;
    return m;
}

std::array<float, 12> to_4x3(const Matrix &m) {
    std::array<float, 12> out{};
    for (std::size_t column = 0; column < 4u; ++column) {
        for (std::size_t row = 0; row < 3u; ++row) out[column * 3u + row] = m[column * 4u + row];
    }
    return out;
}

// A draw of mesh `mesh` (its vertex address) placed at `place` in the world, seen by `cam`.
DrawSummary draw(std::uint32_t mesh, const Matrix &cam, const Matrix &place) {
    gpu::DrawInfo info;
    info.vertex_address = mesh;
    info.vertex_type = 0x11Cu;
    info.count = 36;
    info.primitive = 3;
    info.target = 0x88000u;
    info.world = to_4x3(multiply(cam, place)); // the camera inside the world matrix
    info.view = to_4x3(identity());
    info.projection = {1.5f, 0, 0, 0, 0, 2.6f, 0, 0, 0, 0, -1.0f, -1.0f, 0, 0, -20.0f, 0};
    return summarize(info);
}

struct Scene {
    std::vector<Matrix> props;  // drawn once each, from their own vertices
    std::vector<Matrix> tiles;  // one ground mesh drawn many times
};

std::vector<DrawSummary> frame(const Scene &scene, const Matrix &cam, const std::vector<std::size_t> &tile_order) {
    std::vector<DrawSummary> out;
    for (std::size_t i = 0; i < scene.props.size(); ++i) out.push_back(draw(0x08900000u + static_cast<std::uint32_t>(i) * 0x1000u, cam, scene.props[i]));
    for (const std::size_t t : tile_order) out.push_back(draw(0x08A00000u, cam, scene.tiles[t]));
    mark_eligible(out, 0x88000u);
    return out;
}

} // namespace

int main() {
    Scene scene;
    for (int i = 0; i < 12; ++i) scene.props.push_back(at(static_cast<float>(i * 300 - 1800), 0, -600.0f - static_cast<float>(i * 40)));
    for (int i = 0; i < 20; ++i) scene.tiles.push_back(at(static_cast<float>((i % 5) * 400 - 800), -50, static_cast<float>((i / 5) * -400 - 200)));

    // The camera turns 4 degrees and steps forward; the game draws other ground pieces in another order (one piece
    // leaves the view, one comes in): every piece is found again by where it is, not by drawing order.
    {
        Matcher matcher;
        const std::vector<std::size_t> before_order{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18};
        const std::vector<std::size_t> after_order{1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 19};
        const auto older = frame(scene, camera(10.0f, 0, 0), before_order);
        const auto newer = frame(scene, camera(14.0f, 0, -30.0f), after_order);
        const Matching &m = matcher.match(older, newer, CutThresholds{});
        MHF_CHECK(m.cut == nullptr);
        MHF_CHECK(m.camera_found && std::fabs(m.camera_angle_degrees - 4.0f) < 0.05f);
        MHF_CHECK(m.repaired > 0);
        // Older piece k (scene tile before_order[k]) pairs with the newer draw of the same tile.
        const std::size_t first = scene.props.size();
        int right = 0;
        for (std::size_t k = 0; k < before_order.size(); ++k) {
            const std::int32_t partner = m.newer_of[first + k];
            if (partner < 0) continue;
            right += after_order[static_cast<std::size_t>(partner) - first] == before_order[k] ? 1 : 0;
        }
        MHF_CHECK(right == 18); // tile 0 left the view: no partner of its own
        MHF_CHECK(m.newer_of[first] < 0);
        for (std::size_t i = 0; i < first; ++i) MHF_CHECK(m.newer_of[i] == static_cast<std::int32_t>(i)); // props: by identity
    }

    // Standing still, drawn in the same order: paired in order, nothing repaired, no motion.
    {
        Matcher matcher;
        std::vector<std::size_t> order;
        for (std::size_t i = 0; i < scene.tiles.size(); ++i) order.push_back(i);
        const auto f = frame(scene, camera(0, 0, 0), order);
        const Matching &m = matcher.match(f, f, CutThresholds{});
        MHF_CHECK(m.cut == nullptr && m.repaired == 0 && m.camera_angle_degrees < 0.01f && m.camera_distance < 0.01f);
        MHF_CHECK(m.matched == f.size());
    }

    // A thing that moved far on its own in one frame is another thing: it only follows the camera.
    {
        Matcher matcher;
        const std::vector<std::size_t> order{0, 1, 2};
        auto older = frame(scene, camera(0, 0, 0), order);
        Scene moved = scene;
        moved.props[3] = at(5000.0f, 0, -600.0f);
        auto newer = frame(moved, camera(0, 0, 0), order);
        const Matching &m = matcher.match(older, newer, CutThresholds{});
        MHF_CHECK(m.newer_of[3] == Matching::kFollowCamera && m.rejected == 1);
    }

    // A cut: the camera turned 50 degrees in one frame from standing still.
    {
        Matcher matcher;
        const std::vector<std::size_t> order{0, 1, 2, 3};
        const auto still = frame(scene, camera(0, 0, 0), order);
        (void)matcher.match(still, still, CutThresholds{});
        const Matching &m = matcher.match(still, frame(scene, camera(50.0f, 0, 0), order), CutThresholds{});
        MHF_CHECK(m.cut != nullptr);
    }

    // A camera kept in the view matrix (the world matrices only place things): its turn is found all the same, from
    // the change of the view matrix if need be.
    {
        Matcher matcher;
        const auto in_view = [&](const Matrix &cam) {
            std::vector<DrawSummary> out;
            for (std::size_t t = 0; t < scene.tiles.size(); ++t) {
                gpu::DrawInfo info;
                info.vertex_address = 0x08A00000u;
                info.vertex_type = 0x11Cu;
                info.count = 36;
                info.primitive = 3;
                info.target = 0x88000u;
                info.world = to_4x3(scene.tiles[t]);
                info.view = to_4x3(cam);
                info.projection = {1.5f, 0, 0, 0, 0, 2.6f, 0, 0, 0, 0, -1.0f, -1.0f, 0, 0, -20.0f, 0};
                out.push_back(summarize(info));
            }
            mark_eligible(out, 0x88000u);
            return out;
        };
        const Matching &m = matcher.match(in_view(camera(0, 0, 0)), in_view(camera(6.0f, 0, -20.0f)), CutThresholds{});
        MHF_CHECK(m.cut == nullptr && m.camera_found && std::fabs(m.camera_angle_degrees - 6.0f) < 0.05f);
        MHF_CHECK(m.camera_votes == m.camera_voters);
    }

    // A town drawn as one object of many draws (many meshes under one matrix), and the hunter the camera follows, in
    // three pieces that stay where they are on the screen. Each object voting once, the hunter's pieces would win 3 to
    // 1 and the camera would be no motion at all; counting the pairs of draws, the town's motion wins.
    {
        Matcher matcher;
        const auto town = [&](const Matrix &cam) {
            std::vector<DrawSummary> out;
            for (std::uint32_t mesh = 0; mesh < 200u; ++mesh) out.push_back(draw(0x08B00000u + mesh * 0x100u, cam, identity()));
            for (std::uint32_t piece = 0; piece < 3u; ++piece) {
                out.push_back(draw(0x08C00000u + piece * 0x1000u, identity(), at(static_cast<float>(piece) * 10.0f, -20.0f, -200.0f)));
            }
            mark_eligible(out, 0x88000u);
            return out;
        };
        const Matching &m = matcher.match(town(camera(0, 0, 0)), town(camera(3.0f, 0, -30.0f)), CutThresholds{});
        MHF_CHECK(m.cut == nullptr && m.camera_found);
        MHF_CHECK(std::fabs(m.camera_angle_degrees - 3.0f) < 0.05f && std::fabs(m.camera_distance - 30.0f) < 0.5f);
        MHF_CHECK(m.camera_votes == 14u && m.camera_voters == 17u); // the square root of 200, and 3 more
    }

    // A house: the room drawn as four objects (887, 36, 30 and 12 draws) that move with the camera, and one object of 1144
    // draws turning its own way (an effect stuck to the view). Counting every draw it would win 1144 to 965 and move the
    // room off its path; weighing the square root of each, the room's motion wins.
    {
        Matcher matcher;
        const auto house = [&](const Matrix &cam, const Matrix &spin) {
            std::vector<DrawSummary> out;
            std::uint32_t mesh = 0;
            const std::uint32_t sizes[] = {887u, 36u, 30u, 12u};
            for (std::uint32_t part = 0; part < 4u; ++part) {
                const Matrix place = at(static_cast<float>(part) * 50.0f, 0.0f, -100.0f * static_cast<float>(part + 1));
                for (std::uint32_t k = 0; k < sizes[part]; ++k) out.push_back(draw(0x08B00000u + (mesh++) * 0x100u, cam, place));
            }
            for (std::uint32_t k = 0; k < 1144u; ++k) out.push_back(draw(0x08D00000u + k * 0x100u, spin, identity()));
            mark_eligible(out, 0x88000u);
            return out;
        };
        const Matching &m = matcher.match(house(camera(0, 0, 0), camera(0, 0, 0)), house(camera(0, 0, -22.0f), camera(22.0f, 0, -121.0f)),
                                          CutThresholds{});
        MHF_CHECK(m.cut == nullptr && m.camera_found);
        MHF_CHECK(std::fabs(m.camera_angle_degrees) < 0.05f && std::fabs(m.camera_distance - 22.0f) < 0.5f);
    }

    // Following the camera's turn part of the way: half of a 10-degree turn is a 5-degree turn.
    {
        const RigidMotion motion = rigid_motion(camera(10.0f, 0, 0));
        MHF_CHECK(motion.valid && std::fabs(rotation_angle_degrees(identity(), rigid_at(motion, 0.5f)) - 5.0f) < 0.01f);
    }

    // Scenery that stands still, between two frames where the camera moved and turned (a hunter walking and turning).
    // Blended against the camera the vote found, it lands on the camera's true arc only when the vote was right: with
    // the turn of a hunter's piece of armour in its place (a vote among few objects drawn once), it lands units away
    // from there, and back on the next real frame (the shake players saw). Following its own rigid motion, it lands on
    // the true arc whatever the vote found.
    {
        const Matrix cam_a = camera(0.0f, 0.0f, 0.0f), cam_b = camera(8.0f, 3.0f, -6.0f);
        const Matrix place = at(-400.0f, -50.0f, -900.0f);
        const Matrix older = multiply(cam_a, place), newer = multiply(cam_b, place);
        Matrix a_inverse{};
        MHF_CHECK(affine_inverse(cam_a, a_inverse));
        const RigidMotion truth = rigid_motion(multiply(cam_b, a_inverse));
        // A piece of armour turning 25 degrees about itself, 150 units in front of the eye.
        const Matrix piece = at(20.0f, -30.0f, -150.0f);
        Matrix piece_inverse{};
        MHF_CHECK(affine_inverse(piece, piece_inverse));
        const RigidMotion wrong = rigid_motion(multiply(piece, multiply(camera(25.0f, 0, 0), piece_inverse)));
        const auto origin = [](const Matrix &m) { return std::array<float, 3>{m[12], m[13], m[14]}; };
        const auto apart = [](const std::array<float, 3> &p, const std::array<float, 3> &q) {
            return std::sqrt((p[0] - q[0]) * (p[0] - q[0]) + (p[1] - q[1]) * (p[1] - q[1]) + (p[2] - q[2]) * (p[2] - q[2]));
        };
        const auto on_arc = origin(blend_eye(older, newer, truth, 0.5f));
        MHF_CHECK(apart(origin(blend_eye(older, newer, wrong, 0.5f)), on_arc) > 5.0f);
        RigidMotion own{};
        MHF_CHECK(rigid_between(older, newer, own));
        MHF_CHECK(apart(origin(follow_rigid(older, own, 0.5f)), on_arc) < 0.05f);
        MHF_CHECK(apart(origin(follow_rigid(older, own, 1.0f)), origin(newer)) < 0.05f);
        MHF_CHECK(apart(origin(follow_rigid(older, own, 0.0f)), origin(older)) < 0.01f);
        // A draw whose size changed is not moved rigidly.
        Matrix grown = newer;
        for (int k = 0; k < 3; ++k) grown[k] *= 1.2f;
        MHF_CHECK(!rigid_between(older, grown, own));
    }

    // RT64-style ActorTag matching: identical meshes with distinct actor tags match deterministically even when
    // drawn in swapped order and far apart; SkipAll excludes a draw from blending cleanly.
    {
        Matcher matcher;
        std::vector<DrawSummary> a, b;
        DrawSummary d1 = draw(0x08900000u, at(0.0f, 0.0f, -100.0f), identity());
        d1.actor_tag = 0x1001ull;
        d1.key_hash = Matcher::hash_of(d1);
        DrawSummary d2 = draw(0x08900000u, at(50.0f, 0.0f, -100.0f), identity());
        d2.actor_tag = 0x1002ull;
        d2.key_hash = Matcher::hash_of(d2);
        DrawSummary d3 = draw(0x08910000u, at(10.0f, 0.0f, -100.0f), identity());
        d3.skip_interp = true;
        a = {d1, d2, d3};
        // Swap draw order in frame B and move slightly.
        DrawSummary b2 = draw(0x08900000u, at(52.0f, 0.0f, -100.0f), identity());
        b2.actor_tag = 0x1002ull;
        b2.key_hash = Matcher::hash_of(b2);
        DrawSummary b1 = draw(0x08900000u, at(2.0f, 0.0f, -100.0f), identity());
        b1.actor_tag = 0x1001ull;
        b1.key_hash = Matcher::hash_of(b1);
        DrawSummary b3 = draw(0x08910000u, at(200.0f, 0.0f, -100.0f), identity());
        b3.skip_interp = true;
        b = {b2, b1, b3};
        mark_eligible(a, 0x88000u);
        mark_eligible(b, 0x88000u);
        MHF_CHECK(a[0].eligible && a[1].eligible && !a[2].eligible);
        const Matching &m = matcher.match(a, b, CutThresholds{});
        MHF_CHECK(m.cut == nullptr);
        MHF_CHECK(m.newer_of[0] == 1 && m.newer_of[1] == 0 && m.newer_of[2] == Matching::kNoPartner);
    }

    // TRS + Shortest-Arc Quaternion SLERP in blend_affine: a 120-degree rotation at t=0.5 lands at exactly 60 degrees
    // with orthonormal basis columns (zero linear-blend shrinkage or shear).
    {
        const Matrix a = camera(0.0f, 0.0f, 0.0f);
        const Matrix b = camera(120.0f, 10.0f, -20.0f);
        const Matrix mid = blend_affine(a, b, 0.5f);
        MHF_CHECK(std::fabs(rotation_angle_degrees(a, mid) - 60.0f) < 0.05f);
        MHF_CHECK(std::fabs(rotation_angle_degrees(mid, b) - 60.0f) < 0.05f);
        MHF_CHECK(std::fabs(mid[12] - 0.5f * (a[12] + b[12])) < 1e-4f &&
                  std::fabs(mid[14] - 0.5f * (a[14] + b[14])) < 1e-4f);
        // Basis orthogonality check (column 0 dot column 2 == 0).
        const float dot02 = mid[0] * mid[8] + mid[1] * mid[9] + mid[2] * mid[10];
        MHF_CHECK(std::fabs(dot02) < 1e-4f);
    }

    // FramePacer: arbitrary non-30-multiple FPS (45/144/Uncapped), continuous monotonic alpha, 3-clock separation,
    // pause freeze, and stall immunity (10 sim ticks advance cleanly while GPU is stalled).
    {
        using Clock = FramePacer::Clock;
        const auto t0 = Clock::time_point{std::chrono::seconds(100)};
        FramePacer pacer(144);
        MHF_CHECK(pacer.decoupled() && !pacer.uncapped() && pacer.target_fps() == 144);
        pacer.on_sim_tick(t0, true);
        MHF_CHECK(pacer.sim_tick_id() == 1u);

        // Two fresh distinct phases within one 33.3 ms gameplay tick.
        const auto t1 = t0 + std::chrono::milliseconds(8);
        const auto t2 = t0 + std::chrono::milliseconds(17);
        const float a1 = pacer.compute_alpha(t1);
        MHF_CHECK(a1 > 0.2f && a1 < 0.3f);
        const FrameClocks c1 = pacer.clocks_at(t1);
        pacer.on_present(t1, a1);
        const float a2 = pacer.compute_alpha(t2);
        MHF_CHECK(a2 > a1 && a2 < 0.6f);
        const FrameClocks c2 = pacer.clocks_at(t2);
        MHF_CHECK(c2.sim_tick_id == c1.sim_tick_id && c2.render_seq_id == c1.render_seq_id + 1u);
        MHF_CHECK(c2.visual_time_sec > c1.visual_time_sec);
        pacer.on_present(t2, a2);
        MHF_CHECK(pacer.presents_in_tick() == 2u);

        // Monotonic alpha guard: backward jitter never reverses animation phase.
        MHF_CHECK(pacer.compute_alpha(t1) >= a2);

        // Pause freezes visual_time_sec.
        const FrameClocks cp = pacer.clocks_at(t2 + std::chrono::milliseconds(10), true);
        MHF_CHECK(std::fabs(cp.visual_time_sec - c2.visual_time_sec) < 1e-9);

        // Stall immunity: 10 sim ticks complete while GPU is stalled (gpu_slot_ready == false).
        pacer.set_target_fps(0); // Uncapped
        MHF_CHECK(pacer.uncapped() && pacer.decoupled());
        for (int k = 1; k <= 10; ++k) {
            const auto tk = t0 + std::chrono::microseconds(k * 33367LL);
            pacer.on_sim_tick(tk, true);
            MHF_CHECK(!pacer.should_present(tk, true, false, false));
            MHF_CHECK(!pacer.should_present(tk, true, true, true)); // guest GE work preempts present
        }
        MHF_CHECK(pacer.sim_tick_id() == 11u);
        // Once GPU recovers and GE is idle, uncapped immediately wants to present.
        const auto trec = t0 + std::chrono::microseconds(10 * 33367LL + 5000LL);
        MHF_CHECK(pacer.should_present(trec, true, true, false));

        // Independent frame_gen (x2) + fps_limit (Uncapped): emits at most 2 frames per 30 Hz tick.
        pacer.set_frame_gen(2);
        pacer.set_fps_limit(0);
        MHF_CHECK(pacer.decoupled() && !pacer.uncapped() && pacer.frame_gen() == 2 && pacer.fps_limit() == 0);
        const auto tx0 = t0 + std::chrono::seconds(2);
        pacer.on_sim_tick(tx0, true);
        pacer.on_present(tx0, 0.0f);
        MHF_CHECK(pacer.next_wakeup(tx0 + std::chrono::milliseconds(17), true, true).has_value());
        pacer.on_present(tx0 + std::chrono::milliseconds(17), 0.5f);
        MHF_CHECK(!pacer.next_wakeup(tx0 + std::chrono::milliseconds(25), true, true).has_value());
    }
    {
        using namespace std::chrono_literals;
        const auto now = FramePacer::TimePoint{} + 1s;
        FramePacer pacer(90, FramePacer::kFrameGenOff);
        pacer.on_sim_tick(now, false);
        MHF_CHECK(std::fabs(pacer.clocks_at(now).visual_time_sec - 1.0 / 30.0) < 1e-9);
        pacer.on_present(now, 1.0f);
        MHF_CHECK(pacer.present_deadline(now + 1ms) == now + 11'111us);
        MHF_CHECK(pacer.present_deadline(now + 20ms) == now + 20ms);
    }

    return mhf::test::finish("frame_matching");
}
