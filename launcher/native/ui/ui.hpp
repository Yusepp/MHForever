#pragma once

// The native launcher's interaction state: which control the pointer is over, which one it pressed, which one has
// the focus (and whether to show it, as :focus-visible), the actions of this frame's controls, and the transitions of
// each control kept from frame to frame. Pages rebuild their boxes from the state every frame; a control is known by
// a key that stays the same between frames ("settings.vsync"), so its hover, focus and running transitions survive.
//
// Navigation follows gamepad.ts: arrows and the pad move the focus within the topmost scope, A / Enter / Space
// activate, B / Escape go back, Left and Right step a focused slider (the pad by five steps). While a text field has
// the focus the keyboard edits it and only the pad navigates.

#include "anim.hpp"
#include "canvas.hpp"
#include "focus.hpp"
#include "layout.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace mhf::launcher::ui {

// What a control is, for screen readers (the ARIA of the web launcher). The App hands it to AccessKit.
enum class Role : std::uint8_t { Button, Switch, Radio, Tab, MenuItem, Slider, TextInput, Link };
struct Access {
    Role role = Role::Button;
    std::string name{};      // empty: the label of the settings row it is in (Ui::row_label)
    std::string description{}; // a radio's group, a hint
    std::string value{};     // what it shows: a slider's output, a key binding
    double number = 0, min = 0, max = 0, step = 0; // a slider's
    std::int8_t checked = -1; // a switch's, radio's or tab's state: 0 or 1; -1: none
    bool operator==(const Access &) const = default;
};

// What a control does.
struct Actions {
    std::function<void()> activate;           // click, Enter, Space, A
    std::function<void(int)> step;            // Left (-) and Right (+) while focused, in steps: sliders
    std::function<void(float, float)> drag;   // pointer x and the control's width while pressed: sliders
    std::function<void(float)> pan;           // how far the pointer moved down since the last call while pressed: a scrollbar
    bool nav = true; // false: the pointer's only (a scrollbar's thumb): the keys, the pad and screen readers pass it by
    // A text field: its value, how many characters it takes (0: any), its font (to place the caret under a click),
    // what typing changes and what leaving it (blur, Enter) commits.
    bool text = false;
    std::string value;
    std::size_t max_length = 0;
    Font font;
    float text_x = 0; // where the text starts in the field's box, CSS px from its left
    std::function<void(std::string)> change;
    std::function<void()> commit;
    std::function<void()> submit; // Enter, instead of leaving the field
    Access access;
    // Filled in by Ui::finish.
    Rect rect;
};

// Editing keys of a text field.
enum class EditKey : std::uint8_t { Left, Right, Home, End, Backspace, Delete, Enter, SelectAll, Copy, Cut, Paste };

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
    // A page that changes by itself at `seconds` (a caret's blink) is drawn again then; 0: no such time.
    void redraw_at(double seconds) { redraw_at_ = redraw_at_ == 0 ? seconds : std::min(redraw_at_, seconds); }
    [[nodiscard]] double redraw_time() const { return redraw_at_; }

    // A control under `key` with what it does; the id to put in its box's `target`.
    int target(std::string_view key, Actions actions);
    int target(std::string_view key, std::function<void()> activate) {
        Actions a;
        a.activate = std::move(activate);
        return target(key, std::move(a));
    }
    int target(std::string_view key, std::function<void()> activate, Access access) {
        Actions a;
        a.activate = std::move(activate);
        a.access = std::move(access);
        return target(key, std::move(a));
    }
    // The id of `key` without making it a control (for a disabled one's transitions).
    [[nodiscard]] static int id_of(std::string_view key);
    // What B and Escape do on this frame's page (close the menu, the dialog, go back).
    void on_back(std::function<void()> back) { back_ = std::move(back); }

    struct State {
        bool hover = false, active = false, focus = false, focus_visible = false;
    };
    [[nodiscard]] State state(int id) const;
    // Where a target or tracked box was last frame (empty the first time), and whether the pointer is in it.
    [[nodiscard]] Rect rect_of(int id) const;
    [[nodiscard]] bool pointer_in(int id) const;
    // A tracked scroll box's content height last frame (0 the first time).
    [[nodiscard]] float content_height(int id) const;
    // The mouse wheel: what was scrolled since the last take, CSS px down (positive).
    void wheel(float dy) { wheel_ += dy; }
    [[nodiscard]] float take_wheel() { return std::exchange(wheel_, 0.0f); }
    [[nodiscard]] float pointer_x() const {
        pointer_tracked_ = true;
        return pointer_x_;
    }
    [[nodiscard]] float pointer_y() const {
        pointer_tracked_ = true;
        return pointer_y_;
    }
    // Focuses `key`'s control once it is built (autoFocus), showing it.
    void focus_key(std::string_view key) { wanted_focus_ = id_of(key); }

    // A text field's caret and selection, as byte offsets into its value; `scroll` keeps the caret in view.
    struct Edit {
        std::size_t cursor = 0, anchor = 0;
        float scroll = 0;
        double typed = 0; // when it last changed: the caret stays lit for a while after
    };
    [[nodiscard]] Edit &edit(int id) { return edits_[id]; }

    // The value of a CSS transition towards `target` (it starts there the first time it is asked for).
    float tween(int id, int slot, float target, double duration, CubicBezier curve, double delay = 0.0);
    // The value of a motion spring towards `target`; `from` is where it starts the first time.
    float spring(int id, int slot, float target, float stiffness, float damping, float from);

    // Input. Pointer coordinates are CSS px in the window. A finger (`touch`) taps controls as the mouse clicks them,
    // but once it moves more than a few pixels it scrolls what is under it instead (through the wheel, so whatever the
    // wheel scrolls), and a flick goes on scrolling and slows down. Nothing stays hovered under a lifted finger.
    // pointer_move returns true when the move can change what the page shows (hover, drag, pan or tracked parallax).
    bool pointer_move(float x, float y, bool touch = false);
    void pointer_down(float x, float y, bool touch = false);
    void pointer_up(float x, float y, bool touch = false);
    // When the next input event happened, seconds on the clock of begin() (SDL's event time): flicks are measured with it.
    void input_at(double seconds) { input_now_ = seconds; }
    // Whether a finger is scrolling (or its flick is still moving).
    [[nodiscard]] bool panning() const { return panning_ || fling_ != 0; }
    void pointer_leave();
    // Arrow keys (`pad` false) and the pad's directions: move the focus, or step the focused slider.
    void navigate(Dir dir, bool pad = false);
    void tab(bool forward);
    // Enter, Space, A: the focused control; with nothing focused, the first move.
    void activate(bool pad = false);
    void back();
    void blur() { set_focus(-1, false); }
    [[nodiscard]] int focused() const { return focus_; }
    // While a key is being recorded neither the keyboard nor a pad navigates (setNavigationPaused).
    void set_paused(bool paused) { paused_ = paused; }
    // Paused, or recording a binding.
    [[nodiscard]] bool paused() const { return paused_ || static_cast<bool>(capture_); }

    // Recording a binding (Settings > Controls): while set, the window hands every key, mouse button and pad button here
    // first; what it returns true for does not reach the launcher (keys never do). A key is its UI Events code ("KeyK",
    // "ArrowLeft"), a mouse button "Mouse1" to "Mouse5", a pad source its SDL name ("south", "left_trigger"). Set by
    // the page each frame it records; empty: off.
    enum class Input : std::uint8_t { Key, Mouse, Pad };
    using Capture = std::function<bool(Input, const std::string &code)>;
    void capture(Capture c) { capture_ = std::move(c); }
    [[nodiscard]] bool capturing() const { return static_cast<bool>(capture_); }
    bool captured(Input kind, const std::string &code) {
        const Capture c = capture_; // a copy: the call may end the recording
        return c && c(kind, code);
    }
    // How many controllers are connected (set by the window).
    int pads = 0;
    // Whether the pad was used last (for the pad hints); the mouse clears it.
    [[nodiscard]] bool pad_used() const { return pad_used_; }

    // Screen readers. A settings row names the controls made after it (until the next row or section) that have no
    // name of their own; the status is the text of the toast on screen (role="status").
    void row_label(std::string label) { row_label_ = std::move(label); }
    [[nodiscard]] const std::string &row_name() const { return row_label_; }
    void status(std::string text) { status_ = std::move(text); }
    // A control of the topmost scope, as a screen reader sees it.
    struct Node {
        int id = -1;
        Rect rect;
        Access access;
        bool click = false, steps = false, text = false; // what it does: activate, step (a slider), edit (a field)
        std::string text_value;
        bool operator==(const Node &) const = default;
    };
    // The controls of the scope that takes the navigation, in drawing order.
    [[nodiscard]] std::vector<Node> nodes() const;
    [[nodiscard]] const std::string &status_text() const { return status_; }
    // What a screen reader asks for: focus a control, press it, step it, or set a field's text (committed).
    void focus_id(int id);
    void press(int id);
    void step_id(int id, int steps);
    void set_text(int id, std::string text);

    // Text editing, for the focused text field.
    [[nodiscard]] bool editing() const;
    void type(std::string_view utf8);
    void edit_key(EditKey key, bool shift);
    std::function<std::string()> clipboard_get;
    std::function<void(const std::string &)> clipboard_set;

private:
    struct Slot {
        Tween tween{0, 0, kLinear};
        Spring spring{0, 0, 0};
        bool used = false;
    };
    Slot &slot(int id, int slot, bool &created);
    void set_focus(int id, bool visible);
    Actions *field();
    void replace_selection(std::string_view with);

    Canvas &canvas_;
    double now_ = 0;
    bool animating_ = false, paused_ = false, pad_used_ = false;
    double redraw_at_ = 0;
    int hover_ = -1, pressed_ = -1, focus_ = -1;
    bool focus_visible_ = false;
    float pointer_x_ = -1, pointer_y_ = -1;
    mutable bool pointer_tracked_ = false;
    mutable std::vector<int> pointer_watched_;
    std::vector<Target> targets_;
    // finish()'s scratch, kept between frames: each box's scope and layer, the targets with their layer.
    std::vector<int> scope_of_, layer_of_;
    std::vector<std::pair<int, Target>> layered_;
    std::unordered_map<int, Actions> actions_;
    std::unordered_map<std::uint64_t, Slot> slots_;
    std::unordered_map<int, Edit> edits_;
    std::function<void()> back_;
    Capture capture_;
    std::unordered_map<int, Rect> rects_;
    std::unordered_map<int, float> content_h_;
    float wheel_ = 0;
    int wanted_focus_ = -1;
    // Touch: where the finger went down and was last, whether it scrolls, how fast (px/s, down positive), and whether
    // the last pointer was a finger that has lifted (no hover then).
    static constexpr float kTouchSlop = 8.0f; // px a finger moves before it scrolls rather than taps
    bool touch_ = false, touch_down_ = false, panning_ = false, lifted_ = false;
    float down_x_ = 0, down_y_ = 0, last_y_ = 0, fling_ = 0;
    double last_move_ = 0, fling_at_ = 0, input_now_ = -1;
    [[nodiscard]] double input_now() const { return input_now_ >= 0 ? input_now_ : now_; }
    std::string row_label_, status_;
};

// Draws a laid-out tree: transforms, paint, clip, children, paint_over; boxes with a layer after the rest.
void draw(const Layout &layout, Canvas &canvas);

// UTF-8: the start of the character before / after byte `i`.
[[nodiscard]] std::size_t prev_char(std::string_view s, std::size_t i);
[[nodiscard]] std::size_t next_char(std::string_view s, std::size_t i);

} // namespace mhf::launcher::ui
