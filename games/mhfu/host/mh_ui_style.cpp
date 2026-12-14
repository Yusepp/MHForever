#include "mh_ui_style.hpp"

#include <algorithm>
#include <vector>

namespace mhf::mhfu {

void draw_rect_border(mhf::overlay::Painter &painter, float x, float y, float w, float h, float thickness,
                      mhf::overlay::Color color, float alpha) {
    painter.rect(x, y, w, thickness, color, alpha);
    painter.rect(x, y + h - thickness, w, thickness, color, alpha);
    painter.rect(x, y, thickness, h, color, alpha);
    painter.rect(x + w - thickness, y, thickness, h, color, alpha);
}

// Draws MHFU's signature translucent charcoal window with notched antique-brass borders and 4 corner clasps.
void draw_mh_window(mhf::overlay::Painter &painter, float x, float y, float w, float h, float bg_alpha) {
    // Smoked translucent interior
    painter.rect(x + 2.0f, y + 2.0f, w - 4.0f, h - 4.0f, kMhPanelBg, bg_alpha);

    // Outer dark ink outline, antique-brass rails, and inner dark hairline.
    draw_rect_border(painter, x, y, w, h, 1.0f, kMhFrameInk, 0.96f);
    draw_rect_border(painter, x + 1.0f, y + 1.0f, w - 2.0f, h - 2.0f, 2.0f, kMhBrassLight, 0.96f);
    draw_rect_border(painter, x + 3.0f, y + 3.0f, w - 6.0f, h - 6.0f, 0.75f, kMhFrameInk, 0.92f);

    // Repeating dark square notches along all 4 rails (iconic MHFU riveted border)
    constexpr float kStep = 6.5f;
    for (float nx = x + 6.5f; nx < x + w - 8.5f; nx += kStep) {
        painter.rect(nx, y + 1.0f, 2.2f, 2.0f, kMhFrameInk, 0.90f);
        painter.rect(nx, y + h - 3.0f, 2.2f, 2.0f, kMhFrameInk, 0.90f);
    }
    for (float ny = y + 6.5f; ny < y + h - 8.5f; ny += kStep) {
        painter.rect(x + 1.0f, ny, 2.0f, 2.2f, kMhFrameInk, 0.90f);
        painter.rect(x + w - 3.0f, ny, 2.0f, 2.2f, kMhFrameInk, 0.90f);
    }

    // 4-corner square brass clasps
    auto draw_clasp = [&](float cx, float cy) {
        painter.rect(cx, cy, 4.6f, 4.6f, kMhFrameInk, 0.98f);
        painter.rect(cx + 0.7f, cy + 0.7f, 3.2f, 3.2f, kMhBrassLight, 0.98f);
        painter.rect(cx + 1.6f, cy + 1.6f, 1.4f, 1.4f, kMhBrassDark, 0.98f);
    };
    draw_clasp(x - 0.5f, y - 0.5f);
    draw_clasp(x + w - 4.1f, y - 0.5f);
    draw_clasp(x - 0.5f, y + h - 4.1f);
    draw_clasp(x + w - 4.1f, y + h - 4.1f);
}

// Draws MHFU's dark forest-green prompt ribbon with geometric tribal right-end cap and optional hold fill.
void draw_mh_ribbon(mhf::overlay::Painter &painter, float x, float y, float w, float h, float progress) {
    painter.rect(x, y, w, h, kMhRibbonBg, 0.92f);
    painter.rect(x, y, w, 0.85f, kMhRibbonEdge, 0.92f);
    painter.rect(x, y + h - 0.85f, w, 0.85f, kMhRibbonEdge, 0.92f);
    painter.rect(x, y, 0.85f, h, kMhRibbonEdge, 0.92f);

    if (progress > 0.001f) {
        const float fw = std::clamp(progress, 0.0f, 1.0f) * (w - 14.0f);
        painter.rect(x + 1.0f, y + 1.0f, fw, h - 2.0f, kMhSelectGreen, 0.88f);
    }

    // Geometric tribal motif on the right edge (matching Pokke House / Smithy green bars)
    const float tx = x + w - 12.0f;
    painter.rect(tx, y + 1.5f, 1.2f, h - 3.0f, kMhRibbonTribal, 0.90f);
    painter.rect(tx + 2.5f, y + 2.2f, 7.0f, 1.2f, kMhRibbonTribal, 0.90f);
    painter.rect(tx + 2.5f, y + h - 3.4f, 7.0f, 1.2f, kMhRibbonTribal, 0.90f);
    painter.rect(tx + 5.2f, y + 4.5f, 3.2f, h - 9.0f, kMhRibbonTribal, 0.85f);
    painter.rect(x + w - 1.5f, y + 3.0f, 1.5f, h - 6.0f, kMhRibbonEdge, 0.78f);
}

// Draws MHFU's iconic emerald-green horizontal selection glow (strong on the left, fading right).
void draw_mh_select_bar(mhf::overlay::Painter &painter, float x, float y, float w, float h) {
    constexpr int kBands = 14;
    const float bw = w / static_cast<float>(kBands);
    for (int i = 0; i < kBands; ++i) {
        const float t = static_cast<float>(i) / static_cast<float>(kBands - 1);
        const float alpha = 0.86f * (1.0f - 0.72f * t * t);
        painter.rect(x + static_cast<float>(i) * bw, y, bw + 0.35f, h, kMhSelectGreen, alpha);
    }
    painter.rect(x, y, w, 0.65f, kMhArrowGreen, 0.55f);
    painter.rect(x, y + h - 0.65f, w, 0.65f, kMhArrowGreen, 0.45f);
}

// Draws a PSP-style dark keycap ("SELECT", "L1", "R1") or colored PlayStation face-button badge ("O", "△", "X").
void draw_ps_button(mhf::overlay::Painter &painter, float x, float y, float w, float h, const std::string &label,
                    mhf::overlay::Color fg, bool round_badge) {
    const float rad = round_badge ? h * 0.5f : 1.8f;
    painter.rrect(x, y, w, h, rad, kBtnCapBg, 0.96f);
    painter.rrect(x, y, w, h, rad, round_badge ? fg : kBtnCapBorder, 0.92f, 0.8f);
    const float fsize = round_badge ? 6.8f : 5.8f;
    const float tw = painter.font_ok() ? painter.measure(label, fsize, true, 0.15f) : w * 0.6f;
    painter.text(x + (w - tw) * 0.5f, y + h * 0.74f, label, fsize, fg, 0.98f, true, 0.15f);
}

// MHFU authentic rarity color palette (0-based rarity 0..9 -> Rare 1..10).
mhf::overlay::Color rarity_color(std::uint8_t rarity) noexcept {
    switch (rarity) {
        case 0u:
        case 1u:
        case 2u: return {0.95f, 0.95f, 0.93f}; // Rare 1-3: White / Light Gray
        case 3u: return {0.34f, 0.88f, 0.44f}; // Rare 4: Green
        case 4u: return {0.96f, 0.52f, 0.78f}; // Rare 5: Pink
        case 5u: return {0.36f, 0.64f, 0.98f}; // Rare 6: Blue
        case 6u: return {0.96f, 0.58f, 0.24f}; // Rare 7: Orange
        case 7u: return {0.94f, 0.30f, 0.30f}; // Rare 8: Red
        case 8u: return {0.96f, 0.88f, 0.30f}; // Rare 9: Yellow
        default: return {0.74f, 0.40f, 0.96f}; // Rare 10: Purple
    }
}

// Draws a premultiplied RGBA sprite tinted by `tint` while keeping alpha and dark outlines crisp.
void draw_tinted_icon(mhf::overlay::Painter &painter, float x, float y, float draw_size,
                      const LoadoutSprite &sprite, mhf::overlay::Color tint, float opacity) {
    if (!sprite.valid()) return;
    if (tint.r >= 0.94f && tint.g >= 0.94f && tint.b >= 0.92f) {
        painter.image(x, y, draw_size, sprite.pixels->data(), sprite.size, opacity);
        return;
    }
    const auto &src = *sprite.pixels;
    thread_local std::vector<std::uint32_t> tinted;
    tinted.assign(src.size(), 0u);
    for (std::size_t i = 0; i < src.size(); ++i) {
        const std::uint32_t px = src[i];
        const std::uint32_t a = (px >> 24u) & 0xFFu;
        if (a == 0u) continue;
        const std::uint32_t r = static_cast<std::uint32_t>(std::clamp(static_cast<float>(px & 0xFFu) * tint.r, 0.0f, 255.0f));
        const std::uint32_t g = static_cast<std::uint32_t>(std::clamp(static_cast<float>((px >> 8u) & 0xFFu) * tint.g, 0.0f, 255.0f));
        const std::uint32_t b = static_cast<std::uint32_t>(std::clamp(static_cast<float>((px >> 16u) & 0xFFu) * tint.b, 0.0f, 255.0f));
        tinted[i] = r | (g << 8u) | (b << 16u) | (a << 24u);
    }
    painter.image(x, y, draw_size, tinted.data(), sprite.size, opacity);
}


std::string fit_text(mhf::overlay::Painter &painter, std::string text, float fsize, float max_w) {
    if (!painter.font_ok() || max_w <= 8.0f || painter.measure(text, fsize, false) <= max_w) return text;
    while (text.size() > 2u) {
        // Pop one UTF-8 codepoint at a time so we never split a multibyte character.
        do {
            text.pop_back();
        } while (!text.empty() && (static_cast<unsigned char>(text.back()) & 0xC0u) == 0x80u);
        if (painter.measure(text + "..", fsize, false) <= max_w) return text + "..";
    }
    return text;
}

} // namespace mhf::mhfu
