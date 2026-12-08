#pragma once

#include "gathering_game_art.hpp"
#include "overlay/painter.hpp"

#include <cstdint>
#include <string>

namespace mhf::mhfu {

// Shared native MHFU HUD/menu palette (matching Pokke House / Smithy green ribbons & antique-brass frames).
inline constexpr mhf::overlay::Color kMhRibbonBg{0.114f, 0.251f, 0.078f};
inline constexpr mhf::overlay::Color kMhBrassLight{0.804f, 0.651f, 0.373f};
inline constexpr mhf::overlay::Color kMhBrassDark{0.463f, 0.349f, 0.188f};
inline constexpr mhf::overlay::Color kMhFrameInk{0.055f, 0.047f, 0.039f};
inline constexpr mhf::overlay::Color kMhHeaderYellow{0.925f, 0.871f, 0.341f};
inline constexpr mhf::overlay::Color kMhWhite{0.960f, 0.955f, 0.935f};

inline constexpr mhf::overlay::Color kMhPanelBg{0.075f, 0.070f, 0.062f};
inline constexpr mhf::overlay::Color kMhCellBg{0.032f, 0.032f, 0.032f};
inline constexpr mhf::overlay::Color kMhSelectGreen{0.110f, 0.635f, 0.220f};
inline constexpr mhf::overlay::Color kMhArrowGreen{0.180f, 0.880f, 0.240f};
inline constexpr mhf::overlay::Color kMhRuleGreen{0.455f, 0.678f, 0.420f};
inline constexpr mhf::overlay::Color kMhRibbonEdge{0.278f, 0.420f, 0.180f};
inline constexpr mhf::overlay::Color kMhRibbonTribal{0.235f, 0.392f, 0.145f};
inline constexpr mhf::overlay::Color kMhDimText{0.620f, 0.612f, 0.576f};
inline constexpr mhf::overlay::Color kMhEquippedBlue{0.118f, 0.361f, 0.620f};
inline constexpr mhf::overlay::Color kMhOkText{0.640f, 0.940f, 0.580f};
inline constexpr mhf::overlay::Color kMhErrBg{0.340f, 0.110f, 0.100f};
inline constexpr mhf::overlay::Color kMhErrText{1.0f, 0.680f, 0.640f};
inline constexpr mhf::overlay::Color kBtnCapBg{0.130f, 0.130f, 0.130f};
inline constexpr mhf::overlay::Color kBtnCapBorder{0.580f, 0.575f, 0.545f};
inline constexpr mhf::overlay::Color kBtnCircle{0.930f, 0.350f, 0.350f};
inline constexpr mhf::overlay::Color kBtnTriangle{0.280f, 0.860f, 0.480f};
inline constexpr mhf::overlay::Color kBtnSquare{0.930f, 0.480f, 0.760f};
inline constexpr mhf::overlay::Color kBtnCross{0.430f, 0.670f, 0.960f};

// The menu pieces the loadout panel and the smithy tree draw with.
void draw_rect_border(mhf::overlay::Painter &painter, float x, float y, float w, float h, float thickness,
                      mhf::overlay::Color color, float alpha);
// The translucent charcoal window with notched brass rails and corner clasps.
void draw_mh_window(mhf::overlay::Painter &painter, float x, float y, float w, float h, float bg_alpha = 0.80f);
// The green ribbon header with the tribal end cap, filled to `progress` for a held button.
void draw_mh_ribbon(mhf::overlay::Painter &painter, float x, float y, float w, float h, float progress = 0.0f);
// The green selection glow, strong on the left and fading right.
void draw_mh_select_bar(mhf::overlay::Painter &painter, float x, float y, float w, float h);
// A dark keycap ("SELECT", "L1") or a round face-button badge.
void draw_ps_button(mhf::overlay::Painter &painter, float x, float y, float w, float h, const std::string &label,
                    mhf::overlay::Color fg, bool round_badge);
// The menus' colour for a 0-based rarity.
[[nodiscard]] mhf::overlay::Color rarity_color(std::uint8_t rarity) noexcept;
void draw_tinted_icon(mhf::overlay::Painter &painter, float x, float y, float draw_size, const LoadoutSprite &sprite,
                      mhf::overlay::Color tint, float opacity = 1.0f);
// `text` cut to fit `max_w`, ending in "..".
[[nodiscard]] std::string fit_text(mhf::overlay::Painter &painter, std::string text, float fsize, float max_w);

} // namespace mhf::mhfu
