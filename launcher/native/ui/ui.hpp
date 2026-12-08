#pragma once

// The native launcher's interaction state: which control the pointer is over, which one it pressed, which one has
// the focus (and whether to show it, as :focus-visible), the actions of this frame's controls, and the transitions of
// each control kept from frame to frame. Pages rebuild their boxes from the state every frame; a control is known by
// a key that stays the same between frames ("settings.vsync"), so its hover, focus and running transitions survive.

#include "anim.hpp"
#include "canvas.hpp"
#include "focus.hpp"
#include "layout.hpp"

#include <cstdint>
#include <functional>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace mhf::launcher::ui {

// What a control does.
struct Actions {
    std::function<void()> activate;           // click, Enter, Space, A
    std::function<void(int)> step;            // Left (-1) and Right (+1) while focused: sliders
    std::function<void(float, float)> drag;   // pointer x and the control's rect x, w while pressed: sliders
    float drag_x = 0, drag_w = 0;
};

class Ui {
public:
    explicit Ui(Canvas &canvas) : canvas_(canvas) {}
    Ui(const Ui &) = delete;
    Ui &operator=(const Ui &) = delete;

    [[nodiscard]] Canvas &canvas() const { return canvas_; }
    [[nodiscard]] double now() const { return now_; }

    // A frame: begin, build the page's boxes (controls call target() and the transitions), lay them out, finish
    // (which learns where the controls are), draw.
    void begin(double now);
    void finish(const Layout &layout);
    // Whether a transition is running: draw again soon.
    [[nodiscard]] bool animating() const { return animating_; }
    // For animations that never stop (a spinner, a pulse) while they are drawn.
    void keep_animating() { animating_ = true; }

    // A control under `key` with what it does; the id to put in its box's `target`.
    int target(std::string_view key, Actions actions);
    int target(std::string_view key, std::function<void()> activate) {
        Actions a;
        a.activate = std::move(activate);
        return target(key, std::move(a));
    }
    // The id of `key` without making it a control (for a disabled one's transitions).
    [[nodiscard]] static int id_of(std::string_view key);

    struct State {
        bool hover = false, active = false, focus = false, focus_visible = false;
    };
    [[nodiscard]] State state(int id) const;

    // The value of a CSS transition towards `target` (it starts there the first time it is asked for).
    float tween(int id, int slot, float target, double duration, CubicBezier curve, double delay = 0.0);
    // The value of a motion spring towards `target`; `from` is where it starts the first time.
    float spring(int id, int slot, float target, float stiffness, float damping, float from);

    // Input. Pointer coordinates are CSS px in the window.
    void pointer_move(float x, float y);
    void pointer_down(float x, float y);
    void pointer_up(float x, float y);
    void pointer_leave();
    void navigate(Dir dir); // moves the focus, or steps the focused slider
    void tab(bool forward);
    void activate();        // the focused control
    void blur() { focus_ = -1; }
    [[nodiscard]] int focused() const { return focus_; }

private:
    struct Slot {
        Tween tween{0, 0, kLinear};
        Spring spring{0, 0, 0};
        bool is_spring = false, used = false;
    };
    Slot &slot(int id, int slot, bool &created);

    Canvas &canvas_;
    double now_ = 0;
    bool animating_ = false;
    int hover_ = -1, pressed_ = -1, focus_ = -1;
    bool focus_visible_ = false;
    float pointer_x_ = -1, pointer_y_ = -1;
    std::vector<Target> targets_;
    std::unordered_map<int, Actions> actions_;
    std::unordered_map<std::uint64_t, Slot> slots_;
};

// Draws a laid-out tree from `root`: transforms, paint, clip, children, paint_over.
void draw(const Layout &layout, Canvas &canvas, int root = 0);

} // namespace mhf::launcher::ui
