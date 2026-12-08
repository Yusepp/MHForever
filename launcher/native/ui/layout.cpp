#include "layout.hpp"

#include <algorithm>
#include <cmath>

namespace mhf::launcher::ui {

namespace {

float pad_w(const Box &b) { return b.padding.left + b.padding.right; }
float pad_h(const Box &b) { return b.padding.top + b.padding.bottom; }
bool fixed(float v) { return v != kNone; }
float clamp_w(const Box &b, float w) { return std::max(std::min(w, b.max_w), std::max(b.min_w, 0.0f)); }
float clamp_h(const Box &b, float h) { return std::max(std::min(h, b.max_h), b.min_h); }
bool is_container(const Box &b) { return !b.measure; }

} // namespace

int Layout::add(int parent, Box box) {
    box.parent = parent;
    box.first = box.last = box.next = -1;
    const int index = static_cast<int>(boxes_.size());
    boxes_.push_back(std::move(box));
    if (parent >= 0) {
        Box &p = boxes_[static_cast<std::size_t>(parent)];
        if (p.last >= 0) boxes_[static_cast<std::size_t>(p.last)].next = index;
        else p.first = index;
        p.last = index;
    }
    return index;
}

void Layout::run(Rect viewport) {
    if (boxes_.empty()) return;
    memo_.assign(boxes_.size(), Memo{});
    place(0, viewport);
}

float Layout::min_content_w(int i) {
    const Box &b = (*this)[i];
    if (fixed(b.width)) return clamp_w(b, b.width);
    float w = 0;
    if (!is_container(b)) {
        w = b.measure(0).w;
    } else if (b.axis == Axis::Row && !b.wrap && b.grid_min <= 0) {
        int n = 0;
        each_child(i, [&](int c) {
            if ((*this)[c].absolute) return;
            const Box &cb = (*this)[c];
            w += cb.min_w >= 0 ? cb.min_w : min_content_w(c);
            ++n;
        });
        w += b.gap * static_cast<float>(std::max(n - 1, 0));
    } else {
        each_child(i, [&](int c) {
            if (!(*this)[c].absolute) w = std::max(w, min_content_w(c));
        });
    }
    return clamp_w(b, w + pad_w(b));
}

float Layout::fit_width(int i, float avail) {
    if (memo_.size() != boxes_.size()) memo_.assign(boxes_.size(), Memo{});
    Memo &m = memo_[static_cast<std::size_t>(i)];
    if (m.fit_avail == avail) return m.fit;
    const Box &b = (*this)[i];
    float w;
    if (fixed(b.width)) {
        w = b.width;
    } else if (b.aspect > 0 && fixed(b.height)) {
        w = b.height * b.aspect;
    } else if (!is_container(b)) {
        w = b.measure(std::max(0.0f, avail - pad_w(b))).w + pad_w(b);
    } else if (b.grid_min > 0) {
        w = avail;
    } else {
        const float inner = std::max(0.0f, avail - pad_w(b));
        float content = 0;
        int n = 0;
        each_child(i, [&](int c) {
            if ((*this)[c].absolute) return;
            const float cw = fit_width(c, inner);
            content = b.axis == Axis::Row ? content + cw : std::max(content, cw);
            ++n;
        });
        if (b.axis == Axis::Row) content = std::min(content + b.gap * static_cast<float>(std::max(n - 1, 0)), inner);
        w = content + pad_w(b);
    }
    w = clamp_w(b, w);
    memo_[static_cast<std::size_t>(i)] = {avail, w, m.height_w, m.height};
    return w;
}

float Layout::child_width(int parent, int c, float inner_w) {
    const Box &p = (*this)[parent], &cb = (*this)[c];
    if (fixed(cb.width)) return clamp_w(cb, cb.width);
    if (p.align == Align::Stretch && !cb.self_center && !(cb.aspect > 0 && fixed(cb.height))) return clamp_w(cb, inner_w);
    return std::min(fit_width(c, inner_w), std::max(inner_w, min_content_w(c)));
}

void Layout::resolve_row(int i, float inner_w, std::vector<int> &order, std::vector<float> &widths, std::vector<Line> &lines) {
    const Box &b = (*this)[i];
    order.clear();
    widths.clear();
    lines.clear();
    std::vector<float> base, low;
    each_child(i, [&](int c) {
        const Box &cb = (*this)[c];
        if (cb.absolute) return;
        order.push_back(c);
        float basis = fixed(cb.basis) ? cb.basis : fixed(cb.width) ? cb.width : fit_width(c, inner_w);
        const float floor = cb.min_w >= 0 ? cb.min_w : min_content_w(c);
        base.push_back(basis);
        low.push_back(floor);
        widths.push_back(std::max(std::min(basis, cb.max_w), floor));
    });
    // Lines: as many items as fit, by their hypothetical widths.
    Line line;
    float used = 0;
    for (int k = 0; k < static_cast<int>(order.size()); ++k) {
        const float add = widths[static_cast<std::size_t>(k)] + (k > line.from ? b.gap : 0.0f);
        if (b.wrap && k > line.from && used + add > inner_w) {
            line.to = k;
            lines.push_back(line);
            line = {k, k};
            used = widths[static_cast<std::size_t>(k)];
        } else {
            used += add;
        }
    }
    line.to = static_cast<int>(order.size());
    lines.push_back(line);
    // Flexible lengths, per line: grow into free space, or shrink in proportion to shrink x basis, never below the floor.
    for (const Line &l : lines) {
        for (int round = 0; round < 4; ++round) {
            float sum = b.gap * static_cast<float>(std::max(l.to - l.from - 1, 0));
            for (int k = l.from; k < l.to; ++k) sum += widths[static_cast<std::size_t>(k)];
            const float free = inner_w - sum;
            if (std::fabs(free) < 0.01f) break;
            float weight = 0;
            for (int k = l.from; k < l.to; ++k) {
                const Box &cb = (*this)[order[static_cast<std::size_t>(k)]];
                const float w = widths[static_cast<std::size_t>(k)];
                if (free > 0 && w < cb.max_w) weight += cb.grow;
                if (free < 0 && w > low[static_cast<std::size_t>(k)]) weight += cb.shrink * base[static_cast<std::size_t>(k)];
            }
            if (weight <= 0) break;
            for (int k = l.from; k < l.to; ++k) {
                const Box &cb = (*this)[order[static_cast<std::size_t>(k)]];
                float &w = widths[static_cast<std::size_t>(k)];
                if (free > 0 && w < cb.max_w) w = std::min(cb.max_w, w + free * cb.grow / weight);
                if (free < 0 && w > low[static_cast<std::size_t>(k)])
                    w = std::max(low[static_cast<std::size_t>(k)], w + free * cb.shrink * base[static_cast<std::size_t>(k)] / weight);
            }
        }
    }
}

int Layout::grid_columns(int i, float inner_w) const {
    const Box &b = (*this)[i];
    int n = std::max(1, static_cast<int>(std::floor((inner_w + b.gap) / (b.grid_min + b.gap))));
    if (!b.grid_fill) {
        int items = 0;
        each_child(i, [&](int c) { items += (*this)[c].absolute ? 0 : 1; });
        n = std::max(1, std::min(n, items));
    }
    return n;
}

float Layout::height_at(int i, float w) {
    if (memo_.size() != boxes_.size()) memo_.assign(boxes_.size(), Memo{});
    Memo &m = memo_[static_cast<std::size_t>(i)];
    if (m.height_w == w) return m.height;
    const Box &b = (*this)[i];
    float h = 0;
    const float inner_w = std::max(0.0f, w - pad_w(b));
    if (fixed(b.height)) {
        h = b.height;
    } else if (b.scroll) {
        h = pad_h(b); // overflow-y: auto: its content scrolls rather than sizes it; it takes its size from its parent
    } else if (b.aspect > 0) {
        h = w / b.aspect;
    } else if (!is_container(b)) {
        h = b.measure(inner_w).h + pad_h(b);
    } else if (b.grid_min > 0) {
        const int n = grid_columns(i, inner_w);
        const float col = (inner_w - b.gap * static_cast<float>(n - 1)) / static_cast<float>(n);
        const float row_gap = b.row_gap >= 0 ? b.row_gap : b.gap;
        float row = 0;
        int k = 0, rows = 0;
        each_child(i, [&](int c) {
            if ((*this)[c].absolute) return;
            row = std::max(row, height_at(c, col));
            if (++k % n == 0) {
                h += row + (rows++ > 0 ? row_gap : 0.0f);
                row = 0;
            }
        });
        if (k % n != 0) h += row + (rows > 0 ? row_gap : 0.0f);
        h += pad_h(b);
    } else if (b.axis == Axis::Column) {
        int n = 0;
        each_child(i, [&](int c) {
            if ((*this)[c].absolute) return;
            h += height_at(c, child_width(i, c, inner_w));
            ++n;
        });
        h += b.gap * static_cast<float>(std::max(n - 1, 0)) + pad_h(b);
    } else {
        std::vector<int> order;
        std::vector<float> widths;
        std::vector<Line> lines;
        resolve_row(i, inner_w, order, widths, lines);
        const float row_gap = b.row_gap >= 0 ? b.row_gap : b.gap;
        for (std::size_t l = 0; l < lines.size(); ++l) {
            float line_h = 0;
            for (int k = lines[l].from; k < lines[l].to; ++k)
                line_h = std::max(line_h, height_at(order[static_cast<std::size_t>(k)], widths[static_cast<std::size_t>(k)]));
            h += line_h + (l > 0 ? row_gap : 0.0f);
        }
        h += pad_h(b);
    }
    h = clamp_h(b, h);
    memo_[static_cast<std::size_t>(i)] = {m.fit_avail, m.fit, w, h};
    return h;
}

float Layout::baseline_at(int i, float w) {
    const Box &b = (*this)[i];
    if (!is_container(b)) return b.padding.top + b.measure(std::max(0.0f, w - pad_w(b))).baseline;
    for (int c = b.first; c >= 0; c = (*this)[c].next) {
        if ((*this)[c].absolute) continue;
        return b.padding.top + baseline_at(c, b.axis == Axis::Column ? child_width(i, c, w - pad_w(b)) : fit_width(c, w - pad_w(b)));
    }
    return height_at(i, w); // no baseline: the bottom edge
}

void Layout::place(int i, Rect r) {
    Box &b = (*this)[i];
    b.rect = r;
    const Rect inner{r.x + b.padding.left, r.y + b.padding.top, std::max(0.0f, r.w - pad_w(b)), std::max(0.0f, r.h - pad_h(b))};
    if (!is_container(b)) {
        b.baseline = b.padding.top + b.measure(inner.w).baseline;
    } else if (b.grid_min > 0) {
        place_grid(i, inner);
    } else if (b.axis == Axis::Row) {
        place_row(i, inner);
    } else {
        place_column(i, inner);
    }
    each_child(i, [&](int c) {
        if ((*this)[c].absolute) place_absolute(c, {r.x, r.y, r.w, r.h});
    });
}

void Layout::place_column(int i, Rect inner) {
    std::vector<int> order;
    std::vector<float> widths, heights;
    float total = 0, grow = 0;
    each_child(i, [&](int c) {
        if ((*this)[c].absolute) return;
        const float w = child_width(i, c, inner.w);
        order.push_back(c);
        widths.push_back(w);
        heights.push_back(height_at(c, w));
        total += heights.back();
        grow += (*this)[c].grow;
    });
    Box &b = (*this)[i];
    const auto n = static_cast<float>(order.size());
    total += b.gap * std::max(n - 1.0f, 0.0f);
    float free = b.scroll ? 0.0f : inner.h - total;
    if (free > 0 && grow > 0) {
        for (std::size_t k = 0; k < order.size(); ++k) {
            const Box &cb = (*this)[order[k]];
            if (cb.grow > 0) heights[k] = clamp_h(cb, heights[k] + free * cb.grow / grow);
        }
        free = 0;
    }
    float y = inner.y, gap = b.gap;
    if (free > 0) {
        if (b.justify == Justify::Center) y += free * 0.5f;
        if (b.justify == Justify::End) y += free;
        if (b.justify == Justify::SpaceBetween && order.size() > 1) gap += free / (n - 1.0f);
    }
    if (b.scroll) {
        b.content_h = total;
        b.scroll_y = std::clamp(b.scroll_y, 0.0f, std::max(0.0f, total - inner.h));
        y -= b.scroll_y;
    }
    const Align align = b.align;
    for (std::size_t k = 0; k < order.size(); ++k) {
        const Box &cb = (*this)[order[k]];
        float x = inner.x;
        const Align a = cb.self_center ? Align::Center : align;
        if (a == Align::Center) x += (inner.w - widths[k]) * 0.5f;
        if (a == Align::End) x += inner.w - widths[k];
        place(order[k], {x, y, widths[k], heights[k]});
        if (k == 0) (*this)[i].baseline = (*this)[i].padding.top + (*this)[order[k]].baseline + (y - inner.y);
        y += heights[k] + gap;
    }
}

void Layout::place_row(int i, Rect inner) {
    std::vector<int> order;
    std::vector<float> widths;
    std::vector<Line> lines;
    resolve_row(i, inner.w, order, widths, lines);
    const Box &b = (*this)[i]; // no box is added while laying out: references hold
    const float row_gap = b.row_gap >= 0 ? b.row_gap : b.gap;
    float y = inner.y;
    for (const Line &l : lines) {
        std::vector<float> heights, baselines;
        float line_h = 0, max_base = 0, sum = b.gap * static_cast<float>(std::max(l.to - l.from - 1, 0));
        for (int k = l.from; k < l.to; ++k) {
            const int c = order[static_cast<std::size_t>(k)];
            const float w = widths[static_cast<std::size_t>(k)];
            heights.push_back(height_at(c, w));
            baselines.push_back(b.align == Align::Baseline ? baseline_at(c, w) : 0.0f);
            line_h = std::max(line_h, heights.back());
            max_base = std::max(max_base, baselines.back());
            sum += w;
        }
        if (b.align == Align::Baseline) {
            line_h = 0;
            for (std::size_t k = 0; k < heights.size(); ++k) line_h = std::max(line_h, max_base - baselines[k] + heights[k]);
        }
        if (lines.size() == 1 && !b.wrap) line_h = std::max(line_h, inner.h); // a single line spans the container
        float x = inner.x, gap = b.gap;
        const float free = inner.w - sum;
        if (free > 0) {
            if (b.justify == Justify::Center) x += free * 0.5f;
            if (b.justify == Justify::End) x += free;
            if (b.justify == Justify::SpaceBetween && l.to - l.from > 1) gap += free / static_cast<float>(l.to - l.from - 1);
        }
        for (int k = l.from; k < l.to; ++k) {
            const int c = order[static_cast<std::size_t>(k)];
            const std::size_t j = static_cast<std::size_t>(k - l.from);
            const Box &cb = (*this)[c];
            float h = heights[j], top = y;
            const Align a = cb.self_center ? Align::Center : b.align;
            if (a == Align::Stretch && !fixed(cb.height) && cb.aspect <= 0) h = clamp_h(cb, line_h);
            if (a == Align::Center) top += (line_h - h) * 0.5f;
            if (a == Align::End) top += line_h - h;
            if (a == Align::Baseline) top += max_base - baselines[j];
            place(c, {x, top, widths[static_cast<std::size_t>(k)], h});
            x += widths[static_cast<std::size_t>(k)] + gap;
        }
        if (&l == &lines.front() && l.to > l.from) {
            const Box &first = (*this)[order[static_cast<std::size_t>(l.from)]];
            (*this)[i].baseline = first.rect.y - (*this)[i].rect.y + first.baseline;
        }
        y += line_h + row_gap;
    }
}

void Layout::place_grid(int i, Rect inner) {
    const Box &b = (*this)[i];
    const int n = grid_columns(i, inner.w);
    const float col = (inner.w - b.gap * static_cast<float>(n - 1)) / static_cast<float>(n);
    const float row_gap = b.row_gap >= 0 ? b.row_gap : b.gap;
    std::vector<int> items;
    each_child(i, [&](int c) {
        if (!(*this)[c].absolute) items.push_back(c);
    });
    float y = inner.y;
    for (std::size_t r = 0; r < items.size(); r += static_cast<std::size_t>(n)) {
        const std::size_t end = std::min(items.size(), r + static_cast<std::size_t>(n));
        float row = 0;
        for (std::size_t k = r; k < end; ++k) row = std::max(row, height_at(items[k], col));
        for (std::size_t k = r; k < end; ++k) {
            const Box &cb = (*this)[items[k]];
            const float h = fixed(cb.height) || cb.aspect > 0 ? height_at(items[k], col) : row;
            place(items[k], {inner.x + static_cast<float>(k - r) * (col + b.gap), y, col, h});
        }
        y += row + row_gap;
    }
}

void Layout::place_absolute(int c, Rect pb) {
    const Box &cb = (*this)[c];
    float w = fixed(cb.width) ? cb.width
              : fixed(cb.left) && fixed(cb.right) ? pb.w - cb.left - cb.right
                                                 : fit_width(c, pb.w);
    w = clamp_w(cb, w);
    float h = fixed(cb.height) ? cb.height : fixed(cb.top) && fixed(cb.bottom) ? pb.h - cb.top - cb.bottom : height_at(c, w);
    h = clamp_h(cb, h);
    const float x = fixed(cb.left) ? pb.x + cb.left : fixed(cb.right) ? pb.right() - cb.right - w : pb.x;
    const float y = fixed(cb.top) ? pb.y + cb.top : fixed(cb.bottom) ? pb.bottom() - cb.bottom - h : pb.y;
    place(c, {x, y, w, h});
}

} // namespace mhf::launcher::ui
