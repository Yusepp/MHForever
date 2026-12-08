#pragma once

// Layout and small drawing pieces the weapon tree and the armor screen share (smithy_tree.cpp, smithy_armor.cpp).

#include "mh_ui_style.hpp"
#include "overlay/painter.hpp"

#include <algorithm>
#include <string>

namespace mhf::mhfu::smithy_draw {

// The 480 x 272 screen. Left: the weapon's name and stats over the game's model box, which stays uncovered; right:
// the class tree (or the armor sets) and the materials.
inline constexpr float kHoleX = 10.0f, kHoleY = 105.0f, kHoleW = 220.0f, kHoleH = 149.0f;
inline constexpr float kInfoX = 4.0f, kInfoY = 4.0f, kInfoW = 228.0f, kInfoH = 99.0f;
inline constexpr float kRightX = 234.0f, kRightY = 4.0f, kRightW = 242.0f, kRightH = 250.0f;
inline constexpr float kTreeX = 242.0f, kTreeY = 32.0f, kTreeW = 224.0f, kTreeH = 136.0f;
inline constexpr float kMatY = 170.0f;
inline constexpr float kHelpY = 258.0f;

// By element id: 1 fire, 2 water, 3 thunder, 4 dragon, 5 ice.
inline constexpr mhf::overlay::Color kElementColors[] = {{}, {1.0f, 0.47f, 0.32f}, {0.42f, 0.66f, 1.0f},
                                                         {1.0f, 0.9f, 0.35f}, {0.78f, 0.48f, 0.92f},
                                                         {0.7f, 0.92f, 1.0f}};

// Owned: a round brass badge with a dark check mark, `d` across, its top left at (x, y).
inline void draw_owned_badge(mhf::overlay::Painter &painter, float x, float y, float d) {
    painter.rrect(x, y, d, d, d * 0.5f, kMhBrassLight, 1.0f);
    const float dot = std::max(0.8f, d * 0.16f);
    const auto stroke = [&](float x0, float y0, float x1, float y1) {
        constexpr int kSteps = 6;
        for (int i = 0; i <= kSteps; ++i) {
            const float t = static_cast<float>(i) / kSteps;
            painter.rect(x + d * (x0 + (x1 - x0) * t) - dot * 0.5f, y + d * (y0 + (y1 - y0) * t) - dot * 0.5f, dot, dot,
                         kMhCellBg, 1.0f);
        }
    };
    stroke(0.24f, 0.52f, 0.43f, 0.72f);
    stroke(0.43f, 0.72f, 0.77f, 0.30f);
}

inline std::string signed_text(int value) { return (value > 0 ? "+" : "") + std::to_string(value); }

} // namespace mhf::mhfu::smithy_draw
