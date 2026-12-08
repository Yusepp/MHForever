#pragma once

// SVG paths for the native launcher's icons and scenery (icons.tsx, the hero's and the cards' landscapes): the `d`
// syntax (M L H V C S Q T A Z, absolute and relative), rect with rx and circle, flattened into polylines.

#include <string_view>
#include <utility>
#include <vector>

namespace mhf::launcher::ui {

struct Point {
    float x = 0, y = 0;
};

class Path {
public:
    struct Sub {
        std::vector<Point> points;
        bool closed = false;
    };

    // The commands of an SVG `d` attribute; what it cannot read ends the path there.
    static Path parse(std::string_view d);
    // Adds the subpaths of `d` (another <path> of the same SVG).
    void add(std::string_view d);
    // <rect x y width height rx> and <circle cx cy r>, as SVG draws them (clockwise from the top left / the right).
    void add_rect(float x, float y, float w, float h, float rx = 0);
    void add_circle(float cx, float cy, float r);
    // An open line through `points` (a dash of a dashed border).
    void add_polyline(std::vector<Point> points) { subs_.push_back({std::move(points), false}); }

    [[nodiscard]] const std::vector<Sub> &subpaths() const { return subs_; }
    // The same path turned `degrees` clockwise about (cx, cy) (CSS rotate).
    [[nodiscard]] Path rotated(float degrees, float cx, float cy) const;
    [[nodiscard]] bool empty() const { return subs_.empty(); }

private:
    void move_to(Point p);
    void line_to(Point p);
    void cubic_to(Point c1, Point c2, Point p);
    void arc_to(float rx, float ry, float rotation_deg, bool large, bool sweep, Point p);
    void close();
    [[nodiscard]] Point current() const;

    std::vector<Sub> subs_;
};

} // namespace mhf::launcher::ui
