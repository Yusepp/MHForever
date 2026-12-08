#include "ui.hpp"

#include <functional>
#include <string_view>

namespace mhf::launcher::ui {

namespace {

std::uint64_t slot_key(int id, int slot) {
    return (static_cast<std::uint64_t>(static_cast<std::uint32_t>(id)) << 8U) | static_cast<std::uint8_t>(slot);
}

} // namespace

int Ui::id_of(std::string_view key) { return static_cast<int>(std::hash<std::string_view>{}(key) & 0x3FFFFFFFU); }

void Ui::begin(double now) {
    now_ = now;
    animating_ = false;
    actions_.clear();
    for (auto &[key, s] : slots_) s.used = false;
}

void Ui::finish(const Layout &layout) {
    targets_.clear();
    for (int i = 0; i < layout.size(); ++i) {
        const Box &b = layout[i];
        if (b.target >= 0) targets_.push_back({b.target, b.rect, b.scope, b.nav_default});
        if (b.target >= 0) {
            if (auto it = actions_.find(b.target); it != actions_.end()) {
                it->second.drag_x = b.rect.x;
                it->second.drag_w = b.rect.w;
            }
        }
    }
    // Transitions of controls that are gone this frame go with them.
    std::erase_if(slots_, [](const auto &entry) { return !entry.second.used; });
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
    if (created) {
        s.spring = Spring(from, stiffness, damping);
        s.is_spring = true;
    }
    s.spring.set(target, now_);
    if (s.spring.moving(now_)) animating_ = true;
    return s.spring.value(now_);
}

void Ui::pointer_move(float x, float y) {
    pointer_x_ = x;
    pointer_y_ = y;
    hover_ = hit(targets_, x, y);
    if (pressed_ >= 0) {
        if (auto it = actions_.find(pressed_); it != actions_.end() && it->second.drag) it->second.drag(x - it->second.drag_x, it->second.drag_w);
    }
}

void Ui::pointer_down(float x, float y) {
    pointer_move(x, y);
    pressed_ = hover_;
    focus_ = hover_; // a click focuses, without showing it
    focus_visible_ = false;
    if (pressed_ >= 0) {
        if (auto it = actions_.find(pressed_); it != actions_.end() && it->second.drag) it->second.drag(x - it->second.drag_x, it->second.drag_w);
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

void Ui::navigate(Dir dir) {
    if (focus_ >= 0 && (dir == Dir::Left || dir == Dir::Right)) {
        if (auto it = actions_.find(focus_); it != actions_.end() && it->second.step) {
            focus_visible_ = true;
            return it->second.step(dir == Dir::Left ? -1 : 1);
        }
    }
    if (const int next = ui::navigate(targets_, focus_, dir); next >= 0) focus_ = next;
    focus_visible_ = true;
}

void Ui::tab(bool forward) {
    if (const int next = tab_order(targets_, focus_, forward); next >= 0) focus_ = next;
    focus_visible_ = true;
}

void Ui::activate() {
    if (focus_ < 0) return;
    if (auto it = actions_.find(focus_); it != actions_.end() && it->second.activate) it->second.activate();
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
