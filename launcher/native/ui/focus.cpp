#include "focus.hpp"

#include <algorithm>
#include <cmath>
#include <limits>

namespace mhf::launcher::ui {

namespace {

bool usable(const Target &t) { return t.id >= 0 && t.nav && t.rect.w > 0 && t.rect.h > 0; }

const Target *find(const std::vector<Target> &targets, int id, int scope) {
    for (const Target &t : targets) {
        if (t.id == id && t.scope == scope && usable(t)) return &t;
    }
    return nullptr;
}

} // namespace

int top_scope(const std::vector<Target> &targets) {
    int top = std::numeric_limits<int>::min();
    for (const Target &t : targets) {
        if (usable(t)) top = std::max(top, t.scope);
    }
    return top;
}

int navigate(const std::vector<Target> &targets, int current, Dir dir) {
    const int scope = top_scope(targets);
    const Target *from = find(targets, current, scope);
    if (from == nullptr) {
        const Target *first = nullptr;
        for (const Target &t : targets) {
            if (t.scope != scope || !usable(t)) continue;
            if (t.nav_default) return t.id;
            if (first == nullptr) first = &t;
        }
        return first != nullptr ? first->id : -1;
    }
    // gamepad.ts: centre to centre, ahead by more than 4 px, scored by distance ahead plus 2.2 x the sideways distance.
    const float ax = from->rect.x + from->rect.w / 2, ay = from->rect.y + from->rect.h / 2;
    int best = -1;
    float best_score = std::numeric_limits<float>::infinity();
    for (const Target &t : targets) {
        if (t.scope != scope || !usable(t) || &t == from) continue;
        const float dx = t.rect.x + t.rect.w / 2 - ax, dy = t.rect.y + t.rect.h / 2 - ay;
        float primary = 0, cross = 0;
        switch (dir) {
        case Dir::Right: primary = dx, cross = std::fabs(dy); break;
        case Dir::Left: primary = -dx, cross = std::fabs(dy); break;
        case Dir::Down: primary = dy, cross = std::fabs(dx); break;
        case Dir::Up: primary = -dy, cross = std::fabs(dx); break;
        }
        if (primary <= 4) continue;
        const float score = primary + cross * 2.2f;
        if (score < best_score) {
            best_score = score;
            best = t.id;
        }
    }
    return best;
}

int tab_order(const std::vector<Target> &targets, int current, bool forward) {
    const int scope = top_scope(targets);
    std::vector<int> ids;
    for (const Target &t : targets) {
        if (t.scope == scope && usable(t)) ids.push_back(t.id);
    }
    if (ids.empty()) return -1;
    const auto at = std::find(ids.begin(), ids.end(), current);
    if (at == ids.end()) return forward ? ids.front() : ids.back();
    const auto i = static_cast<std::size_t>(at - ids.begin());
    return ids[forward ? (i + 1) % ids.size() : (i + ids.size() - 1) % ids.size()];
}

int hit(const std::vector<Target> &targets, float x, float y) {
    for (auto t = targets.rbegin(); t != targets.rend(); ++t) {
        if (t->rect.w > 0 && t->rect.h > 0 && t->rect.contains(x, y)) return t->id; // a blocker (-1) stops it there
    }
    return -1;
}

bool Repeat::update(bool pressed, double now_ms, bool repeats) {
    if (!pressed) {
        held_ = false;
        return false;
    }
    if (!held_) {
        held_ = true;
        since_ = now_ms;
        return true;
    }
    if (repeats && now_ms - since_ > 380.0) {
        since_ = now_ms - 380.0 + 110.0;
        return true;
    }
    return false;
}

} // namespace mhf::launcher::ui
