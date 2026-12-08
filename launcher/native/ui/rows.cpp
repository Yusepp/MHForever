#include "rows.hpp"

#include "theme.hpp"
#include "widgets.hpp"

#include <utility>

namespace mhf::launcher::ui {

using namespace theme;

int page_title(Ui &ui, Layout &l, int parent, std::string title, std::string line) {
    Box b;
    b.gap = 6;
    b.shrink = 0;
    const int t = l.add(parent, std::move(b));
    text(ui, l, t, std::move(title), display(700, 38, -0.02f), kInk);
    paragraph(ui, l, t, std::move(line), body(400, 16), kMute, 1.5f);
    return t;
}

int section(Ui &ui, Layout &l, int parent, std::string title) {
    ui.row_label({}); // a section's controls outside rows have names of their own
    Box b;
    b.padding = Insets(8, 26, 14, 26);
    b.shrink = 0;
    const int s = glass(l, parent, std::move(b));
    Box h;
    h.padding = Insets(18, 0, 4, 0); // h3's margins
    const int hb = l.add(s, std::move(h));
    text(ui, l, hb, std::move(title), display(700, 18), kInk);
    return s;
}

void end_section(Layout &l, int s) {
    const int last = l[s].last;
    if (last >= 0) l[last].paint_over = nullptr;
}

Row setting_row(Ui &ui, Layout &l, int parent, std::string label, std::string help, float label_width) {
    ui.row_label(label); // names the row's control (the web launcher's aria-label)
    Box row;
    row.axis = Axis::Row;
    row.align = Align::Center;
    row.justify = Justify::SpaceBetween;
    row.gap = 20;
    row.padding = Insets(18, 0);
    row.wrap = true;
    row.paint_over = [](Canvas &c, const Rect &r) { c.fill({r.x, r.bottom() - 1, r.w, 1}, 0, kLine); };
    const int r = l.add(parent, std::move(row));
    Box lab;
    lab.gap = 4;
    if (label_width > 0) {
        lab.width = label_width;
        lab.shrink = 0;
    } else {
        lab.min_w = 200;
        lab.grow = 1;
        lab.basis = 0;
    }
    const int b = l.add(r, std::move(lab));
    text(ui, l, b, std::move(label), body(700, 16), kInk);
    if (!help.empty()) paragraph(ui, l, b, std::move(help), body(400, 13), kMute, 1.36f);
    return {r, b};
}

int code_box(Ui &ui, Layout &l, int parent, std::string_view key, const std::string &code, std::function<void()> copy,
             bool nav_default) {
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.justify = Justify::SpaceBetween;
    b.gap = 10;
    b.padding = Insets(10, 12);
    b.paint = [](Canvas &c, const Rect &r) {
        c.fill(r, 14, hex(0x000000, 0.35f));
        c.stroke(r, 14, 1, warm(0.08f));
    };
    const int box = l.add(parent, std::move(b));
    // ponytail: .code is a monospace face; the launcher ships none yet, so Manrope with the same tracking.
    text(ui, l, box, code.empty() ? "—" : code, body(600, 14, 0.1f), kInk);
    copy_button(ui, l, box, key, "Copy", std::move(copy),
                {.icon = Icon::Copy, .nav_default = nav_default, .name = "Copy friend code"});
    return box;
}

int row_actions(Layout &l, int parent) {
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 8;
    b.wrap = true;
    return l.add(parent, std::move(b));
}

} // namespace mhf::launcher::ui
