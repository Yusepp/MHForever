#include "ui.hpp"

#include <algorithm>
#include <cmath>
#include <functional>
#include <string_view>

namespace mhf::launcher::ui {

namespace {

std::uint64_t slot_key(int id, int slot) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(id)) << 8U) | static_cast<std::uint8_t>(slot);
}

std::size_t char_count(std::string_view s) {
    std::size_t n = 0;
    for (const char c : s) n += (static_cast<unsigned char>(c) & 0xC0U) != 0x80U ? 1 : 0;
    return n;
}

} // namespace

std::size_t prev_char(std::string_view s, std::size_t i) {
    if (i == 0) return 0;
    --i;
    while (i > 0 && (static_cast<unsigned char>(s[i]) & 0xC0U) == 0x80U) --i;
    return i;
}

std::size_t next_char(std::string_view s, std::size_t i) {
    if (i >= s.size()) return s.size();
    ++i;
    while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0U) == 0x80U) ++i;
    return i;
}

int Ui::id_of(std::string_view key) { return static_cast<int>(std::hash<std::string_view>{}(key) & 0x3FFFFFFFU); }

void Ui::begin(double now) {
    now_ = now;
    animating_ = false;
    redraw_at_ = 0;
    actions_.clear();
    pointer_tracked_ = false;
    pointer_watched_.clear();
    back_ = nullptr;
    row_label_.clear();
    status_.clear();
    for (auto &[key, s] : slots_) s.used = false;
    // A flick: the wheel goes on at the finger's speed, slowing down (about as fast as a phone's list).
    if (fling_ != 0 && !panning_) {
        const auto dt = static_cast<float>(std::clamp(now - fling_at_, 0.0, 0.1));
        fling_at_ = now;
        wheel_ -= fling_ * dt;
        fling_ *= std::exp(-4.0f * dt);
        if (std::abs(fling_) < 20.0f) fling_ = 0;
        else animating_ = true;
    }
}

void Ui::finish(const Layout &layout) {
    targets_.clear();
    rects_.clear();
    content_h_.clear();
    // Scopes and layers pass down to the boxes inside (a parent comes before its children).
    scope_of_.assign(static_cast<std::size_t>(layout.size()), 0);
    layer_of_.assign(scope_of_.size(), 0);
    layered_.clear();
    for (int i = 0; i < layout.size(); ++i) {
        const Box &b = layout[i];
        const auto at = static_cast<std::size_t>(i);
        const auto up = static_cast<std::size_t>(b.parent);
        const int scope = scope_of_[at] = b.scope != 0 ? b.scope : b.parent >= 0 ? scope_of_[up] : 0;
        const int layer = layer_of_[at] = b.layer != 0 ? b.layer : b.parent >= 0 ? layer_of_[up] : 0;
        if (b.track >= 0) {
            rects_[b.track] = b.rect;
            content_h_[b.track] = b.content_h;
        }
        if (b.blocks) layered_.push_back({layer, {-1, b.rect, scope, false}});
        if (b.target < 0) continue;
        rects_[b.target] = b.rect;
        const auto act = actions_.find(b.target);
        if (act != actions_.end()) act->second.rect = b.rect;
        layered_.push_back({layer, {b.target, b.rect, scope, b.nav_default, act == actions_.end() || act->second.nav}});
    }
    // Hits go to what is drawn last: the layers after the rest.
    std::stable_sort(layered_.begin(), layered_.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &[layer, t] : layered_) targets_.push_back(t);
    // Transitions of controls that are gone this frame go with them.
    std::erase_if(slots_, [](const auto &entry) { return !entry.second.used; });
    std::erase_if(edits_, [this](const auto &entry) { return !actions_.contains(entry.first); });
    // What the pointer is over may have moved under it (a page changed, a list scrolled).
    if (pointer_x_ >= 0 && !lifted_ && !panning_) hover_ = hit(targets_, pointer_x_, pointer_y_);
    if (focus_ >= 0 && !actions_.contains(focus_)) focus_ = -1;
    if (wanted_focus_ >= 0 && actions_.contains(wanted_focus_)) {
        set_focus(wanted_focus_, true);
        wanted_focus_ = -1;
    }
}

float Ui::content_height(int id) const {
    const auto it = content_h_.find(id);
    return it != content_h_.end() ? it->second : 0.0f;
}

Rect Ui::rect_of(int id) const {
    const auto it = rects_.find(id);
    return it != rects_.end() ? it->second : Rect{};
}

bool Ui::pointer_in(int id) const {
    if (std::find(pointer_watched_.begin(), pointer_watched_.end(), id) == pointer_watched_.end())
        pointer_watched_.push_back(id);
    const auto it = rects_.find(id);
    return pointer_x_ >= 0 && it != rects_.end() && it->second.contains(pointer_x_, pointer_y_);
}

int Ui::target(std::string_view key, Actions actions) {
    const int id = id_of(key);
    if (actions.access.name.empty()) actions.access.name = row_label_;
    actions_[id] = std::move(actions);
    return id;
}

std::vector<Ui::Node> Ui::nodes() const {
    std::vector<Node> out;
    const int scope = top_scope(targets_);
    for (const Target &t : targets_) {
        if (t.id < 0 || !t.nav || t.scope != scope || t.rect.w <= 0 || t.rect.h <= 0) continue;
        const auto it = actions_.find(t.id);
        if (it == actions_.end()) continue;
        const Actions &a = it->second;
        Node n;
        n.id = t.id;
        n.rect = t.rect;
        n.access = a.access;
        n.click = static_cast<bool>(a.activate);
        n.steps = static_cast<bool>(a.step);
        n.text = a.text;
        if (a.text) n.text_value = a.value;
        out.push_back(std::move(n));
    }
    return out;
}

void Ui::focus_id(int id) {
    if (actions_.contains(id)) set_focus(id, true);
}

void Ui::press(int id) {
    const auto it = actions_.find(id);
    if (it == actions_.end()) return;
    set_focus(id, true);
    if (const auto act = it->second.activate) act();
}

void Ui::step_id(int id, int steps) {
    const auto it = actions_.find(id);
    if (it == actions_.end() || !it->second.step) return;
    set_focus(id, true);
    const auto step = it->second.step;
    step(steps);
}

void Ui::set_text(int id, std::string text) {
    const auto it = actions_.find(id);
    if (it == actions_.end() || !it->second.text) return;
    const Actions a = it->second;
    if (a.max_length > 0) {
        std::size_t chars = 0, at = 0;
        while (at < text.size() && chars < a.max_length) at = next_char(text, at), ++chars;
        text.resize(at);
    }
    if (a.change) a.change(text);
    if (a.commit) a.commit();
}

Ui::State Ui::state(int id) const {
    State s;
    s.hover = id == hover_ && (pressed_ < 0 || pressed_ == id);
    s.active = id == pressed_ && id == hover_;
    s.focus = id == focus_;
    s.focus_visible = s.focus && focus_visible_;
    return s;
}

Ui::Slot &Ui::slot(int id, int slot, bool &created) {
    auto [it, inserted] = slots_.try_emplace(slot_key(id, slot));
    created = inserted;
    it->second.used = true;
    return it->second;
}

float Ui::tween(int id, int n, float target, double duration, CubicBezier curve, double delay) {
    bool created = false;
    Slot &s = slot(id, n, created);
    if (created) s.tween = Tween(target, duration, curve, delay);
    s.tween.set(target, now_);
    if (s.tween.moving(now_)) animating_ = true;
    return s.tween.value(now_);
}

float Ui::spring(int id, int n, float target, float stiffness, float damping, float from) {
    bool created = false;
    Slot &s = slot(id, n, created);
    if (created) s.spring = Spring(from, stiffness, damping);
    s.spring.set(target, now_);
    if (s.spring.moving(now_)) animating_ = true;
    return s.spring.value(now_);
}

void Ui::set_focus(int id, bool visible) {
    if (id != focus_ && focus_ >= 0) {
        // Leaving a text field commits it (onBlur).
        if (auto it = actions_.find(focus_); it != actions_.end() && it->second.text && it->second.commit) {
            const auto commit = it->second.commit;
            focus_ = -1;
            commit();
        }
    }
    if (id != focus_ && id >= 0) {
        if (auto it = actions_.find(id); it != actions_.end() && it->second.text) {
            Edit &e = edits_[id];
            e.cursor = e.anchor = it->second.value.size(); // the caret at the end, as focus() puts it
            e.typed = now_;
        }
    }
    focus_ = id;
    // Text fields show their focus however they got it (:focus-visible matches them on a click too).
    const auto it = actions_.find(id);
    focus_visible_ = visible || (it != actions_.end() && it->second.text);
}

bool Ui::pointer_move(float x, float y, bool touch) {
    const float prev_x = pointer_x_, prev_y = pointer_y_;
    const int prev_hover = hover_;
    const bool prev_panning = panning_;
    const bool prev_pad = pad_used_;
    const float prev_wheel = wheel_;
    bool watched_changed = false;
    for (int id : pointer_watched_) {
        const auto it = rects_.find(id);
        if (it == rects_.end()) continue;
        const bool was = prev_x >= 0 && it->second.contains(prev_x, prev_y);
        const bool now = x >= 0 && it->second.contains(x, y);
        if (was || now) watched_changed = true;
    }
    const float moved_y = y - pointer_y_;
    pointer_x_ = x;
    pointer_y_ = y;
    pad_used_ = false;
    lifted_ = false;
    touch_ = touch;
    if (touch && (pressed_ >= 0 || panning_ || touch_down_)) {
        // A finger that moves far enough scrolls (unless it holds a slider or a scrollbar, which follow it).
        const auto it = actions_.find(pressed_);
        const bool follows = it != actions_.end() && (it->second.drag || it->second.pan);
        if (!panning_ && !follows && std::hypot(x - down_x_, y - down_y_) > kTouchSlop) {
            panning_ = true;
            pressed_ = -1;
            hover_ = -1;
            last_y_ = y;
            last_move_ = input_now();
        }
        if (panning_) {
            const float dy = y - last_y_;
            wheel_ -= dy;
            // The flick's speed: the last moves count most.
            const double dt = std::max(input_now() - last_move_, 1e-3);
            fling_ = 0.6f * fling_ + 0.4f * static_cast<float>(dy / dt);
            last_y_ = y;
            last_move_ = input_now();
            return true;
        }
    }
    hover_ = hit(targets_, x, y);
    bool dragged = false;
    if (pressed_ >= 0) {
        auto it = actions_.find(pressed_);
        if (it != actions_.end() && it->second.drag) {
            it->second.drag(x - it->second.rect.x, it->second.rect.w);
            dragged = true;
        }
        if (it != actions_.end() && it->second.pan && moved_y != 0) {
            it->second.pan(moved_y);
            dragged = true;
        }
    }
    return hover_ != prev_hover || dragged || panning_ != prev_panning || prev_pad || wheel_ != prev_wheel ||
           pointer_tracked_ || watched_changed;
}

void Ui::pointer_down(float x, float y, bool touch) {
    fling_ = 0; // a finger on a moving list stops it
    panning_ = false;
    touch_down_ = touch;
    down_x_ = x;
    down_y_ = y;
    pointer_x_ = x;
    pointer_y_ = y;
    pointer_move(x, y, touch);
    pressed_ = hover_;
    auto it = actions_.find(pressed_);
    if (it == actions_.end() || it->second.nav) set_focus(hover_, false); // a click focuses, without showing it
    if (pressed_ < 0 || it == actions_.end()) return;
    Actions &a = it->second;
    if (a.drag) a.drag(x - a.rect.x, a.rect.w);
    if (a.text) {
        // The caret goes to the character boundary nearest the click.
        Edit &e = edits_[pressed_];
        const float at = x - a.rect.x - a.text_x + e.scroll;
        std::size_t best = 0;
        float best_d = std::abs(at);
        for (std::size_t i = next_char(a.value, 0); i <= a.value.size(); i = next_char(a.value, i)) {
            const float d = std::abs(canvas_.measure(std::string_view(a.value).substr(0, i), a.font) - at);
            if (d < best_d) best_d = d, best = i;
            if (i == a.value.size()) break;
        }
        e.cursor = e.anchor = best;
        e.typed = now_;
    }
}

void Ui::pointer_up(float x, float y, bool touch) {
    if (panning_) {
        panning_ = false;
        touch_down_ = false;
        // Too slow, or held still before lifting: no flick.
        if (std::abs(fling_) < 150.0f || input_now() - last_move_ > 0.1) fling_ = 0;
        fling_at_ = now_;
        if (fling_ != 0) animating_ = true;
        lifted_ = true;
        hover_ = -1;
        return;
    }
    touch_down_ = false;
    pointer_move(x, y, touch);
    const int was = pressed_;
    pressed_ = -1;
    if (was >= 0 && was == hover_) {
        if (auto it = actions_.find(was); it != actions_.end() && it->second.activate) it->second.activate();
    }
    if (touch) { // a lifted finger hovers nothing
        lifted_ = true;
        hover_ = -1;
    }
}

void Ui::pointer_leave() {
    pointer_x_ = pointer_y_ = -1;
    hover_ = -1;
}

void Ui::navigate(Dir dir, bool pad) {
    if (paused_) return;
    if (pad) pad_used_ = true;
    if (focus_ >= 0 && (dir == Dir::Left || dir == Dir::Right)) {
        if (auto it = actions_.find(focus_); it != actions_.end() && it->second.step) {
            focus_visible_ = true;
            return it->second.step((dir == Dir::Left ? -1 : 1) * (pad ? 5 : 1));
        }
    }
    if (const int next = ui::navigate(targets_, focus_, dir); next >= 0) set_focus(next, true);
}

void Ui::tab(bool forward) {
    if (paused_) return;
    if (const int next = tab_order(targets_, focus_, forward); next >= 0) set_focus(next, true);
}

void Ui::activate(bool pad) {
    if (paused_) return;
    if (pad) pad_used_ = true;
    if (focus_ < 0) return navigate(Dir::Down, pad);
    if (auto it = actions_.find(focus_); it != actions_.end() && it->second.activate) it->second.activate();
}

void Ui::back() {
    if (paused_) return;
    if (back_) back_();
}

Actions *Ui::field() {
    if (focus_ < 0) return nullptr;
    const auto it = actions_.find(focus_);
    return it != actions_.end() && it->second.text ? &it->second : nullptr;
}

bool Ui::editing() const {
    if (focus_ < 0) return false;
    const auto it = actions_.find(focus_);
    return it != actions_.end() && it->second.text;
}

void Ui::replace_selection(std::string_view with) {
    Actions *a = field();
    if (a == nullptr) return;
    Edit &e = edits_[focus_];
    const std::size_t from = std::min({e.cursor, e.anchor, a->value.size()});
    const std::size_t to = std::min(std::max(e.cursor, e.anchor), a->value.size());
    std::string next = a->value.substr(0, from);
    // maxLength counts characters: what does not fit is dropped, whole characters only.
    std::string_view add = with;
    if (a->max_length > 0) {
        const std::size_t kept = char_count(next) + char_count(std::string_view(a->value).substr(to));
        const std::size_t room = a->max_length > kept ? a->max_length - kept : 0;
        std::size_t end = 0;
        for (std::size_t n = 0; n < room && end < add.size(); ++n) end = next_char(add, end);
        add = add.substr(0, end);
    }
    next += add;
    next += a->value.substr(to);
    e.cursor = e.anchor = from + add.size();
    e.typed = now_;
    if (next == a->value) return;
    a->value = next; // later keys of this frame see it before the page rebuilds
    if (a->change) a->change(std::move(next));
}

void Ui::type(std::string_view utf8) { replace_selection(utf8); }

void Ui::edit_key(EditKey key, bool shift) {
    Actions *a = field();
    if (a == nullptr) return;
    Edit &e = edits_[focus_];
    const std::string &v = a->value;
    e.cursor = std::min(e.cursor, v.size());
    e.anchor = std::min(e.anchor, v.size());
    const bool selected = e.cursor != e.anchor;
    const auto move_to = [&](std::size_t to) {
        e.cursor = to;
        if (!shift) e.anchor = to;
        e.typed = now_;
    };
    switch (key) {
    case EditKey::Left: move_to(selected && !shift ? std::min(e.cursor, e.anchor) : prev_char(v, e.cursor)); break;
    case EditKey::Right: move_to(selected && !shift ? std::max(e.cursor, e.anchor) : next_char(v, e.cursor)); break;
    case EditKey::Home: move_to(0); break;
    case EditKey::End: move_to(v.size()); break;
    case EditKey::Backspace:
        if (!selected) e.anchor = prev_char(v, e.cursor);
        replace_selection({});
        break;
    case EditKey::Delete:
        if (!selected) e.anchor = next_char(v, e.cursor);
        replace_selection({});
        break;
    case EditKey::Enter:
        if (a->submit) {
            const auto submit = a->submit; // it may rebuild what `a` points into
            submit();
        } else {
            blur(); // (e.target).blur(): commits
        }
        break;
    case EditKey::SelectAll:
        e.anchor = 0;
        e.cursor = v.size();
        break;
    case EditKey::Copy:
    case EditKey::Cut:
        if (selected && clipboard_set) {
            clipboard_set(v.substr(std::min(e.cursor, e.anchor), std::max(e.cursor, e.anchor) - std::min(e.cursor, e.anchor)));
            if (key == EditKey::Cut) replace_selection({});
        }
        break;
    case EditKey::Paste:
        if (clipboard_get) {
            // One line: a pasted newline ends what is taken.
            std::string text = clipboard_get();
            text = text.substr(0, text.find_first_of("\r\n"));
            replace_selection(text);
        }
        break;
    }
}

namespace {

void draw_box(const Layout &layout, Canvas &canvas, int i, bool top) {
    const Box &b = layout[i];
    if (b.opacity <= 0.0f || (!top && b.layer > 0)) return; // a layer is drawn later, from draw()
    const bool moved = b.dx != 0 || b.dy != 0 || b.scale != 1 || b.opacity != 1;
    if (moved) canvas.push_transform(b.dx, b.dy, b.scale, b.rect.x + b.rect.w / 2, b.rect.y + b.rect.h / 2, b.opacity);
    if (b.paint) b.paint(canvas, b.rect);
    const bool clip = b.clip || b.scroll;
    if (clip) canvas.push_clip(b.rect, b.clip_radius);
    layout.each_child(i, [&](int c) { draw_box(layout, canvas, c, false); });
    if (clip) canvas.pop_clip();
    if (b.paint_over) b.paint_over(canvas, b.rect);
    if (moved) canvas.pop_transform();
}

} // namespace

void draw(const Layout &layout, Canvas &canvas) {
    if (layout.size() == 0) return;
    draw_box(layout, canvas, 0, true);
    // Layers, lowest first, in tree order within one. A layer inside a layer is drawn with it.
    std::vector<std::pair<int, int>> layers;
    for (int i = 1; i < layout.size(); ++i) {
        if (layout[i].layer <= 0) continue;
        bool nested = false;
        for (int p = layout[i].parent; p >= 0 && !nested; p = layout[p].parent) nested = layout[p].layer > 0;
        if (!nested) layers.emplace_back(layout[i].layer, i);
    }
    std::stable_sort(layers.begin(), layers.end(), [](const auto &a, const auto &b) { return a.first < b.first; });
    for (const auto &[z, i] : layers) {
        // The ancestors' transforms still move it (a menu under a lifted button moves with it).
        int moved = 0;
        std::vector<int> chain;
        for (int p = layout[i].parent; p >= 0; p = layout[p].parent) chain.push_back(p);
        for (auto it = chain.rbegin(); it != chain.rend(); ++it) {
            const Box &a = layout[*it];
            if (a.dx == 0 && a.dy == 0 && a.scale == 1 && a.opacity == 1) continue;
            canvas.push_transform(a.dx, a.dy, a.scale, a.rect.x + a.rect.w / 2, a.rect.y + a.rect.h / 2, a.opacity);
            ++moved;
        }
        draw_box(layout, canvas, i, true);
        while (moved-- > 0) canvas.pop_transform();
    }
}

} // namespace mhf::launcher::ui
