#pragma once

// The launcher's controls, as styles.css draws them: each adds its boxes to a page's layout under `parent` and
// returns its outer box. Transitions follow the CSS (property, duration, curve); the state they run from is the
// Ui's (hover, :active, :focus-visible).

#include "icons.hpp"
#include "layout.hpp"
#include "ui.hpp"

#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace mhf::launcher::ui {

using Action = std::function<void()>;

// Colours: mixed as CSS transitions mix them (premultiplied).
[[nodiscard]] Rgba mix(Rgba a, Rgba b, float t);
[[nodiscard]] Shadow mix(const Shadow &a, const Shadow &b, float t);

// :focus-visible: a 2 px accent outline 3 px out and, for controls with no shadow of their own, a 6 px glow.
void focus_ring(Box &box, const Ui::State &state, Radii radii, bool glow = true);

// Content.
enum class TextAlign : std::uint8_t { Left, Center, Right };
// One line (white-space: nowrap), `line_height` px or normal (0).
int text(Ui &ui, Layout &layout, int parent, std::string s, Font font, Rgba color, float line_height = 0,
         TextAlign align = TextAlign::Left);
// Wrapping prose, `line_height` times the font size.
int paragraph(Ui &ui, Layout &layout, int parent, std::string s, Font font, Rgba color, float line_height,
              TextAlign align = TextAlign::Left);
int icon(Layout &layout, int parent, Icon which, float size, Rgba color, float width = -1);

// Buttons.
struct ButtonOptions {
    std::optional<Icon> icon{};
    float icon_size = -1; // -1: the icon's own
    bool disabled = false;
    bool nav_default = false;
    int scope = 0;
    std::string name{}; // what a screen reader says (aria-label); empty: the label
};
// Row: .f-actions .play.small (38 px, the Friends drawer's rows).
enum class PlaySize : std::uint8_t { Normal, Small, Row };
int play_button(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action,
                ButtonOptions options = {}, PlaySize size = PlaySize::Normal);
// Row: .f-btn (38 px); More: .f-btn.more (narrower sides).
enum class GhostSize : std::uint8_t { Normal, Mid, Top, Row, More };
int ghost_button(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action,
                 ButtonOptions options = {}, GhostSize size = GhostSize::Normal, bool danger = false);
int copy_button(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action,
                ButtonOptions options = {});
int menu_item(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, Action action,
              ButtonOptions options = {});
// The navigation rail's square button, with its tooltip to the right. `on` lights it; with `own_pill` false the
// accent behind it is the caller's (the rail's pill that springs between buttons, motion's layoutId).
int rail_button(Ui &ui, Layout &layout, int parent, std::string_view key, Icon which, std::string tip, bool on,
                Action action, int scope = 0, bool own_pill = true);
// A key binding: the pad button's name over the key.
int keycap(Ui &ui, Layout &layout, int parent, std::string_view key, std::string name, std::string value, bool unset,
           bool listening, Action action);

// Settings controls.
int toggle(Ui &ui, Layout &layout, int parent, std::string_view key, bool on, Action action);
struct Option {
    std::string label;
};
int segmented(Ui &ui, Layout &layout, int parent, std::string_view key, const std::vector<Option> &options, int selected,
              std::function<void(int)> select, bool wide = true, bool hide_pill = false, bool disabled = false);
// A range input and its value: `value` in [min, max] by `step`; `format` writes the output ("50", "80%").
int slider(Ui &ui, Layout &layout, int parent, std::string_view key, float value, float min, float max, float step,
           std::function<std::string(float)> format, std::function<void(float)> change, float output_width = 42);

// A one-line text field (.text-input): `change` gets every edit, `commit` runs when it loses the focus or on Enter.
struct TextInputOptions {
    std::string placeholder{};
    std::size_t max_length = 0; // characters; 0: any
    float width = kNone;        // none: as wide as its flex says (grow it)
    float grow = 0;
    int scope = 0;
    std::function<void()> submit{}; // Enter does this instead of leaving the field
    std::string name{};             // aria-label; empty: the settings row's label
};
int text_input(Ui &ui, Layout &layout, int parent, std::string_view key, const std::string &value,
               std::function<void(std::string)> change, std::function<void()> commit, TextInputOptions options = {});

// Labels.
int chip(Ui &ui, Layout &layout, int parent, std::string label, bool warn = false, std::optional<Icon> lead = {},
         std::optional<Rgba> lead_color = {});
// A .chip led by the pulsing .dot.
int dot_chip(Ui &ui, Layout &layout, int parent, std::string label);
int soon(Ui &ui, Layout &layout, int parent, std::string label);
// The pulsing online dot.
int dot(Ui &ui, Layout &layout, int parent);
int avatar(Ui &ui, Layout &layout, int parent, std::string initials, bool online);

// Surfaces: containers the caller fills.
int glass(Layout &layout, int parent, Box box, float radius = 24);
int notice(Layout &layout, int parent, Box box);
int toast(Ui &ui, Layout &layout, int parent, std::string text, bool check);
// A scroll box's thin scrollbar (the web's scrollbar-width: thin, rgba(255,236,210,0.15) on transparent): an absolute
// child at the box's right edge whose thumb the pointer drags. `area` is the box's rect and `most` how far it scrolls
// (nothing when 0); `scroll` is the scroll position it moves.
void scrollbar(Ui &ui, Layout &layout, int parent, std::string_view key, float &scroll, const Rect &area, float most);

// Progress.
int progress(Ui &ui, Layout &layout, int parent, std::string_view key, float fraction, float width);
// The 120 px spinning ring.
int ring(Ui &ui, Layout &layout, int parent);
// The 120 px badge (a check or an alert inside); scale it with the box's `scale`.
int badge_big(Layout &layout, int parent, bool warn);
enum class StepState : std::uint8_t { Todo, Now, Done };
int step(Ui &ui, Layout &layout, int parent, std::string_view key, std::string label, StepState state);

} // namespace mhf::launcher::ui
