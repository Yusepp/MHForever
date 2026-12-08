#pragma once

// The launcher's stroke icons (launcher/ui/src/icons.tsx): 24-unit SVGs drawn `size` px wide, stroked `width` units
// with round caps and joins, or filled (play).

#include "canvas.hpp"
#include "path.hpp"

namespace mhf::launcher::ui {

enum class Icon : std::uint8_t { Home, Library, Friends, Sliders, Play, Check, Copy, Chevron, Plus, Close, Alert, Folder };

// icons.tsx's defaults for each icon.
struct IconStyle {
    float size;
    float width; // stroke width in the 24-unit box (unused for filled icons)
};
[[nodiscard]] IconStyle icon_default(Icon icon);

// Draws `icon` with its top left at (x, y).
void draw_icon(Canvas &canvas, Icon icon, float x, float y, float size, Rgba color, float width = -1, float opacity = 1.0f,
               float rotate_deg = 0.0f);

} // namespace mhf::launcher::ui
