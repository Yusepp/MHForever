#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <optional>
#include <span>

namespace mhf::mhfu {

struct NativeAnimationKey {
    float time{}, value{}, incoming{}, outgoing{};
};

using NativeMatrix = std::array<float, 16>;

[[nodiscard]] inline NativeMatrix multiply_native_matrices(const NativeMatrix &a, const NativeMatrix &b) {
    NativeMatrix out{};
    for (unsigned col = 0; col < 4u; ++col)
        for (unsigned row = 0; row < 4u; ++row)
            for (unsigned axis = 0; axis < 4u; ++axis)
                out[col * 4u + row] += a[axis * 4u + row] * b[col * 4u + axis];
    return out;
}

[[nodiscard]] inline std::optional<NativeMatrix> scale_native_local(
    NativeMatrix local, const std::array<float, 3> &parent_scale, const std::array<float, 3> &scale) {
    for (unsigned axis = 0; axis < 3u; ++axis) {
        if (!std::isfinite(parent_scale[axis]) || parent_scale[axis] == 0.0f ||
            !std::isfinite(scale[axis])) return std::nullopt;
        const float inverse = 1.0f / parent_scale[axis];
        const float cumulative = parent_scale[axis] * scale[axis];
        for (unsigned row = 0; row < 3u; ++row) {
            const auto index = axis * 4u + row;
            local[index] = (local[index] * inverse) * cumulative;
        }
    }
    return local;
}

[[nodiscard]] inline std::optional<float> evaluate_native_keys(std::span<const NativeAnimationKey> keys,
                                                               float time) {
    if (keys.empty() || !std::isfinite(time)) return std::nullopt;
    if (time <= keys.front().time) return keys.front().value;
    if (time >= keys.back().time) return keys.back().value;
    const auto right = std::upper_bound(keys.begin(), keys.end(), time,
                                        [](float t, const auto &key) { return t < key.time; });
    const auto &left = *(right - 1);
    if (time == left.time) return left.value;

    const float span = right->time - left.time;
    const float t = (time - left.time) / span;
    const float t2 = t * t;
    const float t3 = t2 * t;
    return (2.0f * t3 - 3.0f * t2 + 1.0f) * left.value +
           (t3 - 2.0f * t2 + t) * span * left.outgoing +
           (3.0f * t2 - 2.0f * t3) * right->value +
           (t3 - t2) * span * right->incoming;
}

[[nodiscard]] inline NativeMatrix compose_native_local_matrix(const std::array<float, 6> &channels) {
    const float sx = std::sin(channels[0]), cx = std::cos(channels[0]);
    const float sy = std::sin(channels[1]), cy = std::cos(channels[1]);
    const float sz = std::sin(channels[2]), cz = std::cos(channels[2]);
    return {
        cy * cz, cy * sz, -sy, 0.0f,
        (sy * cz) * sx - sz * cx, cz * cx + (sy * sz) * sx, cy * sx, 0.0f,
        sx * sz + (sy * cz) * cx, (sy * sz) * cx - sx * cz, cy * cx, 0.0f,
        channels[3], channels[4], channels[5], 1.0f,
    };
}

} // namespace mhf::mhfu
