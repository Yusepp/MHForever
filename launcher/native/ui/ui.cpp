#include "ui.hpp"

#include <algorithm>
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
    actions_.clear();
    back_ = nullptr;
    for (auto &[key, s] : slots_) s.used = false;
}

void Ui::finish(const Layout &layout) {
    targets_.clear();
    for (int i = 0; i < layout.size(); ++i) {
        const Box &b = layout[i];
        if (b.target < 0) continue;
        targets_.push_back({b.target, b.rect, b.scope, b.nav_default});
        if (auto it = actions_.find(b.target); it != actions_.end()) it->second.rect = b.rect;
    }
    // Transitions of controls that are gone this frame go with them.
    std::erase_if(slots_, [](const auto &entry) { return !entry.second.used; });
    std::erase_if(edits_, [this](const auto &entry) { return !actions_.contains(entry.first); });
    // What the pointer is over may have moved under it (a page changed, a list scrolled).
    if (pointer_x_ >= 0) hover_ = hit(targets_, pointer_x_, pointer_y_);
    if (focus_ >= 0 && !actions_.contains(focus_)) focus_ = -1;
}

int Ui::target(std::string_view key, Actions actions) {
    const int id = id_of(key);
    actions_[id] = std::move(actions);
    return id;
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

void Ui::pointer_move(float x, float y) {
    pointer_x_ = x;
    pointer_y_ = y;
    pad_used_ = false;
    hover_ = hit(targets_, x, y);
    if (pressed_ >= 0) {
        if (auto it = actions_.find(pressed_); it != actions_.end() && it->second.drag) it->second.drag(x - it->second.rect.x, it->second.rect.w);
    }
}

void Ui::pointer_down(float x, float y) {
    pointer_move(x, y);
    pressed_ = hover_;
    set_focus(hover_, false); // a click focuses, without showing it
    if (pressed_ < 0) return;
    auto it = actions_.find(pressed_);
    if (it == actions_.end()) return;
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

void Ui::pointer_up(float x, float y) {
    pointer_move(x, y);
    const int was = pressed_;
    pressed_ = -1;
    if (was >= 0 && was == hover_) {
        if (auto it = actions_.find(was); it != actions_.end() && it->second.activate) it->second.activate();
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
    case EditKey::Enter: blur(); break; // (e.target).blur(): commits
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

void draw(const Layout &layout, Canvas &canvas, int i) {
    if (i < 0 || i >= layout.size()) return;
    const Box &b = layout[i];
    if (b.opacity <= 0.0f) return;
    const bool moved = b.dx != 0 || b.dy != 0 || b.scale != 1 || b.opacity != 1;
    if (moved) canvas.push_transform(b.dx, b.dy, b.scale, b.rect.x + b.rect.w / 2, b.rect.y + b.rect.h / 2, b.opacity);
    if (b.paint) b.paint(canvas, b.rect);
    const bool clip = b.clip || b.scroll;
    if (clip) canvas.push_clip(b.rect, b.clip_radius);
    layout.each_child(i, [&](int c) { draw(layout, canvas, c); });
    if (clip) canvas.pop_clip();
    if (b.paint_over) b.paint_over(canvas, b.rect);
    if (moved) canvas.pop_transform();
}

} // namespace mhf::launcher::ui
