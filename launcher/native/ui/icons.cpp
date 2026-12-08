#include "icons.hpp"

#include <array>

namespace mhf::launcher::ui {

namespace {

constexpr std::size_t kIcons = static_cast<std::size_t>(Icon::Folder) + 1;

// The web launcher's icons.tsx, element for element.
Path build(Icon icon) {
    Path p;
    switch (icon) {
    case Icon::Home: p.add("M3 11 12 4l9 7"), p.add("M5 10v10h14V10"); break;
    case Icon::Library:
        p.add_rect(3, 3, 7, 7, 2), p.add_rect(14, 3, 7, 7, 2), p.add_rect(3, 14, 7, 7, 2), p.add_rect(14, 14, 7, 7, 2);
        break;
    case Icon::Friends:
        p.add_circle(9, 8, 3.5f);
        p.add("M2.5 20c.8-3.6 3.4-5.5 6.5-5.5s5.7 1.9 6.5 5.5"), p.add("M16 4.5a3.5 3.5 0 0 1 0 7"),
            p.add("M18 14.8c1.9.7 3.1 2.4 3.5 5.2");
        break;
    case Icon::Sliders: p.add("M4 7h10M18 7h2M4 17h4M12 17h8"), p.add_circle(16, 7, 2), p.add_circle(10, 17, 2); break;
    case Icon::Play: p.add("M7 4.5v15a1 1 0 0 0 1.5.86l12.5-7.5a1 1 0 0 0 0-1.72L8.5 3.64A1 1 0 0 0 7 4.5Z"); break;
    case Icon::Check: p.add("M5 12l5 5L20 7"); break;
    case Icon::Copy: p.add_rect(9, 9, 11, 11, 2.5f), p.add("M5 15V6a2 2 0 0 1 2-2h9"); break;
    case Icon::Chevron: p.add("M6 9l6 6 6-6"); break;
    case Icon::Plus: p.add("M12 5v14M5 12h14"); break;
    case Icon::Close: p.add("M6 6l12 12M18 6 6 18"); break;
    case Icon::Alert: p.add("M12 3 2 20h20L12 3Z"), p.add("M12 10v4M12 17.5v.01"); break;
    case Icon::Folder: p.add("M3 7a2 2 0 0 1 2-2h4l2 2h8a2 2 0 0 1 2 2v8a2 2 0 0 1-2 2H5a2 2 0 0 1-2-2V7Z"); break;
    }
    return p;
}

const Path &path_of(Icon icon) {
    static const std::array<Path, kIcons> paths = [] {
        std::array<Path, kIcons> all;
        for (std::size_t i = 0; i < kIcons; ++i) all[i] = build(static_cast<Icon>(i));
        return all;
    }();
    return paths[static_cast<std::size_t>(icon)];
}

} // namespace

IconStyle icon_default(Icon icon) {
    switch (icon) {
    case Icon::Home:
    case Icon::Library:
    case Icon::Friends:
    case Icon::Sliders: return {22, 2};
    case Icon::Play: return {22, 0};
    case Icon::Check: return {14, 3};
    case Icon::Copy: return {16, 2};
    case Icon::Chevron: return {16, 2.4f};
    case Icon::Plus: return {26, 2.4f};
    case Icon::Close: return {20, 2.2f};
    case Icon::Alert: return {18, 2.2f};
    case Icon::Folder: return {18, 2};
    }
    return {22, 2};
}

void draw_icon(Canvas &canvas, Icon icon, float x, float y, float size, Rgba color, float width, float opacity,
               float rotate_deg) {
    const float scale = size / 24.0f;
    const Path turned = rotate_deg != 0.0f ? path_of(icon).rotated(rotate_deg, 12, 12) : Path{};
    const Path &path = rotate_deg != 0.0f ? turned : path_of(icon);
    if (icon == Icon::Play) return canvas.fill_path(path, x, y, scale, color, opacity);
    canvas.stroke_path(path, x, y, scale, width > 0 ? width : icon_default(icon).width, color, opacity);
}

} // namespace mhf::launcher::ui
