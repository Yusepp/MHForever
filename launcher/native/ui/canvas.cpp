#include "canvas.hpp"

#include "stb_truetype.h"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <iterator>

namespace mhf::launcher::ui {

namespace {

// Decodes one UTF-8 sequence; malformed bytes come out as U+FFFD.
std::uint32_t next_codepoint(std::string_view s, std::size_t &i) {
    const auto b = static_cast<unsigned char>(s[i++]);
    if (b < 0x80) return b;
    int extra = b >= 0xF0 ? 3 : b >= 0xE0 ? 2 : b >= 0xC0 ? 1 : -1;
    if (extra < 0) return 0xFFFD;
    std::uint32_t cp = b & (0x3F >> extra);
    for (; extra > 0; --extra) {
        if (i >= s.size() || (static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) return 0xFFFD;
        cp = (cp << 6) | (static_cast<unsigned char>(s[i++]) & 0x3F);
    }
    return cp;
}

// A premultiplied colour, channels 0..255.
struct Premul {
    float r = 0, g = 0, b = 0, a = 0;
};

Premul premul(Rgba c, float opacity = 1.0f) {
    const float a = std::clamp(c.a * opacity, 0.0f, 1.0f) * 255.0f;
    return {c.r * a, c.g * a, c.b * a, a};
}

// dst = src * k + dst * (1 - src.a * k), in 8-bit sRGB as browsers blend.
inline void blend(std::uint32_t &d, const Premul &s, float k) {
    const float a = s.a * k;
    if (a <= 0.0f) return;
    const float inv = 1.0f - a * (1.0f / 255.0f);
    const auto mix = [&](float src, unsigned shift) {
        const float v = src * k + static_cast<float>((d >> shift) & 0xFFu) * inv + 0.5f;
        return static_cast<std::uint32_t>(std::clamp(v, 0.0f, 255.0f)) << shift;
    };
    d = mix(s.r, 0) | mix(s.g, 8) | mix(s.b, 16) | mix(s.a, 24);
}

// Signed distance from a device pixel centre to a rounded box (negative inside).
inline float rrect_distance(float px, float py, float cx, float cy, float hw, float hh, const Radii &r) {
    const float dx = px - cx, dy = py - cy;
    const float rad = dx < 0 ? (dy < 0 ? r.tl : r.bl) : (dy < 0 ? r.tr : r.br);
    const float qx = std::fabs(dx) - hw + rad, qy = std::fabs(dy) - hh + rad;
    const float ox = std::max(qx, 0.0f), oy = std::max(qy, 0.0f);
    return std::sqrt(ox * ox + oy * oy) + std::min(std::max(qx, qy), 0.0f) - rad;
}

constexpr float kNoBound = 1e30f;

inline float coverage_of(float distance) { return std::clamp(0.5f - distance, 0.0f, 1.0f); }

// CSS scales every radius down by one factor when adjacent radii add up to more than a side.
Radii fitted(Radii r, float w, float h) {
    float f = 1.0f;
    const auto limit = [&f](float side, float a, float b) {
        if (a + b > side && a + b > 0) f = std::min(f, side / (a + b));
    };
    limit(w, r.tl, r.tr);
    limit(w, r.bl, r.br);
    limit(h, r.tl, r.bl);
    limit(h, r.tr, r.br);
    return {r.tl * f, r.tr * f, r.br * f, r.bl * f};
}

// A rounded box in device pixels, ready for coverage queries.
struct Shape {
    float cx, cy, hw, hh;
    Radii r;
    float corner; // the largest radius: outside the corner squares, coverage needs no distance

    // `box` in device pixels; `radii` in CSS px, times `scale`.
    Shape(Rect box, Radii radii, float scale) {
        const float x = box.x, y = box.y, w = std::max(0.0f, box.w), h = std::max(0.0f, box.h);
        r = fitted({radii.tl * scale, radii.tr * scale, radii.br * scale, radii.bl * scale}, w, h);
        cx = x + w * 0.5f;
        cy = y + h * 0.5f;
        hw = w * 0.5f;
        hh = h * 0.5f;
        corner = std::max({r.tl, r.tr, r.br, r.bl});
    }
    [[nodiscard]] float coverage(float px, float py) const {
        // Half a pixel inside the edges and clear of the corners: fully covered.
        const float ax = std::fabs(px - cx), ay = std::fabs(py - cy);
        if (ax <= hw - 0.5f && ay <= hh - 0.5f && (ax <= hw - corner || ay <= hh - corner)) return 1.0f;
        return coverage_of(rrect_distance(px, py, cx, cy, hw, hh, r));
    }
};

// The colour of a paint over a box, sampled at device pixel centres.
class Sampler {
public:
    // `box` in device pixels.
    Sampler(const Paint &paint, Rect box, float opacity) : kind_(paint.kind) {
        if (kind_ == Paint::Kind::Solid) {
            solid_ = premul(paint.color, opacity);
            return;
        }
        const float x = box.x, y = box.y, w = box.w, h = box.h;
        if (kind_ == Paint::Kind::Linear) {
            // CSS: the gradient line passes through the centre at the angle; its length makes the corners 0 and 1.
            const float a = paint.angle_deg * 3.14159265358979f / 180.0f;
            dx_ = std::sin(a);
            dy_ = -std::cos(a);
            const float length = std::fabs(w * dx_) + std::fabs(h * dy_);
            ox_ = x + w * 0.5f - dx_ * length * 0.5f;
            oy_ = y + h * 0.5f - dy_ * length * 0.5f;
            inv_length_ = length > 0 ? 1.0f / length : 0.0f;
        } else {
            ox_ = x + w * paint.cx;
            oy_ = y + h * paint.cy;
            dx_ = paint.rx * w > 0 ? 1.0f / (paint.rx * w) : 0.0f;
            dy_ = paint.ry * h > 0 ? 1.0f / (paint.ry * h) : 0.0f;
        }
        // Colours between stops mix premultiplied, as CSS gradients do.
        for (int i = 0; i < kLut; ++i) {
            const float t = static_cast<float>(i) / (kLut - 1);
            lut_[i] = at(paint, t, opacity);
        }
    }
    [[nodiscard]] bool solid() const { return kind_ == Paint::Kind::Solid; }
    [[nodiscard]] const Premul &color() const { return solid_; }
    [[nodiscard]] const Premul &operator()(float px, float py) const {
        float t;
        if (kind_ == Paint::Kind::Linear) {
            t = ((px - ox_) * dx_ + (py - oy_) * dy_) * inv_length_;
        } else {
            const float u = (px - ox_) * dx_, v = (py - oy_) * dy_;
            t = std::sqrt(u * u + v * v);
        }
        const int i = static_cast<int>(std::clamp(t, 0.0f, 1.0f) * (kLut - 1) + 0.5f);
        return lut_[i];
    }

private:
    static constexpr int kLut = 512;
    static Premul at(const Paint &p, float t, float opacity) {
        if (p.stop_count == 0) return {};
        const auto &s = p.stops;
        if (t <= s[0].at) return premul(s[0].color, opacity);
        for (int i = 1; i < p.stop_count; ++i) {
            if (t <= s[i].at) {
                const float span = s[i].at - s[i - 1].at;
                const float f = span > 0 ? (t - s[i - 1].at) / span : 1.0f;
                const Premul a = premul(s[i - 1].color, opacity), b = premul(s[i].color, opacity);
                return {a.r + (b.r - a.r) * f, a.g + (b.g - a.g) * f, a.b + (b.b - a.b) * f, a.a + (b.a - a.a) * f};
            }
        }
        return premul(s[p.stop_count - 1].color, opacity);
    }
    Paint::Kind kind_;
    Premul solid_;
    float ox_ = 0, oy_ = 0, dx_ = 0, dy_ = 0, inv_length_ = 0;
    std::array<Premul, kLut> lut_{};
};

// Three box blurs in a row approximate a Gaussian of `sigma` (W. Jarosz, "Fast image convolutions").
std::array<int, 3> box_sizes(float sigma) {
    const float ideal = std::sqrt(12.0f * sigma * sigma / 3.0f + 1.0f);
    int wl = static_cast<int>(std::floor(ideal));
    if (wl % 2 == 0) --wl;
    const int wu = wl + 2;
    const float mideal = (12.0f * sigma * sigma - 3.0f * wl * wl - 12.0f * wl - 9.0f) / (-4.0f * wl - 4.0f);
    const int m = static_cast<int>(std::lround(mideal));
    return {0 < m ? wl : wu, 1 < m ? wl : wu, 2 < m ? wl : wu};
}

// One box blur of radius `r` along rows (stride 1) or columns (stride w), from `in` to `out`.
void box_blur(const std::vector<float> &in, std::vector<float> &out, int w, int h, int r, bool rows) {
    const int n = rows ? w : h, lines = rows ? h : w;
    const std::size_t step = rows ? 1 : static_cast<std::size_t>(w);
    const float inv = 1.0f / static_cast<float>(2 * r + 1);
    for (int line = 0; line < lines; ++line) {
        const std::size_t base = rows ? static_cast<std::size_t>(line) * static_cast<std::size_t>(w) : static_cast<std::size_t>(line);
        const auto get = [&](int i) { return i < 0 || i >= n ? 0.0f : in[base + static_cast<std::size_t>(i) * step]; };
        float sum = 0.0f;
        for (int i = -r; i <= r; ++i) sum += get(i);
        for (int i = 0; i < n; ++i) {
            out[base + static_cast<std::size_t>(i) * step] = sum * inv;
            sum += get(i + r + 1) - get(i - r);
        }
    }
}

} // namespace

Paint Paint::linear(float angle_deg, std::initializer_list<Stop> stops) {
    Paint p;
    p.kind = Kind::Linear;
    p.angle_deg = angle_deg;
    for (const Stop &s : stops) {
        if (p.stop_count < static_cast<int>(p.stops.size())) p.stops[static_cast<std::size_t>(p.stop_count++)] = s;
    }
    return p;
}

Paint Paint::radial(float cx, float cy, float rx, float ry, std::initializer_list<Stop> stops) {
    Paint p = linear(0, stops);
    p.kind = Kind::Radial;
    p.cx = cx;
    p.cy = cy;
    p.rx = rx;
    p.ry = ry;
    return p;
}

std::string upper(std::string_view text) {
    std::string out(text);
    for (char &c : out) {
        if (c >= 'a' && c <= 'z') c = static_cast<char>(c - 'a' + 'A');
    }
    return out;
}

// ---------------------------------------------------------------------------------------------------------- fonts

namespace {
constexpr std::array<int, 4> kSoraWeights{400, 600, 700, 800};
constexpr std::array<int, 5> kManropeWeights{400, 500, 600, 700, 800};
} // namespace

std::filesystem::path Canvas::find_font(const std::string &name) const {
    for (const auto &dir : font_dirs_) {
        std::error_code ec;
        if (std::filesystem::is_regular_file(dir / name, ec)) return dir / name;
    }
    return {};
}

Canvas::Face Canvas::load(const std::string &name) const {
    Face face;
    const auto file = find_font(name);
    if (file.empty()) return face;
    std::ifstream in(file, std::ios::binary);
    face.data.assign(std::istreambuf_iterator<char>(in), {});
    if (face.data.empty()) return face;
    face.info = std::make_unique<stbtt_fontinfo>();
    if (stbtt_InitFont(face.info.get(), face.data.data(), stbtt_GetFontOffsetForIndex(face.data.data(), 0)) == 0) {
        face.info.reset();
        return face;
    }
    face.units_per_em = 1.0f / stbtt_ScaleForMappingEmToPixels(face.info.get(), 1.0f);
    stbtt_GetFontVMetrics(face.info.get(), &face.ascent, &face.descent, &face.line_gap);
    return face;
}

Canvas::Canvas(std::vector<std::filesystem::path> font_dirs) : font_dirs_(std::move(font_dirs)) {
    std::size_t i = 0;
    for (int w : kSoraWeights) faces_[i++] = load("Sora-" + std::to_string(w) + ".ttf");
    for (int w : kManropeWeights) faces_[i++] = load("Manrope-" + std::to_string(w) + ".ttf");
    fonts_ok_ = std::all_of(faces_.begin(), faces_.end(), [](const Face &f) { return f.info != nullptr; });
}

Canvas::~Canvas() = default;

// CSS font matching by weight among the faces there are: 400 to 500 look lighter first, heavier ones look heavier.
const Canvas::Face &Canvas::face(const Font &font) const {
    const bool sora = font.family == Family::Display;
    const int *weights = sora ? kSoraWeights.data() : kManropeWeights.data();
    const int n = sora ? static_cast<int>(kSoraWeights.size()) : static_cast<int>(kManropeWeights.size());
    const std::size_t base = sora ? 0 : kSoraWeights.size();
    const int want = font.weight;
    int best = -1;
    for (int i = 0; i < n; ++i) {
        if (weights[i] == want) best = i;
    }
    if (best < 0) {
        const bool lighter_first = want <= 500;
        if (lighter_first) {
            for (int i = n - 1; i >= 0 && best < 0; --i) {
                if (weights[i] < want) best = i;
            }
            for (int i = 0; i < n && best < 0; ++i) {
                if (weights[i] > want) best = i;
            }
        } else {
            for (int i = 0; i < n && best < 0; ++i) {
                if (weights[i] > want) best = i;
            }
            for (int i = n - 1; i >= 0 && best < 0; --i) {
                if (weights[i] < want) best = i;
            }
        }
    }
    return faces_[base + static_cast<std::size_t>(std::max(best, 0))];
}

Canvas::Source Canvas::source(std::uint32_t cp, const Face &main) const {
    if (main.info) {
        if (const int gi = stbtt_FindGlyphIndex(main.info.get(), static_cast<int>(cp)); gi != 0 || cp == ' ') return {&main, gi};
    }
    if (!liberation_tried_) {
        liberation_tried_ = true;
        liberation_ = load("LiberationSans-Regular.ttf");
    }
    if (liberation_.info) {
        if (const int gi = stbtt_FindGlyphIndex(liberation_.info.get(), static_cast<int>(cp)); gi != 0) return {&liberation_, gi};
    }
    if (cp >= 0x2E80) {
        if (!japanese_tried_) {
            japanese_tried_ = true;
            japanese_ = load("NotoSansJP-Regular.otf");
        }
        if (japanese_.info) {
            if (const int gi = stbtt_FindGlyphIndex(japanese_.info.get(), static_cast<int>(cp)); gi != 0) return {&japanese_, gi};
        }
    }
    return {&main, main.info ? stbtt_FindGlyphIndex(main.info.get(), '?') : 0};
}

LineMetrics Canvas::metrics(const Font &font) const {
    const Face &f = face(font);
    const float k = font.size / f.units_per_em;
    return {static_cast<float>(f.ascent) * k, static_cast<float>(-f.descent) * k, static_cast<float>(f.line_gap) * k};
}

float Canvas::measure(std::string_view text, const Font &font) const {
    const Face &main = face(font);
    if (!main.info) return 0.0f;
    float width = 0.0f;
    const Face *prev_face = nullptr;
    int prev = 0;
    for (std::size_t i = 0; i < text.size();) {
        const Source src = source(next_codepoint(text, i), main);
        const float k = font.size / src.face->units_per_em;
        if (prev_face == src.face) width += static_cast<float>(stbtt_GetGlyphKernAdvance(src.face->info.get(), prev, src.index)) * k;
        int advance = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(src.face->info.get(), src.index, &advance, &lsb);
        width += static_cast<float>(advance) * k + font.tracking;
        prev_face = src.face;
        prev = src.index;
    }
    return width;
}

const Canvas::Glyph &Canvas::glyph(const Source &src, float pixel_size, int subpixel) {
    const std::uint64_t face_id = src.face == &liberation_ ? 9 : src.face == &japanese_ ? 10 : static_cast<std::uint64_t>(src.face - faces_.data());
    const auto size_key = static_cast<std::uint64_t>(std::lround(pixel_size * 4.0f)) & 0x3FFFFFu;
    const std::uint64_t key = (face_id << 40u) | (static_cast<std::uint64_t>(src.index & 0xFFFF) << 24u) | (size_key << 2u) |
                              static_cast<std::uint64_t>(subpixel & 3);
    if (auto it = glyphs_.find(key); it != glyphs_.end()) return it->second;
    Glyph g;
    const float k = static_cast<float>(size_key) / 4.0f / src.face->units_per_em;
    const float shift = static_cast<float>(subpixel) / 4.0f;
    int x0, y0, x1, y1;
    stbtt_GetGlyphBitmapBoxSubpixel(src.face->info.get(), src.index, k, k, shift, 0.0f, &x0, &y0, &x1, &y1);
    g.x0 = x0;
    g.y0 = y0;
    g.w = std::max(0, x1 - x0);
    g.h = std::max(0, y1 - y0);
    g.bitmap.resize(static_cast<std::size_t>(g.w) * static_cast<std::size_t>(g.h));
    if (g.w > 0 && g.h > 0) {
        stbtt_MakeGlyphBitmapSubpixel(src.face->info.get(), g.bitmap.data(), g.w, g.h, g.w, k, k, shift, 0.0f, src.index);
    }
    return glyphs_.emplace(key, std::move(g)).first->second;
}

float Canvas::text(float x, float baseline, std::string_view str, const Font &font, Rgba color, float opacity) {
    const Face &main = face(font);
    if (!main.info || px_ == nullptr) return 0.0f;
    const Premul c = premul(color, opacity * xf_.alpha);
    const float pixel_size = font.size * xf_.k;
    const int base_y = static_cast<int>(std::lround(baseline * xf_.k + xf_.ty));
    const Bounds clip = clips_.back().bounds;
    const bool rounded = clips_.back().rounded > 0;
    float pen = x * xf_.k + xf_.tx;
    const float start = pen;
    const Face *prev_face = nullptr;
    int prev = 0;
    for (std::size_t i = 0; i < str.size();) {
        const Source src = source(next_codepoint(str, i), main);
        const float k = pixel_size / src.face->units_per_em;
        if (prev_face == src.face) pen += static_cast<float>(stbtt_GetGlyphKernAdvance(src.face->info.get(), prev, src.index)) * k;
        const float whole = std::floor(pen);
        const int sub = std::min(3, static_cast<int>((pen - whole) * 4.0f));
        const Glyph &g = glyph(src, pixel_size, sub);
        const int ox = static_cast<int>(whole) + g.x0, oy = base_y + g.y0;
        const int gy0 = std::max(0, clip.y0 - oy), gy1 = std::min(g.h, clip.y1 - oy);
        const int gx0 = std::max(0, clip.x0 - ox), gx1 = std::min(g.w, clip.x1 - ox);
        for (int gy = gy0; gy < gy1; ++gy) {
            std::uint32_t *row = px_->data() + static_cast<std::size_t>(oy + gy) * static_cast<std::size_t>(width_);
            const unsigned char *bm = g.bitmap.data() + static_cast<std::size_t>(gy) * static_cast<std::size_t>(g.w);
            for (int gx = gx0; gx < gx1; ++gx) {
                if (bm[gx] == 0) continue;
                float cov = static_cast<float>(bm[gx]) * (1.0f / 255.0f);
                if (rounded) cov *= clip_coverage(static_cast<float>(ox + gx) + 0.5f, static_cast<float>(oy + gy) + 0.5f);
                blend(row[ox + gx], c, cov);
            }
        }
        int advance = 0, lsb = 0;
        stbtt_GetGlyphHMetrics(src.face->info.get(), src.index, &advance, &lsb);
        pen += static_cast<float>(advance) * k + font.tracking * xf_.k;
        prev_face = src.face;
        prev = src.index;
    }
    return (pen - start) / xf_.k;
}

std::string Canvas::fit(std::string_view text, const Font &font, float max_width) const {
    if (measure(text, font) <= max_width) return std::string(text);
    const float ellipsis = measure("\xE2\x80\xA6", font);
    std::size_t end = 0;
    for (std::size_t next = 0; next < text.size();) {
        next_codepoint(text, next);
        if (measure(text.substr(0, next), font) + ellipsis > max_width) break;
        end = next;
    }
    return std::string(text.substr(0, end)) + "\xE2\x80\xA6";
}

std::vector<std::string> Canvas::wrap(std::string_view text, const Font &font, float max_width) const {
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string_view::npos) end = text.size();
        const std::string_view para = text.substr(start, end - start);
        std::string line;
        for (std::size_t i = 0; i < para.size();) {
            std::size_t j = para.find(' ', i);
            if (j == std::string_view::npos) j = para.size();
            const std::string_view word = para.substr(i, j - i);
            const std::string candidate = line.empty() ? std::string(word) : line + " " + std::string(word);
            if (measure(candidate, font) <= max_width) {
                line = candidate;
            } else if (measure(word, font) <= max_width) {
                lines.push_back(line);
                line = std::string(word);
            } else {
                // Too wide for any line (a path, Japanese without spaces): break it between characters.
                if (!line.empty()) line += ' ';
                for (std::size_t k = 0; k < word.size();) {
                    const std::size_t from = k;
                    next_codepoint(word, k);
                    const std::string_view ch = word.substr(from, k - from);
                    if (!line.empty() && measure(line + std::string(ch), font) > max_width) {
                        lines.push_back(line);
                        line.clear();
                    }
                    line += ch;
                }
            }
            i = j + 1;
        }
        lines.push_back(line);
        start = end + 1;
    }
    while (!lines.empty() && lines.back().empty()) lines.pop_back();
    return lines;
}

// ---------------------------------------------------------------------------------------------------------- shapes

void Canvas::begin(std::vector<std::uint32_t> &pixels, int width, int height, float scale) {
    width_ = width;
    height_ = height;
    scale_ = scale;
    pixels.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0u);
    px_ = &pixels;
    clips_.assign(1, Clip{{0, 0, width, height}, 0});
    rounded_.clear();
    xf_ = {scale, 0, 0, 1};
    transforms_.clear();
}

void Canvas::push_transform(float dx, float dy, float scale, float pivot_x, float pivot_y, float opacity) {
    transforms_.push_back(xf_);
    // p -> pivot + (p - pivot) * scale + d, then the transform before.
    xf_.tx += xf_.k * (pivot_x * (1.0f - scale) + dx);
    xf_.ty += xf_.k * (pivot_y * (1.0f - scale) + dy);
    xf_.k *= scale;
    xf_.alpha *= opacity;
}

void Canvas::pop_transform() {
    if (transforms_.empty()) return;
    xf_ = transforms_.back();
    transforms_.pop_back();
}

Canvas::Bounds Canvas::bounds_of(Rect d) const {
    const Bounds &c = clips_.back().bounds;
    return {std::max(c.x0, static_cast<int>(std::floor(d.x))), std::max(c.y0, static_cast<int>(std::floor(d.y))),
            std::min(c.x1, static_cast<int>(std::ceil(d.x + d.w))), std::min(c.y1, static_cast<int>(std::ceil(d.y + d.h)))};
}

void Canvas::push_clip(Rect area, Radii radii) {
    const Rect d = xf_.map(area);
    Clip next{bounds_of(d), clips_.back().rounded};
    next.bounds.x1 = std::max(next.bounds.x0, next.bounds.x1);
    next.bounds.y1 = std::max(next.bounds.y0, next.bounds.y1);
    if (radii.tl > 0 || radii.tr > 0 || radii.br > 0 || radii.bl > 0) {
        const Shape s(d, radii, xf_.k);
        rounded_.resize(static_cast<std::size_t>(next.rounded));
        rounded_.push_back({s.cx, s.cy, s.hw, s.hh, s.r});
        ++next.rounded;
    }
    clips_.push_back(next);
}

void Canvas::pop_clip() {
    if (clips_.size() > 1) clips_.pop_back();
}

float Canvas::clip_coverage(float fx, float fy) const {
    float cov = 1.0f;
    for (int i = 0; i < clips_.back().rounded; ++i) {
        const ClipShape &s = rounded_[static_cast<std::size_t>(i)];
        cov *= coverage_of(rrect_distance(fx, fy, s.cx, s.cy, s.hw, s.hh, s.radii));
        if (cov <= 0.0f) break;
    }
    return cov;
}

void Canvas::fill(Rect box, Radii radii, const Paint &paint, float opacity) {
    if (px_ == nullptr || box.w <= 0 || box.h <= 0) return;
    const Rect d = xf_.map(box);
    const Shape shape(d, radii, xf_.k);
    const Sampler sample(paint, d, opacity * xf_.alpha);
    const Bounds b = bounds_of(d);
    const bool rounded = clips_.back().rounded > 0;
    for (int y = b.y0; y < b.y1; ++y) {
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width_);
        const float fy = static_cast<float>(y) + 0.5f;
        for (int x = b.x0; x < b.x1; ++x) {
            const float fx = static_cast<float>(x) + 0.5f;
            float cov = shape.coverage(fx, fy);
            if (rounded && cov > 0.0f) cov *= clip_coverage(fx, fy);
            if (cov <= 0.0f) continue;
            blend(row[x], sample.solid() ? sample.color() : sample(fx, fy), cov);
        }
    }
}

void Canvas::stroke(Rect box, Radii radii, float width, const Paint &paint, float opacity) {
    if (px_ == nullptr || box.w <= 0 || box.h <= 0 || width <= 0) return;
    const Rect d = xf_.map(box);
    const Shape outer(d, radii, xf_.k);
    const Shape inner(xf_.map(box.inset(width)), radii.grown(-width), xf_.k);
    const bool hollow = box.w > 2 * width && box.h > 2 * width;
    const Sampler sample(paint, d, opacity * xf_.alpha);
    const Bounds b = bounds_of(d);
    const bool rounded = clips_.back().rounded > 0;
    // Rows and columns well inside the inner box hold nothing of the border: skip across them.
    const float pad = std::max({inner.r.tl, inner.r.tr, inner.r.br, inner.r.bl}) + 1.0f;
    const float skip_x0 = inner.cx - inner.hw + pad, skip_x1 = inner.cx + inner.hw - pad;
    const float skip_y0 = inner.cy - inner.hh + pad, skip_y1 = inner.cy + inner.hh - pad;
    for (int y = b.y0; y < b.y1; ++y) {
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width_);
        const float fy = static_cast<float>(y) + 0.5f;
        const bool middle = hollow && fy > skip_y0 && fy < skip_y1;
        for (int x = b.x0; x < b.x1; ++x) {
            const float fx = static_cast<float>(x) + 0.5f;
            if (middle && fx > skip_x0 && fx < skip_x1) {
                x = std::max(x, static_cast<int>(std::floor(skip_x1)) - 1);
                continue;
            }
            float cov = outer.coverage(fx, fy) - (hollow ? inner.coverage(fx, fy) : 0.0f);
            if (rounded && cov > 0.0f) cov *= clip_coverage(fx, fy);
            if (cov <= 0.0f) continue;
            blend(row[x], sample.solid() ? sample.color() : sample(fx, fy), cov);
        }
    }
}

void Canvas::shadow(Rect box, Radii radii, const Shadow &s, float opacity) {
    if (px_ == nullptr || box.w <= 0 || box.h <= 0) return;
    const Rect cast{box.x + s.dx - s.spread, box.y + s.dy - s.spread, box.w + 2 * s.spread, box.h + 2 * s.spread};
    if (cast.w <= 0 || cast.h <= 0) return;
    const Rect dc = xf_.map(cast);
    const Shape shape(dc, radii.grown(s.spread), xf_.k);
    const Shape self(xf_.map(box), radii, xf_.k);
    const Premul c = premul(s.color, opacity * xf_.alpha);
    const bool rounded = clips_.back().rounded > 0;
    // CSS: a blur radius B is a Gaussian of standard deviation B / 2.
    const float sigma = s.blur * 0.5f * xf_.k;
    const int pad = sigma > 0 ? static_cast<int>(std::ceil(sigma * 3.0f)) : 0;
    const int mx0 = static_cast<int>(std::floor(dc.x)) - pad, my0 = static_cast<int>(std::floor(dc.y)) - pad;
    const int mw = static_cast<int>(std::ceil(dc.right())) + pad - mx0;
    const int mh = static_cast<int>(std::ceil(dc.bottom())) + pad - my0;
    std::vector<float> mask(static_cast<std::size_t>(mw) * static_cast<std::size_t>(mh));
    for (int y = 0; y < mh; ++y) {
        for (int x = 0; x < mw; ++x) {
            mask[static_cast<std::size_t>(y) * static_cast<std::size_t>(mw) + static_cast<std::size_t>(x)] =
                shape.coverage(static_cast<float>(mx0 + x) + 0.5f, static_cast<float>(my0 + y) + 0.5f);
        }
    }
    if (sigma > 0) {
        std::vector<float> tmp(mask.size());
        for (int r : box_sizes(sigma)) {
            box_blur(mask, tmp, mw, mh, (r - 1) / 2, true);
            box_blur(tmp, mask, mw, mh, (r - 1) / 2, false);
        }
    }
    const Bounds b = bounds_of({static_cast<float>(mx0), static_cast<float>(my0), static_cast<float>(mw), static_cast<float>(mh)});
    for (int y = b.y0; y < b.y1; ++y) {
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width_);
        const float fy = static_cast<float>(y) + 0.5f;
        const float *m = mask.data() + static_cast<std::size_t>(y - my0) * static_cast<std::size_t>(mw);
        for (int x = b.x0; x < b.x1; ++x) {
            const float fx = static_cast<float>(x) + 0.5f;
            float cov = m[x - mx0];
            if (cov <= 0.0f) continue;
            cov *= 1.0f - self.coverage(fx, fy);
            if (rounded && cov > 0.0f) cov *= clip_coverage(fx, fy);
            if (cov > 0.0f) blend(row[x], c, cov);
        }
    }
}

void Canvas::inset_shadow(Rect box, Radii radii, const Shadow &s, float opacity) {
    if (px_ == nullptr || box.w <= 0 || box.h <= 0) return;
    const Rect d = xf_.map(box);
    const Shape outer(d, radii, xf_.k);
    const Shape hole(xf_.map(box.moved(s.dx, s.dy).inset(s.spread)), radii.grown(-s.spread), xf_.k);
    const Premul c = premul(s.color, opacity * xf_.alpha);
    const Bounds b = bounds_of(d);
    const bool rounded = clips_.back().rounded > 0;
    for (int y = b.y0; y < b.y1; ++y) {
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width_);
        const float fy = static_cast<float>(y) + 0.5f;
        for (int x = b.x0; x < b.x1; ++x) {
            const float fx = static_cast<float>(x) + 0.5f;
            const float in_hole = hole.hw > 0 && hole.hh > 0 ? hole.coverage(fx, fy) : 0.0f;
            if (in_hole >= 1.0f) continue;
            float cov = outer.coverage(fx, fy) * (1.0f - in_hole);
            if (rounded && cov > 0.0f) cov *= clip_coverage(fx, fy);
            if (cov > 0.0f) blend(row[x], c, cov);
        }
    }
}

// Signed-area accumulation (as font-rs and stb_truetype do): each edge adds the area it covers to the cells it
// crosses; a running sum along each row is then the winding coverage of each pixel.
void Canvas::fill_path(const Path &path, float x, float y, float scale, Rgba color, float opacity) {
    if (px_ == nullptr || path.empty()) return;
    const float k = scale * xf_.k, ox = x * xf_.k + xf_.tx, oy = y * xf_.k + xf_.ty;
    float x0 = kNoBound, y0 = kNoBound, x1 = -kNoBound, y1 = -kNoBound;
    for (const auto &sub : path.subpaths()) {
        for (const Point &p : sub.points) {
            x0 = std::min(x0, p.x * k + ox), x1 = std::max(x1, p.x * k + ox);
            y0 = std::min(y0, p.y * k + oy), y1 = std::max(y1, p.y * k + oy);
        }
    }
    const Bounds b = bounds_of({x0, y0, x1 - x0, y1 - y0});
    if (b.empty()) return;
    const int bw = b.x1 - b.x0, bh = b.y1 - b.y0, stride = bw + 2;
    cover_.assign(static_cast<std::size_t>(stride) * static_cast<std::size_t>(bh), 0.0f);
    const auto edge = [&](Point a, Point c) {
        // Into the buffer's coordinates; x clamped to it (the area left of it still counts in column 0).
        a = {std::clamp(a.x * k + ox - static_cast<float>(b.x0), 0.0f, static_cast<float>(bw)), a.y * k + oy - static_cast<float>(b.y0)};
        c = {std::clamp(c.x * k + ox - static_cast<float>(b.x0), 0.0f, static_cast<float>(bw)), c.y * k + oy - static_cast<float>(b.y0)};
        if (a.y == c.y) return;
        float dir = 1.0f;
        if (a.y > c.y) {
            std::swap(a, c);
            dir = -1.0f;
        }
        const float dxdy = (c.x - a.x) / (c.y - a.y);
        float px = a.x;
        int row = static_cast<int>(std::floor(a.y));
        if (a.y < 0) {
            px -= a.y * dxdy;
            row = 0;
        }
        const int end = std::min(bh, static_cast<int>(std::ceil(c.y)));
        for (; row < end; ++row) {
            float *line = cover_.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride);
            const float dy = std::min(static_cast<float>(row + 1), c.y) - std::max(static_cast<float>(row), a.y);
            const float next = px + dxdy * dy, d = dy * dir;
            const float lo = std::min(px, next), hi = std::max(px, next);
            const float lo_floor = std::floor(lo);
            const int i0 = static_cast<int>(lo_floor), i1 = static_cast<int>(std::ceil(hi));
            if (i1 <= i0 + 1) {
                const float mid = 0.5f * (px + next) - lo_floor;
                line[i0] += d - d * mid;
                line[i0 + 1] += d * mid;
            } else {
                const float s = 1.0f / (hi - lo);
                const float f0 = lo - lo_floor;
                const float a0 = 0.5f * s * (1.0f - f0) * (1.0f - f0);
                const float f1 = hi - static_cast<float>(i1) + 1.0f;
                const float am = 0.5f * s * f1 * f1;
                line[i0] += d * a0;
                if (i1 == i0 + 2) {
                    line[i0 + 1] += d * (1.0f - a0 - am);
                } else {
                    const float a1 = s * (1.5f - f0);
                    line[i0 + 1] += d * (a1 - a0);
                    for (int i = i0 + 2; i < i1 - 1; ++i) line[i] += d * s;
                    const float a2 = a1 + static_cast<float>(i1 - i0 - 3) * s;
                    line[i1 - 1] += d * (1.0f - a2 - am);
                }
                line[i1] += d * am;
            }
            px = next;
        }
    };
    for (const auto &sub : path.subpaths()) {
        const auto &pts = sub.points;
        for (std::size_t i = 1; i < pts.size(); ++i) edge(pts[i - 1], pts[i]);
        if (pts.size() > 2) edge(pts.back(), pts.front()); // a fill closes every subpath
    }
    const Premul c = premul(color, opacity * xf_.alpha);
    const bool rounded = clips_.back().rounded > 0;
    for (int row = 0; row < bh; ++row) {
        const float *line = cover_.data() + static_cast<std::size_t>(row) * static_cast<std::size_t>(stride);
        std::uint32_t *dst = px_->data() + static_cast<std::size_t>(b.y0 + row) * static_cast<std::size_t>(width_);
        float sum = 0.0f;
        for (int col = 0; col < bw; ++col) {
            sum += line[col];
            float cov = std::min(std::fabs(sum), 1.0f);
            if (cov <= 0.002f) continue;
            if (rounded) cov *= clip_coverage(static_cast<float>(b.x0 + col) + 0.5f, static_cast<float>(b.y0 + row) + 0.5f);
            blend(dst[b.x0 + col], c, cov);
        }
    }
}

// Coverage from the distance to the nearest segment: round caps and joins come free.
void Canvas::stroke_path(const Path &path, float x, float y, float scale, float width, Rgba color, float opacity) {
    if (px_ == nullptr || path.empty() || width <= 0) return;
    const float k = scale * xf_.k, ox = x * xf_.k + xf_.tx, oy = y * xf_.k + xf_.ty;
    const float half = width * k * 0.5f;
    struct Segment {
        Point a, b;
    };
    std::vector<Segment> segs;
    float x0 = kNoBound, y0 = kNoBound, x1 = -kNoBound, y1 = -kNoBound;
    for (const auto &sub : path.subpaths()) {
        const auto &pts = sub.points;
        const auto dev = [&](Point p) { return Point{p.x * k + ox, p.y * k + oy}; };
        for (std::size_t i = 1; i < pts.size(); ++i) segs.push_back({dev(pts[i - 1]), dev(pts[i])});
        if (sub.closed && pts.size() > 1) segs.push_back({dev(pts.back()), dev(pts.front())});
        for (const Point &p : pts) {
            const Point d = dev(p);
            x0 = std::min(x0, d.x), x1 = std::max(x1, d.x), y0 = std::min(y0, d.y), y1 = std::max(y1, d.y);
        }
    }
    const Bounds b = bounds_of({x0 - half - 1, y0 - half - 1, x1 - x0 + 2 * half + 2, y1 - y0 + 2 * half + 2});
    const Premul c = premul(color, opacity * xf_.alpha);
    const bool rounded = clips_.back().rounded > 0;
    for (int py = b.y0; py < b.y1; ++py) {
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_);
        const float fy = static_cast<float>(py) + 0.5f;
        for (int px = b.x0; px < b.x1; ++px) {
            const float fx = static_cast<float>(px) + 0.5f;
            float best = kNoBound;
            for (const Segment &s : segs) {
                const float vx = s.b.x - s.a.x, vy = s.b.y - s.a.y, wx = fx - s.a.x, wy = fy - s.a.y;
                const float len = vx * vx + vy * vy;
                const float t = len > 0 ? std::clamp((wx * vx + wy * vy) / len, 0.0f, 1.0f) : 0.0f;
                const float dx = wx - t * vx, dy = wy - t * vy;
                best = std::min(best, dx * dx + dy * dy);
            }
            float cov = std::clamp(half + 0.5f - std::sqrt(best), 0.0f, 1.0f);
            if (cov <= 0.0f) continue;
            if (rounded) cov *= clip_coverage(fx, fy);
            blend(row[px], c, cov);
        }
    }
}

void Canvas::image(Rect dest, const std::uint32_t *source, int sw, int sh, float opacity) {
    if (px_ == nullptr || source == nullptr || sw <= 0 || sh <= 0 || dest.w <= 0 || dest.h <= 0) return;
    const Rect d = xf_.map(dest);
    opacity *= xf_.alpha;
    const Bounds b = bounds_of(d);
    const bool rounded = clips_.back().rounded > 0;
    const float sx = static_cast<float>(sw) / d.w, sy = static_cast<float>(sh) / d.h;
    const auto texel = [&](int x, int y, int c) {
        x = std::clamp(x, 0, sw - 1);
        y = std::clamp(y, 0, sh - 1);
        return static_cast<float>((source[static_cast<std::size_t>(y) * static_cast<std::size_t>(sw) + static_cast<std::size_t>(x)] >> (8 * c)) & 0xFFu);
    };
    for (int y = b.y0; y < b.y1; ++y) {
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(y) * static_cast<std::size_t>(width_);
        const float fy = static_cast<float>(y) + 0.5f;
        if (fy < d.y || fy >= d.y + d.h) continue;
        for (int x = b.x0; x < b.x1; ++x) {
            const float fx = static_cast<float>(x) + 0.5f;
            if (fx < d.x || fx >= d.x + d.w) continue;
            float v[4] = {};
            if (sx > 1.0f || sy > 1.0f) {
                // Shrinking: the average of the source pixels this pixel covers.
                const int x0 = static_cast<int>((fx - 0.5f - d.x) * sx), y0 = static_cast<int>((fy - 0.5f - d.y) * sy);
                const int x1 = std::max(x0 + 1, static_cast<int>((fx + 0.5f - d.x) * sx));
                const int y1 = std::max(y0 + 1, static_cast<int>((fy + 0.5f - d.y) * sy));
                int count = 0;
                for (int yy = y0; yy < y1; ++yy) {
                    for (int xx = x0; xx < x1; ++xx, ++count) {
                        for (int c = 0; c < 4; ++c) v[c] += texel(xx, yy, c);
                    }
                }
                for (float &c : v) c /= static_cast<float>(std::max(count, 1));
            } else {
                // Growing: bilinear between the four nearest.
                const float u = (fx - d.x) * sx - 0.5f, w = (fy - d.y) * sy - 0.5f;
                const int ix = static_cast<int>(std::floor(u)), iy = static_cast<int>(std::floor(w));
                const float ax = u - static_cast<float>(ix), ay = w - static_cast<float>(iy);
                for (int c = 0; c < 4; ++c) {
                    const float top = texel(ix, iy, c) * (1 - ax) + texel(ix + 1, iy, c) * ax;
                    const float bottom = texel(ix, iy + 1, c) * (1 - ax) + texel(ix + 1, iy + 1, c) * ax;
                    v[c] = top * (1 - ay) + bottom * ay;
                }
            }
            float k = opacity;
            if (rounded) k *= clip_coverage(fx, fy);
            if (k <= 0.0f || v[3] <= 0.0f) continue;
            blend(row[x], Premul{v[0], v[1], v[2], v[3]}, k);
        }
    }
}

} // namespace mhf::launcher::ui
