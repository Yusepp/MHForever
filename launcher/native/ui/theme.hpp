#pragma once

// The web launcher's design tokens (launcher/ui/src/styles.css, :root), for the native one.

#include "anim.hpp"
#include "canvas.hpp"

namespace mhf::launcher::ui::theme {

inline constexpr Rgba kAccent = hex(0xf2a541);
inline constexpr Rgba kAccent2 = hex(0xe07b4c);
inline constexpr Rgba kInk = hex(0xf4efe6);
inline constexpr Rgba kInk2 = hex(0xd9cfc2);
inline constexpr Rgba kMute = hex(0xa59d90);
inline constexpr Rgba kGround = hex(0x0b0c10);
inline constexpr Rgba kLine = hex(0xffecd2, 0.09f);
inline constexpr Rgba kLine2 = hex(0xffecd2, 0.2f);
inline constexpr Rgba kGlass = hex(0x181614, 0.62f);
inline constexpr Rgba kOk = hex(0x6fd18b);
inline constexpr Rgba kWarn = hex(0xf2c14e);
inline constexpr Rgba kOnAccent = hex(0x1a1208);
inline constexpr Rgba kDanger = hex(0xe0684b); // .ghost.danger's border and wash
// rgba(255, 236, 210, a): the warm white every wash and line is made of.
constexpr Rgba warm(float alpha) { return hex(0xffecd2, alpha); }
constexpr Rgba black(float alpha) { return hex(0x000000, alpha); }

inline constexpr CubicBezier kEase = ui::kEase;     // --ease
inline constexpr CubicBezier kSpring = kSpringCurve; // --spring

// Fonts by role.
constexpr Font display(int weight, float size, float tracking_em = 0) { return {Family::Display, weight, size, tracking_em * size}; }
constexpr Font body(int weight, float size, float tracking_em = 0) { return {Family::Body, weight, size, tracking_em * size}; }

} // namespace mhf::launcher::ui::theme
