// Quaternion-SLERP skeletal bone interpolation for native-rate monster, hunter, Palico, and NPC animation.
// Operates on PSP GE 4x3 column-major bone/model-view matrices (pure math, zero external deps).

#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace mhf::psp::bones {

struct BonePalette {
    std::uint8_t count = 0; // 0 = not skinned, 1..8 = active GE bone matrices
    std::array<std::array<float, 12>, 8> matrices{};
};

struct DecomposedBone {
    float q[4]{0.0f, 0.0f, 0.0f, 1.0f}; // unit quaternion (x, y, z, w)
    float t[3]{0.0f, 0.0f, 0.0f};       // translation
    float s[3]{1.0f, 1.0f, 1.0f};       // positive column scales
    bool valid = false;
};

// Multiplies two 4x3 column-major affine matrices (matching GE's Matrix43 layout: 4 columns of 3 floats).
inline std::array<float, 12> mul_4x3(const std::array<float, 12> &a, const std::array<float, 12> &b) noexcept {
    std::array<float, 12> out{};
    for (int col = 0; col < 3; ++col) {
        const float bx = b[col * 3 + 0], by = b[col * 3 + 1], bz = b[col * 3 + 2];
        out[col * 3 + 0] = a[0] * bx + a[3] * by + a[6] * bz;
        out[col * 3 + 1] = a[1] * bx + a[4] * by + a[7] * bz;
        out[col * 3 + 2] = a[2] * bx + a[5] * by + a[8] * bz;
    }
    const float tx = b[9], ty = b[10], tz = b[11];
    out[9] = a[0] * tx + a[3] * ty + a[6] * tz + a[9];
    out[10] = a[1] * tx + a[4] * ty + a[7] * tz + a[10];
    out[11] = a[2] * tx + a[5] * ty + a[8] * tz + a[11];
    return out;
}

// Multiplies a 4x4 column-major affine matrix `a` (interpolation::Matrix) by a 4x3 column-major matrix `b`.
inline std::array<float, 12> mul_4x4_4x3(const std::array<float, 16> &a, const std::array<float, 12> &b) noexcept {
    std::array<float, 12> out{};
    for (int col = 0; col < 3; ++col) {
        const float bx = b[col * 3 + 0], by = b[col * 3 + 1], bz = b[col * 3 + 2];
        out[col * 3 + 0] = a[0] * bx + a[4] * by + a[8] * bz;
        out[col * 3 + 1] = a[1] * bx + a[5] * by + a[9] * bz;
        out[col * 3 + 2] = a[2] * bx + a[6] * by + a[10] * bz;
    }
    const float tx = b[9], ty = b[10], tz = b[11];
    out[9] = a[0] * tx + a[4] * ty + a[8] * tz + a[12];
    out[10] = a[1] * tx + a[5] * ty + a[9] * tz + a[13];
    out[11] = a[2] * tx + a[6] * ty + a[10] * tz + a[14];
    return out;
}

// Decomposes a 4x3 column-major affine matrix into (unit quaternion, translation, positive scale).
// Returns valid=false for reflections (det < 0), sheared/degenerate bases, or non-finite values.
inline DecomposedBone decompose_4x3(const std::array<float, 12> &m) noexcept {
    DecomposedBone d{};
    for (float v : m) {
        if (!std::isfinite(v)) return d;
    }
    d.t[0] = m[9];
    d.t[1] = m[10];
    d.t[2] = m[11];

    const float sx = std::hypot(m[0], m[1], m[2]);
    const float sy = std::hypot(m[3], m[4], m[5]);
    const float sz = std::hypot(m[6], m[7], m[8]);
    if (sx < 1e-4f || sy < 1e-4f || sz < 1e-4f) return d;
    d.s[0] = sx;
    d.s[1] = sy;
    d.s[2] = sz;

    const float r00 = m[0] / sx, r10 = m[1] / sx, r20 = m[2] / sx;
    const float r01 = m[3] / sy, r11 = m[4] / sy, r21 = m[5] / sy;
    const float r02 = m[6] / sz, r12 = m[7] / sz, r22 = m[8] / sz;

    // Reject mirrored/reflected or strongly sheared bone transforms.
    const float det = r00 * (r11 * r22 - r12 * r21) - r01 * (r10 * r22 - r12 * r20) + r02 * (r10 * r21 - r11 * r20);
    if (det < 0.85f || det > 1.15f) return d;
    if (std::fabs(r00 * r01 + r10 * r11 + r20 * r21) > 0.12f ||
        std::fabs(r00 * r02 + r10 * r12 + r20 * r22) > 0.12f ||
        std::fabs(r01 * r02 + r11 * r12 + r21 * r22) > 0.12f) {
        return d;
    }

    // Shepperd's method for numerically stable rotation matrix -> unit quaternion.
    const float trace = r00 + r11 + r22;
    float qx = 0.0f, qy = 0.0f, qz = 0.0f, qw = 1.0f;
    if (trace > 0.0f) {
        const float s = std::sqrt(trace + 1.0f) * 2.0f;
        qw = 0.25f * s;
        qx = (r21 - r12) / s;
        qy = (r02 - r20) / s;
        qz = (r10 - r01) / s;
    } else if (r00 > r11 && r00 > r22) {
        const float s = std::sqrt(1.0f + r00 - r11 - r22) * 2.0f;
        qw = (r21 - r12) / s;
        qx = 0.25f * s;
        qy = (r01 + r10) / s;
        qz = (r02 + r20) / s;
    } else if (r11 > r22) {
        const float s = std::sqrt(1.0f + r11 - r00 - r22) * 2.0f;
        qw = (r02 - r20) / s;
        qx = (r01 + r10) / s;
        qy = 0.25f * s;
        qz = (r12 + r21) / s;
    } else {
        const float s = std::sqrt(1.0f + r22 - r00 - r11) * 2.0f;
        qw = (r10 - r01) / s;
        qx = (r02 + r20) / s;
        qy = (r12 + r21) / s;
        qz = 0.25f * s;
    }

    const float qlen = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
    if (!std::isfinite(qlen) || qlen < 1e-5f) return d;
    const float inv = 1.0f / qlen;
    d.q[0] = qx * inv;
    d.q[1] = qy * inv;
    d.q[2] = qz * inv;
    d.q[3] = qw * inv;
    d.valid = true;
    return d;
}

// Composes (unit quaternion, translation, scale) into a row-major 3x4 affine matrix (for GPU mul_3x4).
inline void compose_row_major_3x4(const float q[4], const float t[3], const float s[3], float out[12]) noexcept {
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float xx = x * x, yy = y * y, zz = z * z;
    const float xy = x * y, xz = x * z, yz = y * z;
    const float wx = w * x, wy = w * y, wz = w * z;

    out[0] = (1.0f - 2.0f * (yy + zz)) * s[0];
    out[1] = (2.0f * (xy - wz)) * s[1];
    out[2] = (2.0f * (xz + wy)) * s[2];
    out[3] = t[0];

    out[4] = (2.0f * (xy + wz)) * s[0];
    out[5] = (1.0f - 2.0f * (xx + zz)) * s[1];
    out[6] = (2.0f * (yz - wx)) * s[2];
    out[7] = t[1];

    out[8] = (2.0f * (xz - wy)) * s[0];
    out[9] = (2.0f * (yz + wx)) * s[1];
    out[10] = (1.0f - 2.0f * (xx + yy)) * s[2];
    out[11] = t[2];
}

// Evaluates SLERP(a, b, phase) into row-major 3x4 `out`.
// Returns false if a or b is invalid, or if the bone rotated > 120 deg or teleported > max_jump.
inline bool slerp_bone_row_major(const DecomposedBone &a, const DecomposedBone &b, float phase, float out[12],
                                 float max_jump = 650.0f) noexcept {
    if (!a.valid || !b.valid) return false;
    const float dx = b.t[0] - a.t[0], dy = b.t[1] - a.t[1], dz = b.t[2] - a.t[2];
    if (dx * dx + dy * dy + dz * dz > max_jump * max_jump) return false;

    float bq[4] = {b.q[0], b.q[1], b.q[2], b.q[3]};
    float dot = a.q[0] * bq[0] + a.q[1] * bq[1] + a.q[2] * bq[2] + a.q[3] * bq[3];
    if (dot < 0.0f) {
        dot = -dot;
        for (float &v : bq) v = -v;
    }
    // Guard against animation cuts / >120 deg single-tick bone flips (cos(60 deg) = 0.5).
    if (dot < 0.5f) return false;

    float q[4];
    if (dot > 0.9995f) {
        for (int i = 0; i < 4; ++i) q[i] = a.q[i] + phase * (bq[i] - a.q[i]);
    } else {
        const float theta = std::acos(std::clamp(dot, -1.0f, 1.0f));
        const float inv_sin = 1.0f / std::sin(theta);
        const float w0 = std::sin((1.0f - phase) * theta) * inv_sin;
        const float w1 = std::sin(phase * theta) * inv_sin;
        for (int i = 0; i < 4; ++i) q[i] = w0 * a.q[i] + w1 * bq[i];
    }
    const float qlen = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
    if (qlen < 1e-5f) return false;
    const float inv = 1.0f / qlen;
    for (float &v : q) v *= inv;

    const float t[3] = {
        a.t[0] + phase * dx,
        a.t[1] + phase * dy,
        a.t[2] + phase * dz,
    };
    const float s[3] = {
        a.s[0] + phase * (b.s[0] - a.s[0]),
        a.s[1] + phase * (b.s[1] - a.s[1]),
        a.s[2] + phase * (b.s[2] - a.s[2]),
    };
    compose_row_major_3x4(q, t, s, out);
    return true;
}

} // namespace mhf::psp::bones
