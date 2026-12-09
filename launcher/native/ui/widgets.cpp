#include "widgets.hpp"

#include "theme.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <utility>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

constexpr float kPill = 999.0f;

// Transition slots of a control (Ui::tween's `slot`).
enum Slot : int { kLift, kScale, kHover, kOn, kSheen, kFade, kSlide, kExtra };

float lerp(float a, float b, float t) { return a + (b - a) * t; }

// A clickable control and what a screen reader calls it.
int control(Ui &ui, std::string_view key, Action action, Access access) {
    Actions a;
    a.activate = std::move(action);
    a.access = std::move(access);
    return ui.target(key, std::move(a));
}
Access named(const std::string &label, const ButtonOptions &o, Role role = Role::Button) {
    Access a;
    a.role = role;
    a.name = o.name.empty() ? label : o.name;
    return a;
}

// The lift and press every button has: transform: translateY(lift) on hover, scale(press) on :active, over
// `duration` seconds of the --spring curve.
struct Motion {
    float dy = 0, scale = 1;
};
Motion button_motion(Ui &ui, int id, const Ui::State &s, bool disabled, float lift, float hover_scale, float press,
                     double duration) {
    float dy = 0, scale = 1;
    if (!disabled && s.active) {
        scale = press;
    } else if (!disabled && s.hover) {
        dy = lift;
        scale = hover_scale;
    }
    return {ui.tween(id, kLift, dy, duration, kSpring), ui.tween(id, kScale, scale, duration, kSpring)};
}

int add_label(Ui &ui, Layout &layout, int parent, const ButtonOptions &o, std::string label, Font font, Rgba color,
              float icon_width = -1) {
    if (o.icon) icon(layout, parent, *o.icon, o.icon_size > 0 ? o.icon_size : icon_default(*o.icon).size, color, icon_width);
    if (!label.empty()) return text(ui, layout, parent, std::move(label), font, color);
    return -1;
}

} // namespace

Rgba mix(Rgba a, Rgba b, float t) {
    const float alpha = lerp(a.a, b.a, t);
    if (alpha <= 0.0f) return {b.r, b.g, b.b, 0.0f};
    const auto ch = [&](float x, float y) { return lerp(x * a.a, y * b.a, t) / alpha; };
    return {ch(a.r, b.r), ch(a.g, b.g), ch(a.b, b.b), alpha};
}

Shadow mix(const Shadow &a, const Shadow &b, float t) {
    return {lerp(a.dx, b.dx, t), lerp(a.dy, b.dy, t), lerp(a.blur, b.blur, t), lerp(a.spread, b.spread, t),
            mix(a.color, b.color, t)};
}

void focus_ring(Box &box, const Ui::State &state, Radii radii, bool glow) {
    if (!state.focus_visible) return;
    if (glow) {
        box.paint = [radii, inner = std::move(box.paint)](Canvas &c, const Rect &r) {
            c.shadow(r, radii, {0, 0, 0, 6, with_alpha(kAccent, 0.18f)});
            if (inner) inner(c, r);
        };
    }
    box.paint_over = [radii, inner = std::move(box.paint_over)](Canvas &c, const Rect &r) {
        if (inner) inner(c, r);
        c.stroke(r.inset(-5), radii.grown(5), 2, kAccent);
    };
}

int text(Ui &ui, Layout &layout, int parent, std::string s, Font font, Rgba color, float line_height, TextAlign align) {
    Canvas *canvas = &ui.canvas();
    const LineMetrics m = canvas->metrics(font);
    const float lh = line_height > 0 ? line_height : m.normal_line_height();
    const float w = canvas->measure(s, font);
    Box b;
    b.measure = [w, lh, base = m.baseline(0, lh)](float) { return Extent{w, lh, base}; };
    b.paint = [canvas, s = std::move(s), font, color, w, lh, m, align](Canvas &, const Rect &r) {
        float x = r.x;
        if (align == TextAlign::Center) x = r.x + (r.w - w) / 2;
        if (align == TextAlign::Right) x = r.right() - w;
        canvas->text(x, m.baseline(r.y, lh), s, font, color);
    };
    return layout.add(parent, std::move(b));
}

int paragraph(Ui &ui, Layout &layout, int parent, std::string s, Font font, Rgba color, float line_height, TextAlign align) {
    Canvas *canvas = &ui.canvas();
    const LineMetrics m = canvas->metrics(font);
    const float lh = line_height * font.size;
    Box b;
    b.measure = [canvas, s, font, lh, base = m.baseline(0, lh)](float max_w) {
        float w = 0;
        const auto lines = canvas->wrap(s, font, max_w);
        for (const auto &line : lines) w = std::max(w, canvas->measure(line, font));
        return Extent{w, lh * static_cast<float>(std::max<std::size_t>(1, lines.size())), base};
    };
    b.paint = [canvas, s = std::move(s), font, color, lh, m, align](Canvas &, const Rect &r) {
        float y = r.y;
        for (const auto &line : canvas->wrap(s, font, r.w + 0.5f)) {
            const float w = canvas->measure(line, font);
            float x = r.x;
            if (align == TextAlign::Center) x = r.x + (r.w - w) / 2;
            if (align == TextAlign::Right) x = r.right() - w;
            canvas->text(x, m.baseline(y, lh), line, font, color);
            y += lh;
        }
    };
    return layout.add(parent, std::move(b));
}

int icon(Layout &layout, int parent, Icon which, float size, Rgba color, float width) {
    Box b;
    b.width = b.height = size;
    b.shrink = 0;
    b.paint = [which, size, color, width](Canvas &c, const Rect &r) { draw_icon(c, which, r.x, r.y, size, color, width); };
    return layout.add(parent, std::move(b));
}

int play_button(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action,
                ButtonOptions o, PlaySize size) {
    const bool small = size != PlaySize::Normal;
    const bool row = size == PlaySize::Row;
    const int id = o.disabled ? Ui::id_of(key) : control(ui, key, std::move(action), named(label, o));
    const Ui::State s = o.disabled ? Ui::State{} : ui.state(id);
    const Motion m = button_motion(ui, id, s, o.disabled, -3, 1.03f, 0.96f, 0.45);
    const float hover = ui.tween(id, kHover, s.hover && !o.disabled ? 1 : 0, 0.35, kEase);
    const float sheen = ui.tween(id, kSheen, s.hover && !o.disabled ? 1.2f : -1.2f, 0.9, kEase);
    const float shadow = ui.tween(id, kFade, o.disabled ? 0 : 1, 0.35, kEase);
    const float dim = ui.tween(id, kOn, s.active && !o.disabled ? 1 : 0, 0.25, kCssEase); // filter: brightness(0.95)
    const Radii radius = row ? 12 : small ? 14 : 20;

    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 12;
    b.height = row ? 38 : small ? 46 : 64;
    b.padding = row ? Insets(0, 14) : small ? Insets(0, 18) : Insets(0, 34, 0, 26);
    b.shrink = 0;
    b.dy = m.dy;
    b.scale = m.scale;
    b.opacity = ui.tween(id, kExtra, o.disabled ? 0.45f : 1.0f, 0.25, kCssEase);
    b.target = o.disabled ? -1 : id;
    b.scope = o.scope;
    b.nav_default = o.nav_default;
    b.clip = true;
    b.clip_radius = radius;
    b.paint = [radius, hover, shadow](Canvas &c, const Rect &r) {
        const Shadow rest{0, 18, 50, -14, kAccent}, lifted{0, 26, 70, -14, kAccent};
        if (shadow > 0) c.shadow(r, radius, mix(rest, lifted, hover), shadow);
        c.fill(r, radius, kAccent);
        c.inset_shadow(r, radius, {0, 1, 0, 0, hex(0xffffff, lerp(0.45f, 0.5f, hover))}, shadow);
    };
    b.paint_over = [radius, sheen, dim](Canvas &c, const Rect &r) {
        if (sheen > -1.19f && sheen < 1.19f) {
            c.push_clip(r, radius);
            c.fill(r.moved(r.w * sheen, 0), 0,
                   Paint::linear(110, {{hex(0xffffff, 0), 0.3f}, {hex(0xffffff, 0.55f), 0.5f}, {hex(0xffffff, 0), 0.7f}}));
            c.pop_clip();
        }
        if (dim > 0) c.fill(r, radius, black(0.05f), dim);
    };
    focus_ring(b, s, radius, false);
    const int box = layout.add(parent, std::move(b));
    add_label(ui, layout, box, o, std::move(label), display(800, row ? 13 : small ? 14 : 19, 0.02f), kOnAccent);
    return box;
}

int ghost_button(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action,
                 ButtonOptions o, GhostSize size, bool danger) {
    const int id = o.disabled ? Ui::id_of(key) : control(ui, key, std::move(action), named(label, o));
    const Ui::State s = o.disabled ? Ui::State{} : ui.state(id);
    const Motion m = button_motion(ui, id, s, o.disabled, -2, 1, 0.96f, 0.4);
    const float hover = ui.tween(id, kHover, s.hover && !o.disabled ? 1 : 0, 0.25, kCssEase);
    const bool row = size == GhostSize::Row || size == GhostSize::More;
    const Radii radius = row ? 12 : size == GhostSize::Normal ? 20 : size == GhostSize::Mid ? 14 : 16;

    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 10;
    b.height = row ? 38 : size == GhostSize::Normal ? 64 : size == GhostSize::Mid ? 48 : 52;
    b.padding = Insets(0, size == GhostSize::More ? 10 : row ? 12 : size == GhostSize::Top ? 16 : 22);
    b.shrink = 0;
    b.dy = m.dy;
    b.scale = m.scale;
    b.opacity = ui.tween(id, kFade, o.disabled ? 0.5f : 1.0f, 0.25, kCssEase);
    b.target = o.disabled ? -1 : id;
    b.scope = o.scope;
    b.nav_default = o.nav_default;
    b.paint = [radius, hover, danger](Canvas &c, const Rect &r) {
        const Rgba bg = danger ? mix(warm(0.04f), hex(0xe0684b, 0.1f), hover) : mix(warm(0.04f), warm(0.09f), hover);
        const Rgba line = danger ? mix(kLine, hex(0xe0684b, 0.6f), hover) : mix(kLine, kLine2, hover);
        c.fill(r, radius, bg);
        c.stroke(r, radius, 1, line);
    };
    focus_ring(b, s, radius);
    const int box = layout.add(parent, std::move(b));
    add_label(ui, layout, box, o, std::move(label),
              body(600, size == GhostSize::Normal ? 15 : row ? 13 : 14, size == GhostSize::More ? 0.1f : 0), kInk);
    return box;
}

int copy_button(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action, ButtonOptions o) {
    const int id = control(ui, key, std::move(action), named(label, o));
    const Ui::State s = ui.state(id);
    const Motion m = button_motion(ui, id, s, false, 0, 1, 0.94f, 0.35);
    const float hover = ui.tween(id, kHover, s.hover ? 1 : 0, 0.2, kCssEase);
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 8;
    b.height = 40;
    b.padding = Insets(0, 14);
    b.shrink = 0;
    b.dy = m.dy;
    b.scale = m.scale;
    b.target = id;
    b.scope = o.scope;
    b.nav_default = o.nav_default;
    b.paint = [hover](Canvas &c, const Rect &r) {
        c.fill(r, 12, mix(warm(0.05f), warm(0.1f), hover));
        c.stroke(r, 12, 1, kLine);
    };
    focus_ring(b, s, 12);
    const int box = layout.add(parent, std::move(b));
    if (!o.icon) o.icon = Icon::Copy;
    add_label(ui, layout, box, o, std::move(label), body(600, 13), kInk);
    return box;
}

int menu_item(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action, ButtonOptions o) {
    const int id = control(ui, key, std::move(action), named(label, o, Role::MenuItem));
    const Ui::State s = ui.state(id);
    const float hover = ui.tween(id, kHover, s.hover ? 1 : 0, 0.2, kCssEase);
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 10;
    b.padding = Insets(10, 12);
    b.dx = ui.tween(id, kSlide, s.hover ? 3 : 0, 0.3, kSpring);
    b.target = id;
    b.scope = o.scope;
    b.nav_default = o.nav_default;
    b.paint = [hover](Canvas &c, const Rect &r) {
        if (hover > 0) c.fill(r, 12, warm(0.07f), hover);
    };
    focus_ring(b, s, 12);
    const int box = layout.add(parent, std::move(b));
    add_label(ui, layout, box, o, std::move(label), body(600, 14), kInk);
    return box;
}

int rail_button(Ui &ui, Layout &layout, int parent, std::string_view key, Icon which, std::string tip, bool on,
                Action action, int scope, bool own_pill) {
    Access access{.role = Role::Tab, .name = tip, .checked = static_cast<std::int8_t>(on)}; // aria-current="page"
    const int id = control(ui, key, std::move(action), std::move(access));
    const Ui::State s = ui.state(id);
    const Motion m = button_motion(ui, id, s, false, -2, 1, 0.92f, 0.35);
    const float hover = ui.tween(id, kHover, s.hover ? 1 : 0, 0.25, kEase);
    const float lit = ui.tween(id, kOn, on ? 1 : 0, 0.25, kEase);
    const float pill = own_pill ? lit : 0.0f;
    const float shown = s.hover || s.focus_visible ? 1.0f : 0.0f;
    const float tip_alpha = ui.tween(id, kFade, shown, 0.2, kEase);
    const float tip_dx = ui.tween(id, kSlide, shown > 0 ? 0 : -6, 0.25, kEase);

    Box b;
    b.width = b.height = 52;
    b.shrink = 0;
    b.align = Align::Center;
    b.justify = Justify::Center;
    b.dy = m.dy;
    b.scale = m.scale;
    b.target = id;
    b.scope = scope;
    b.paint = [hover, pill](Canvas &c, const Rect &r) {
        if (pill > 0) c.shadow(r, 16, {0, 10, 30, -8, kAccent}, pill);
        const Rgba bg = mix(mix(warm(0), warm(0.06f), hover), kAccent, pill);
        if (bg.a > 0) c.fill(r, 16, bg);
    };
    focus_ring(b, s, 16, !on);
    const int box = layout.add(parent, std::move(b));
    icon(layout, box, which, 22, mix(mix(kMute, kInk, hover), kOnAccent, lit));
    if (tip_alpha > 0.001f) {
        Box t;
        t.absolute = true;
        t.layer = 10; // z-index: 10, over what comes after the rail
        t.left = 64;
        t.top = 26; // top: 50% then translateY(-50%): placed by its height below
        t.axis = Axis::Row;
        t.padding = Insets(7, 11);
        t.opacity = tip_alpha;
        t.dx = tip_dx;
        t.paint = [](Canvas &c, const Rect &r) {
            c.fill(r, 9, hex(0x1d1a17));
            c.stroke(r, 9, 1, kLine);
        };
        const int tb = layout.add(box, std::move(t));
        text(ui, layout, tb, std::move(tip), body(600, 13), kInk);
        const LineMetrics lm = ui.canvas().metrics(body(600, 13));
        layout[tb].dy = -(lm.normal_line_height() + 14) / 2;
    }
    return box;
}

int keycap(Ui &ui, Layout &layout, int parent, std::string_view key, std::string name, std::string value, bool unset,
           bool listening, Action action) {
    const int id = control(ui, key, std::move(action), Access{.name = name, .value = value});
    const Ui::State s = ui.state(id);
    const Motion m = button_motion(ui, id, s, false, 0, 1, 0.97f, 0.3);
    const float hover = ui.tween(id, kHover, s.hover ? 1 : 0, 0.25, kCssEase);
    const float listen = ui.tween(id, kOn, listening ? 1 : 0, 0.25, kCssEase);
    Box b;
    b.gap = 2;
    b.align = Align::Start;
    b.min_w = 92;
    b.padding = Insets(8, 12);
    b.shrink = 0;
    b.dy = m.dy;
    b.scale = m.scale;
    b.target = id;
    b.paint = [hover, listen](Canvas &c, const Rect &r) {
        c.fill(r, 12, mix(mix(warm(0.04f), warm(0.08f), hover), with_alpha(kAccent, 0.12f), listen));
        c.stroke(r, 12, 1, mix(mix(kLine, kLine2, hover), kAccent, listen));
    };
    focus_ring(b, s, 12);
    const int box = layout.add(parent, std::move(b));
    text(ui, layout, box, upper(name), body(700, 11, 0.04f), kMute);
    text(ui, layout, box, std::move(value), body(unset && !listening ? 600 : 700, 14),
         listening ? kAccent : unset ? kMute : kInk);
    return box;
}

int toggle(Ui &ui, Layout &layout, int parent, std::string_view key, bool on, Action action) {
    const int id = control(ui, key, std::move(action), Access{.role = Role::Switch, .checked = static_cast<std::int8_t>(on)});
    const Ui::State s = ui.state(id);
    const float lit = ui.tween(id, kOn, on ? 1 : 0, 0.3, kCssEase);
    const float knob = ui.tween(id, kSlide, on ? 24 : 0, 0.45, kSpring);
    Box b;
    b.width = 56;
    b.height = 32;
    b.shrink = 0;
    b.target = id;
    b.paint = [lit, knob](Canvas &c, const Rect &r) {
        c.fill(r, kPill, mix(warm(0.12f), kAccent, lit));
        const Rect k{r.x + 4 + knob, r.y + 4, 24, 24};
        c.shadow(k, 12, {0, 2, 8, 0, black(0.4f)});
        c.fill(k, 12, kInk);
    };
    focus_ring(b, s, kPill);
    return layout.add(parent, std::move(b));
}

int segmented(Ui &ui, Layout &layout, int parent, std::string_view key, const std::vector<Option> &options, int selected,
              std::function<void(int)> select, bool wide, bool hide_pill, bool disabled) {
    const int n = std::max<int>(1, static_cast<int>(options.size()));
    const int group = Ui::id_of(key);
    const float pill = ui.tween(group, kSlide, static_cast<float>(std::max(0, selected)), 0.5, kSpring);
    // Equal segments when every label fits in them; otherwise each one as wide as its label (and the room left shared
    // out equally), and the control on its own line under the row's label, as wide as the row.
    const float width = wide ? 480 : 360;
    const Font font = body(700, 14);
    constexpr float kSegmentPad = 22;
    std::vector<float> natural(static_cast<std::size_t>(n), 0.0f);
    float sum = 0, widest = 0;
    for (std::size_t i = 0; i < options.size() && i < natural.size(); ++i) {
        natural[i] = ui.canvas().measure(options[i].label, font) + kSegmentPad;
        sum += natural[i];
        widest = std::max(widest, natural[i]);
    }
    const bool equal = widest * static_cast<float>(n) <= width - 10;
    if (equal) std::fill(natural.begin(), natural.end(), 0.0f);
    Box b;
    b.axis = Axis::Row;
    if (equal) {
        b.width = width;
        b.min_w = 0;
    } else {
        b.grow = 1;
        b.basis = 100000; // flex-basis: 100%: a line of its own
        b.min_w = sum + 10;
    }
    b.padding = 5; // the 1 px border and 4 px of padding
    b.opacity = disabled ? 0.45f : 1.0f;
    b.paint = [hide_pill, pill, n, natural, sum = equal ? 0.0f : sum](Canvas &c, const Rect &r) {
        c.fill(r, 14, black(0.35f));
        c.stroke(r, 14, 1, kLine);
        if (hide_pill) return;
        // Segment i: its natural width and an equal share of the rest (all equal when natural is all zero).
        const float extra = (r.w - 10 - sum) / static_cast<float>(n);
        const auto left = [&](int i) {
            float x = 0;
            for (int k = 0; k < i && k < n; ++k) x += natural[static_cast<std::size_t>(k)] + extra;
            return x;
        };
        const int at = std::clamp(static_cast<int>(std::floor(pill)), 0, n - 1);
        const float f = pill - static_cast<float>(at);
        const float x0 = left(at), w0 = natural[static_cast<std::size_t>(at)] + extra;
        const float w1 = at + 1 < n ? natural[static_cast<std::size_t>(at + 1)] + extra : w0;
        const Rect p{r.x + 5 + x0 + f * w0, r.y + 5, w0 + f * (w1 - w0), r.h - 10};
        c.shadow(p, 10, {0, 8, 24, -8, kAccent});
        c.fill(p, 10, kAccent);
    };
    const int box = layout.add(parent, std::move(b));
    for (int i = 0; i < n && i < static_cast<int>(options.size()); ++i) {
        std::string sub(key);
        sub += '.';
        sub += std::to_string(i);
        // role="radio" in a radiogroup named by the row: the group goes in the description.
        Access access{.role = Role::Radio, .name = options[static_cast<std::size_t>(i)].label, .description = ui.row_name(),
                      .checked = static_cast<std::int8_t>(i == selected)};
        const int id = disabled ? Ui::id_of(sub) : control(ui, sub, [select, i] { select(i); }, std::move(access));
        const Ui::State s = disabled ? Ui::State{} : ui.state(id);
        const float on = ui.tween(id, kOn, i == selected && !disabled && !hide_pill ? 1 : 0, 0.25, kCssEase);
        Box o;
        o.axis = Axis::Row;
        o.align = Align::Center;
        o.justify = Justify::Center;
        o.height = 40;
        o.grow = 1;
        o.basis = natural[static_cast<std::size_t>(i)];
        o.min_w = natural[static_cast<std::size_t>(i)];
        o.target = disabled ? -1 : id;
        focus_ring(o, s, 10);
        const int ob = layout.add(box, std::move(o));
        text(ui, layout, ob, options[static_cast<std::size_t>(i)].label, font, mix(kMute, kOnAccent, on));
    }
    return box;
}

int slider(Ui &ui, Layout &layout, int parent, std::string_view key, float value, float min, float max, float step,
           std::function<std::string(float)> format, std::function<void(float)> change, float output_width) {
    const auto snap = [min, max, step](float v) {
        if (step > 0) v = min + std::round((v - min) / step) * step;
        return std::clamp(v, min, max);
    };
    Actions a;
    a.step = [=](int dir) { change(snap(value + static_cast<float>(dir) * (step > 0 ? step : (max - min) / 100))); };
    a.drag = [=](float x, float w) {
        const float f = std::clamp((x - 11) / std::max(1.0f, w - 22), 0.0f, 1.0f);
        const float v = snap(min + f * (max - min));
        if (v != value) change(v);
    };
    a.access = {.role = Role::Slider, .value = format ? format(value) : std::string(), .number = value, .min = min, .max = max,
                .step = step};
    const int id = ui.target(key, std::move(a));
    const Ui::State s = ui.state(id);
    const float grow = ui.tween(id, kScale, s.hover || s.focus_visible || s.active ? 1.2f : 1.0f, 0.3, kSpring);
    const float frac = max > min ? std::clamp((value - min) / (max - min), 0.0f, 1.0f) : 0.0f;

    Box row;
    row.axis = Axis::Row;
    row.align = Align::Center;
    row.gap = 14;
    row.grow = 1;
    row.min_w = 240;
    const int box = layout.add(parent, std::move(row));
    Box track;
    track.height = 22;
    track.grow = 1;
    track.basis = 0;
    track.min_w = 0;
    track.target = id;
    track.paint = [frac, grow](Canvas &c, const Rect &r) {
        const Rect t{r.x, r.y + (r.h - 6) / 2, r.w, 6};
        c.push_clip(t, 3);
        c.fill({t.x, t.y, t.w * frac, t.h}, 0, kAccent);
        c.fill({t.x + t.w * frac, t.y, t.w * (1 - frac), t.h}, 0, warm(0.12f));
        c.pop_clip();
        const Rect k{r.x + (r.w - 22) * frac, r.y, 22, 22};
        c.push_transform(0, 0, grow, k.x + 11, k.y + 11);
        c.shadow(k, 11, {0, 4, 14, 0, black(0.5f)});
        c.fill(k, 11, kInk);
        c.stroke(k, 11, 4, kAccent);
        c.pop_transform();
    };
    // The range input's own focus ring: round its 6 px track.
    if (s.focus_visible) {
        track.paint_over = [](Canvas &c, const Rect &r) {
            const Rect t{r.x, r.y + (r.h - 6) / 2, r.w, 6};
            c.stroke(t.inset(-5), 8, 2, kAccent);
        };
    }
    layout.add(box, std::move(track));
    const int out = text(ui, layout, box, format(value), body(700, 16), kInk, 0, TextAlign::Right);
    layout[out].width = output_width;
    layout[out].shrink = 0;
    return box;
}

int text_input(Ui &ui, Layout &layout, int parent, std::string_view key, const std::string &value,
               std::function<void(std::string)> change, std::function<void()> commit, TextInputOptions o) {
    const Font font = body(400, 15);
    Actions a;
    a.text = true;
    a.value = value;
    a.max_length = o.max_length;
    a.font = font;
    a.text_x = 15; // the 1 px border and 14 px of padding
    a.change = std::move(change);
    a.commit = std::move(commit);
    a.submit = std::move(o.submit);
    a.access = {.role = Role::TextInput, .name = o.name, .description = o.placeholder};
    const int id = ui.target(key, std::move(a));
    const Ui::State s = ui.state(id);
    const float lit = ui.tween(id, kOn, s.focus ? 1 : 0, 0.2, kCssEase);
    Ui::Edit *edit = s.focus ? &ui.edit(id) : nullptr;
    Canvas *canvas = &ui.canvas();
    // The caret blinks (on half a second, off half a second), lit while typing.
    const double blink = edit != nullptr ? std::fmod(ui.now() - edit->typed, 1.0) : 0;
    const bool caret = edit != nullptr && blink < 0.5;
    if (edit != nullptr) ui.redraw_at(ui.now() + (blink < 0.5 ? 0.5 : 1.0) - blink);

    Box b;
    b.height = 46;
    b.width = o.width;
    b.grow = o.grow;
    b.min_w = 0;
    b.target = id;
    b.scope = o.scope;
    b.paint = [=, value = value, placeholder = o.placeholder](Canvas &c, const Rect &r) {
        c.fill(r, 14, black(0.35f));
        c.stroke(r, 14, 1, mix(warm(0.12f), kAccent, lit));
        const LineMetrics m = canvas->metrics(font);
        const float base = m.baseline(r.y, r.h), inner = r.w - 30;
        float scroll = 0;
        if (edit != nullptr) {
            // Keep the caret in view.
            edit->cursor = std::min(edit->cursor, value.size());
            edit->anchor = std::min(edit->anchor, value.size());
            const float at = canvas->measure(std::string_view(value).substr(0, edit->cursor), font);
            if (at - edit->scroll > inner) edit->scroll = at - inner;
            if (at - edit->scroll < 0) edit->scroll = at;
            edit->scroll = std::max(0.0f, std::min(edit->scroll, canvas->measure(value, font) - inner + 1));
            scroll = edit->scroll;
        }
        c.push_clip({r.x + 1, r.y + 1, r.w - 2, r.h - 2}, 13);
        const float x = r.x + 15 - scroll;
        if (value.empty()) {
            c.text(r.x + 15, base, placeholder, font, hex(0xa9a9a9));
        } else {
            if (edit != nullptr && edit->cursor != edit->anchor) {
                const std::size_t from = std::min(edit->cursor, edit->anchor), to = std::max(edit->cursor, edit->anchor);
                const float x0 = canvas->measure(std::string_view(value).substr(0, from), font);
                const float x1 = canvas->measure(std::string_view(value).substr(0, to), font);
                c.fill({x + x0, base - m.ascent, x1 - x0, m.ascent + m.descent}, 0, hex(0xf2a541, 0.35f));
            }
            c.text(x, base, value, font, kInk);
        }
        if (caret) {
            const float at = canvas->measure(std::string_view(value).substr(0, edit->cursor), font);
            c.fill({x + at, base - m.ascent, 1, m.ascent + m.descent}, 0, kInk);
        }
        c.pop_clip();
    };
    focus_ring(b, s, 14);
    return layout.add(parent, std::move(b));
}

namespace {

int chip_box(Layout &layout, int parent, bool warn) {
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 7;
    b.height = 30;
    b.padding = Insets(0, 12);
    b.shrink = 0;
    b.paint = [warn](Canvas &c, const Rect &r) {
        c.fill(r, kPill, warm(0.06f));
        c.stroke(r, kPill, 1, warn ? hex(0xf2c14e, 0.35f) : kLine);
    };
    return layout.add(parent, std::move(b));
}

} // namespace

int chip(Ui &ui, Layout &layout, int parent, std::string label, bool warn, std::optional<Icon> lead,
         std::optional<Rgba> lead_color) {
    const int box = chip_box(layout, parent, warn);
    const Rgba color = warn ? kWarn : kInk;
    if (lead) icon(layout, box, *lead, 14, lead_color.value_or(color));
    text(ui, layout, box, std::move(label), body(600, 13), color);
    return box;
}

int dot_chip(Ui &ui, Layout &layout, int parent, std::string label) {
    const int box = chip_box(layout, parent, false);
    dot(ui, layout, box);
    text(ui, layout, box, std::move(label), body(600, 13), kInk);
    return box;
}

int soon(Ui &ui, Layout &layout, int parent, std::string label) {
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.height = 22;
    b.padding = Insets(0, 8);
    b.shrink = 0;
    b.paint = [](Canvas &c, const Rect &r) { c.fill(r, kPill, warm(0.08f)); };
    const int box = layout.add(parent, std::move(b));
    text(ui, layout, box, upper(label), body(800, 11, 0.06f), kMute);
    return box;
}

int dot(Ui &ui, Layout &layout, int parent) {
    ui.keep_animating();
    // @keyframes pulse over 2.2 s: the ring grows to 9 px and fades by 70 %, then is gone.
    const double t = std::fmod(ui.now(), 2.2) / 2.2;
    const float u = t < 0.7 ? kCssEase(static_cast<float>(t / 0.7)) : 1.0f;
    Box b;
    b.width = b.height = 8;
    b.shrink = 0;
    b.paint = [u](Canvas &c, const Rect &r) {
        if (u < 1) c.shadow(r, 4, {0, 0, 0, 9 * u, hex(0x6fd18b, 0.55f * (1 - u))});
        c.fill(r, 4, kOk);
    };
    return layout.add(parent, std::move(b));
}

int avatar(Ui &ui, Layout &layout, int parent, std::string initials, bool online) {
    Box b;
    b.width = b.height = 40;
    b.shrink = 0;
    b.align = Align::Center;
    b.justify = Justify::Center;
    b.paint = [](Canvas &c, const Rect &r) { c.fill(r, 13, Paint::linear(145, {{kAccent, 0}, {kAccent2, 1}})); };
    if (online) {
        b.paint_over = [](Canvas &c, const Rect &r) {
            const Rect d{r.right() - 10, r.bottom() - 10, 13, 13};
            c.fill(d, 6.5f, hex(0x15130f));
            c.fill(d.inset(3), 3.5f, kOk);
        };
    }
    const int box = layout.add(parent, std::move(b));
    text(ui, layout, box, std::move(initials), display(700, 15), kOnAccent);
    return box;
}

int glass(Layout &layout, int parent, Box box, float radius) {
    box.paint = [radius](Canvas &c, const Rect &r) {
        c.fill(r, radius, kGlass);
        c.stroke(r, radius, 1, kLine);
    };
    return layout.add(parent, std::move(box));
}

int notice(Layout &layout, int parent, Box box) {
    box.axis = Axis::Row;
    box.align = Align::Center;
    box.gap = 12;
    box.padding = Insets(12, 14);
    box.paint = [](Canvas &c, const Rect &r) {
        c.fill(r, 16, hex(0xf2c14e, 0.08f));
        c.stroke(r, 16, 1, hex(0xf2c14e, 0.28f));
    };
    return layout.add(parent, std::move(box));
}

int toast(Ui &ui, Layout &layout, int parent, std::string message, bool check) {
    ui.status(message); // role="status": read out when it appears
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 8;
    b.padding = Insets(12, 18);
    b.paint = [](Canvas &c, const Rect &r) {
        c.shadow(r, 14, {0, 20, 50, -10, black(0.6f)});
        c.fill(r, 14, kInk);
    };
    const int box = layout.add(parent, std::move(b));
    if (check) icon(layout, box, Icon::Check, 16, kOnAccent);
    text(ui, layout, box, std::move(message), body(700, 14), kOnAccent);
    return box;
}

int progress(Ui &ui, Layout &layout, int parent, std::string_view key, float fraction, float width) {
    const float f = ui.tween(Ui::id_of(key), kSlide, std::clamp(fraction, 0.0f, 1.0f), 0.12, kLinear);
    Box b;
    b.width = width;
    b.height = 8;
    b.shrink = 0;
    b.paint = [f](Canvas &c, const Rect &r) {
        c.fill(r, kPill, warm(0.1f));
        if (f <= 0) return;
        c.push_clip(r, kPill);
        c.fill({r.x, r.y, r.w * f, r.h}, kPill, Paint::linear(90, {{kAccent, 0}, {hex(0xffd08a), 1}}));
        c.pop_clip();
    };
    return layout.add(parent, std::move(b));
}

int ring(Ui &ui, Layout &layout, int parent) {
    ui.keep_animating();
    const float turn = static_cast<float>(std::fmod(ui.now(), 1.0)) * 360.0f; // spin 1s linear infinite
    Box b;
    b.width = b.height = 120;
    b.shrink = 0;
    b.paint = [turn](Canvas &c, const Rect &r) {
        c.stroke(r, 60, 3, warm(0.1f));
        // The top border of a round box: the quarter between the diagonals, cut along them.
        const float cx = r.x + 60, cy = r.y + 60, a0 = (-135.0f + turn) * 3.14159265f / 180.0f, a1 = a0 + 3.14159265f / 2;
        char d[256];
        std::snprintf(d, sizeof d, "M%f %f A60 60 0 0 1 %f %f L%f %f A57 57 0 0 0 %f %f Z", cx + 60 * std::cos(a0),
                      cy + 60 * std::sin(a0), cx + 60 * std::cos(a1), cy + 60 * std::sin(a1), cx + 57 * std::cos(a1),
                      cy + 57 * std::sin(a1), cx + 57 * std::cos(a0), cy + 57 * std::sin(a0));
        c.fill_path(Path::parse(d), 0, 0, 1, kAccent);
    };
    return layout.add(parent, std::move(b));
}

int badge_big(Layout &layout, int parent, bool warn) {
    Box b;
    b.width = b.height = 120;
    b.shrink = 0;
    b.align = Align::Center;
    b.justify = Justify::Center;
    b.paint = [warn](Canvas &c, const Rect &r) {
        const Rgba color = warn ? kWarn : kAccent;
        c.shadow(r, 60, {0, 0, 80, -10, color});
        c.fill(r, 60, color);
    };
    return layout.add(parent, std::move(b));
}

int step(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, StepState state) {
    const int id = Ui::id_of(key);
    const float lit = ui.tween(id, kHover, state == StepState::Todo ? 0 : 1, 0.3, kCssEase);
    const float done = ui.tween(id, kOn, state == StepState::Done ? 1 : 0, 0.4, kSpring);
    const float ring_on = ui.tween(id, kFade, state == StepState::Todo ? 0 : 1, 0.4, kSpring);
    Box row;
    row.axis = Axis::Row;
    row.align = Align::Center;
    row.gap = 10;
    const int box = layout.add(parent, std::move(row));
    Box b;
    b.width = b.height = 22;
    b.shrink = 0;
    b.align = Align::Center;
    b.justify = Justify::Center;
    b.scale = lerp(1, 1.1f, done);
    b.paint = [done, ring_on](Canvas &c, const Rect &r) {
        if (done > 0) c.fill(r, 11, kAccent, std::clamp(done, 0.0f, 1.0f));
        c.stroke(r, 11, 2, mix(warm(0.2f), kAccent, std::clamp(ring_on, 0.0f, 1.0f)));
    };
    const int bb = layout.add(box, std::move(b));
    if (state == StepState::Done) icon(layout, bb, Icon::Check, 12, kOnAccent, 4);
    text(ui, layout, box, std::move(label), body(400, 15), mix(kMute, kInk, lit));
    return box;
}


void scrollbar(Ui &ui, Layout &layout, int parent, std::string_view key, float &scroll, const Rect &area, float most) {
    if (most <= 0.5f || area.h <= 0) return;
    const float thumb = std::max(36.0f, area.h * area.h / (area.h + most));
    const float travel = std::max(1.0f, area.h - 8 - thumb);
    Actions a;
    a.nav = false;
    a.pan = [&scroll, most, travel](float dy) { scroll = std::clamp(scroll + dy * most / travel, 0.0f, most); };
    const int id = ui.target(key, std::move(a));
    const Ui::State s = ui.state(id);
    const float lit = ui.tween(id, kOn, s.hover || s.active ? 1 : 0, 0.15, kCssEase);
    Box b;
    b.absolute = true;
    b.right = 1;
    b.top = 4 + travel * std::clamp(scroll / most, 0.0f, 1.0f);
    b.width = 12; // wider than it looks, for the pointer
    b.height = thumb;
    b.target = id;
    b.paint = [lit](Canvas &c, const Rect &r) {
        const float w = 6 + 2 * lit;
        c.fill({r.right() - w - 2, r.y, w, r.h}, w / 2, warm(0.15f + 0.15f * lit));
    };
    layout.add(parent, std::move(b));
}

} // namespace mhf::launcher::ui
