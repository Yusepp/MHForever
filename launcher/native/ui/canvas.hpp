#pragma once

// CPU drawing for the native launcher, with the CSS model the web launcher was drawn with (launcher/ui/src/styles.css):
// rounded boxes with a radius per corner, borders inside the box, linear and radial gradients, blurred box shadows,
// images, rounded clips, and text in Sora and Manrope by weight with kerning and letter spacing.
//
// Coordinates are CSS pixels (floats); `scale` device pixels per CSS pixel. Output is premultiplied RGBA, R in the low
// byte, the layout SDL_PIXELFORMAT_ABGR8888 uploads.
//
// ponytail: separate from core/overlay's Painter, which keeps the game overlays' simpler model (one regular and one
// bold face, vertical clips); the two share stb_truetype and nothing else.

#include "path.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

struct stbtt_fontinfo;

namespace mhf::launcher::ui {

// Straight (not premultiplied) colour, each channel 0..1.
struct Rgba {
    float r = 0, g = 0, b = 0, a = 0;
};
// #rrggbb with an alpha.
constexpr Rgba hex(std::uint32_t rgb, float alpha = 1.0f) {
    return {static_cast<float>((rgb >> 16) & 0xFF) / 255.0f, static_cast<float>((rgb >> 8) & 0xFF) / 255.0f,
            static_cast<float>(rgb & 0xFF) / 255.0f, alpha};
}
constexpr Rgba with_alpha(Rgba c, float alpha) { return {c.r, c.g, c.b, alpha}; }

struct Rect {
    float x = 0, y = 0, w = 0, h = 0;
    [[nodiscard]] constexpr float right() const { return x + w; }
    [[nodiscard]] constexpr float bottom() const { return y + h; }
    [[nodiscard]] constexpr bool contains(float px, float py) const { return px >= x && py >= y && px < x + w && py < y + h; }
    [[nodiscard]] constexpr Rect inset(float d) const { return {x + d, y + d, w - 2 * d, h - 2 * d}; }
    [[nodiscard]] constexpr Rect moved(float dx, float dy) const { return {x + dx, y + dy, w, h}; }
    bool operator==(const Rect &) const = default;
};

// border-radius: top left, top right, bottom right, bottom left.
struct Radii {
    float tl = 0, tr = 0, br = 0, bl = 0;
    constexpr Radii() = default;
    constexpr Radii(float all) : tl(all), tr(all), br(all), bl(all) {} // NOLINT: a plain number is all four
    constexpr Radii(float tl_, float tr_, float br_, float bl_) : tl(tl_), tr(tr_), br(br_), bl(bl_) {}
    // Each radius that is not 0 grown by `d` (shrunk when negative), never below 0: a shadow's spread, a border's inside.
    [[nodiscard]] constexpr Radii grown(float d) const;
};

// A background: a colour, or a CSS linear-gradient / radial-gradient over the box drawn.
struct Paint {
    enum class Kind : std::uint8_t { Solid, Linear, Radial };
    struct Stop {
        Rgba color;
        float at; // 0..1 along the gradient
    };
    Kind kind = Kind::Solid;
    Rgba color;                // Solid
    float angle_deg = 180.0f;  // Linear: CSS angle, 180 = to bottom
    float cx = 0.5f, cy = 0.5f; // Radial: centre, fractions of the box
    float rx = 0.5f, ry = 0.5f; // Radial: radii, fractions of the box's width and height
    std::array<Stop, 4> stops{};
    int stop_count = 0;

    constexpr Paint() = default;
    constexpr Paint(Rgba c) : color(c) {} // NOLINT: a colour is a paint
    static Paint linear(float angle_deg, std::initializer_list<Stop> stops);
    static Paint radial(float cx, float cy, float rx, float ry, std::initializer_list<Stop> stops);
};

// Where CSS pixels land: device = css * k + (tx, ty), and how opaque drawing is (the group opacities multiplied).
struct Transform {
    float k = 1, tx = 0, ty = 0, alpha = 1;
    [[nodiscard]] constexpr Rect map(Rect r) const { return {r.x * k + tx, r.y * k + ty, r.w * k, r.h * k}; }
};

// box-shadow: offset, blur radius, spread, colour.
struct Shadow {
    float dx = 0, dy = 0, blur = 0, spread = 0;
    Rgba color;
};

enum class Family : std::uint8_t { Display, Body }; // Sora, Manrope

struct Font {
    Family family = Family::Body;
    int weight = 400;
    float size = 16;         // CSS px (the em)
    float tracking = 0;      // letter-spacing in CSS px, after every character
};

// CSS line metrics of a font, in CSS px: the content area is ascent + descent.
struct LineMetrics {
    float ascent = 0, descent = 0, line_gap = 0;
    [[nodiscard]] float normal_line_height() const { return ascent + descent + line_gap; }
    // The baseline of a line box of `line_height` whose top is `top` (half-leading above and below).
    [[nodiscard]] float baseline(float top, float line_height) const { return top + (line_height - ascent - descent) * 0.5f + ascent; }
};

class Canvas {
public:
    // `font_dirs` are searched in order for Sora-<weight>.ttf, Manrope-<weight>.ttf, and the fallbacks for characters
    // they lack (LiberationSans-Regular.ttf, NotoSansJP-Regular.otf).
    explicit Canvas(std::vector<std::filesystem::path> font_dirs);
    ~Canvas();
    Canvas(const Canvas &) = delete;
    Canvas &operator=(const Canvas &) = delete;

    // Sora and Manrope were found.
    [[nodiscard]] bool fonts_ok() const { return fonts_ok_; }

    // Starts drawing into `pixels`, cleared to transparent: `width` x `height` device pixels, `scale` per CSS pixel.
    void begin(std::vector<std::uint32_t> &pixels, int width, int height, float scale);
    void end() { px_ = nullptr; }
    [[nodiscard]] float scale() const { return scale_; }
    [[nodiscard]] int width() const { return width_; }
    [[nodiscard]] int height() const { return height_; }

    // CSS transform: translate(dx, dy) scale(scale) about (pivot_x, pivot_y), and opacity, until pop_transform().
    // Opacity multiplies each thing drawn (not the group as one layer: overlaps inside show through).
    void push_transform(float dx, float dy, float scale = 1.0f, float pivot_x = 0.0f, float pivot_y = 0.0f, float opacity = 1.0f);
    void pop_transform();
    [[nodiscard]] const Transform &transform() const { return xf_; }

    // Draws only inside `area` (rounded by `radii`), within the clips already pushed, until pop_clip(). A square clip
    // takes whole device pixels (overflow: hidden on boxes laid out on whole CSS pixels).
    void push_clip(Rect area, Radii radii = {});
    void pop_clip();

    void fill(Rect box, Radii radii, const Paint &paint, float opacity = 1.0f);
    // A border of `width` inside the box (CSS borders).
    void stroke(Rect box, Radii radii, float width, const Paint &paint, float opacity = 1.0f);
    // An outer box-shadow of `box`, not drawn under the box itself.
    void shadow(Rect box, Radii radii, const Shadow &s, float opacity = 1.0f);
    // An inset box-shadow without blur (a highlight along an edge).
    void inset_shadow(Rect box, Radii radii, const Shadow &s, float opacity = 1.0f);
    // A premultiplied RGBA image of `source_w` x `source_h` pixels, scaled into `dest`.
    void image(Rect dest, const std::uint32_t *source, int source_w, int source_h, float opacity = 1.0f);

    // An SVG path in its own units placed at (x, y) CSS px, `scale` CSS px per unit: filled (nonzero), or stroked
    // `width` units wide with round caps and joins (the icons' stroke-linecap and stroke-linejoin).
    void fill_path(const Path &path, float x, float y, float scale, Rgba color, float opacity = 1.0f);
    void stroke_path(const Path &path, float x, float y, float scale, float width, Rgba color, float opacity = 1.0f);

    [[nodiscard]] LineMetrics metrics(const Font &font) const;
    // Width in CSS px, letter spacing and kerning included.
    [[nodiscard]] float measure(std::string_view text, const Font &font) const;
    // Draws `text` from x with its baseline at `baseline`; returns the width.
    float text(float x, float baseline, std::string_view text, const Font &font, Rgba color, float opacity = 1.0f);
    // Shortens `text` with an ellipsis to fit `max_width` (text-overflow: ellipsis).
    [[nodiscard]] std::string fit(std::string_view text, const Font &font, float max_width) const;
    // Breaks `text` into lines no wider than `max_width` at spaces (and anywhere in a word too long for a line).
    [[nodiscard]] std::vector<std::string> wrap(std::string_view text, const Font &font, float max_width) const;

private:
    struct Face {
        std::vector<unsigned char> data;
        std::unique_ptr<stbtt_fontinfo> info; // null when missing
        float units_per_em = 1000.0f;
        int ascent = 0, descent = 0, line_gap = 0; // hhea, font units
    };
    struct Glyph {
        int x0 = 0, y0 = 0, w = 0, h = 0;
        std::vector<unsigned char> bitmap;
    };
    struct Source {
        const Face *face;
        int index; // glyph index
    };
    struct ClipShape {
        float cx, cy, hw, hh; // device pixels
        Radii radii;          // device pixels
    };

    [[nodiscard]] std::filesystem::path find_font(const std::string &name) const;
    [[nodiscard]] Face load(const std::string &name) const;
    [[nodiscard]] const Face &face(const Font &font) const;
    [[nodiscard]] Source source(std::uint32_t cp, const Face &main) const;
    const Glyph &glyph(const Source &src, float pixel_size, int subpixel);
    // Coverage of the rounded clips at a device pixel centre.
    [[nodiscard]] float clip_coverage(float fx, float fy) const;
    struct Bounds {
        int x0, y0, x1, y1;
        [[nodiscard]] bool empty() const { return x0 >= x1 || y0 >= y1; }
    };
    [[nodiscard]] Bounds bounds_of(Rect device) const;

    std::vector<std::filesystem::path> font_dirs_;
    std::array<Face, 9> faces_;       // Sora 400 600 700 800, Manrope 400 500 600 700 800
    mutable Face liberation_, japanese_; // loaded on first use
    mutable bool liberation_tried_ = false, japanese_tried_ = false;
    bool fonts_ok_ = false;
    std::unordered_map<std::uint64_t, Glyph> glyphs_;

    std::vector<std::uint32_t> *px_ = nullptr;
    int width_ = 0, height_ = 0;
    float scale_ = 1.0f;
    Transform xf_;
    std::vector<Transform> transforms_;
    struct Clip {
        Bounds bounds;
        int rounded; // entries of rounded_ in force
    };
    std::vector<Clip> clips_;
    std::vector<ClipShape> rounded_;
    std::vector<float> cover_; // fill_path's accumulation buffer, kept between calls
};

constexpr Radii Radii::grown(float d) const {
    const auto g = [d](float r) { return r > 0 && r + d > 0 ? r + d : 0.0f; };
    return {g(tl), g(tr), g(br), g(bl)};
}

// ASCII upper case (text-transform: uppercase for the launcher's own labels).
std::string upper(std::string_view text);

} // namespace mhf::launcher::ui
