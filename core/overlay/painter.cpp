#include "overlay/painter.hpp"

#include "stb_truetype.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iterator>

namespace mhf::overlay {

namespace {

// Decodes one UTF-8 sequence; malformed bytes come out as U+FFFD.
std::uint32_t next_codepoint(const std::string &s, std::size_t &i) {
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

// Exact (v + 127) / 255 for 0 <= v <= 65025 without integer division.
inline std::uint32_t div255(std::uint32_t v) noexcept { return (v + 128u + ((v + 128u) >> 8u)) >> 8u; }

// Premultiplied "over" in 8-bit integers: dst = src * a + dst * (1 - a), alpha included.
inline void blend_px(std::uint32_t &d, std::uint32_t r, std::uint32_t g, std::uint32_t b, std::uint32_t a) noexcept {
    if (a == 0u) return;
    if (a == 255u) {
        d = r | (g << 8u) | (b << 16u) | (255u << 24u);
        return;
    }
    if (d == 0u) {
        d = div255(r * a) | (div255(g * a) << 8u) | (div255(b * a) << 16u) | (a << 24u);
        return;
    }
    const std::uint32_t inv = 255u - a;
    const auto mix = [&](std::uint32_t src, unsigned shift) {
        const std::uint32_t v = div255(src * a + ((d >> shift) & 0xFFu) * inv);
        return std::min(v, 255u) << shift;
    };
    d = mix(r, 0) | mix(g, 8) | mix(b, 16) | mix(255u, 24);
}

std::uint32_t byte(float v) { return static_cast<std::uint32_t>(std::clamp(v * 255.0f + 0.5f, 0.0f, 255.0f)); }

} // namespace

Painter::Face Painter::Face::load(const std::filesystem::path &file) {
    Face face;
    std::ifstream in(file, std::ios::binary);
    face.data.assign(std::istreambuf_iterator<char>(in), {});
    if (face.data.empty()) return face;
    face.info = std::make_unique<stbtt_fontinfo>();
    if (stbtt_InitFont(face.info.get(), face.data.data(), stbtt_GetFontOffsetForIndex(face.data.data(), 0)) == 0)
        face.info.reset();
    return face;
}

Painter::Painter(const std::filesystem::path &font_directory, const FontFaces &faces)
    : regular_(Face::load(font_directory / faces.regular)), japanese_(Face::load(font_directory / "NotoSansJP-Regular.otf")) {
    font_ok_ = regular_.info != nullptr;
    if (!font_ok_) std::fprintf(stderr, "[overlay] no font %s in %s\n", faces.regular.c_str(), font_directory.string().c_str());
    if (!faces.bold.empty()) bold_ = Face::load(font_directory / faces.bold);
    if (const std::string liberation = FontFaces{}.regular; faces.regular != liberation)
        fallback_ = Face::load(font_directory / liberation);
}

Painter::~Painter() = default;

void Painter::begin(std::vector<std::uint32_t> &pixels, int width, int height, float scale) {
    width_ = width;
    height_ = height;
    scale_ = scale;
    pixels.assign(static_cast<std::size_t>(width) * static_cast<std::size_t>(height), 0u);
    px_ = &pixels;
    unclip();
}

void Painter::clip(float y0, float y1) {
    clip_y0_ = std::clamp(static_cast<int>(std::lround(y0 * scale_)), 0, height_);
    clip_y1_ = std::clamp(static_cast<int>(std::lround(y1 * scale_)), clip_y0_, height_);
}

void Painter::unclip() {
    clip_y0_ = 0;
    clip_y1_ = height_;
}

void Painter::blend(int x, int y, Color c, float a) {
    if (a <= 0.0f || x < 0 || y < clip_y0_ || x >= width_ || y >= clip_y1_) return;
    blend_px((*px_)[static_cast<std::size_t>(y) * static_cast<std::size_t>(width_) + static_cast<std::size_t>(x)], byte(c.r),
             byte(c.g), byte(c.b), byte(std::min(a, 1.0f)));
}

// Only the corners need the distance function; straight edges and the interior take fast paths.
void Painter::rrect(float x, float y, float w, float h, float radius, Color top, float alpha, float border,
                    const Color *bottom) {
    const float s = scale_;
    const float X = x * s, Y = y * s, Wd = w * s, Hd = h * s, R = radius * s, B = border * s;
    const int x0 = std::max(0, static_cast<int>(std::floor(X))), x1 = std::min(width_, static_cast<int>(std::ceil(X + Wd)));
    const int y0 = std::max(clip_y0_, static_cast<int>(std::floor(Y))), y1 = std::min(clip_y1_, static_cast<int>(std::ceil(Y + Hd)));
    const float cx = X + Wd * 0.5f, cy = Y + Hd * 0.5f, hx = Wd * 0.5f - R, hy = Hd * 0.5f - R;
    const std::uint32_t full = byte(std::min(alpha, 1.0f));
    for (int py = y0; py < y1; ++py) {
        const float fy = static_cast<float>(py) + 0.5f;
        Color c = top;
        if (bottom != nullptr) {
            const float t = std::clamp((fy - Y) / std::max(Hd, 1.0f), 0.0f, 1.0f);
            c = {top.r + (bottom->r - top.r) * t, top.g + (bottom->g - top.g) * t, top.b + (bottom->b - top.b) * t};
        }
        const std::uint32_t r = byte(c.r), g = byte(c.g), b = byte(c.b);
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_);
        const float qy = std::fabs(fy - cy) - hy;
        // Rows clear of the top/bottom edges: the interior is fully covered (fill) or untouched (stroke).
        const bool middle = qy + R < -(B > 0.0f ? B : 0.0f) - 1.0f;
        const float edge = (B > 0.0f ? B : 0.0f) + 1.0f; // pixels from the left/right edge needing coverage
        const int mid_l = std::clamp(static_cast<int>(std::floor(X + edge)) + 1, x0, x1);
        const int mid_r = std::clamp(static_cast<int>(std::ceil(X + Wd - edge)), mid_l, x1);
        const auto shade_span = [&](int from, int to) {
            for (int pxx = from; pxx < to; ++pxx) {
                const float fx = static_cast<float>(pxx) + 0.5f;
                const float qx = std::fabs(fx - cx) - hx;
                float d;
                if (qx > 0.0f && qy > 0.0f) d = std::sqrt(qx * qx + qy * qy) - R;
                else d = std::max(qx, qy) - R;
                float cov;
                if (B > 0.0f) cov = std::clamp(0.5f - (std::fabs(d + B * 0.5f) - B * 0.5f), 0.0f, 1.0f);
                else cov = std::clamp(0.5f - d, 0.0f, 1.0f);
                if (cov > 0.0f) blend_px(row[pxx], r, g, b, byte(alpha * cov));
            }
        };
        if (middle && mid_l < mid_r) {
            shade_span(x0, mid_l);
            if (B <= 0.0f) {
                for (int pxx = mid_l; pxx < mid_r; ++pxx) blend_px(row[pxx], r, g, b, full);
            }
            shade_span(mid_r, x1);
        } else {
            shade_span(x0, x1);
        }
    }
}

void Painter::fill_all(Color c, float alpha) {
    const std::uint32_t a = byte(alpha);
    const std::uint32_t value = ((byte(c.r) * a / 255u)) | ((byte(c.g) * a / 255u) << 8u) |
                                ((byte(c.b) * a / 255u) << 16u) | (a << 24u);
    for (auto &d : *px_) {
        if (d == 0) d = value;
        else blend_px(d, byte(c.r), byte(c.g), byte(c.b), a);
    }
}

Painter::Source Painter::source(std::uint32_t cp, float pixel_size, bool bold) const {
    const stbtt_fontinfo *main = bold && bold_.info ? bold_.info.get() : regular_.info.get();
    const float scale = stbtt_ScaleForPixelHeight(main, pixel_size);
    if (const int gi = stbtt_FindGlyphIndex(main, static_cast<int>(cp)); gi != 0 || cp == ' ') return {main, gi, scale};
    // The others at the same em as the face (fonts' ascent-to-descent heights differ).
    const float em = scale / stbtt_ScaleForMappingEmToPixels(main, 1.0f);
    for (const Face *other : {&fallback_, &japanese_}) {
        if (!other->info) continue;
        if (const int gi = stbtt_FindGlyphIndex(other->info.get(), static_cast<int>(cp)); gi != 0)
            return {other->info.get(), gi, stbtt_ScaleForMappingEmToPixels(other->info.get(), em)};
    }
    return {main, stbtt_FindGlyphIndex(main, '?'), scale};
}

const Painter::Glyph &Painter::glyph(std::uint32_t cp, float pixel_size, float subx, bool bold) {
    const int size_key = static_cast<int>(pixel_size * 4.0f + 0.5f);
    const int sub_key = static_cast<int>(subx * 4.0f) & 3;
    const bool face_bold = bold && bold_.info;
    const std::uint64_t key = (static_cast<std::uint64_t>(cp) << 25u) | (static_cast<std::uint64_t>(face_bold) << 24u) |
                              (static_cast<std::uint64_t>(static_cast<std::uint32_t>(size_key) & 0x3FFFFFu) << 2u) |
                              static_cast<std::uint64_t>(sub_key);
    if (auto it = glyphs_.find(key); it != glyphs_.end()) return it->second;
    Glyph g{};
    const auto [font, gi, scale] = source(cp, static_cast<float>(size_key) / 4.0f, bold);
    int adv = 0, lsb = 0;
    stbtt_GetGlyphHMetrics(font, gi, &adv, &lsb);
    g.advance = static_cast<float>(adv) * scale;
    int x0, y0, x1, y1;
    stbtt_GetGlyphBitmapBoxSubpixel(font, gi, scale, scale, static_cast<float>(sub_key) / 4.0f, 0.0f, &x0, &y0,
                                    &x1, &y1);
    g.x0 = x0;
    g.y0 = y0;
    g.w = std::max(0, x1 - x0);
    g.h = std::max(0, y1 - y0);
    g.bitmap.resize(static_cast<std::size_t>(g.w) * static_cast<std::size_t>(g.h));
    if (g.w > 0 && g.h > 0)
        stbtt_MakeGlyphBitmapSubpixel(font, g.bitmap.data(), g.w, g.h, g.w, scale, scale,
                                      static_cast<float>(sub_key) / 4.0f, 0.0f, gi);
    return glyphs_.emplace(key, std::move(g)).first->second;
}

float Painter::advance(std::uint32_t cp, float pixel_size, bool bold) const {
    if (!font_ok_) return 0.0f;
    const auto [font, gi, scale] = source(cp, pixel_size, bold);
    int adv, lsb;
    stbtt_GetGlyphHMetrics(font, gi, &adv, &lsb);
    return static_cast<float>(adv) * scale;
}

float Painter::measure(const std::string &text, float size, bool bold, float tracking) const {
    if (!font_ok_) return 0.0f;
    float w = 0.0f;
    int glyphs = 0;
    for (std::size_t i = 0; i < text.size(); ++glyphs) w += advance(next_codepoint(text, i), size * scale_, bold);
    return w / scale_ + (faux_bold(bold) ? 0.4f : 0.0f) + tracking * static_cast<float>(glyphs);
}

void Painter::image(float x, float y, float size, const std::uint32_t *source, int source_size, float opacity) {
    const auto fade = byte(opacity);
    if (!source || source_size <= 0 || fade == 0) return;
    const int dest = std::max(1, static_cast<int>(std::lround(size * scale_)));
    const int x0 = static_cast<int>(std::lround(x * scale_)), y0 = static_cast<int>(std::lround(y * scale_));
    if (dest == source_size) {
        // One source pixel to one: the same blend without the averaging (sprites made at the painter's scale).
        for (int dy = 0; dy < dest; ++dy) {
            const int py = y0 + dy;
            if (py < clip_y0_ || py >= clip_y1_) continue;
            const std::uint32_t *row = source + static_cast<std::size_t>(dy) * static_cast<std::size_t>(source_size);
            std::uint32_t *line = px_->data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_);
            for (int dx = std::max(0, -x0); dx < dest && x0 + dx < width_; ++dx) {
                const std::uint32_t p = row[dx];
                if ((p >> 24u) == 0u) continue;
                const std::uint32_t a = ((p >> 24u) * fade + 127u) / 255u;
                if (a == 0) continue;
                std::uint32_t &d = line[x0 + dx];
                const std::uint32_t inv = 255u - a;
                std::uint32_t out = 0;
                for (int c = 0; c < 4; ++c) {
                    const std::uint32_t v = (((p >> (8 * c)) & 0xFFu) * fade + 127u) / 255u +
                                            (((d >> (8 * c)) & 0xFFu) * inv + 127u) / 255u;
                    out |= std::min(v, 255u) << (8 * c);
                }
                d = out;
            }
        }
        return;
    }
    const float ratio = static_cast<float>(source_size) / static_cast<float>(dest);
    for (int dy = 0; dy < dest; ++dy) {
        const int py = y0 + dy;
        if (py < clip_y0_ || py >= clip_y1_) continue;
        const int sy0 = static_cast<int>(static_cast<float>(dy) * ratio);
        const int sy1 = std::max(sy0 + 1, static_cast<int>(static_cast<float>(dy + 1) * ratio));
        for (int dx = 0; dx < dest; ++dx) {
            const int pxx = x0 + dx;
            if (pxx < 0 || pxx >= width_) continue;
            const int sx0 = static_cast<int>(static_cast<float>(dx) * ratio);
            const int sx1 = std::max(sx0 + 1, static_cast<int>(static_cast<float>(dx + 1) * ratio));
            std::uint32_t sum[4] = {};
            int count = 0;
            for (int sy = sy0; sy < std::min(sy1, source_size); ++sy) {
                for (int sx = sx0; sx < std::min(sx1, source_size); ++sx) {
                    const std::uint32_t p = source[sy * source_size + sx];
                    for (int c = 0; c < 4; ++c) sum[c] += (p >> (8 * c)) & 0xFFu;
                    ++count;
                }
            }
            if (count == 0) continue;
            const std::uint32_t a = ((sum[3] / static_cast<std::uint32_t>(count)) * fade + 127u) / 255u;
            if (a == 0) continue;
            // Premultiplied source: dst = src + dst * (1 - a).
            std::uint32_t &d = (*px_)[static_cast<std::size_t>(py) * static_cast<std::size_t>(width_) + static_cast<std::size_t>(pxx)];
            const std::uint32_t inv = 255u - a;
            std::uint32_t out = 0;
            for (int c = 0; c < 4; ++c) {
                const std::uint32_t v = ((sum[c] / static_cast<std::uint32_t>(count)) * fade + 127u) / 255u +
                                        (((d >> (8 * c)) & 0xFFu) * inv + 127u) / 255u;
                out |= std::min(v, 255u) << (8 * c);
            }
            d = out;
        }
    }
}

void Painter::rect(float x, float y, float w, float h, Color c, float alpha) {
    const int x0 = std::max(0, static_cast<int>(std::lround(x * scale_))), x1 = std::min(width_, static_cast<int>(std::lround((x + w) * scale_)));
    const int y0 = std::max(clip_y0_, static_cast<int>(std::lround(y * scale_))), y1 = std::min(clip_y1_, static_cast<int>(std::lround((y + h) * scale_)));
    const std::uint32_t a = byte(std::min(alpha, 1.0f)), r = byte(c.r), g = byte(c.g), b = byte(c.b);
    for (int py = y0; py < y1; ++py) {
        std::uint32_t *row = px_->data() + static_cast<std::size_t>(py) * static_cast<std::size_t>(width_);
        for (int pxx = x0; pxx < x1; ++pxx) blend_px(row[pxx], r, g, b, a);
    }
}

float Painter::text(float x, float baseline, const std::string &str, float size, Color c, float alpha, bool bold,
                    float tracking) {
    if (!font_ok_) return 0.0f;
    const float s = scale_;
    const float pixel_size = size * s;
    const int passes = faux_bold(bold) ? 2 : 1;
    const std::uint32_t cr = byte(c.r), cg = byte(c.g), cb = byte(c.b);
    const float base = baseline * s;
    const int base_y = static_cast<int>(std::lround(base));
    const float track_px = tracking * s;
    const float start_pen = x * s;
    float final_pen = start_pen;
    for (int pass = 0; pass < passes; ++pass) {
        float pen = start_pen + static_cast<float>(pass) * 0.4f * s;
        for (std::size_t i = 0; i < str.size();) {
            const std::uint32_t cp = next_codepoint(str, i);
            const float fl = std::floor(pen);
            const Glyph &g = glyph(cp, pixel_size, pen - fl, bold);
            const int ox = static_cast<int>(fl) + g.x0, oy = base_y + g.y0;
            const int gy0 = std::max(0, clip_y0_ - oy);
            const int gy1 = std::min(g.h, clip_y1_ - oy);
            const int gx0 = std::max(0, -ox);
            const int gx1 = std::min(g.w, width_ - ox);
            for (int gy = gy0; gy < gy1; ++gy) {
                std::uint32_t *row = px_->data() + static_cast<std::size_t>(oy + gy) * static_cast<std::size_t>(width_);
                const unsigned char *bm = g.bitmap.data() + static_cast<std::size_t>(gy * g.w);
                for (int gx = gx0; gx < gx1; ++gx) {
                    const unsigned char v = bm[gx];
                    if (v != 0) {
                        const std::uint32_t a = byte(alpha * static_cast<float>(v) * (1.0f / 255.0f));
                        if (a != 0) blend_px(row[ox + gx], cr, cg, cb, a);
                    }
                }
            }
            pen += g.advance + track_px;
        }
        if (pass == 0) final_pen = pen;
    }
    return (final_pen - start_pen) / s + (faux_bold(bold) ? 0.4f : 0.0f);
}

std::string Painter::fit(const std::string &str, float size, float max_width) const {
    if (!font_ok_ || measure(str, size) <= max_width) return str;
    const float pixel_size = size * scale_;
    const float ellipsis = advance(0x2026, pixel_size, false);
    float width = 0.0f;
    std::size_t end = 0;
    for (std::size_t next = 0; next < str.size();) {
        width += advance(next_codepoint(str, next), pixel_size, false);
        if ((width + ellipsis) / scale_ > max_width) break;
        end = next;
    }
    return str.substr(0, end) + "…";
}

std::vector<std::string> Painter::wrap(const std::string &str, float size, float max_width) const {
    if (!font_ok_) return str.empty() ? std::vector<std::string>{} : std::vector<std::string>{str};
    std::vector<std::string> lines;
    std::size_t start = 0;
    while (start <= str.size()) {
        std::size_t end = str.find('\n', start);
        if (end == std::string::npos) end = str.size();
        const std::string para = str.substr(start, end - start);
        std::string line;
        std::size_t i = 0;
        while (i < para.size()) {
            std::size_t j = para.find(' ', i);
            if (j == std::string::npos) j = para.size();
            const std::string word = para.substr(i, j - i);
            const std::string candidate = line.empty() ? word : line + " " + word;
            if (measure(candidate, size) <= max_width) {
                line = candidate;
            } else if (measure(word, size) <= max_width) {
                lines.push_back(line);
                line = word;
            } else {
                // Too wide for any line (Japanese has no spaces): break it between characters.
                if (!line.empty()) line += ' ';
                for (std::size_t k = 0; k < word.size();) {
                    const std::size_t from = k;
                    next_codepoint(word, k);
                    const std::string ch = word.substr(from, k - from);
                    if (!line.empty() && measure(line + ch, size) > max_width) {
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

} // namespace mhf::overlay
