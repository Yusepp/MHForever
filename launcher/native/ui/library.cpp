// Library (launcher/ui/src/Library.tsx): a card for each copy the player has added, and the card that adds one.

#include "shell.hpp"

#include "icons.hpp"
#include "path.hpp"
#include "rows.hpp"
#include "theme.hpp"
#include "widgets.hpp"

#include <algorithm>
#include <cmath>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

constexpr int kSlotHover = 0, kSlotShine = 1, kSlotPlus = 2;
constexpr float kCardRadius = 26;

// The card's landscape: a 300 x 400 SVG (preserveAspectRatio xMidYMax slice).
struct Shape {
    Path path;
    Rgba color;
    float opacity;
};

const std::vector<Shape> &landscape() {
    static const std::vector<Shape> shapes = [] {
        Path moon;
        moon.add_circle(210, 110, 34);
        return std::vector<Shape>{
            {std::move(moon), hex(0xffd9a0), 0.85f},
            {Path::parse("M0 270 L60 200 L110 245 L170 160 L230 240 L300 190 L300 400 L0 400 Z"), hex(0x2c1d2b), 1},
            {Path::parse("M0 330 L70 290 L140 320 L210 285 L300 320 L300 400 L0 400 Z"), hex(0x160f17), 1},
        };
    }();
    return shapes;
}

// border-style: dashed, the way Chromium draws it: dashes of three widths and gaps of about two, spread evenly round
// the rounded rectangle.
void dashed_border(Canvas &c, const Rect &r, float radius, float width, Rgba color) {
    Path outline;
    const float half = width / 2;
    outline.add_rect(r.x + half, r.y + half, r.w - width, r.h - width, radius - half);
    const auto &pts = outline.subpaths().front().points;
    float length = 0;
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const Point a = pts[i], b = pts[(i + 1) % pts.size()];
        length += std::hypot(b.x - a.x, b.y - a.y);
    }
    const float dash = width * 3;
    const float period = length / static_cast<float>(std::max(1L, std::lround(length / (width * 5))));
    // Walks the outline once, cutting it into dashes; each is drawn alone so its bounds stay small.
    std::vector<Point> run;
    float at = 0; // distance along the outline at the start of the segment
    for (std::size_t i = 0; i < pts.size(); ++i) {
        const Point a = pts[i], b = pts[(i + 1) % pts.size()];
        const float seg = std::hypot(b.x - a.x, b.y - a.y);
        if (seg <= 0) continue;
        float s = 0;
        while (s < seg) {
            const float phase = std::fmod(at + s, period);
            const bool on = phase < dash;
            const float step = std::min(seg - s, on ? dash - phase : period - phase);
            const Point p{a.x + (b.x - a.x) * s / seg, a.y + (b.y - a.y) * s / seg};
            const Point q{a.x + (b.x - a.x) * (s + step) / seg, a.y + (b.y - a.y) * (s + step) / seg};
            if (on) {
                if (run.empty()) run.push_back(p);
                run.push_back(q);
                if (phase + step >= dash - 1e-3f) {
                    Path d;
                    d.add_polyline(std::move(run));
                    c.stroke_path(d, 0, 0, 1, width, color);
                    run.clear();
                }
            }
            s += std::max(step, 1e-3f);
        }
        at += seg;
    }
    if (run.size() > 1) {
        Path d;
        d.add_polyline(std::move(run));
        c.stroke_path(d, 0, 0, 1, width, color);
    }
}

} // namespace

void Shell::library(Ui &ui, Layout &l, int parent) {
    const int t = page_title(ui, l, parent, "Library", "Games you have added from your own copies.");
    rise(l, t, 0);

    Box grid;
    grid.grid_min = 250;
    grid.grid_fill = true;
    grid.gap = 22;
    const int g = l.add(parent, std::move(grid));
    const Json &games = state_["games"];
    const Json *selected = selected_game();
    const std::string selected_disc = selected != nullptr ? (*selected)["discId"].as_string() : "";
    std::size_t count = 0;
    if (games.is_array()) {
        for (const Json &game : games.as_array()) {
            game_card(ui, l, g, game, game["discId"].as_string() == selected_disc);
            ++count;
        }
    }
    add_card(ui, l, g, count == 0);
}

// .card3d: the copy's card. Under the pointer it grows a little, lifts its shadow and shows a shine that follows the
// pointer; opening it selects the copy and goes Home.
// ponytail: the web card also tilts toward the pointer (perspective rotateX/Y); the Canvas has no 3D transform, so the
// native one only scales.
void Shell::game_card(Ui &ui, Layout &l, int parent, const Json &game, bool selected) {
    const std::string disc = game["discId"].as_string();
    const std::string key = "lib.card." + game["id"].as_string() + disc;
    const int id = ui.target(key, [this, disc] {
        state_ = backend_.select_game(disc);
        go(Screen::Home);
    }, {.name = game["title"].as_string() + ", " + game["region"].as_string()});
    const Ui::State s = ui.state(id);
    const Rect was = ui.rect_of(id);
    float px = 0.5f, py = 0.5f;
    if (s.hover && was.w > 0) {
        px = std::clamp((ui.pointer_x() - was.x) / was.w, 0.0f, 1.0f);
        py = std::clamp((ui.pointer_y() - was.y) / was.h, 0.0f, 1.0f);
    }
    const float hover = ui.tween(id, kSlotHover, s.hover ? 1 : 0, 0.5, kEase);
    const float shine = ui.tween(id, kSlotShine, s.hover ? 1 : 0, 0.4, kCssEase);

    Box b;
    b.aspect = 3.0f / 4.0f;
    b.justify = Justify::End;
    b.clip = true;
    b.clip_radius = kCardRadius;
    b.target = id;
    b.scale = 1 + 0.03f * hover;
    b.paint = [hover](Canvas &c, const Rect &r) {
        if (hover > 0) {
            c.shadow(r, kCardRadius, {0, 40, 80, -30, hex(0x000000, 0.8f)}, hover);
            c.shadow(r, kCardRadius, {0, 0, 0, 1, hex(0xf2a541, 0.35f)}, hover);
        }
        c.fill(r, kCardRadius, Paint::linear(180, {{hex(0x2a2230), 0}, {hex(0x6b3a2e), 0.6f}, {hex(0xc4703f), 1}}));
        c.push_clip(r, kCardRadius);
        const float k = std::max(r.w / 300.0f, r.h / 400.0f);
        const float ox = r.x + (r.w - 300 * k) / 2, oy = r.y + r.h - 400 * k;
        for (const Shape &shape : landscape()) c.fill_path(shape.path, ox, oy, k, shape.color, shape.opacity);
        c.pop_clip();
    };
    b.paint_over = [shine, sx = px, sy = py](Canvas &c, const Rect &r) {
        if (shine > 0) {
            c.fill(r, kCardRadius,
                   Paint::radial(sx, sy, 0.6f, 0.5f, {{hex(0xfff0d2, 0.28f), 0}, {hex(0xfff0d2, 0), 0.6f}}), shine);
        }
        c.stroke(r, kCardRadius, 1, kLine);
    };
    focus_ring(b, s, kCardRadius);
    const int card = l.add(parent, std::move(b));
    rise(l, card, 0.08);

    Box meta;
    meta.padding = 22;
    meta.gap = 8;
    meta.paint = [](Canvas &c, const Rect &r) {
        c.fill(r, 0, Paint::linear(0, {{hex(0x0a090b, 0.92f), 0}, {hex(0x0a090b, 0), 1}}));
    };
    const int m = l.add(card, std::move(meta));
    Box chip_row;
    chip_row.axis = Axis::Row;
    const int cr = l.add(m, std::move(chip_row));
    if (!game["supported"].as_bool()) {
        chip(ui, l, cr, "Not supported yet", true);
    } else if (game["verification"].as_string() != "verified") {
        chip(ui, l, cr, "Unverified dump", true, Icon::Alert);
    } else {
        dot_chip(ui, l, cr, selected ? "Selected · ready to play" : "Ready to play");
    }
    text(ui, l, m, game["title"].as_string(), display(800, 26, -0.02f), kInk);
    text(ui, l, m, game["region"].as_string() + " · " + disc, body(400, 13), kInk2);
}

// .addcard: picks a disc image to add (the same as Home's Add my copy).
void Shell::add_card(Ui &ui, Layout &l, int parent, bool first) {
    const int id = ui.target("lib.add", [this] { add_copy(); }, {.name = first ? "Add my copy" : "Add another copy"});
    const Ui::State s = ui.state(id);
    const float hover = ui.tween(id, kSlotHover, s.hover ? 1 : 0, 0.3, kCssEase);
    const float grow = ui.tween(id, kSlotShine, s.hover ? 1 : 0, 0.45, kSpring);
    const float plus = ui.tween(id, kSlotPlus, s.hover ? 1 : 0, 0.5, kSpring);

    Box b;
    b.aspect = 3.0f / 4.0f;
    b.padding = 24;
    b.gap = 14;
    b.align = Align::Center;
    b.justify = Justify::Center;
    b.target = id;
    b.nav_default = first;
    b.scale = 1 + 0.015f * grow;
    b.paint = [hover](Canvas &c, const Rect &r) {
        c.fill(r, kCardRadius, mix(warm(0.02f), hex(0xf2a541, 0.06f), hover));
        dashed_border(c, r, kCardRadius, 1.5f, mix(warm(0.18f), kAccent, hover));
    };
    focus_ring(b, s, kCardRadius);
    const int card = l.add(parent, std::move(b));
    rise(l, card, 0.16);
    const Rgba color = mix(kMute, kInk, hover);

    Box p;
    p.width = p.height = 58;
    p.shrink = 0;
    p.paint = [plus, color](Canvas &c, const Rect &r) {
        c.push_transform(0, 0, 1 + 0.1f * plus, r.x + r.w / 2, r.y + r.h / 2);
        c.fill(r, 18, warm(0.06f));
        const IconStyle st = icon_default(Icon::Plus);
        draw_icon(c, Icon::Plus, r.x + (r.w - st.size) / 2, r.y + (r.h - st.size) / 2, st.size, color, -1, 1, 90 * plus);
        c.pop_transform();
    };
    l.add(card, std::move(p));
    text(ui, l, card, first ? "Add my copy" : "Add another copy", display(700, 18), color);
    const int line = paragraph(ui, l, card, "Pick your ISO. It is checked on this computer and never uploaded anywhere.",
                               body(400, 13), color, 1.5f, TextAlign::Center);
    l[line].max_w = 210;
}

} // namespace mhf::launcher::ui
