#pragma once

// The box model of the native launcher's pages: the part of CSS flexbox and grid that styles.css uses. A page builds a
// tree of boxes from the state each time something changes, lays it out (measure, then place) and draws it; the tree
// is a value, rebuilt rather than updated, so nothing outlives the state it was built from.

#include "canvas.hpp"

#include <functional>
#include <limits>
#include <vector>

namespace mhf::launcher::ui {

inline constexpr float kNone = std::numeric_limits<float>::infinity();

enum class Axis : std::uint8_t { Row, Column };
enum class Align : std::uint8_t { Start, Center, End, Stretch, Baseline }; // align-items
enum class Justify : std::uint8_t { Start, Center, End, SpaceBetween };    // justify-content

struct Insets {
    float top = 0, right = 0, bottom = 0, left = 0;
    constexpr Insets() = default;
    constexpr Insets(float all) : top(all), right(all), bottom(all), left(all) {} // NOLINT: padding: 8px
    constexpr Insets(float v, float h) : top(v), right(h), bottom(v), left(h) {}
    constexpr Insets(float t, float r, float b, float l) : top(t), right(r), bottom(b), left(l) {}
};

// What a leaf's content needs at a width: its size and the baseline of its first line from its top.
struct Extent {
    float w = 0, h = 0, baseline = 0;
};

struct Box {
    // Container
    Axis axis = Axis::Column;
    float gap = 0;
    float row_gap = -1; // between wrapped lines and grid rows; -1: the same as gap
    Insets padding;
    Align align = Align::Stretch;
    Justify justify = Justify::Start;
    bool wrap = false;
    float grid_min = 0;    // > 0: a grid of columns at least this wide (repeat(auto-fit, minmax(grid_min, 1fr)))
    bool grid_fill = false; // auto-fill (empty columns kept) instead of auto-fit
    bool scroll = false;   // overflow-y: auto: children lay out at their own height, moved up by scroll_y
    float scroll_y = 0;

    // Item
    float width = kNone, height = kNone; // fixed sizes (border box); none: from content or the container
    float min_w = -1, max_w = kNone, min_h = 0, max_h = kNone; // min_w -1: auto (a flex item's min-content)
    float grow = 0, shrink = 1; // flex-grow, flex-shrink (along the parent's axis)
    float basis = kNone;        // flex-basis; none: auto (its width). `flex: 1` is grow 1, basis 0
    float aspect = 0;           // width / height (aspect-ratio)
    bool self_center = false;   // align-self: center
    bool absolute = false;      // position: absolute in the parent's padding box, from these:
    float left = kNone, top = kNone, right = kNone, bottom = kNone;

    // Leaf content (text, an icon): its extent within a width. Containers leave it empty.
    std::function<Extent(float max_width)> measure;

    // Drawing (draw() in widgets.hpp): `paint` before the children (background, border, content), `paint_over` after
    // them (the focus ring). `clip` cuts the children to the box (overflow: hidden) with `clip_radius`; `dx`, `dy`,
    // `scale` (about the centre) and `opacity` are the box's CSS transform and opacity, its children included.
    std::function<void(Canvas &, const Rect &)> paint, paint_over;
    bool clip = false;
    Radii clip_radius;
    float dx = 0, dy = 0, scale = 1, opacity = 1;
    int target = -1;  // a focusable or clickable id (Ui), or -1
    int scope = 0;    // the navigation scope of the targets inside (0: the parent's; the topmost takes the focus)
    bool nav_default = false;
    int layer = 0;    // > 0: drawn (and hit) after the rest, higher last, without the ancestors' clips (z-index)
    int track = -1;   // an id whose rect Ui keeps for the next frame (hover areas that are not controls)
    bool blocks = false; // the pointer stops here (a modal's backdrop): what is under it is not hovered or clicked

    // Results
    Rect rect;               // border box, CSS px, in the page
    float baseline = 0;      // first baseline from rect.y
    float content_h = 0;     // a scroll area's content height
    int parent = -1, first = -1, last = -1, next = -1;
};

class Layout {
public:
    // Adds a box under `parent` (-1: the root, only once) and returns its index. Indices stay valid; references may not.
    int add(int parent, Box box);
    Box &operator[](int i) { return boxes_[static_cast<std::size_t>(i)]; }
    const Box &operator[](int i) const { return boxes_[static_cast<std::size_t>(i)]; }
    [[nodiscard]] int size() const { return static_cast<int>(boxes_.size()); }
    void clear() { boxes_.clear(); }

    // Lays the root out in `viewport`.
    void run(Rect viewport);

    // Children of `i` in order.
    template <class F> void each_child(int i, F &&f) const {
        for (int c = (*this)[i].first; c >= 0; c = (*this)[c].next) f(c);
    }

    // The border-box width `i` takes within `avail` (fit-content), and its height laid out `w` wide.
    [[nodiscard]] float fit_width(int i, float avail);
    [[nodiscard]] float height_at(int i, float w);

private:
    struct Line {
        int from = 0, to = 0; // flow children [from, to) in `order`
    };
    // A row's flow children's widths within `inner_w`, in lines (one unless it wraps).
    void resolve_row(int i, float inner_w, std::vector<int> &order, std::vector<float> &widths, std::vector<Line> &lines);
    [[nodiscard]] float child_width(int parent, int c, float inner_w);
    [[nodiscard]] float min_content_w(int i);
    [[nodiscard]] float baseline_at(int i, float w);
    [[nodiscard]] int grid_columns(int i, float inner_w) const;
    void place(int i, Rect r);
    void place_row(int i, Rect inner);
    void place_column(int i, Rect inner);
    void place_grid(int i, Rect inner);
    void place_absolute(int c, Rect padding_box);

    std::vector<Box> boxes_;
    struct Memo {
        float fit_avail = -1, fit = 0, height_w = -1, height = 0;
    };
    std::vector<Memo> memo_;
};

} // namespace mhf::launcher::ui
