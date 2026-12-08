// Draws the native launcher's controls on one page and saves it as a PNG, to compare with the web launcher's
// screenshots by eye: launcher_ui_gallery <out.png> [scale].

#include "canvas.hpp"
#include "layout.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include "widgets.hpp"

#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <filesystem>
#include <cstdlib>
#include <string>
#include <vector>

namespace ui = mhf::launcher::ui;
using namespace ui::theme;

namespace {

constexpr int kWidth = 1280, kHeight = 800;

// A settings row: the label and its help on the left, the control on the right (.srow, .slabel).
int setting_row(ui::Ui &u, ui::Layout &l, int parent, const char *label, const char *help) {
    ui::Box row;
    row.axis = ui::Axis::Row;
    row.align = ui::Align::Center;
    row.justify = ui::Justify::SpaceBetween;
    row.gap = 20;
    row.padding = ui::Insets(18, 0);
    row.wrap = true;
    row.paint_over = [](ui::Canvas &c, const ui::Rect &r) { c.fill({r.x, r.bottom() - 1, r.w, 1}, 0, kLine); };
    const int r = l.add(parent, row);
    ui::Box lab;
    lab.gap = 4;
    lab.min_w = 200;
    lab.grow = 1;
    lab.basis = 0;
    const int b = l.add(r, lab);
    ui::text(u, l, b, label, body(700, 16), kInk);
    ui::paragraph(u, l, b, help, body(400, 13), kMute, 1.36f);
    return r;
}

void build(ui::Ui &u, ui::Layout &l, bool &vsync, int &mode, float &volume) {
    ui::Box root;
    root.padding = ui::Insets(40, 44);
    root.gap = 26;
    root.paint = [](ui::Canvas &c, const ui::Rect &r) { c.fill(r, 0, kGround); };
    const int page = l.add(-1, root);

    ui::Box cols;
    cols.axis = ui::Axis::Row;
    cols.gap = 26;
    cols.align = ui::Align::Start;
    const int split = l.add(page, cols);

    ui::Box card;
    card.padding = ui::Insets(26, 26, 8, 26);
    card.width = 640;
    const int c = ui::glass(l, split, card);
    ui::text(u, l, c, "Display", display(700, 18), kInk);
    ui::toggle(u, l, setting_row(u, l, c, "VSync", "Waits for the display before each frame."), "vsync", vsync,
               [&] { vsync = !vsync; });
    ui::segmented(u, l, setting_row(u, l, c, "Upscaler", "Draws fewer pixels and fills in the rest."), "mode",
                  {{"Off"}, {"FSR 4"}, {"Auto"}}, mode, [&](int i) { mode = i; }, false);
    ui::slider(u, l, setting_row(u, l, c, "Music", "Background music volume."), "volume", volume, 0, 100, 1,
               [](float v) { return std::to_string(static_cast<int>(v)); }, [&](float v) { volume = v; });
    const int keys = setting_row(u, l, c, "Attack", "The key for the pad's Triangle.");
    ui::keycap(u, l, keys, "key", "Triangle", "I", false, false, [] {});

    ui::Box side;
    side.gap = 18;
    side.align = ui::Align::Start;
    const int s = l.add(split, side);
    ui::Box row;
    row.axis = ui::Axis::Row;
    row.gap = 12;
    row.align = ui::Align::Center;
    const int r1 = l.add(s, row);
    ui::play_button(u, l, r1, "play", "Play", [] {}, {.icon = ui::Icon::Play});
    ui::ghost_button(u, l, r1, "ghost", "Game settings", [] {}, {.icon = ui::Icon::Sliders, .icon_size = 18});
    const int r2 = l.add(s, row);
    ui::ghost_button(u, l, r2, "friends", "Friends", [] {}, {.icon = ui::Icon::Friends, .icon_size = 18}, ui::GhostSize::Top);
    ui::ghost_button(u, l, r2, "update", "Update now", [] {}, {}, ui::GhostSize::Mid);
    ui::copy_button(u, l, r2, "copy", "Copy", [] {});
    const int r3 = l.add(s, row);
    ui::chip(u, l, r3, "FUComplete", false);
    ui::chip(u, l, r3, "Not verified", true, ui::Icon::Alert);
    ui::soon(u, l, r3, "Soon");
    ui::dot(u, l, r3);
    ui::avatar(u, l, r3, "H", true);
    const int r4 = l.add(s, row);
    ui::play_button(u, l, r4, "small", "Add a game", [] {}, {.icon = ui::Icon::Plus, .icon_size = 18}, ui::PlaySize::Small);
    ui::play_button(u, l, r4, "off", "Play", [] {}, {.disabled = true}, ui::PlaySize::Small);
    ui::Box n;
    n.width = 520;
    const int nb = ui::notice(l, s, n);
    ui::icon(l, nb, ui::Icon::Alert, 18, kWarn);
    ui::paragraph(u, l, nb, "This copy has not been verified. It may not start.", body(400, 14), kInk2, 1.4f);
    const int r5 = l.add(s, row);
    ui::progress(u, l, r5, "bar", 0.62f, 300);
    ui::toast(u, l, r5, "Copied", true);
    const int r6 = l.add(s, row);
    ui::ring(u, l, r6);
    ui::icon(l, ui::badge_big(l, r6, false), ui::Icon::Check, 52, kOnAccent, 2.6f);
    ui::Box steps;
    steps.gap = 12;
    const int st = l.add(r6, steps);
    ui::step(u, l, st, "s1", "Reading the disc", ui::StepState::Done);
    ui::step(u, l, st, "s2", "Checking it", ui::StepState::Now);
    ui::step(u, l, st, "s3", "Done", ui::StepState::Todo);

    ui::Box rail;
    rail.axis = ui::Axis::Row;
    rail.gap = 14;
    const int rl = l.add(page, rail);
    ui::rail_button(u, l, rl, "r.home", ui::Icon::Home, "Home", false, [] {});
    ui::rail_button(u, l, rl, "r.lib", ui::Icon::Library, "Library", false, [] {});
    ui::rail_button(u, l, rl, "r.set", ui::Icon::Sliders, "Settings", true, [] {});
    const int menu = l.add(rl, [] {
        ui::Box m;
        m.width = 220;
        m.padding = 6;
        m.paint = [](ui::Canvas &c, const ui::Rect &r) { c.fill(r, 16, ui::hex(0x161411, 0.96f)); };
        return m;
    }());
    ui::menu_item(u, l, menu, "m1", "Back up identity", [] {});
    ui::menu_item(u, l, menu, "m2", "Restore identity", [] {});
}

} // namespace

int main(int argc, char **argv) {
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
    bool vsync = true;
    int mode = 1;
    float volume = 70;
    ui::Layout layout;
    std::vector<std::uint32_t> px;
    const auto frame = [&](double now) {
        layout.clear();
        u.begin(now);
        build(u, layout, vsync, mode, volume);
        layout.run({0, 0, kWidth, kHeight});
        u.finish(layout);
    };
    // Hover the Play button, the rail's Home and the first menu item; focus the toggle from the pad.
    frame(0);
    const auto find = [&](const char *key) {
        for (int i = 0; i < layout.size(); ++i)
            if (layout[i].target == ui::Ui::id_of(key)) return layout[i].rect;
        return ui::Rect{};
    };
    const ui::Rect play = find("play");
    u.pointer_move(play.x + 20, play.y + 20);
    frame(0.01);
    while (u.focused() != ui::Ui::id_of("vsync")) {
        u.navigate(ui::Dir::Down);
        if (u.focused() == ui::Ui::id_of("volume")) break;
    }
    frame(0.5);
    frame(3); // transitions finished (the sheen mid-way is not interesting)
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
