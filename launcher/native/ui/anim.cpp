#include "anim.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>

namespace mhf::launcher::ui {

namespace {
std::atomic<bool> g_reduced{false};
} // namespace

void set_reduced_motion(bool on) { g_reduced = on; }
bool reduced_motion() { return g_reduced; }

// x(s) and y(s) of the curve from (0,0) through (x1,y1), (x2,y2) to (1,1); find s for x = t, then y(s).
float CubicBezier::operator()(float t) const {
    if (t <= 0.0f) return 0.0f;
    if (t >= 1.0f) return 1.0f;
    const auto coord = [](float s, float p1, float p2) {
        const float u = 1.0f - s;
        return 3.0f * u * u * s * p1 + 3.0f * u * s * s * p2 + s * s * s;
    };
    const auto slope = [](float s, float p1, float p2) {
        const float u = 1.0f - s;
        return 3.0f * u * u * p1 + 6.0f * u * s * (p2 - p1) + 3.0f * s * s * (1.0f - p2);
    };
    float s = t;
    for (int i = 0; i < 8; ++i) { // Newton, then bisection where the slope is flat
        const float err = coord(s, x1_, x2_) - t;
        if (std::fabs(err) < 1e-6f) return coord(s, y1_, y2_);
        const float d = slope(s, x1_, x2_);
        if (std::fabs(d) < 1e-6f) break;
        s -= err / d;
    }
    float lo = 0.0f, hi = 1.0f;
    s = t;
    for (int i = 0; i < 40; ++i) {
        const float x = coord(s, x1_, x2_);
        if (std::fabs(x - t) < 1e-6f) break;
        (x < t ? lo : hi) = s;
        s = (lo + hi) * 0.5f;
    }
    return coord(s, y1_, y2_);
}

void Tween::set(float target, double now) {
    if (target == to_) return;
    from_ = reduced_motion() ? target : value(now);
    to_ = target;
    start_ = now;
}

void Tween::snap(float value) { from_ = to_ = value; }

float Tween::value(double now) const {
    const double t = now - start_ - delay_;
    if (t <= 0.0) return from_;
    if (t >= duration_ || duration_ <= 0.0) return to_;
    return from_ + (to_ - from_) * curve_(static_cast<float>(t / duration_));
}

bool Tween::moving(double now) const { return from_ != to_ && now - start_ - delay_ < duration_; }

void Spring::set(float target, double now) {
    if (target == to_ && !moving(now)) return;
    if (reduced_motion()) return snap(target);
    const float at = value(now), speed = velocity(now);
    from_ = at;
    v0_ = speed;
    to_ = target;
    start_ = now;
}

void Spring::snap(float value) {
    from_ = to_ = value;
    v0_ = 0.0f;
}

double Spring::offset(double t) const {
    const double y0 = from_ - to_, v0 = v0_;
    const double w0 = std::sqrt(static_cast<double>(stiffness_)); // mass 1
    const double zeta = damping_ / (2.0 * w0);
    if (zeta < 1.0) {
        const double wd = w0 * std::sqrt(1.0 - zeta * zeta);
        return std::exp(-zeta * w0 * t) * (y0 * std::cos(wd * t) + (v0 + zeta * w0 * y0) / wd * std::sin(wd * t));
    }
    if (zeta == 1.0) return std::exp(-w0 * t) * (y0 + (v0 + w0 * y0) * t);
    const double wdd = w0 * std::sqrt(zeta * zeta - 1.0);
    const double r1 = -zeta * w0 + wdd, r2 = -zeta * w0 - wdd;
    const double c1 = (v0 - r2 * y0) / (r1 - r2), c2 = y0 - c1;
    return c1 * std::exp(r1 * t) + c2 * std::exp(r2 * t);
}

float Spring::value(double now) const {
    if (!moving(now)) return to_;
    return static_cast<float>(to_ + offset(std::max(0.0, now - start_)));
}

float Spring::velocity(double now) const {
    if (from_ == to_ && v0_ == 0.0f) return 0.0f;
    const double t = std::max(0.0, now - start_), h = 1e-4;
    return static_cast<float>((offset(t + h) - offset(t - h)) / (2.0 * h)); // the closed form holds on both sides of 0
}

// motion: at rest when within restDelta of the target and slower than restSpeed; both are finer for small ranges
// (under 5: opacity, scale) than for pixels.
bool Spring::moving(double now) const {
    if (from_ == to_ && v0_ == 0.0f) return false;
    const double t = std::max(0.0, now - start_);
    if (t > 10.0) return false; // motion's maxDuration
    const bool granular = std::fabs(from_ - to_) < 5.0f;
    const double rest_delta = granular ? 0.005 : 0.5, rest_speed = granular ? 0.01 : 2.0;
    const double h = 1e-4;
    const double y = offset(t), v = (offset(t + h) - offset(t - h)) / (2.0 * h);
    return std::fabs(y) > rest_delta || std::fabs(v) > rest_speed;
}

} // namespace mhf::launcher::ui
