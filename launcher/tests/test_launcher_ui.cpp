// The native launcher's drawing, without a window: what it draws must match the web launcher's CSS.

#include "anim.hpp"
#include "background.hpp"
#include "canvas.hpp"
#include "focus.hpp"
#include "icons.hpp"
#include "layout.hpp"
#include "theme.hpp"
#include "ui.hpp"
#include "widgets.hpp"
#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using mhf::launcher::ui::Background;
using mhf::launcher::ui::drift_at;
namespace ui = mhf::launcher::ui;

bool near(float a, float b) { return std::fabs(a - b) < 1e-3f; }

// @keyframes drift: still at 0 s, the 50 % keyframe at 11 s, the last at 22 s, then backwards (alternate).
void test_drift() {
    const auto d0 = drift_at(0.0), d11 = drift_at(11.0), d22 = drift_at(22.0), d33 = drift_at(33.0), d44 = drift_at(44.0);
    MHF_CHECK(near(d0.dx, 0.0f) && near(d0.dy, 0.0f) && near(d0.scale, 1.0f));
    MHF_CHECK(near(d11.dx, -0.03f) && near(d11.dy, 0.02f) && near(d11.scale, 1.06f));
    MHF_CHECK(near(d22.dx, 0.02f) && near(d22.dy, -0.02f) && near(d22.scale, 1.02f));
    MHF_CHECK(near(d33.dx, d11.dx) && near(d33.scale, d11.scale));
    MHF_CHECK(near(d44.dx, 0.0f) && near(d44.scale, 1.0f));
    // ease-in-out: slow at the ends, so a quarter of the way in time is less than a quarter of the way.
    MHF_CHECK(drift_at(2.75).dx > -0.0075f && drift_at(2.75).dx < 0.0f);
}

// The first glow at its centre: rgba(242, 165, 65, 0.2), premultiplied; and nothing far from every glow.
void test_aurora() {
    constexpr int w = 100, h = 100;
    const auto px = Background::aurora_pixels(w, h);
    const std::uint32_t centre = px[static_cast<std::size_t>(25 * w + 20)]; // the pixel at 20 %, 25 %
    MHF_CHECK((centre >> 24u) >= 49u && (centre >> 24u) <= 51u);
    MHF_CHECK((centre & 0xFFu) >= 47u && (centre & 0xFFu) <= 49u); // 242 * 0.2 ~ 48
    MHF_CHECK(px[static_cast<std::size_t>(50 * w + 50)] == 0u);  // the middle is clear
}

std::uint32_t at(const std::vector<std::uint32_t> &px, int w, int x, int y) {
    return px[static_cast<std::size_t>(y) * static_cast<std::size_t>(w) + static_cast<std::size_t>(x)];
}
unsigned channel(std::uint32_t p, int c) { return (p >> (8 * c)) & 0xFFu; }

ui::Canvas make_canvas() {
    const std::filesystem::path fonts = MHF_FONTS_DIR;
    return ui::Canvas({fonts / "sora", fonts / "manrope", fonts / "liberation-sans"});
}

// Boxes: a square fill covers whole pixels exactly, a rounded corner partly, a border leaves the inside alone.
void test_shapes() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 20, 20, 1.0f);
    canvas.fill({1, 1, 2, 2}, 0, ui::hex(0xff0000));
    MHF_CHECK(at(px, 20, 1, 1) == 0xFF0000FFu && at(px, 20, 2, 2) == 0xFF0000FFu);
    MHF_CHECK(at(px, 20, 0, 0) == 0u && at(px, 20, 3, 3) == 0u);
    canvas.fill({4, 4, 12, 12}, 4, ui::hex(0xffffff));
    const unsigned corner = channel(at(px, 20, 4, 4), 3), edge = channel(at(px, 20, 10, 4), 3);
    MHF_CHECK(corner < 40u && edge == 255u && channel(at(px, 20, 10, 10), 3) == 255u);
    canvas.begin(px, 20, 20, 1.0f);
    canvas.stroke({2, 2, 16, 16}, 4, 1, ui::hex(0x00ff00, 0.5f));
    MHF_CHECK(channel(at(px, 20, 10, 2), 3) == 128u && channel(at(px, 20, 10, 2), 1) == 128u); // premultiplied
    MHF_CHECK(at(px, 20, 10, 10) == 0u && at(px, 20, 10, 3) == 0u);
    // At twice the scale, the same box covers twice the pixels.
    canvas.begin(px, 20, 20, 2.0f);
    canvas.fill({1, 1, 2, 2}, 0, ui::hex(0x0000ff));
    MHF_CHECK(at(px, 20, 2, 2) == 0xFFFF0000u && at(px, 20, 5, 5) == 0xFFFF0000u && at(px, 20, 6, 6) == 0u);
}

// CSS gradients: linear 180deg runs top to bottom; a radial one is its first stop at its centre.
void test_gradients() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 10, 100, 1.0f);
    canvas.fill({0, 0, 10, 100}, 0, ui::Paint::linear(180, {{ui::hex(0x000000), 0}, {ui::hex(0xffffff), 1}}));
    MHF_CHECK(channel(at(px, 10, 5, 0), 0) <= 3u && channel(at(px, 10, 5, 99), 0) >= 252u);
    MHF_CHECK(channel(at(px, 10, 5, 50), 0) >= 125u && channel(at(px, 10, 5, 50), 0) <= 131u);
    canvas.fill({0, 0, 10, 100}, 0, ui::Paint::linear(90, {{ui::hex(0xff0000), 0}, {ui::hex(0x0000ff), 1}}));
    MHF_CHECK(channel(at(px, 10, 0, 50), 0) > 200u && channel(at(px, 10, 9, 50), 2) > 200u);
    canvas.begin(px, 100, 100, 1.0f);
    canvas.fill({0, 0, 100, 100}, 0,
                ui::Paint::radial(0.2f, 0.3f, 0.4f, 0.4f, {{ui::hex(0xffffff, 1.0f), 0}, {ui::hex(0xffffff, 0.0f), 0.7f}}));
    MHF_CHECK(channel(at(px, 100, 20, 30), 3) >= 240u && at(px, 100, 90, 90) == 0u);
}

// box-shadow: blurred outside the box, never under it; an inset one is an edge inside it.
void test_shadows() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 60, 60, 1.0f);
    canvas.shadow({20, 20, 20, 20}, 4, {0, 10, 10, 0, ui::hex(0x000000, 1.0f)});
    MHF_CHECK(at(px, 60, 30, 30) == 0u);                 // under the box
    MHF_CHECK(channel(at(px, 60, 30, 42), 3) > 100u);     // below it, where it is cast
    MHF_CHECK(channel(at(px, 60, 30, 17), 3) < channel(at(px, 60, 30, 42), 3));
    MHF_CHECK(at(px, 60, 30, 2) == 0u);                   // beyond three sigmas
    canvas.begin(px, 60, 60, 1.0f);
    canvas.inset_shadow({10, 10, 40, 40}, 8, {0, 1, 0, 0, ui::hex(0xffffff, 1.0f)});
    MHF_CHECK(channel(at(px, 60, 30, 10), 3) == 255u && at(px, 60, 30, 11) == 0u && at(px, 60, 30, 30) == 0u);
}

// Clips: a rounded one cuts the corners off what is drawn inside it, and popping it lifts it.
void test_clips() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 40, 40, 1.0f);
    canvas.push_clip({0, 0, 40, 40}, 12);
    canvas.push_clip({0, 0, 30, 40});
    canvas.fill({0, 0, 40, 40}, 0, ui::hex(0xffffff));
    MHF_CHECK(at(px, 40, 0, 0) == 0u && channel(at(px, 40, 20, 20), 3) == 255u && at(px, 40, 35, 20) == 0u);
    canvas.pop_clip();
    canvas.pop_clip();
    canvas.fill({0, 0, 2, 2}, 0, ui::hex(0xffffff));
    MHF_CHECK(channel(at(px, 40, 0, 0), 3) == 255u);
    // An image grown into a box keeps its colours.
    const std::vector<std::uint32_t> image(4, 0xFF00FF00u);
    canvas.image({10, 10, 8, 8}, image.data(), 2, 2);
    MHF_CHECK(at(px, 40, 14, 14) == 0xFF00FF00u);
}

// Text: Sora and Manrope by weight (500 in Sora is its 400), kerning, letter spacing, ellipsis and wrapping.
void test_text() {
    ui::Canvas canvas = make_canvas();
    MHF_CHECK(canvas.fonts_ok());
    const ui::Font sora{ui::Family::Display, 400, 20};
    ui::Font sora500 = sora, sora800 = sora, tracked = sora;
    sora500.weight = 500;
    sora800.weight = 800;
    tracked.tracking = 2;
    MHF_CHECK(canvas.measure("Hunter", sora) == canvas.measure("Hunter", sora500));
    MHF_CHECK(canvas.measure("Hunter", sora800) > canvas.measure("Hunter", sora));
    MHF_CHECK(std::fabs(canvas.measure("Hunter", tracked) - canvas.measure("Hunter", sora) - 12.0f) < 1e-3f);
    MHF_CHECK(canvas.measure("AV", sora) < canvas.measure("A", sora) + canvas.measure("V", sora)); // GPOS kerning
    const ui::LineMetrics m = canvas.metrics(sora);
    MHF_CHECK(m.ascent > 10 && m.descent > 0 && m.ascent < 30);
    const std::string fitted = canvas.fit("A rather long title for the box", sora, 120);
    MHF_CHECK(fitted.ends_with("\xE2\x80\xA6") && canvas.measure(fitted, sora) <= 120.0f);
    const auto lines = canvas.wrap("One two three four five six", sora, 100);
    MHF_CHECK(lines.size() >= 2);
    for (const auto &line : lines) MHF_CHECK(canvas.measure(line, sora) <= 100.0f);
    std::vector<std::uint32_t> px;
    canvas.begin(px, 100, 40, 1.0f);
    const float w = canvas.text(4, 28, "Hunter", sora, ui::hex(0xffffff));
    MHF_CHECK(std::fabs(w - canvas.measure("Hunter", sora)) < 0.01f);
    int lit = 0;
    for (std::uint32_t p : px) lit += p != 0u;
    MHF_CHECK(lit > 50);
    MHF_CHECK(ui::upper("Room 3: ok") == "ROOM 3: OK");
}


// Motion: CSS curves end where they should and overshoot where --spring does; springs settle, keep their velocity
// when retargeted, and reduce motion jumps.
void test_anim() {
    MHF_CHECK(ui::kEase(0.0f) == 0.0f && ui::kEase(1.0f) == 1.0f);
    MHF_CHECK(std::fabs(ui::kLinear(0.3f) - 0.3f) < 1e-4f);
    MHF_CHECK(std::fabs(ui::kEaseInOut(0.5f) - 0.5f) < 1e-3f);
    MHF_CHECK(ui::kEase(0.5f) > 0.85f); // fast out, long settle
    float peak = 0.0f;
    for (int i = 0; i <= 100; ++i) peak = std::max(peak, ui::kSpringCurve(static_cast<float>(i) / 100.0f));
    MHF_CHECK(peak > 1.05f && peak < 1.15f);

    ui::Tween fade(0.0f, 0.2, ui::kLinear);
    fade.set(1.0f, 10.0);
    MHF_CHECK(std::fabs(fade.value(10.1) - 0.5f) < 1e-3f && fade.moving(10.1) && !fade.moving(10.3) && fade.value(10.3) == 1.0f);
    fade.set(0.0f, 10.1); // from where it is
    MHF_CHECK(std::fabs(fade.value(10.1) - 0.5f) < 1e-3f && std::fabs(fade.value(10.2) - 0.25f) < 1e-3f);

    // The badge's spring: stiffness 260, damping 15 overshoots, then rests on the target.
    ui::Spring badge(0.4f, 260, 15);
    badge.set(1.0f, 0.0);
    float top = 0.0f;
    for (int i = 0; i < 200; ++i) top = std::max(top, badge.value(i / 100.0));
    MHF_CHECK(top > 1.05f && badge.moving(0.1) && !badge.moving(5.0) && badge.value(5.0) == 1.0f);
    // The rail's pill (420, 32) retargeted mid-way keeps moving the way it was going.
    ui::Spring pill(0.0f, 420, 32);
    pill.set(100.0f, 0.0);
    const float v = pill.velocity(0.05), x = pill.value(0.05);
    pill.set(0.0f, 0.05);
    MHF_CHECK(std::fabs(pill.value(0.05) - x) < 1e-3f && std::fabs(pill.velocity(0.05) - v) < 1.0f && v > 0.0f);
    MHF_CHECK(pill.value(0.06) > x); // still going up for a moment

    ui::set_reduced_motion(true);
    ui::Spring jump(0.0f, 300, 34);
    jump.set(5.0f, 0.0);
    MHF_CHECK(jump.value(0.0) == 5.0f && !jump.moving(0.0));
    ui::set_reduced_motion(false);
}


// A stand-in for text: 10 px a character, 20 px a line, wrapping at spaces; baseline 15 px into the line.
ui::Box words(std::string text, float baseline = 15.0f) {
    ui::Box b;
    b.measure = [text = std::move(text), baseline](float max_width) {
        float line = 0, widest = 0;
        int lines = 1;
        std::size_t start = 0;
        while (start <= text.size()) {
            std::size_t end = text.find(' ', start);
            if (end == std::string::npos) end = text.size();
            const float word = static_cast<float>(end - start) * 10.0f;
            const float next = line > 0 ? line + 10.0f + word : word;
            if (line > 0 && next > max_width) {
                ++lines;
                line = word;
            } else {
                line = next;
            }
            widest = std::max(widest, line);
            start = end + 1;
        }
        return ui::Extent{widest, 20.0f * static_cast<float>(lines), baseline};
    };
    return b;
}

ui::Box sized(float w, float h) {
    ui::Box b;
    b.width = w;
    b.height = h;
    return b;
}

bool rect_is(const ui::Rect &r, float x, float y, float w, float h) {
    return std::fabs(r.x - x) < 0.01f && std::fabs(r.y - y) < 0.01f && std::fabs(r.w - w) < 0.01f && std::fabs(r.h - h) < 0.01f;
}

// Flexbox and grid as styles.css uses them.
void test_layout() {
    {
        // A row: fixed items, one growing into the rest; the single line spans the container's height.
        ui::Layout l;
        ui::Box row;
        row.axis = ui::Axis::Row;
        row.gap = 10;
        row.padding = 5;
        const int root = l.add(-1, row);
        const int a = l.add(root, sized(50, 20));
        ui::Box fill;
        fill.grow = 1;
        fill.basis = 0;
        const int b = l.add(root, fill);
        const int c = l.add(root, sized(50, 30));
        l.run({0, 0, 310, 100});
        MHF_CHECK(rect_is(l[a].rect, 5, 5, 50, 20) && rect_is(l[b].rect, 65, 5, 180, 90) && rect_is(l[c].rect, 255, 5, 50, 30));
    }
    {
        // A column stretches its children; justify and align move them.
        ui::Layout l;
        ui::Box col;
        col.padding = {10, 20};
        col.gap = 4;
        const int root = l.add(-1, col);
        const int t = l.add(root, words("one two three"));
        ui::Box centred = sized(40, 10);
        centred.self_center = true;
        const int c = l.add(root, centred);
        l.run({0, 0, 140, 300}); // 100 wide inside: "one two" / "three"
        MHF_CHECK(rect_is(l[t].rect, 20, 10, 100, 40) && rect_is(l[c].rect, 50, 54, 40, 10));
        MHF_CHECK(std::fabs(l.height_at(root, 140) - 74.0f) < 0.01f);
        MHF_CHECK(std::fabs(l.fit_width(t, 1000) - 130.0f) < 0.01f);
    }
    {
        // space-between and align center; baseline alignment lines up the first baselines.
        ui::Layout l;
        ui::Box row;
        row.axis = ui::Axis::Row;
        row.justify = ui::Justify::SpaceBetween;
        row.align = ui::Align::Center;
        const int root = l.add(-1, row);
        const int a = l.add(root, sized(30, 10));
        const int b = l.add(root, sized(30, 30));
        l.run({0, 0, 100, 30});
        MHF_CHECK(rect_is(l[a].rect, 0, 10, 30, 10) && rect_is(l[b].rect, 70, 0, 30, 30));

        ui::Layout m;
        ui::Box brand;
        brand.axis = ui::Axis::Row;
        brand.align = ui::Align::Baseline;
        brand.gap = 14;
        const int r = m.add(-1, brand);
        const int big = m.add(r, words("MHForever", 25));
        const int small = m.add(r, words("v1", 12));
        m.run({0, 0, 400, 50});
        MHF_CHECK(std::fabs((m[big].rect.y + m[big].baseline) - (m[small].rect.y + m[small].baseline)) < 0.01f);
        MHF_CHECK(std::fabs(m[small].rect.y - 13.0f) < 0.01f && std::fabs(m[small].rect.x - 104.0f) < 0.01f);
    }
    {
        // Wrapping rows break where the next item would not fit; shrinking stops at an item's min-content.
        ui::Layout l;
        ui::Box row;
        row.axis = ui::Axis::Row;
        row.wrap = true;
        row.gap = 10;
        const int root = l.add(-1, row);
        int items[3];
        for (int &i : items) i = l.add(root, sized(120, 20));
        l.run({0, 0, 300, 100});
        MHF_CHECK(rect_is(l[items[1]].rect, 130, 0, 120, 20) && rect_is(l[items[2]].rect, 0, 30, 120, 20));

        ui::Layout m;
        row.wrap = false;
        const int r = m.add(-1, row);
        const int x = m.add(r, words("aaaa bb"));
        const int y = m.add(r, words("cccccccc"));
        m.run({0, 0, 110, 100});
        MHF_CHECK(std::fabs(m[y].rect.w - 80.0f) < 0.01f && std::fabs(m[x].rect.w - 40.0f) < 0.01f); // y cannot shrink
        MHF_CHECK(std::fabs(m[x].rect.h - 100.0f) < 0.01f); // stretched to the row
    }
    {
        // repeat(auto-fit, minmax(100px, 1fr)): as many columns as fit, collapsed to the items there are.
        ui::Layout l;
        ui::Box grid;
        grid.grid_min = 100;
        grid.gap = 10;
        const int root = l.add(-1, grid);
        int cards[4];
        for (int &c : cards) c = l.add(root, words("card"));
        l.run({0, 0, 330, 500});
        MHF_CHECK(std::fabs(l[cards[1]].rect.x - (100.0f + 10.0f / 3.0f + 10.0f)) < 0.01f);
        MHF_CHECK(std::fabs(l[cards[3]].rect.y - 30.0f) < 0.01f);

        ui::Layout m;
        const int r = m.add(-1, grid);
        const int one = m.add(r, words("a"));
        m.add(r, words("b"));
        m.run({0, 0, 330, 500});
        MHF_CHECK(std::fabs(m[one].rect.w - 160.0f) < 0.01f);
        ui::Box square;
        square.aspect = 0.75f; // 3 / 4
        const int s = m.add(r, square);
        m.run({0, 0, 330, 500});
        MHF_CHECK(std::fabs(m[s].rect.h - m[s].rect.w / 0.75f) < 0.01f);
    }
    {
        // Absolute children sit in the padding box; a scroll area clamps its offset to its content.
        ui::Layout l;
        ui::Box frame;
        frame.padding = 10;
        frame.scroll = true;
        frame.scroll_y = 1000;
        const int root = l.add(-1, frame);
        ui::Box dot = sized(10, 10);
        dot.absolute = true;
        dot.right = -3;
        dot.bottom = -3;
        const int d = l.add(root, dot);
        int rows[10];
        for (int &r : rows) r = l.add(root, sized(50, 30));
        l.run({0, 0, 100, 120});
        MHF_CHECK(rect_is(l[d].rect, 93, 113, 10, 10));
        MHF_CHECK(std::fabs(l[root].content_h - 300.0f) < 0.01f && std::fabs(l[root].scroll_y - 200.0f) < 0.01f);
        MHF_CHECK(std::fabs(l[rows[0]].rect.y - (10.0f - 200.0f)) < 0.01f);
    }
}


// gamepad.ts: spatial moves within the topmost scope, its default first, Tab order, hits, and held-button repeats.
void test_focus() {
    std::vector<ui::Target> t{
        {1, {0, 0, 50, 50}, 0, false},    // a grid of four
        {2, {100, 0, 50, 50}, 0, true},
        {3, {0, 100, 50, 50}, 0, false},
        {4, {100, 100, 50, 50}, 0, false},
        {5, {300, 10, 50, 50}, 0, false}, // far right, a little lower
        {6, {0, 300, 0, 0}, 0, false},    // hidden: never chosen
    };
    MHF_CHECK(ui::navigate(t, -1, ui::Dir::Down) == 2);
    MHF_CHECK(ui::navigate(t, 1, ui::Dir::Right) == 2 && ui::navigate(t, 1, ui::Dir::Down) == 3);
    MHF_CHECK(ui::navigate(t, 2, ui::Dir::Right) == 5 && ui::navigate(t, 4, ui::Dir::Up) == 2);
    MHF_CHECK(ui::navigate(t, 1, ui::Dir::Up) == -1 && ui::navigate(t, 3, ui::Dir::Down) == -1);
    MHF_CHECK(ui::tab_order(t, 5, true) == 1 && ui::tab_order(t, 1, false) == 5);
    // A drawer opens: only its targets take the focus, and the page's focus counts as none.
    t.push_back({7, {400, 0, 80, 40}, 1, false});
    t.push_back({8, {400, 60, 80, 40}, 1, false});
    MHF_CHECK(ui::navigate(t, 2, ui::Dir::Down) == 7 && ui::navigate(t, 7, ui::Dir::Down) == 8);
    MHF_CHECK(ui::navigate(t, 7, ui::Dir::Left) == -1);
    MHF_CHECK(ui::hit(t, 420, 70) == 8 && ui::hit(t, 10, 10) == 1 && ui::hit(t, 250, 250) == -1);

    ui::Repeat r;
    MHF_CHECK(r.update(true, 0, true) && !r.update(true, 300, true) && r.update(true, 381, true));
    MHF_CHECK(!r.update(true, 450, true) && r.update(true, 492, true));
    MHF_CHECK(!r.update(false, 500, true) && r.update(true, 510, true));
    ui::Repeat a;
    MHF_CHECK(a.update(true, 0, false) && !a.update(true, 1000, false));
}


bool point_is(const ui::Point &p, float x, float y) { return std::fabs(p.x - x) < 0.01f && std::fabs(p.y - y) < 0.01f; }

// SVG paths as the web launcher's icons.tsx wrote them, filled and stroked; CSS transforms move and scale what is drawn.
void test_paths() {
    const auto home = ui::Path::parse("M3 11 12 4l9 7");
    MHF_CHECK(home.subpaths().size() == 1 && home.subpaths()[0].points.size() == 3);
    MHF_CHECK(point_is(home.subpaths()[0].points[2], 21, 11));
    const auto box = ui::Path::parse("M5 10v10h14V10");
    MHF_CHECK(box.subpaths().size() == 1 && point_is(box.subpaths()[0].points[3], 19, 10));
    const auto arc = ui::Path::parse("M16 4.5a3.5 3.5 0 0 1 0 7");
    const auto &ap = arc.subpaths()[0].points;
    MHF_CHECK(point_is(ap.back(), 16, 11.5f));
    float rightmost = 0;
    for (const auto &p : ap) rightmost = std::max(rightmost, p.x);
    MHF_CHECK(std::fabs(rightmost - 19.5f) < 0.05f); // a half circle bulging right (sweep 1)
    MHF_CHECK(point_is(ui::Path::parse("M0 0a1 1 0 010 2").subpaths()[0].points.back(), 0, 2)); // run-together flags
    const auto two = ui::Path::parse("M6 6l12 12M18 6 6 18");
    MHF_CHECK(two.subpaths().size() == 2 && point_is(two.subpaths()[1].points[1], 6, 18));
    const auto closed = ui::Path::parse("M12 3 2 20h20L12 3Z M12 10v4");
    MHF_CHECK(closed.subpaths().size() == 2 && closed.subpaths()[0].closed && point_is(closed.subpaths()[1].points[0], 12, 10));
    ui::Path circle;
    circle.add_circle(10, 10, 5);
    for (const auto &p : circle.subpaths()[0].points) MHF_CHECK(std::fabs(std::hypot(p.x - 10, p.y - 10) - 5) < 0.01f);

    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    canvas.begin(px, 40, 40, 1.0f);
    canvas.fill_path(ui::Path::parse("M10 10h10v10h-10Z"), 0, 0, 1, ui::hex(0xffffff));
    MHF_CHECK(channel(at(px, 40, 10, 10), 3) == 255u && channel(at(px, 40, 19, 19), 3) == 255u);
    MHF_CHECK(at(px, 40, 9, 15) == 0u && at(px, 40, 20, 15) == 0u);
    canvas.begin(px, 40, 40, 1.0f);
    canvas.fill_path(ui::Path::parse("M0 0L20 0L0 20Z"), 0, 0, 1, ui::hex(0xffffff));
    MHF_CHECK(channel(at(px, 40, 2, 2), 3) == 255u && at(px, 40, 15, 15) == 0u);
    const unsigned diagonal = channel(at(px, 40, 10, 9), 3); // the edge runs through this pixel's corner
    MHF_CHECK(diagonal > 100u && diagonal < 155u);
    canvas.begin(px, 40, 40, 1.0f);
    canvas.stroke_path(ui::Path::parse("M10 20h20"), 0, 0, 1, 4, ui::hex(0xffffff));
    MHF_CHECK(channel(at(px, 40, 20, 19), 3) == 255u && channel(at(px, 40, 20, 21), 3) == 255u && at(px, 40, 20, 23) == 0u);
    MHF_CHECK(channel(at(px, 40, 8, 19), 3) > 200u && at(px, 40, 7, 19) == 0u); // the round cap: 2 units past the end

    // translate(10px) then scale(2) about a box's centre.
    canvas.begin(px, 40, 40, 1.0f);
    canvas.push_transform(10, 0);
    canvas.fill({0, 0, 4, 4}, 0, ui::hex(0xff0000));
    canvas.push_transform(0, 0, 2, 2, 22, 0.5f);
    canvas.fill({0, 20, 4, 4}, 0, ui::hex(0x0000ff));
    canvas.pop_transform();
    canvas.pop_transform();
    MHF_CHECK(at(px, 40, 10, 0) == 0xFF0000FFu && at(px, 40, 0, 0) == 0u);
    MHF_CHECK(channel(at(px, 40, 8, 18), 2) == 128u && channel(at(px, 40, 15, 25), 3) == 128u && at(px, 40, 16, 26) == 0u);
}

// Every icon draws inside its box; the play icon is filled, the others stroked.
void test_icons() {
    ui::Canvas canvas = make_canvas();
    std::vector<std::uint32_t> px;
    for (int i = 0; i <= static_cast<int>(ui::Icon::Folder); ++i) {
        const auto icon = static_cast<ui::Icon>(i);
        canvas.begin(px, 32, 32, 1.0f);
        ui::draw_icon(canvas, icon, 4, 4, 24, ui::theme::kInk);
        int inked = 0, outside = 0;
        for (int y = 0; y < 32; ++y) {
            for (int x = 0; x < 32; ++x) {
                if (channel(at(px, 32, x, y), 3) == 0u) continue;
                ++inked;
                if (x < 4 || y < 4 || x >= 28 || y >= 28) ++outside;
            }
        }
        MHF_CHECK(inked > 20 && outside == 0);
    }
    canvas.begin(px, 32, 32, 1.0f);
    ui::draw_icon(canvas, ui::Icon::Play, 4, 4, 24, ui::theme::kInk);
    MHF_CHECK(channel(at(px, 32, 14, 16), 3) == 255u); // inside the triangle
    canvas.begin(px, 32, 32, 1.0f);
    ui::draw_icon(canvas, ui::Icon::Library, 4, 4, 24, ui::theme::kInk);
    MHF_CHECK(at(px, 32, 10, 10) == 0u); // a tile's middle stays empty
}

// A settings-like page: controls lay out, draw, answer the pointer and the pad, and run their transitions.
void test_widgets() {
    ui::Canvas canvas = make_canvas();
    ui::Ui u(canvas);
    bool vsync = false;
    int mode = 0, played = 0;
    float volume = 50;
    std::vector<std::uint32_t> px;
    ui::Layout layout;
    int play_box = -1, toggle_box = -1;
    const auto frame = [&](double now) {
        layout.clear();
        u.begin(now);
        ui::Box root;
        root.padding = 20;
        root.gap = 16;
        root.align = ui::Align::Start;
        const int r = layout.add(-1, root);
        play_box = ui::play_button(u, layout, r, "play", "Play", [&] { ++played; }, {.icon = ui::Icon::Play, .nav_default = true});
        toggle_box = ui::toggle(u, layout, r, "vsync", vsync, [&] { vsync = !vsync; });
        ui::segmented(u, layout, r, "mode", {{"Off"}, {"Auto"}, {"On"}}, mode, [&](int i) { mode = i; });
        ui::Box line;
        line.axis = ui::Axis::Row;
        line.width = 400;
        const int l = layout.add(r, line);
        ui::slider(u, layout, l, "volume", volume, 0, 100, 1, [](float v) { return std::to_string(static_cast<int>(v)); },
                   [&](float v) { volume = v; });
        ui::chip(u, layout, r, "Online", false, ui::Icon::Check);
        layout.run({0, 0, 640, 480});
        u.finish(layout);
        canvas.begin(px, 640, 480, 1.0f);
        ui::draw(layout, canvas);
        canvas.end();
    };
    frame(0);
    const ui::Rect play = layout[play_box].rect, tog = layout[toggle_box].rect;
    MHF_CHECK(play.h == 64 && play.w > 120 && tog.w == 56 && tog.h == 32 && tog.y == play.bottom() + 16);
    MHF_CHECK(at(px, 640, static_cast<int>(play.x + 10), static_cast<int>(play.y + 32)) != 0u);

    // Hover lifts the button over 0.45 s; a click on it plays.
    u.pointer_move(play.x + 10, play.y + 30);
    frame(0.01);
    MHF_CHECK(u.state(ui::Ui::id_of("play")).hover && u.animating());
    frame(1.0);
    MHF_CHECK(std::fabs(layout[play_box].dy + 3) < 0.01f && std::fabs(layout[play_box].scale - 1.03f) < 0.001f && !u.animating());
    u.pointer_down(play.x + 10, play.y + 30);
    u.pointer_up(play.x + 10, play.y + 30);
    MHF_CHECK(played == 1);
    // Pressed on it but let go elsewhere: no click.
    u.pointer_down(play.x + 10, play.y + 30);
    u.pointer_up(600, 470);
    MHF_CHECK(played == 1);

    // The toggle, the segmented control and the slider.
    u.pointer_down(tog.x + 5, tog.y + 5);
    u.pointer_up(tog.x + 5, tog.y + 5);
    MHF_CHECK(vsync);
    frame(1.1);
    int seg = -1, track = -1;
    for (int i = 0; i < layout.size(); ++i) {
        if (layout[i].target == ui::Ui::id_of("mode.2")) seg = i;
        if (layout[i].target == ui::Ui::id_of("volume")) track = i;
    }
    MHF_CHECK(seg > 0 && track > 0);
    const ui::Rect on = layout[seg].rect, tr = layout[track].rect;
    u.pointer_down(on.x + 5, on.y + 5);
    u.pointer_up(on.x + 5, on.y + 5);
    MHF_CHECK(mode == 2);
    u.pointer_down(tr.x + 11, tr.y + 5); // the thumb's centre at the left end is 0
    u.pointer_move(tr.right() - 11, tr.y + 5);
    u.pointer_up(tr.right() - 11, tr.y + 5);
    MHF_CHECK(volume == 100.0f);
    frame(1.2);
    MHF_CHECK(u.animating()); // the pill and the toggle's knob are on their way

    // The pad: the default first, down to the toggle, A toggles it back; Right on the slider steps it.
    u.pointer_leave();
    u.blur();
    frame(3);
    u.navigate(ui::Dir::Down);
    MHF_CHECK(u.focused() == ui::Ui::id_of("play") && u.state(u.focused()).focus_visible);
    u.navigate(ui::Dir::Down);
    MHF_CHECK(u.focused() == ui::Ui::id_of("vsync"));
    u.activate();
    MHF_CHECK(!vsync);
    frame(3.1);
    u.navigate(ui::Dir::Down);
    u.navigate(ui::Dir::Down);
    MHF_CHECK(u.focused() == ui::Ui::id_of("volume"));
    u.navigate(ui::Dir::Left);
    MHF_CHECK(volume == 99.0f && u.focused() == ui::Ui::id_of("volume"));
    frame(3.2);
    u.navigate(ui::Dir::Left, true); // the pad steps five at a time
    MHF_CHECK(volume == 94.0f && u.pad_used());
}

// A text field: a click puts the caret, typing and the editing keys change the value within maxLength (in
// characters), leaving it commits; B goes back.
void test_text_input() {
    ui::Canvas canvas = make_canvas();
    ui::Ui u(canvas);
    std::string name = "Hunter";
    int commits = 0, backs = 0, other = 0;
    std::string clip;
    u.clipboard_get = [&] { return std::string("Paste\nline two"); };
    u.clipboard_set = [&](const std::string &t) { clip = t; };
    ui::Layout layout;
    std::vector<std::uint32_t> px;
    int field = -1;
    const auto frame = [&](double now) {
        layout.clear();
        u.begin(now);
        u.on_back([&] { ++backs; });
        ui::Box root;
        root.padding = 20;
        root.gap = 10;
        root.align = ui::Align::Start;
        const int r = layout.add(-1, root);
        field = ui::text_input(u, layout, r, "name", name, [&](std::string v) { name = std::move(v); }, [&] { ++commits; },
                               {.max_length = 8, .width = 240});
        ui::ghost_button(u, layout, r, "other", "Other", [&] { ++other; });
        layout.run({0, 0, 400, 300});
        u.finish(layout);
        canvas.begin(px, 400, 300, 1.0f);
        ui::draw(layout, canvas);
    };
    frame(0);
    const ui::Rect f = layout[field].rect;
    MHF_CHECK(f.w == 240 && f.h == 46 && !u.editing());
    u.pointer_down(f.x + 2, f.y + 20); // before the first letter
    u.pointer_up(f.x + 2, f.y + 20);
    MHF_CHECK(u.editing() && u.state(u.focused()).focus_visible && u.edit(u.focused()).cursor == 0);
    u.type("Ms ");
    MHF_CHECK(name == "MsHunter"); // 8 characters at most: what does not fit is not typed
    frame(0.1);
    u.edit_key(ui::EditKey::End, false);
    u.edit_key(ui::EditKey::Backspace, false);
    MHF_CHECK(name == "MsHunte");
    u.type("éé"); // one fits
    MHF_CHECK(name == "MsHunteé");
    u.edit_key(ui::EditKey::Backspace, false); // a whole character, not a byte
    MHF_CHECK(name == "MsHunte");
    u.edit_key(ui::EditKey::Home, false);
    u.edit_key(ui::EditKey::Right, true);
    u.edit_key(ui::EditKey::Right, true);
    u.edit_key(ui::EditKey::Copy, false);
    MHF_CHECK(clip == "Ms");
    u.edit_key(ui::EditKey::Delete, false);
    MHF_CHECK(name == "Hunte");
    u.edit_key(ui::EditKey::SelectAll, false);
    u.edit_key(ui::EditKey::Paste, false);
    MHF_CHECK(name == "Paste"); // the first line only
    frame(0.2);
    MHF_CHECK(commits == 0);
    u.edit_key(ui::EditKey::Enter, false);
    MHF_CHECK(commits == 1 && !u.editing());
    u.back();
    MHF_CHECK(backs == 1);
    // Clicking elsewhere also commits.
    u.pointer_down(f.x + 100, f.y + 20);
    u.pointer_up(f.x + 100, f.y + 20);
    frame(0.3);
    const ui::Rect o = layout[layout[field].next].rect;
    u.pointer_down(o.x + 5, o.y + 5);
    u.pointer_up(o.x + 5, o.y + 5);
    MHF_CHECK(commits == 2 && other == 1 && !u.editing());
    // Paused (a key is being recorded): nothing navigates.
    u.set_paused(true);
    u.blur();
    u.navigate(ui::Dir::Down, true);
    u.back();
    MHF_CHECK(u.focused() < 0 && backs == 1);
}

// A menu in a layer: drawn over what comes after it, hit first, and its scope (set on the menu, not the buttons)
// traps the pad. A tracked box reports its rect; focus_key focuses a field once built; Enter submits.
void test_layers() {
    ui::Canvas canvas = make_canvas();
    ui::Ui u(canvas);
    std::vector<std::uint32_t> px;
    ui::Layout layout;
    int clicked = 0, submitted = 0;
    bool menu = true;
    const auto frame = [&](double now) {
        layout.clear();
        u.begin(now);
        ui::Box root;
        root.padding = 10;
        root.gap = 10;
        root.align = ui::Align::Start;
        const int r = layout.add(-1, root);
        ui::Box holder;
        holder.width = 100;
        holder.height = 40;
        holder.track = ui::Ui::id_of("holder");
        const int h = layout.add(r, holder);
        if (menu) {
            ui::Box m;
            m.absolute = true;
            m.left = 0;
            m.top = 30;
            m.width = 120;
            m.height = 60;
            m.layer = 1;
            m.scope = 1;
            m.paint = [](ui::Canvas &c, const ui::Rect &rr) { c.fill(rr, 0, ui::hex(0x00ff00)); };
            const int mb = layout.add(h, m);
            ui::menu_item(u, layout, mb, "item", "Item", [&] { ++clicked; });
        }
        ui::ghost_button(u, layout, r, "below", "Below", [] {}); // laid out under the menu
        ui::text_input(u, layout, r, "field", "", [](std::string) {}, [] {}, {.width = 200, .submit = [&] { ++submitted; }});
        layout.run({0, 0, 300, 300});
        u.finish(layout);
        canvas.begin(px, 300, 300, 1.0f);
        ui::draw(layout, canvas);
    };
    frame(0);
    const ui::Rect below = u.rect_of(ui::Ui::id_of("below"));
    MHF_CHECK(below.y == 60 && u.rect_of(ui::Ui::id_of("holder")).w == 100);
    // The menu (40..100) covers the top of the button (60..124): its green is on top, and a click there is its.
    MHF_CHECK(at(px, 300, 120, 65) == 0xFF00FF00u);
    u.pointer_down(115, 65);
    u.pointer_up(115, 65);
    MHF_CHECK(clicked == 1);
    // Scope 1 is topmost: the pad cannot leave the menu.
    u.blur();
    u.navigate(ui::Dir::Down, true);
    MHF_CHECK(u.focused() == ui::Ui::id_of("item"));
    u.navigate(ui::Dir::Down, true);
    MHF_CHECK(u.focused() == ui::Ui::id_of("item"));
    menu = false;
    u.focus_key("field");
    frame(0.1);
    MHF_CHECK(u.focused() == ui::Ui::id_of("field") && u.editing());
    u.edit_key(ui::EditKey::Enter, false);
    MHF_CHECK(submitted == 1 && u.editing());
}

// pointer_move reports whether the frame actually needs a redraw: hover changes, drags, pad->mouse transition, and
// pointer-tracking surfaces (home hero parallax via pointer_in, library card shine via pointer_x/y) return true;
// idle movement returns false.
void test_pointer_move_dirty() {
    ui::Canvas canvas = make_canvas();
    ui::Ui u(canvas);
    ui::Layout layout;
    bool watch_hero = false;
    bool read_pointer = false;
    float vol = 50.0f;
    const auto frame = [&](double now) {
        layout.clear();
        u.begin(now);
        ui::Box root;
        root.padding = 10;
        root.gap = 10;
        root.align = ui::Align::Start;
        const int r = layout.add(-1, root);
        ui::ghost_button(u, layout, r, "btn", "Button", [] {});
        ui::slider(u, layout, r, "vol", vol, 0.0f, 100.0f, 5.0f,
                   [](float v) { return std::to_string(static_cast<int>(v)); }, [&](float v) { vol = v; });
        ui::Box hero;
        hero.width = 120;
        hero.height = 60;
        hero.track = ui::Ui::id_of("hero");
        layout.add(r, hero);
        if (watch_hero) (void)u.pointer_in(ui::Ui::id_of("hero"));
        if (read_pointer) (void)(u.pointer_x() + u.pointer_y());
        layout.run({0, 0, 300, 300});
        u.finish(layout);
    };
    frame(0.0);
    const ui::Rect btn = u.rect_of(ui::Ui::id_of("btn"));
    const ui::Rect sld = u.rect_of(ui::Ui::id_of("vol"));
    const ui::Rect hero = u.rect_of(ui::Ui::id_of("hero"));

    // Empty space: no redraw needed.
    MHF_CHECK(!u.pointer_move(280, 280));
    MHF_CHECK(!u.pointer_move(285, 285));
    // Entering a button dirties once; moving inside it does not; leaving dirties once.
    MHF_CHECK(u.pointer_move(btn.x + 5, btn.y + 5));
    MHF_CHECK(!u.pointer_move(btn.x + 10, btn.y + 5));
    MHF_CHECK(u.pointer_move(280, 280));
    // Dragging a slider always dirties.
    u.pointer_down(sld.x + 10, sld.y + sld.h * 0.5f);
    MHF_CHECK(u.pointer_move(sld.x + 40, sld.y + sld.h * 0.5f));
    u.pointer_up(sld.x + 40, sld.y + sld.h * 0.5f);
    MHF_CHECK(u.pointer_move(280, 280));  // leaving slider
    MHF_CHECK(!u.pointer_move(282, 282)); // idle again
    // Leaving gamepad mode hides the pad hint -> dirty once.
    u.navigate(ui::Dir::Down, true);
    MHF_CHECK(u.pad_used());
    MHF_CHECK(u.pointer_move(284, 284));
    MHF_CHECK(!u.pointer_move(286, 286));
    // Hero parallax (pointer_in): dirty inside the watched rect, idle outside.
    watch_hero = true;
    frame(0.1);
    MHF_CHECK(!u.pointer_move(280, 280));
    MHF_CHECK(u.pointer_move(hero.x + 10, hero.y + 10));
    MHF_CHECK(u.pointer_move(hero.x + 20, hero.y + 15));
    MHF_CHECK(u.pointer_move(280, 280));  // leaving the watched rect settles parallax
    MHF_CHECK(!u.pointer_move(285, 285)); // already outside
    // Card shine (pointer_x/pointer_y): dirty on move while active.
    watch_hero = false;
    read_pointer = true;
    frame(0.2);
    MHF_CHECK(u.pointer_move(270, 270));
}

} // namespace

int main() {
    test_drift();
    test_aurora();
    test_shapes();
    test_gradients();
    test_shadows();
    test_clips();
    test_text();
    test_anim();
    test_layout();
    test_focus();
    test_paths();
    test_icons();
    test_widgets();
    test_text_input();
    test_layers();
    test_pointer_move_dirty();
    return mhf::test::finish("launcher_ui");
}
