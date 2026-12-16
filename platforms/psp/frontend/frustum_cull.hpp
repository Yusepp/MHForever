// World-space AABB and 6-plane Gribb-Hartmann frustum culling helpers for static zone geometry.

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>

namespace mhf::psp::cull {

struct Aabb {
    float min[3]{std::numeric_limits<float>::max(), std::numeric_limits<float>::max(), std::numeric_limits<float>::max()};
    float max[3]{std::numeric_limits<float>::lowest(), std::numeric_limits<float>::lowest(),
                 std::numeric_limits<float>::lowest()};
    bool valid = false;

    void expand(float x, float y, float z) noexcept {
        if (x < min[0]) min[0] = x;
        if (y < min[1]) min[1] = y;
        if (z < min[2]) min[2] = z;
        if (x > max[0]) max[0] = x;
        if (y > max[1]) max[1] = y;
        if (z > max[2]) max[2] = z;
        valid = true;
    }

    void reset() noexcept {
        min[0] = min[1] = min[2] = std::numeric_limits<float>::max();
        max[0] = max[1] = max[2] = std::numeric_limits<float>::lowest();
        valid = false;
    }
};

struct Frustum {
    // 6 inward-facing planes (ax + by + cz + d >= 0 is inside): left, right, bottom, top, near, far.
    float planes[6][4]{};
    bool valid = false;
};

// Extracts 6 world-space frustum planes from column-major `proj * view` (OpenGL/PSP clip Z in [-w, +w]).
// Adds a small conservative margin so guard-band/jittered/animated edges never pop at screen borders.
inline Frustum extract_frustum(const float proj[16], const float view[16]) noexcept {
    Frustum f{};
    float vp[16]{};
    for (int col = 0; col < 4; ++col) {
        const float v0 = view[col * 4 + 0], v1 = view[col * 4 + 1], v2 = view[col * 4 + 2], v3 = view[col * 4 + 3];
        for (int row = 0; row < 4; ++row) {
            vp[col * 4 + row] = proj[0 + row] * v0 + proj[4 + row] * v1 + proj[8 + row] * v2 + proj[12 + row] * v3;
        }
    }
    const auto row = [&](int r, float out[4]) noexcept {
        out[0] = vp[0 + r];
        out[1] = vp[4 + r];
        out[2] = vp[8 + r];
        out[3] = vp[12 + r];
    };
    float r0[4], r1[4], r2[4], r3[4];
    row(0, r0);
    row(1, r1);
    row(2, r2);
    row(3, r3);

    const auto set_plane = [&](int idx, float a, float b, float c, float d) noexcept -> bool {
        const float len = std::sqrt(a * a + b * b + c * c);
        if (!std::isfinite(len) || len < 1e-6f) return false;
        const float inv = 1.0f / len;
        f.planes[idx][0] = a * inv;
        f.planes[idx][1] = b * inv;
        f.planes[idx][2] = c * inv;
        f.planes[idx][3] = d * inv;
        return std::isfinite(f.planes[idx][3]);
    };

    // Slightly expand left/right/bottom/top by 4% (w * 1.04) to keep shadow/FSR jitter/widescreen edges conservative.
    constexpr float kGuard = 1.04f;
    if (!set_plane(0, r3[0] * kGuard + r0[0], r3[1] * kGuard + r0[1], r3[2] * kGuard + r0[2], r3[3] * kGuard + r0[3])) return f;
    if (!set_plane(1, r3[0] * kGuard - r0[0], r3[1] * kGuard - r0[1], r3[2] * kGuard - r0[2], r3[3] * kGuard - r0[3])) return f;
    if (!set_plane(2, r3[0] * kGuard + r1[0], r3[1] * kGuard + r1[1], r3[2] * kGuard + r1[2], r3[3] * kGuard + r1[3])) return f;
    if (!set_plane(3, r3[0] * kGuard - r1[0], r3[1] * kGuard - r1[1], r3[2] * kGuard - r1[2], r3[3] * kGuard - r1[3])) return f;
    if (!set_plane(4, r3[0] + r2[0], r3[1] + r2[1], r3[2] + r2[2], r3[3] + r2[3])) return f;
    if (!set_plane(5, r3[0] - r2[0], r3[1] - r2[1], r3[2] - r2[2], r3[3] - r2[3])) return f;
    f.valid = true;
    return f;
}

// Returns true if the world-space AABB intersects or lies inside the frustum.
inline bool aabb_visible(const Frustum &f, const float bmin[3], const float bmax[3]) noexcept {
    if (!f.valid) return true;
    for (int i = 0; i < 6; ++i) {
        const float *p = f.planes[i];
        const float px = p[0] >= 0.0f ? bmax[0] : bmin[0];
        const float py = p[1] >= 0.0f ? bmax[1] : bmin[1];
        const float pz = p[2] >= 0.0f ? bmax[2] : bmin[2];
        if (p[0] * px + p[1] * py + p[2] * pz + p[3] < 0.0f) return false;
    }
    return true;
}

} // namespace mhf::psp::cull
