#include "gallery.hpp"

#include "theme.hpp"
#include "widgets.hpp"

#include <string>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

// A settings row: the label and its help on the left, the control on the right (.srow, .slabel).
int setting_row(Ui &u, Layout &l, int parent, const char *label, const char *help) {
    Box row;
    row.axis = Axis::Row;
    row.align = Align::Center;
    row.justify = Justify::SpaceBetween;
    row.gap = 20;
    row.padding = Insets(18, 0);
    row.wrap = true;
    row.paint_over = [](Canvas &c, const Rect &r) { c.fill({r.x, r.bottom() - 1, r.w, 1}, 0, kLine); };
    const int r = l.add(parent, row);
    Box lab;
    lab.gap = 4;
    lab.min_w = 200;
    lab.grow = 1;
    lab.basis = 0;
    const int b = l.add(r, lab);
    text(u, l, b, label, body(700, 16), kInk);
    paragraph(u, l, b, help, body(400, 13), kMute, 1.36f);
    return r;
}

} // namespace

void gallery(Ui &u, Layout &l, int parent, GalleryState &state) {
    bool &vsync = state.vsync;
    int &mode = state.mode;
    float &volume = state.volume;
    Box root;
    root.padding = Insets(40, 44);
    root.gap = 26;
    root.grow = 1;
    const int page = l.add(parent, root);

    Box cols;
    cols.axis = Axis::Row;
    cols.gap = 26;
    cols.align = Align::Start;
    const int split = l.add(page, cols);

    Box card;
    card.padding = Insets(26, 26, 8, 26);
    card.width = 640;
    const int c = glass(l, split, card);
    text(u, l, c, "Display", display(700, 18), kInk);
    toggle(u, l, setting_row(u, l, c, "VSync", "Waits for the display before each frame."), "vsync", vsync,
               [&] { vsync = !vsync; });
    segmented(u, l, setting_row(u, l, c, "Upscaler", "Draws fewer pixels and fills in the rest."), "mode",
                  {{"Off"}, {"FSR 4"}, {"Auto"}}, mode, [&](int i) { mode = i; }, false);
    slider(u, l, setting_row(u, l, c, "Music", "Background music volume."), "volume", volume, 0, 100, 1,
               [](float v) { return std::to_string(static_cast<int>(v)); }, [&](float v) { volume = v; });
    text_input(u, l, setting_row(u, l, c, "Name", "Shown to friends."), "name", state.name,
               [&state](std::string v) { state.name = std::move(v); }, [] {}, {.max_length = 16, .width = 240});
    const int keys = setting_row(u, l, c, "Attack", "The key for the pad's Triangle.");
    keycap(u, l, keys, "key", "Triangle", "I", false, false, [] {});

    Box side;
    side.gap = 18;
    side.align = Align::Start;
    const int s = l.add(split, side);
    Box row;
    row.axis = Axis::Row;
    row.gap = 12;
    row.align = Align::Center;
    const int r1 = l.add(s, row);
    play_button(u, l, r1, "play", "Play", [] {}, {.icon = Icon::Play});
    ghost_button(u, l, r1, "ghost", "Game settings", [] {}, {.icon = Icon::Sliders, .icon_size = 18});
    const int r2 = l.add(s, row);
    ghost_button(u, l, r2, "friends", "Friends", [] {}, {.icon = Icon::Friends, .icon_size = 18}, GhostSize::Top);
    ghost_button(u, l, r2, "update", "Update now", [] {}, {}, GhostSize::Mid);
    copy_button(u, l, r2, "copy", "Copy", [] {});
    const int r3 = l.add(s, row);
    chip(u, l, r3, "FUComplete", false);
    chip(u, l, r3, "Not verified", true, Icon::Alert);
    soon(u, l, r3, "Soon");
    dot(u, l, r3);
    avatar(u, l, r3, "H", true);
    const int r4 = l.add(s, row);
    play_button(u, l, r4, "small", "Add a game", [] {}, {.icon = Icon::Plus, .icon_size = 18}, PlaySize::Small);
    play_button(u, l, r4, "off", "Play", [] {}, {.disabled = true}, PlaySize::Small);
    Box n;
    n.width = 520;
    const int nb = notice(l, s, n);
    icon(l, nb, Icon::Alert, 18, kWarn);
    paragraph(u, l, nb, "This copy has not been verified. It may not start.", body(400, 14), kInk2, 1.4f);
    const int r5 = l.add(s, row);
    progress(u, l, r5, "bar", 0.62f, 300);
    toast(u, l, r5, "Copied", true);
    const int r6 = l.add(s, row);
    ring(u, l, r6);
    icon(l, badge_big(l, r6, false), Icon::Check, 52, kOnAccent, 2.6f);
    Box steps;
    steps.gap = 12;
    const int st = l.add(r6, steps);
    step(u, l, st, "s1", "Reading the disc", StepState::Done);
    step(u, l, st, "s2", "Checking it", StepState::Now);
    step(u, l, st, "s3", "Done", StepState::Todo);

    Box rail;
    rail.axis = Axis::Row;
    rail.gap = 14;
    const int rl = l.add(page, rail);
    rail_button(u, l, rl, "r.home", Icon::Home, "Home", false, [] {});
    rail_button(u, l, rl, "r.lib", Icon::Library, "Library", false, [] {});
    rail_button(u, l, rl, "r.set", Icon::Sliders, "Settings", true, [] {});
    const int menu = l.add(rl, [] {
        Box m;
        m.width = 220;
        m.padding = 6;
        m.paint = [](Canvas &c, const Rect &r) { c.fill(r, 16, hex(0x161411, 0.96f)); };
        return m;
    }());
    menu_item(u, l, menu, "m1", "Back up identity", [] {});
    menu_item(u, l, menu, "m2", "Restore identity", [] {});
}

} // namespace mhf::launcher::ui
