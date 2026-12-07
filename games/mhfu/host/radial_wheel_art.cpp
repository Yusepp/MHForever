#include "radial_wheel_art.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <memory>
#include <numbers>

namespace mhf::mhfu {

namespace {

struct Rgba {
    float r = 0, g = 0, b = 0, a = 0; // straight alpha
};

Rgba mix(Rgba x, Rgba y, float t) noexcept {
    return {x.r + (y.r - x.r) * t, x.g + (y.g - x.g) * t, x.b + (y.b - x.b) * t, x.a + (y.a - x.a) * t};
}

// Paints a square sprite `side` logical units wide: `shade` gives the colour at a point (logical units from the
// middle, y down), sampled 2 x 2 times per pixel so edges come out smooth.
template <typename Shade> WheelSprite paint(float side, float scale, Shade shade) {
    WheelSprite s;
    s.size = std::max(1, static_cast<int>(std::lround(side * scale)));
    s.pixels.assign(static_cast<std::size_t>(s.size) * s.size, 0u);
    const float unit = side / static_cast<float>(s.size);
    constexpr int kSub = 2;
    for (int py = 0; py < s.size; ++py) {
        for (int px = 0; px < s.size; ++px) {
            float r = 0, g = 0, b = 0, a = 0;
            for (int sy = 0; sy < kSub; ++sy) {
                for (int sx = 0; sx < kSub; ++sx) {
                    const float x = (static_cast<float>(px) + (static_cast<float>(sx) + 0.5f) / kSub) * unit - side * 0.5f;
                    const float y = (static_cast<float>(py) + (static_cast<float>(sy) + 0.5f) / kSub) * unit - side * 0.5f;
                    const Rgba c = shade(x, y);
                    r += c.r * c.a;
                    g += c.g * c.a;
                    b += c.b * c.a;
                    a += c.a;
                }
            }
            constexpr float kN = kSub * kSub;
            const auto byte = [](float v) { return static_cast<std::uint32_t>(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
            s.pixels[static_cast<std::size_t>(py) * s.size + px] =
                byte(r / kN) | (byte(g / kN) << 8u) | (byte(b / kN) << 16u) | (byte(a / kN) << 24u);
        }
    }
    return s;
}

// Distance outside (positive) or inside (negative) a regular octagon with flat top, bottom and sides.
float octagon(float x, float y, float apothem) noexcept {
    const float k = std::numbers::sqrt2_v<float> * 0.5f;
    return std::max({std::abs(x), std::abs(y), (std::abs(x) + std::abs(y)) * k}) - apothem;
}

enum class SlotLook { empty, filled, chosen };

Rgba slot_shade(float x, float y, SlotLook look) noexcept {
    constexpr float kApothem = kWheelSlot * 0.46f;
    const float d = octagon(x, y, kApothem);
    if (d > 0.0f) return {};
    if (d > -0.9f) return {0.03f, 0.03f, 0.04f, 0.95f}; // dark outline
    const float t = std::clamp((y + kApothem) / (2.0f * kApothem), 0.0f, 1.0f);
    if (d > -3.0f) { // the rim, lit from above
        const bool gold = look == SlotLook::chosen;
        const Rgba top = gold ? Rgba{1.00f, 0.91f, 0.58f, 1} : Rgba{0.86f, 0.87f, 0.89f, 1};
        const Rgba bottom = gold ? Rgba{0.76f, 0.52f, 0.16f, 1} : Rgba{0.42f, 0.44f, 0.48f, 1};
        Rgba c = mix(top, bottom, t);
        if (d > -1.5f) c = mix(c, Rgba{1, 1, 1, 1}, 0.18f);
        return c;
    }
    if (d > -3.6f) return {0.04f, 0.05f, 0.08f, 1}; // the rim's inner edge
    Rgba face = mix(Rgba{0.15f, 0.20f, 0.31f, 1}, Rgba{0.08f, 0.11f, 0.19f, 1}, t);
    if (look == SlotLook::chosen) face = mix(face, Rgba{0.32f, 0.35f, 0.42f, 1}, 0.4f);
    if (look == SlotLook::empty) { // concentric diamonds
        const float m = (std::abs(x) + std::abs(y)) / kApothem;
        const float band = m * 2.4f - std::floor(m * 2.4f);
        if (m < 1.05f && band > 0.62f) return {0.27f, 0.35f, 0.50f, 1};
    }
    return face;
}

float segment_distance(float px, float py, float ax, float ay, float bx, float by) noexcept {
    const float dx = bx - ax, dy = by - ay;
    const float t = std::clamp(((px - ax) * dx + (py - ay) * dy) / (dx * dx + dy * dy), 0.0f, 1.0f);
    return std::hypot(px - ax - t * dx, py - ay - t * dy);
}

std::array<std::pair<float, float>, kRadialSlots> slot_centres() noexcept {
    std::array<std::pair<float, float>, kRadialSlots> c{};
    for (std::size_t i = 0; i < kRadialSlots; ++i) {
        const float a = static_cast<float>(i) * 2.0f * std::numbers::pi_v<float> / static_cast<float>(kRadialSlots);
        c[i] = {std::sin(a) * kWheelRing, -std::cos(a) * kWheelRing};
    }
    return c;
}

Rgba links_shade(float x, float y) noexcept {
    static const auto centres = slot_centres();
    float d = 1e9f;
    // Top to right to bottom to left: the diagonal slots sit on the lines.
    for (std::size_t i = 0; i < kRadialSlots; i += 2) {
        const auto [ax, ay] = centres[i];
        const auto [bx, by] = centres[(i + 2) % kRadialSlots];
        d = std::min(d, segment_distance(x, y, ax, ay, bx, by));
    }
    if (d < 0.7f) return {0.05f, 0.05f, 0.07f, 0.92f};
    if (d < 1.3f) return {0.62f, 0.64f, 0.68f, 0.55f};
    return {};
}

// `chosen`: the slot whose kite is lit, or kRadialSlots for none.
Rgba hub_shade(float x, float y, std::size_t chosen) noexcept {
    const float r = std::hypot(x, y);
    if (r <= 9.4f) { // the R stick: white ring on dark grey
        if (r > 8.6f) return {0.03f, 0.03f, 0.04f, 0.95f};
        if (r > 7.0f) return {0.93f, 0.93f, 0.95f, 1};
        return mix(Rgba{0.36f, 0.37f, 0.40f, 0.95f}, Rgba{0.16f, 0.17f, 0.20f, 0.95f}, std::clamp((y + 7.0f) / 14.0f, 0.0f, 1.0f));
    }
    if (r > 21.0f) return {}; // past the longest kite's tip
    // Only the kite of the slot in this direction can hold the point: the kites sit apart, one per sector.
    static const auto units = [] {
        std::array<std::pair<float, float>, kRadialSlots> u{};
        for (std::size_t k = 0; k < kRadialSlots; ++k) {
            const float a = static_cast<float>(k) * 2.0f * std::numbers::pi_v<float> / static_cast<float>(kRadialSlots);
            u[k] = {std::sin(a), -std::cos(a)};
        }
        return u;
    }();
    float angle = std::atan2(x, -y);
    if (angle < 0.0f) angle += 2.0f * std::numbers::pi_v<float>;
    const auto k = static_cast<std::size_t>(std::lround(angle * static_cast<float>(kRadialSlots) /
                                                        (2.0f * std::numbers::pi_v<float>))) % kRadialSlots;
    const auto [ux, uy] = units[k];
    const float u = x * ux + y * uy, v = -x * uy + y * ux;
    const bool lit = k == chosen;
    const float centre = lit ? 16.0f : 15.0f, half_len = lit ? 4.6f : 3.8f, half_wide = lit ? 2.3f : 1.7f;
    const float q = std::abs(u - centre) / half_len + std::abs(v) / half_wide;
    if (q > 1.0f) return {};
    if (q > 0.66f) return lit ? Rgba{1.0f, 0.95f, 0.75f, 1} : Rgba{0.80f, 0.82f, 0.85f, 0.92f};
    return lit ? Rgba{1.0f, 0.78f, 0.28f, 1} : Rgba{0.10f, 0.11f, 0.13f, 0.88f};
}

float capsule(float px, float py, float ax, float ay, float bx, float by, float radius) noexcept {
    return segment_distance(px, py, ax, ay, bx, by) - radius;
}

// An open hand raised palm out: ivory with a dark edge, like the gathering prompts' icons.
Rgba gesture_shade(float x, float y) noexcept {
    // Drawn on a 16-unit grid, fitted into the sprite with a margin and centred.
    constexpr float kFit = 0.82f;
    x /= kFit;
    y = y / kFit - 0.5f;
    float d = capsule(x, y, -0.6f, 2.4f, 0.6f, 2.4f, 3.6f); // the palm
    constexpr float kFingers[4][3] = {{-3.0f, -1.0f, -4.2f}, {-1.0f, -1.4f, -6.0f}, {1.0f, -1.4f, -6.2f}, {3.0f, -1.0f, -4.8f}};
    for (const auto &f : kFingers) d = std::min(d, capsule(x, y, f[0], f[1], f[0] * 1.08f, f[2], 0.85f));
    d = std::min(d, capsule(x, y, -3.4f, 3.0f, -6.0f, 0.2f, 0.95f)); // the thumb
    if (d < 0.0f) return {0.97f, 0.93f, 0.82f, 1};
    if (d < 0.9f) return {0.05f, 0.05f, 0.07f, 0.95f};
    return {};
}

Rgba cross_shade(float x, float y) noexcept {
    float d = 1e9f;
    for (const float s : {1.0f, -1.0f}) {
        const float across = std::abs(x - s * y) * std::numbers::sqrt2_v<float> * 0.5f;
        const float along = std::abs(x + s * y) * std::numbers::sqrt2_v<float> * 0.5f;
        if (along <= kWheelSlot * 0.33f) d = std::min(d, across);
    }
    if (d < 1.4f) return {0.93f, 0.17f, 0.13f, 1};
    if (d < 2.2f) return {0.10f, 0.02f, 0.02f, 0.85f};
    return {};
}

RadialWheelArt make_art(float scale) {
    RadialWheelArt art;
    art.scale = scale;
    art.slot_empty = paint(kWheelSlot, scale, [](float x, float y) { return slot_shade(x, y, SlotLook::empty); });
    art.slot_filled = paint(kWheelSlot, scale, [](float x, float y) { return slot_shade(x, y, SlotLook::filled); });
    art.slot_chosen = paint(kWheelSlot, scale, [](float x, float y) { return slot_shade(x, y, SlotLook::chosen); });
    art.links = paint(kWheelLinks, scale, links_shade);
    art.cross = paint(kWheelSlot, scale, cross_shade);
    art.gesture = paint(kWheelGesture, scale, gesture_shade);
    for (std::size_t i = 0; i <= kRadialSlots; ++i) {
        const std::size_t chosen = i == 0 ? kRadialSlots : i - 1;
        art.hub[i] = paint(kWheelHub, scale, [chosen](float x, float y) { return hub_shade(x, y, chosen); });
    }
    return art;
}

} // namespace

const RadialWheelArt &radial_wheel_art(float scale) {
    static std::unique_ptr<RadialWheelArt> art;
    if (!art || std::abs(art->scale - scale) > 1e-3f) art = std::make_unique<RadialWheelArt>(make_art(scale));
    return *art;
}

} // namespace mhf::mhfu
