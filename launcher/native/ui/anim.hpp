#pragma once

// The web launcher's motion, for the native one: CSS transitions (a duration and a cubic-bezier curve) and motion's
// springs (motion-dom's spring generator: mass 1, solved in closed form, at rest within restDelta and restSpeed).
// Values are plain floats; times are seconds on one clock the caller passes in. Nothing ticks by itself: the loop asks
// `moving()` to know whether to draw another frame.

namespace mhf::launcher::ui {

// CSS cubic-bezier(x1, y1, x2, y2).
class CubicBezier {
public:
    constexpr CubicBezier(float x1, float y1, float x2, float y2) : x1_(x1), y1_(y1), x2_(x2), y2_(y2) {}
    // The eased progress at linear progress t (0..1).
    [[nodiscard]] float operator()(float t) const;

private:
    float x1_, y1_, x2_, y2_;
};

inline constexpr CubicBezier kEase{0.22f, 1.0f, 0.36f, 1.0f};        // --ease
inline constexpr CubicBezier kSpringCurve{0.34f, 1.56f, 0.64f, 1.0f}; // --spring (overshoots)
inline constexpr CubicBezier kCssEase{0.25f, 0.1f, 0.25f, 1.0f};      // CSS `ease` (a transition with no curve)
inline constexpr CubicBezier kEaseInOut{0.42f, 0.0f, 0.58f, 1.0f};    // motion's tween default, CSS ease-in-out
inline constexpr CubicBezier kLinear{0.0f, 0.0f, 1.0f, 1.0f};

// Reduce motion (the OS setting or the launcher's): every animation jumps to its end.
void set_reduced_motion(bool on);
[[nodiscard]] bool reduced_motion();

// A CSS transition of one value. A new target starts from where the value is, with the whole duration.
class Tween {
public:
    Tween(float value, double duration, CubicBezier curve, double delay = 0.0)
        : from_(value), to_(value), duration_(duration), delay_(delay), curve_(curve) {}
    void set(float target, double now);
    // Jumps there, without animating.
    void snap(float value);
    [[nodiscard]] float value(double now) const;
    [[nodiscard]] float target() const { return to_; }
    [[nodiscard]] bool moving(double now) const;

private:
    float from_, to_;
    double start_ = 0.0, duration_, delay_;
    CubicBezier curve_;
};

// A motion spring: {type: 'spring', stiffness, damping}. A new target keeps the velocity the value has.
class Spring {
public:
    Spring(float value, float stiffness, float damping) : from_(value), to_(value), stiffness_(stiffness), damping_(damping) {}
    void set(float target, double now);
    void snap(float value);
    [[nodiscard]] float value(double now) const;
    [[nodiscard]] float velocity(double now) const; // per second
    [[nodiscard]] float target() const { return to_; }
    [[nodiscard]] bool moving(double now) const;

private:
    // Displacement from the target `t` seconds after the start.
    [[nodiscard]] double offset(double t) const;
    float from_, to_;
    float v0_ = 0.0f; // velocity at the start
    double start_ = 0.0;
    float stiffness_, damping_;
};

} // namespace mhf::launcher::ui
