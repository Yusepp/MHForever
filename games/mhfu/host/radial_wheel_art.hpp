#pragma once

// The radial menu's pieces, drawn once per pixel scale and then only copied: octagonal slots with a metal rim and a
// dark blue face (a diamond pattern when empty, a gold rim when chosen), the thin lines joining them in a diamond, the
// R stick in the middle with a kite pointing at each slot, a red cross for a slot that cannot be used, and a raised
// hand for a gesture. Sizes are logical units of the 480 x 272 overlay; each sprite is square.

#include "radial_sets.hpp"

#include <array>
#include <cstdint>
#include <vector>

namespace mhf::mhfu {

inline constexpr float kWheelRing = 42.0f;  // middle to a slot's middle
inline constexpr float kWheelSlot = 30.0f;  // a slot sprite's side
inline constexpr float kWheelHub = 40.0f;   // the middle sprite's side
inline constexpr float kWheelLinks = 2.0f * kWheelRing + 8.0f; // the joining lines' sprite side
inline constexpr float kWheelGesture = 14.0f; // the raised hand that marks a gesture

struct WheelSprite {
    int size = 0; // pixels per side
    std::vector<std::uint32_t> pixels; // premultiplied RGBA, R in the low byte
    [[nodiscard]] bool valid() const noexcept { return size > 0 && pixels.size() == static_cast<std::size_t>(size) * size; }
};

struct RadialWheelArt {
    float scale = 0.0f; // pixels per logical unit
    WheelSprite slot_empty, slot_filled, slot_chosen, links, cross, gesture;
    std::array<WheelSprite, kRadialSlots + 1> hub; // [0] no slot chosen, [1 + i] slot i chosen
};

// Made on the first use at a scale and kept (one scale at a time; a window resize makes it again).
[[nodiscard]] const RadialWheelArt &radial_wheel_art(float scale);

} // namespace mhf::mhfu
