// Draws the native launcher's controls (gallery.cpp) and saves them as a PNG, to compare with the web launcher's
// screenshots by eye: launcher_ui_gallery <out.png> [scale].

#include "canvas.hpp"
#include "gallery.hpp"
#include "theme.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <vector>

namespace ui = mhf::launcher::ui;

int main(int argc, char **argv) {
    constexpr int kWidth = 1280, kHeight = 800;
    if (argc < 2) {
        std::fprintf(stderr, "usage: launcher_ui_gallery <out.png> [scale]\n");
        return 2;
    }
    const float scale = argc > 2 ? std::strtof(argv[2], nullptr) : 1.0f;
    const std::filesystem::path fonts = MHF_FONTS_DIR;
    ui::Canvas canvas({fonts / "sora", fonts / "manrope", fonts / "liberation-sans", fonts / "noto-sans-jp"});
    if (!canvas.fonts_ok()) {
        std::fprintf(stderr, "fonts not found in %s\n", MHF_FONTS_DIR);
        return 1;
    }
    ui::Ui u(canvas);
    ui::GalleryState state;
    ui::Layout layout;
    std::vector<std::uint32_t> px;
    const auto frame = [&](double now) {
        layout.clear();
        u.begin(now);
        ui::Box root;
        root.paint = [](ui::Canvas &c, const ui::Rect &r) { c.fill(r, 0, ui::theme::kGround); };
        ui::gallery(u, layout, layout.add(-1, root), state);
        layout.run({0, 0, kWidth, kHeight});
        u.finish(layout);
    };
    // Hover the Play button and focus the toggle from the pad.
    frame(0);
    for (int i = 0; i < layout.size(); ++i) {
        if (layout[i].target == ui::Ui::id_of("play")) u.pointer_move(layout[i].rect.x + 20, layout[i].rect.y + 20);
    }
    frame(0.01);
    while (u.focused() != ui::Ui::id_of("vsync") && u.focused() != ui::Ui::id_of("volume")) u.navigate(ui::Dir::Down);
    frame(3); // transitions finished
    const int pw = static_cast<int>(kWidth * scale), ph = static_cast<int>(kHeight * scale);
    canvas.begin(px, pw, ph, scale);
    ui::draw(layout, canvas);
    canvas.end();
    if (stbi_write_png(argv[1], pw, ph, 4, px.data(), pw * 4) == 0) {
        std::fprintf(stderr, "cannot write %s\n", argv[1]);
        return 1;
    }
    return 0;
}
