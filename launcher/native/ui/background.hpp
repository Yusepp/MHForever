#pragma once

// The launcher's backdrop (styles.css `.app`, `.aurora`, `.grain`): the dark ground, three soft coloured glows that
// drift over 22 seconds, and a fine grain of dots. The glows are drawn once, small, and the GPU scales, moves and
// filters them every frame (the scaling is the blur the CSS asks for), so the drift costs no drawing.

#include "sdl.hpp"

#include <cstdint>
#include <vector>

namespace mhf::launcher::ui {

class Background {
public:
    // The glows' image at `width` x `height` (premultiplied RGBA, 0xAABBGGRR), the size of the aurora's box (the window
    // and 20 % more on each side) divided by kDownscale. Exposed for tests.
    static std::vector<std::uint32_t> aurora_pixels(int width, int height);
    static constexpr int kDownscale = 4;

    // Draws the ground, the glows `seconds` into their drift and the grain over the whole `renderer` target
    // (`density`: pixels per logical pixel). Textures are made on first use and when the size changes.
    void draw(SDL_Renderer *renderer, float density, double seconds);

private:
    TexturePtr aurora_, grain_;
    int aurora_w_ = 0, aurora_h_ = 0;
    float grain_density_ = 0.0f;
};

// The drift (@keyframes drift, ease-in-out, alternate): where the aurora's box is moved and how much it is scaled at
// `seconds`, as fractions of its size.
struct Drift {
    float dx, dy, scale;
};
Drift drift_at(double seconds) noexcept;

} // namespace mhf::launcher::ui
