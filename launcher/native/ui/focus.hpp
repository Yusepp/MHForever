#pragma once

// Keyboard and gamepad navigation (the port of launcher/ui/src/gamepad.ts): the focus moves spatially between the
// focusable boxes of the topmost scope (an open menu, drawer or dialog traps it), A activates, B goes back, and held
// directions repeat.

#include "canvas.hpp"

#include <vector>

namespace mhf::launcher::ui {

enum class Dir : std::uint8_t { Up, Down, Left, Right };

// A focusable box, in drawing order.
struct Target {
    int id = -1;         // the caller's name for it; -1: a blocker, which takes the pointer from what is under it
    Rect rect;           // where it is on screen
    int scope = 0;       // the layer it belongs to: the highest one present takes the navigation
    bool nav_default = false; // focused first when nothing in the scope is (data-nav-default)
    bool nav = true;          // false: hit by the pointer, never focused (a scrollbar)
};

// The scope that takes the navigation: the highest of the targets that can be focused.
int top_scope(const std::vector<Target> &targets);
// The target the focus moves to from `current` in `dir`, or -1 (stay). With no current target in the topmost scope:
// its default, else its first.
int navigate(const std::vector<Target> &targets, int current, Dir dir);
// Tab and Shift+Tab: the next or previous target of the topmost scope in drawing order, wrapping round.
int tab_order(const std::vector<Target> &targets, int current, bool forward);
// The topmost target under a point (the last drawn), or -1.
int hit(const std::vector<Target> &targets, float x, float y);

// A held button or direction: acts when pressed, then again after 380 ms and every 110 ms while held (directions only).
class Repeat {
public:
    // Whether to act now.
    bool update(bool pressed, double now_ms, bool repeats);

private:
    bool held_ = false;
    double since_ = 0;
};

} // namespace mhf::launcher::ui
