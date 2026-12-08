#include "path.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <string>

namespace mhf::launcher::ui {

namespace {

constexpr float kPi = 3.14159265358979f;
constexpr int kCurveSegments = 16; // the icons are 22 px: 16 chords per curve are below a tenth of a pixel off

// Reads the numbers and flags of SVG path data: "1.5-2", ".5.5" and "1e-3" are all several numbers or one.
class Reader {
public:
    explicit Reader(std::string_view s) : s_(s) {}
    void skip() {
        while (i_ < s_.size() && (std::isspace(static_cast<unsigned char>(s_[i_])) || s_[i_] == ',')) ++i_;
    }
    [[nodiscard]] bool done() {
        skip();
        return i_ >= s_.size();
    }
    [[nodiscard]] bool command_next() {
        skip();
        return i_ < s_.size() && std::isalpha(static_cast<unsigned char>(s_[i_])) && s_[i_] != 'e' && s_[i_] != 'E';
    }
    char command() { return s_[i_++]; }
    bool number(float &out) {
        skip();
        std::size_t j = i_;
        if (j < s_.size() && (s_[j] == '-' || s_[j] == '+')) ++j;
        bool digits = false, dot = false;
        while (j < s_.size()) {
            const char c = s_[j];
            if (std::isdigit(static_cast<unsigned char>(c))) {
                digits = true;
            } else if (c == '.' && !dot) {
                dot = true;
            } else {
                break;
            }
            ++j;
        }
        if (!digits) return false;
        if (j < s_.size() && (s_[j] == 'e' || s_[j] == 'E')) {
            std::size_t k = j + 1;
            if (k < s_.size() && (s_[k] == '-' || s_[k] == '+')) ++k;
            if (k < s_.size() && std::isdigit(static_cast<unsigned char>(s_[k]))) {
                while (k < s_.size() && std::isdigit(static_cast<unsigned char>(s_[k]))) ++k;
                j = k;
            }
        }
        out = std::strtof(std::string(s_.substr(i_, j - i_)).c_str(), nullptr);
        i_ = j;
        return true;
    }
    // Arc flags may run together with what follows ("a1 1 0 0 1 0 7" or "a1 1 0 010 7").
    bool flag(bool &out) {
        skip();
        if (i_ < s_.size() && (s_[i_] == '0' || s_[i_] == '1')) {
            out = s_[i_++] == '1';
            return true;
        }
        return false;
    }

private:
    std::string_view s_;
    std::size_t i_ = 0;
};

} // namespace

Point Path::current() const {
    if (subs_.empty() || subs_.back().points.empty()) return {};
    // After Z the pen is back at the subpath's start.
    return subs_.back().closed ? subs_.back().points.front() : subs_.back().points.back();
}

void Path::move_to(Point p) { subs_.push_back({{p}, false}); }

void Path::line_to(Point p) {
    if (subs_.empty() || subs_.back().closed) {
        const Point start = subs_.empty() ? Point{} : subs_.back().points.front();
        subs_.push_back({{start}, false});
    }
    subs_.back().points.push_back(p);
}

void Path::cubic_to(Point c1, Point c2, Point p) {
    const Point p0 = current();
    for (int i = 1; i <= kCurveSegments; ++i) {
        const float t = static_cast<float>(i) / kCurveSegments, u = 1.0f - t;
        const float a = u * u * u, b = 3 * u * u * t, c = 3 * u * t * t, d = t * t * t;
        line_to({a * p0.x + b * c1.x + c * c2.x + d * p.x, a * p0.y + b * c1.y + c * c2.y + d * p.y});
    }
}

// SVG 1.1 appendix F.6.5: endpoint to centre parameterization.
void Path::arc_to(float rx, float ry, float rotation_deg, bool large, bool sweep, Point p) {
    const Point p0 = current();
    if (p0.x == p.x && p0.y == p.y) return;
    rx = std::fabs(rx);
    ry = std::fabs(ry);
    if (rx == 0 || ry == 0) return line_to(p);
    const float phi = rotation_deg * kPi / 180.0f, cphi = std::cos(phi), sphi = std::sin(phi);
    const float hx = (p0.x - p.x) / 2, hy = (p0.y - p.y) / 2;
    const float x1 = cphi * hx + sphi * hy, y1 = -sphi * hx + cphi * hy;
    const float lambda = (x1 * x1) / (rx * rx) + (y1 * y1) / (ry * ry);
    if (lambda > 1) {
        rx *= std::sqrt(lambda);
        ry *= std::sqrt(lambda);
    }
    const float num = rx * rx * ry * ry - rx * rx * y1 * y1 - ry * ry * x1 * x1;
    const float den = rx * rx * y1 * y1 + ry * ry * x1 * x1;
    float coef = den > 0 ? std::sqrt(std::max(0.0f, num / den)) : 0.0f;
    if (large == sweep) coef = -coef;
    const float cx1 = coef * rx * y1 / ry, cy1 = -coef * ry * x1 / rx;
    const float cx = cphi * cx1 - sphi * cy1 + (p0.x + p.x) / 2, cy = sphi * cx1 + cphi * cy1 + (p0.y + p.y) / 2;
    const auto angle = [](float ux, float uy, float vx, float vy) {
        return std::atan2(ux * vy - uy * vx, ux * vx + uy * vy);
    };
    const float theta = angle(1, 0, (x1 - cx1) / rx, (y1 - cy1) / ry);
    float delta = angle((x1 - cx1) / rx, (y1 - cy1) / ry, (-x1 - cx1) / rx, (-y1 - cy1) / ry);
    if (!sweep && delta > 0) delta -= 2 * kPi;
    if (sweep && delta < 0) delta += 2 * kPi;
    const int n = std::max(4, static_cast<int>(std::ceil(std::fabs(delta) / (kPi / 24))));
    for (int i = 1; i <= n; ++i) {
        const float a = theta + delta * static_cast<float>(i) / static_cast<float>(n);
        const float ex = rx * std::cos(a), ey = ry * std::sin(a);
        line_to(i == n ? p : Point{cphi * ex - sphi * ey + cx, sphi * ex + cphi * ey + cy});
    }
}

void Path::close() {
    if (!subs_.empty()) subs_.back().closed = true;
}

Path Path::parse(std::string_view d) {
    Path path;
    path.add(d);
    return path;
}

void Path::add(std::string_view d) {
    Path &path = *this;
    const std::size_t first = subs_.size();
    Reader r(d);
    char cmd = 0;
    Point last_control;
    char last_cmd = 0;
    while (!r.done()) {
        if (r.command_next()) {
            cmd = r.command();
        } else if (cmd == 0 || cmd == 'Z' || cmd == 'z') {
            break; // numbers without a command
        }
        const bool rel = std::islower(static_cast<unsigned char>(cmd)) != 0;
        const Point at = subs_.size() > first ? path.current() : Point{};
        const auto pt = [&](float x, float y) { return rel ? Point{at.x + x, at.y + y} : Point{x, y}; };
        float a = 0, b = 0, c = 0, e = 0, f = 0, g = 0;
        bool large = false, sweep = false;
        switch (std::toupper(static_cast<unsigned char>(cmd))) {
        case 'M':
            if (!r.number(a) || !r.number(b)) return;
            path.move_to(pt(a, b));
            cmd = rel ? 'l' : 'L'; // more pairs after M are lines
            break;
        case 'L':
            if (!r.number(a) || !r.number(b)) return;
            path.line_to(pt(a, b));
            break;
        case 'H':
            if (!r.number(a)) return;
            path.line_to({rel ? at.x + a : a, at.y});
            break;
        case 'V':
            if (!r.number(a)) return;
            path.line_to({at.x, rel ? at.y + a : a});
            break;
        case 'C':
            if (!r.number(a) || !r.number(b) || !r.number(c) || !r.number(e) || !r.number(f) || !r.number(g)) return;
            path.cubic_to(pt(a, b), pt(c, e), pt(f, g));
            last_control = pt(c, e);
            break;
        case 'S': {
            if (!r.number(c) || !r.number(e) || !r.number(f) || !r.number(g)) return;
            const bool smooth = last_cmd == 'C' || last_cmd == 'S';
            const Point c1 = smooth ? Point{2 * at.x - last_control.x, 2 * at.y - last_control.y} : at;
            last_control = pt(c, e);
            path.cubic_to(c1, last_control, pt(f, g));
            break;
        }
        case 'Q': {
            if (!r.number(a) || !r.number(b) || !r.number(c) || !r.number(e)) return;
            const Point q = pt(a, b), p = pt(c, e);
            path.cubic_to({at.x + 2.0f / 3 * (q.x - at.x), at.y + 2.0f / 3 * (q.y - at.y)},
                          {p.x + 2.0f / 3 * (q.x - p.x), p.y + 2.0f / 3 * (q.y - p.y)}, p);
            last_control = q;
            break;
        }
        case 'T': {
            if (!r.number(a) || !r.number(b)) return;
            const bool smooth = last_cmd == 'Q' || last_cmd == 'T';
            const Point q = smooth ? Point{2 * at.x - last_control.x, 2 * at.y - last_control.y} : at, p = pt(a, b);
            path.cubic_to({at.x + 2.0f / 3 * (q.x - at.x), at.y + 2.0f / 3 * (q.y - at.y)},
                          {p.x + 2.0f / 3 * (q.x - p.x), p.y + 2.0f / 3 * (q.y - p.y)}, p);
            last_control = q;
            break;
        }
        case 'A':
            if (!r.number(a) || !r.number(b) || !r.number(c) || !r.flag(large) || !r.flag(sweep) || !r.number(f) || !r.number(g))
                return;
            path.arc_to(a, b, c, large, sweep, pt(f, g));
            break;
        case 'Z':
            path.close(); // a command after it starts a new subpath at this one's start (line_to)
            break;
        default:
            return;
        }
        last_cmd = static_cast<char>(std::toupper(static_cast<unsigned char>(cmd)));
    }
}

void Path::add_rect(float x, float y, float w, float h, float rx) {
    rx = std::clamp(rx, 0.0f, std::min(w, h) / 2);
    if (rx <= 0) {
        subs_.push_back({{{x, y}, {x + w, y}, {x + w, y + h}, {x, y + h}}, true});
        return;
    }
    move_to({x + rx, y});
    line_to({x + w - rx, y});
    arc_to(rx, rx, 0, false, true, {x + w, y + rx});
    line_to({x + w, y + h - rx});
    arc_to(rx, rx, 0, false, true, {x + w - rx, y + h});
    line_to({x + rx, y + h});
    arc_to(rx, rx, 0, false, true, {x, y + h - rx});
    line_to({x, y + rx});
    arc_to(rx, rx, 0, false, true, {x + rx, y});
    close();
}

void Path::add_circle(float cx, float cy, float r) {
    move_to({cx + r, cy});
    arc_to(r, r, 0, false, true, {cx - r, cy});
    arc_to(r, r, 0, false, true, {cx + r, cy});
    close();
}

Path Path::rotated(float degrees, float cx, float cy) const {
    const float a = degrees * 3.14159265f / 180.0f, c = std::cos(a), s = std::sin(a);
    Path out = *this;
    for (Sub &sub : out.subs_)
        for (Point &p : sub.points) {
            const float x = p.x - cx, y = p.y - cy;
            p = {cx + x * c - y * s, cy + x * s + y * c};
        }
    return out;
}

} // namespace mhf::launcher::ui
