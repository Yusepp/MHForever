#pragma once

// CPU drawing for the overlays shown over a game (system dialogs, the in-game menu): rounded rectangles, anti-aliased
// text with a free font, in the launcher's style (dark surfaces, amber accent). Console-independent: coordinates are
// "logical" units of a canvas (480x272 for the PSP) scaled to the image size.

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct stbtt_fontinfo;

namespace mhf::overlay {

// Palette (the launcher's: launcher/native/ui/theme.hpp).
struct Color {
    float r, g, b;
};
inline constexpr Color kText{0.949f, 0.957f, 0.973f};
inline constexpr Color kDim{0.604f, 0.639f, 0.698f};
inline constexpr Color kAccent{0.961f, 0.651f, 0.141f}; // amber
inline constexpr Color kDanger{1.0f, 0.353f, 0.373f};
inline constexpr Color kInk{0.067f, 0.059f, 0.051f};    // text on amber
inline constexpr Color kPanelTop{0.090f, 0.102f, 0.129f};
inline constexpr Color kPanelBottom{0.055f, 0.063f, 0.082f};
inline constexpr Color kWhite{1.0f, 1.0f, 1.0f};
inline constexpr Color kBlack{0.0f, 0.0f, 0.0f};

// The font files a Painter draws with: regular text, and bold text (none: the regular font drawn twice).
struct FontFaces {
    std::string regular = "LiberationSans-Regular.ttf";
    std::string bold;
};

class Painter {
public:
    // `font_directory` holds the faces' files and LiberationSans-Regular.ttf and NotoSansJP-Regular.otf, for the
    // characters the faces lack (arrows, Japanese save titles).
    explicit Painter(const std::filesystem::path &font_directory, const FontFaces &faces = {});
    ~Painter();
    Painter(const Painter &) = delete;
    Painter &operator=(const Painter &) = delete;

    [[nodiscard]] bool font_ok() const { return font_ok_; }
    // Pixels per logical unit since the last begin().
    [[nodiscard]] float scale() const { return scale_; }

    // Starts drawing into `pixels` (cleared): premultiplied RGBA, R in the low byte, `width` x `height` pixels, where
    // one logical unit is `scale` pixels.
    void begin(std::vector<std::uint32_t> &pixels, int width, int height, float scale);
    void end() { px_ = nullptr; }
    // Draws only between logical y0 and y1 until unclip() (a list scrolled under a header).
    void clip(float y0, float y1);
    void unclip();

    // Rounded rectangle in logical units. `border` > 0 strokes instead of filling. `bottom` blends a vertical gradient.
    void rrect(float x, float y, float w, float h, float radius, Color top, float alpha, float border = 0.0f,
               const Color *bottom = nullptr);
    void fill_all(Color c, float alpha);

    // Width in logical units of `text` at `size` logical pixels; `tracking` is extra space after every glyph.
    [[nodiscard]] float measure(const std::string &text, float size, bool bold = false, float tracking = 0.0f) const;
    // Draws `text` with its baseline at logical (x, baseline); returns the logical width.
    float text(float x, float baseline, const std::string &str, float size, Color c, float alpha = 1.0f, bool bold = false,
               float tracking = 0.0f);
    // A square image (premultiplied RGBA, `source_size` pixels a side) drawn `size` logical units wide at (x, y). Shrinking
    // averages the source pixels each destination pixel covers, so it stays smooth at any scale.
    void image(float x, float y, float size, const std::uint32_t *source, int source_size, float opacity = 1.0f);
    // A line of `thickness` logical units: an axis-aligned filled rectangle without rounding.
    void rect(float x, float y, float w, float h, Color c, float alpha);
    // Shortens `str` with an ellipsis to fit `max_width`.
    [[nodiscard]] std::string fit(const std::string &str, float size, float max_width) const;
    // Greedy word wrap.
    [[nodiscard]] std::vector<std::string> wrap(const std::string &str, float size, float max_width) const;

private:
    struct Glyph {
        int x0, y0, w, h;
        float advance;
        std::vector<unsigned char> bitmap;
    };
    struct Face {
        std::vector<unsigned char> data;
        std::unique_ptr<stbtt_fontinfo> info; // null when the file is missing or unreadable
        static Face load(const std::filesystem::path &file);
    };
    // The font, glyph and scale that draw `cp` at `pixel_size`: the face, else Liberation Sans, else the Japanese
    // font, else '?'.
    struct Source {
        const stbtt_fontinfo *font;
        int index;
        float scale;
    };
    [[nodiscard]] Source source(std::uint32_t cp, float pixel_size, bool bold) const;
    const Glyph &glyph(std::uint32_t cp, float pixel_size, float subx, bool bold);
    [[nodiscard]] float advance(std::uint32_t cp, float pixel_size, bool bold) const;
    [[nodiscard]] bool faux_bold(bool bold) const { return bold && !bold_.info; }
    void blend(int x, int y, Color c, float a);

    Face regular_, bold_, fallback_, japanese_;
    bool font_ok_ = false;
    std::unordered_map<std::uint64_t, Glyph> glyphs_; // packed (codepoint, bold, pixel size * 4, subpixel quarter)

    std::vector<std::uint32_t> *px_ = nullptr;
    int width_ = 0, height_ = 0;
    int clip_y0_ = 0, clip_y1_ = 0; // pixel rows drawn: [clip_y0_, clip_y1_)
    float scale_ = 1.0f;
};

} // namespace mhf::overlay
