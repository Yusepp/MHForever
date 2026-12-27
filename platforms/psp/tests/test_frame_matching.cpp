// Frame interpolation's matching (frontend/frame_matching.*): draws of one frame found again in the next, the camera's
// motion, instances of one mesh paired by where they are, and cuts. Frames are made up the way MHFU draws: the view
// matrix stays put and the camera is inside every world matrix.

#include "bone_slerp.hpp"
#include "frustum_cull.hpp"
#include "frame_matching.hpp"
#include "frame_gen_clock.hpp"
#include "frame_pacer.hpp"

#include "check.hpp"

#include <chrono>
#include <cmath>
#include <cstdlib>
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

    // A unique draw (e.g. enraged boss monster charge) moving 250 cm in one 30 Hz tick stays paired,
    // while teleports (5000 cm above) are still rejected.
    {
        Matcher matcher;
        const std::vector<std::size_t> order{0, 1, 2};
        auto older = frame(scene, camera(0, 0, 0), order);
        Scene moved = scene;
        moved.props[3] = at(-650.0f, 0, -720.0f);
        auto newer = frame(moved, camera(0, 0, 0), order);
        const Matching &m = matcher.match(older, newer, CutThresholds{});
        MHF_CHECK(m.newer_of[3] == 3 && m.rejected == 0);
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

    // A rigid weapon can turn about a stationary grip. Camera motion alone should not move it twice.
    {
        const auto grip = at(12.0f, 4.0f, -1000.0f);
        const auto view = camera(15.0f, 4.0f, 2.0f);
        const auto start = multiply(view, grip);
        const auto end = multiply(view, multiply(grip, camera(60.0f, 0, 0)));
        MHF_CHECK(same_pose(start, multiply(view, grip)));
        MHF_CHECK(!same_pose(start, end));
        RigidMotion turn{};
        MHF_CHECK(rigid_between(start, end, turn));
        const auto mid = follow_rigid(start, turn, 0.5f);
        MHF_CHECK(std::fabs(rotation_angle_degrees(start, mid) - 30.0f) < 0.01f);
        for (int i = 12; i < 15; ++i) MHF_CHECK(std::fabs(mid[i] - start[i]) < 0.01f);
        MHF_CHECK(!same_pose(grip, at(12.0f, 4.0f, -998.0f)));
        MHF_CHECK(same_pose(grip, at(12.0f, 4.0f, -999.5f)));
        auto scaled = grip;
        scaled[5] = 1.25f;
        MHF_CHECK(!same_pose(grip, scaled));
        MHF_CHECK(same_pose(grip, at(12.0f, 4.0f, -999.999f)));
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

    // Skeletal bone SLERP: 90-degree limb swing preserves full radius (1.0, not 0.707 chord shrinkage),
    // interpolates translation/scale, and rejects >120 deg flips or mirrored reflections cleanly.
    {
        using namespace mhf::psp::bones;
        const std::array<float, 12> m0 = {1, 0, 0,  0, 1, 0,  0, 0, 1,  10, 20, 30};
        // 90 deg around Y + uniform scale 2.0 + translation (30, 40, 50)
        const std::array<float, 12> m1 = {0, 0, -2,  0, 2, 0,  2, 0, 0,  30, 40, 50};
        const DecomposedBone d0 = decompose_4x3(m0);
        const DecomposedBone d1 = decompose_4x3(m1);
        MHF_CHECK(d0.valid && d1.valid);
        float out[12]{};
        // Past the older pose the motion goes on (object motion of a frame drawn in the scene before): not held at it.
        float at_end[12]{}, past_end[12]{};
        MHF_CHECK(slerp_bone_row_major(d0, d1, 1.0f, at_end) && slerp_bone_row_major(d0, d1, 1.4f, past_end));
        MHF_CHECK(std::abs(past_end[3] - (d0.t[0] + 1.4f * (d1.t[0] - d0.t[0]))) < 1e-3f);
        MHF_CHECK(std::abs(past_end[1] - at_end[1]) > 1e-3f || std::abs(past_end[0] - at_end[0]) > 1e-3f);
        MHF_CHECK(slerp_bone_row_major(d0, d1, 0.5f, out));
        // Midpoint scale is 1.5, translation is (20, 30, 40), point (1, 0, 0) rotates 45 deg around Y at radius 1.5.
        const float px = out[0] * 1.0f + out[3];
        const float py = out[4] * 1.0f + out[7];
        const float pz = out[8] * 1.0f + out[11];
        const float rad = std::hypot(px - 20.0f, pz - 40.0f);
        MHF_CHECK(std::fabs(rad - 1.5f) < 1e-3f);
        MHF_CHECK(std::fabs(py - 30.0f) < 1e-4f);

        // 150-degree flip must be rejected so caller falls back safely.
        const float c150 = std::cos(150.0f * 3.14159265f / 180.0f);
        const float s150 = std::sin(150.0f * 3.14159265f / 180.0f);
        const std::array<float, 12> m_flip = {c150, 0, -s150,  0, 1, 0,  s150, 0, c150,  10, 20, 30};
        MHF_CHECK(!slerp_bone_row_major(d0, decompose_4x3(m_flip), 0.5f, out));

        // Negative-determinant reflection must fail decomposition.
        const std::array<float, 12> m_refl = {-1, 0, 0,  0, 1, 0,  0, 0, 1,  0, 0, 0};
        MHF_CHECK(!decompose_4x3(m_refl).valid);
    }

    // World-space AABB 6-plane Gribb-Hartmann frustum culling.
    {
        using namespace mhf::psp::cull;
        const Matrix view = identity();
        // Standard OpenGL perspective: fovY=90 deg, aspect=1, near=1, far=100.
        const float proj[16] = {
            1.0f, 0.0f,  0.0f,                    0.0f,
            0.0f, 1.0f,  0.0f,                    0.0f,
            0.0f, 0.0f, -(101.0f / 99.0f),       -1.0f,
            0.0f, 0.0f, -(200.0f / 99.0f),        0.0f,
        };
        const Frustum fr = extract_frustum(proj, view.data());
        MHF_CHECK(fr.valid);
        const float in_min[3] = {-2.0f, -2.0f, -15.0f}, in_max[3] = {2.0f, 2.0f, -5.0f};
        const float behind_min[3] = {-2.0f, -2.0f, 5.0f}, behind_max[3] = {2.0f, 2.0f, 15.0f};
        const float left_min[3] = {-60.0f, -2.0f, -12.0f}, left_max[3] = {-40.0f, 2.0f, -8.0f};
        const float far_min[3] = {-2.0f, -2.0f, -150.0f}, far_max[3] = {2.0f, 2.0f, -120.0f};
        MHF_CHECK(aabb_visible(fr, in_min, in_max));
        MHF_CHECK(!aabb_visible(fr, behind_min, behind_max));
        MHF_CHECK(!aabb_visible(fr, left_min, left_max));
        MHF_CHECK(!aabb_visible(fr, far_min, far_max));

        // The screen area of a box: in front of the eye, passing it (a lake the camera stands over), and behind it.
        const auto ahead = screen_bounds(proj, in_min, in_max);
        MHF_CHECK(std::fabs(ahead.min[0] + 0.4f) < 1e-5f && std::fabs(ahead.max[1] - 0.4f) < 1e-5f);
        const float lake_min[3] = {-50.0f, -2.0f, -80.0f}, lake_max[3] = {50.0f, -2.0f, 80.0f};
        const auto lake = screen_bounds(proj, lake_min, lake_max);
        MHF_CHECK(lake.min[0] < -1.0f && lake.max[0] > 1.0f && lake.min[1] < -1.0f);
        MHF_CHECK(std::fabs(lake.max[1] + 2.0f / 80.0f) < 1e-5f); // its far shore is the horizon side
        const auto behind = screen_bounds(proj, behind_min, behind_max);
        MHF_CHECK(behind.min[0] > behind.max[0]);
    }

    // FramePacer: FPS limits, the presentation counter and stall immunity (sim ticks advance without presents).
    {
        using namespace std::chrono_literals;
        const auto t0 = FramePacer::TimePoint{} + 100s;
        FramePacer pacer(144);
        MHF_CHECK(pacer.fps_limit() == 144);
        pacer.on_sim_tick(t0);
        MHF_CHECK(pacer.sim_tick_id() == 1u);
        pacer.on_present(t0 + 8ms);
        pacer.on_present(t0 + 17ms);
        MHF_CHECK(pacer.render_seq_id() == 2u && pacer.sim_tick_id() == 1u);

        // Stall immunity: 10 sim ticks complete with no presents in between.
        pacer.set_fps_limit(0);
        MHF_CHECK(pacer.fps_limit() == 0);
        MHF_CHECK(pacer.present_deadline(t0 + 18ms) == t0 + 18ms);
        for (int k = 1; k <= 10; ++k) pacer.on_sim_tick(t0 + std::chrono::microseconds(k * 33367LL));
        MHF_CHECK(pacer.sim_tick_id() == 11u);
        MHF_CHECK(std::abs(pacer.tick_period_us() - 33367LL) < 50LL);
    }
    {
        using namespace std::chrono_literals;
        const auto now = FramePacer::TimePoint{} + 1s;
        FramePacer pacer(90);
        pacer.on_present(now);
        MHF_CHECK(pacer.present_deadline(now + 1ms) == now + 11'111us);
        MHF_CHECK(pacer.present_deadline(now + 20ms) == now + 20ms);
        // A present just past its deadline keeps the grid, so wake-up delays do not lower the rate; a late one moves it.
        pacer.on_present(now + 11'111us + 400us);
        MHF_CHECK(pacer.present_deadline(now + 12ms) == now + 22'222us);
        pacer.on_present(now + 30ms);
        MHF_CHECK(pacer.present_deadline(now + 30ms) == now + 41'111us);
    }
    {
        // Auto: no cap on a fixed or unknown refresh; refresh - refresh^2/3600 under VRR (171 fps at 180 Hz).
        using namespace std::chrono_literals;
        const auto now = FramePacer::TimePoint{} + 1s;
        FramePacer pacer(FramePacer::kAutoFps);
        MHF_CHECK(pacer.fps_limit() == FramePacer::kAutoFps && !pacer.capped());
        pacer.on_present(now);
        MHF_CHECK(pacer.present_deadline(now + 1ms) == now + 1ms);
        pacer.set_display(false, 180.0);
        MHF_CHECK(pacer.capped() && pacer.cap_fps() == 180.0);
        pacer.set_display(true, 180.0);
        MHF_CHECK(pacer.capped() && std::abs(pacer.cap_fps() - 171.0) < 0.01);
        MHF_CHECK(std::abs(std::chrono::duration<double, std::micro>(pacer.present_deadline(now) - now).count() - 5847.95) < 1.0);
        // The render starts its measured cost before the deadline, never in the past.
        MHF_CHECK(pacer.render_start_due(now, 2ms) > now + 3800us && pacer.render_start_due(now, 2ms) < now + 3900us);
        MHF_CHECK(pacer.render_start_due(now + 5ms, 2ms) == now + 5ms);
        pacer.set_fps_limit(0);
        MHF_CHECK(!pacer.capped() && pacer.render_start_due(now, 2ms) == now);
        pacer.set_fps_limit(120);
        MHF_CHECK(pacer.capped() && pacer.cap_fps() == 120.0);
    }
    {
        // Frame generation shows no more than the display does: its VRR cap or its refresh, or a lower limit.
        FramePacer pacer(FramePacer::kUncappedFps);
        MHF_CHECK(pacer.generated_cap_fps(false) == 0.0 && pacer.generated_cap_fps(true) == 0.0);
        pacer.set_display(false, 60.0);
        MHF_CHECK(pacer.generated_cap_fps(false) == 60.0 && pacer.generated_cap_fps(true) == 60.0 && !pacer.capped());
        pacer.set_display(true, 120.0);
        // One frame each refresh (Auto) fills the refresh; frames the display follows (xN) stay in the VRR range.
        for (const int limit : {FramePacer::kUncappedFps, FramePacer::kAutoFps, 240}) {
            pacer.set_fps_limit(limit);
            MHF_CHECK(std::abs(pacer.generated_cap_fps(false) - 116.0) < 0.01 && pacer.generated_cap_fps(true) == 120.0);
        }
        pacer.set_fps_limit(60);
        MHF_CHECK(pacer.generated_cap_fps(false) == 60.0 && pacer.generated_cap_fps(true) == 60.0);
        // xN passes the refresh only without a limit or with one above it.
        for (const auto &[limit, past] : {std::pair{FramePacer::kUncappedFps, true}, {FramePacer::kAutoFps, false},
                                          {60, false}, {120, false}, {144, true}, {240, true}}) {
            pacer.set_fps_limit(limit);
            MHF_CHECK(pacer.past_refresh() == past);
        }
    }
    {
        // Auto frame generation: with real frames 10 to 20 ms apart and a 120 Hz display, every shown frame advances
        // the content evenly, the display does not run out, and the queue stays short.
        constexpr std::int64_t kPeriod = 8'333'333, kMs = 1'000'000;
        FrameGenClock clock;
        clock.restart_at(1000 * kMs);
        std::int64_t start = 1000 * kMs, shown_until = 0, content = 0, latency = 0;
        std::uint32_t random = 1, dry = 0, uneven = 0;
        std::array<float, 7> phases{};
        for (int i = 0; i < 4000; ++i) {
            random = random * 1664525u + 1013904223u;
            const std::int64_t a = start;
            start += 10 * kMs + static_cast<std::int64_t>(random >> 16u) * 10 * kMs / 65536;
            const std::int64_t submit = start + 3 * kMs, ready = submit + 9 * kMs;
            const auto waiting = static_cast<std::size_t>(std::max<std::int64_t>(shown_until - submit, 0) / kPeriod);
            const std::uint32_t count = clock.plan(a, start, kPeriod, submit, waiting, 0, phases);
            if (i > 200 && ready > shown_until) ++dry;
            for (std::uint32_t k = 0; k < count; ++k) {
                const auto next = a + static_cast<std::int64_t>(static_cast<double>(phases[k]) * static_cast<double>(start - a));
                if (i > 200 && std::abs(next - content - kPeriod) > kPeriod / 20) ++uneven;
                content = next;
            }
            clock.on_ready(ready, count, kPeriod);
            shown_until = std::max(shown_until, ready) + count * kPeriod;
            latency = std::max(latency, i > 200 ? shown_until - content : 0);
        }
        MHF_CHECK(uneven == 0u);
        MHF_CHECK(dry <= 4u);
        MHF_CHECK(latency < 60 * kMs);
        std::printf("auto clock: dry %u uneven %u latency %lld us\n", dry, uneven, static_cast<long long>(latency / 1000));
    }

    {
        // xN: frames ready 6 to 12 ms after their content, and now and then a slow one, still reach the screen evenly.
        constexpr std::int64_t kMs = 1'000'000, kStep = 8'620'000;
        FrameShowClock clock;
        std::int64_t shown = 0, content = 1000 * kMs, latency = 0;
        std::uint32_t random = 1, uneven = 0, early = 0;
        for (int i = 0; i < 20000; ++i, content += kStep) {
            random = random * 1664525u + 1013904223u;
            const std::int64_t ready = content + 6 * kMs + static_cast<std::int64_t>(random >> 16u) * 6 * kMs / 65536 +
                                       (i % 1000 == 999 ? 8 * kMs : 0);
            const auto due = std::max(clock.due(content, ready, 8'333'333), ready);
            if (i > 1000) {
                uneven += std::abs(due - shown - kStep) > kMs;
                early += due - shown < 8'000'000;
                latency += (due - content) / 19000;
            }
            shown = due;
        }
        std::printf("show clock: uneven %u early %u latency %lld us\n", uneven, early, static_cast<long long>(latency / 1000));
        MHF_CHECK(uneven <= 200u && early == 0u); // of 19000
        MHF_CHECK(latency < 18 * kMs);
        // On a fixed refresh the content steps by whole refreshes: a late frame is caught up with all the same.
        FrameShowClock fixed;
        for (int i = 0; i < 400; ++i) shown = fixed.due(kMs + i * 8'333'333LL, 6 * kMs + i * 8'333'333LL + (i == 200 ? 12 * kMs : 0), 0);
        MHF_CHECK(shown - 399 * 8'333'333LL < 9 * kMs);
        // A held combat sample resumes with two long content steps from the same GPU batch.
        // The hold already occupied screen time. Resume at the normal cadence.
        for (const std::int64_t minimum : {0LL, 8'333'333LL}) {
            FrameShowClock recovery;
            constexpr auto cadence = 5 * kMs;
            MHF_CHECK(recovery.due(100 * kMs, 120 * kMs, minimum, cadence) == 120 * kMs);
            MHF_CHECK(recovery.due(100 * kMs, 130 * kMs, minimum, cadence) == 130 * kMs);
            const auto first = recovery.due(122 * kMs, 139 * kMs, minimum, cadence);
            const auto second = recovery.due(144 * kMs, 139 * kMs + 7'000, minimum, cadence);
            MHF_CHECK(first == 139 * kMs);
            MHF_CHECK(second == first + std::max(minimum, cadence));
            const auto normal = recovery.due(149 * kMs, 150 * kMs, minimum, cadence);
            MHF_CHECK(normal >= second + minimum && normal < 160 * kMs);
        }
        // A pause starts it again, without waiting for the old delay.
        MHF_CHECK(clock.due(content + 1000 * kMs, content + 1005 * kMs, 8'333'333) == content + 1005 * kMs);
    }
    {
        // x2 through FIFO: three frames too many in the queue drain without a refresh ever going without one.
        constexpr std::int64_t kRefresh = 8'333'333;
        DisplayQueue queue;
        std::int64_t wait = 4 * kRefresh, least = wait;
        for (int i = 0; i < 1200; ++i) {
            queue.add(wait);
            queue.add(wait);
            wait -= queue.slip(kRefresh, 2 * kRefresh);
            least = std::min(least, wait);
        }
        MHF_CHECK(wait < kRefresh + 1'000'000 && least > kRefresh - 1'000'000);
    }
    {
        // Auto: the same, by showing its frames a little further apart. Its clock cannot see that queue by itself.
        constexpr std::int64_t kMs = 1'000'000, kRefresh = 8'333'333, kReal = 12 * kMs;
        FrameGenClock clock;
        DisplayQueue queue;
        clock.restart_at(1000 * kMs);
        std::array<float, 7> phases{};
        std::int64_t shown_until = 1000 * kMs + 5 * kRefresh, wait = 0;
        bool dry = false;
        for (std::int64_t i = 0; i < 1500; ++i) {
            const std::int64_t a = 1000 * kMs + i * kReal, ready = a + kReal + 9 * kMs;
            const auto count = clock.plan(a, a + kReal, kRefresh, a + kReal, 0, queue.slip(kRefresh + FrameGenClock::kMarginNs, kRefresh),
                                          phases);
            clock.on_ready(ready, count, kRefresh);
            for (std::uint32_t k = 0; k < count; ++k) {
                dry |= i > 10 && shown_until < ready;
                shown_until = std::max(shown_until, ready) + kRefresh;
                queue.add(wait = shown_until - ready);
            }
        }
        MHF_CHECK(!dry);
        MHF_CHECK(wait < 3 * kRefresh);
        std::printf("auto queue: wait %lld us\n", static_cast<long long>(wait / 1000));
    }
    {
        // x2 at 116 fps: a fixed 120 Hz shows each frame for one refresh or two, real VRR for as long as its spacing.
        constexpr std::int64_t kRefresh = 8'333'333, kStep = 8'620'000;
        FixedRefreshCheck steps, follows;
        std::int64_t last = 0;
        std::uint32_t random = 1;
        for (int i = 1; i <= 600; ++i) {
            random = random * 1664525u + 1013904223u;
            const std::int64_t jitter = static_cast<std::int64_t>(random >> 16u) * 300'000 / 65536 - 150'000;
            const std::int64_t shown = (i * kStep + jitter + kRefresh - 1) / kRefresh * kRefresh;
            steps.add(shown - last, kRefresh);
            last = shown;
            follows.add(kStep + jitter, kRefresh);
        }
        MHF_CHECK(steps.fixed());
        MHF_CHECK(!follows.fixed());
    }

    return mhf::test::finish("frame_matching");
}
