// Game settings > Controls: the keyboard's and the
// controller's bindings. Pick an action, then press what should do it; two actions never share a key or a pad source
// (the other one takes what this one had), Backspace or Delete leaves it unset, Esc cancels (docs/07-launcher-ux.md
// section 5). While recording, the window hands the input to the page instead of the launcher (Ui::capture).

#include "shell.hpp"

#include "rows.hpp"
#include "theme.hpp"
#include "widgets.hpp"

#include <cctype>
#include <string_view>
#include <vector>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

struct Binding {
    const char *id, *label;
};
struct Group {
    const char *title;
    std::vector<Binding> actions;
};

const std::vector<Group> &key_groups() {
    static const std::vector<Group> groups{
        {"Face buttons", {{"south", "Cross"}, {"east", "Circle"}, {"west", "Square"}, {"north", "Triangle"}}},
        {"Shoulders", {{"left_shoulder", "L"}, {"right_shoulder", "R"}}},
        {"Menu", {{"start", "Start"}, {"select", "Select"}}},
        {"D-pad", {{"up", "Up"}, {"down", "Down"}, {"left", "Left"}, {"right", "Right"}}},
        {"Analog stick", {{"stick_up", "Forward"}, {"stick_down", "Back"}, {"stick_left", "Left"}, {"stick_right", "Right"}}},
    };
    return groups;
}
// The controller's: the analog stick is one choice, not four buttons.
const std::vector<Group> &pad_groups() {
    static const std::vector<Group> groups(key_groups().begin(), key_groups().end() - 1);
    return groups;
}

// Keys the game keeps for itself, whatever the player binds.
const char *reserved(std::string_view code) {
    if (code == "Escape") return "it opens the in-game menu.";
    if (code == "F11") return "it switches fullscreen.";
    return nullptr;
}

// The name of a key as the player knows it: "K", "↑", "Left Shift", "Not set" (keys.ts, keyLabel).
std::string key_label(const std::string &code) {
    static constexpr std::pair<const char *, const char *> kNamed[] = {
        {"ArrowUp", "↑"},           {"ArrowDown", "↓"},           {"ArrowLeft", "←"},          {"ArrowRight", "→"},
        {"Enter", "Enter"},         {"NumpadEnter", "Num Enter"}, {"Backspace", "Backspace"},  {"Delete", "Delete"},
        {"Space", "Space"},         {"Tab", "Tab"},               {"CapsLock", "Caps Lock"},   {"ShiftLeft", "Left Shift"},
        {"ShiftRight", "Right Shift"}, {"ControlLeft", "Left Ctrl"}, {"ControlRight", "Right Ctrl"},
        {"AltLeft", "Left Alt"},    {"AltRight", "Right Alt"},    {"Mouse1", "Left Click"},    {"Mouse2", "Right Click"},
        {"Mouse3", "Middle Click"}, {"Mouse4", "Mouse 4"},        {"Mouse5", "Mouse 5"},
    };
    if (code.empty()) return "Not set";
    for (const auto &[c, name] : kNamed) {
        if (code == c) return name;
    }
    const auto upper_at = [&](std::size_t i) { return i < code.size() && std::isupper(static_cast<unsigned char>(code[i])); };
    const auto digit_at = [&](std::size_t i) { return i < code.size() && std::isdigit(static_cast<unsigned char>(code[i])); };
    if (code.size() == 4 && code.starts_with("Key") && upper_at(3)) return code.substr(3);
    if (code.size() == 6 && code.starts_with("Digit") && digit_at(5)) return code.substr(5);
    if (code.size() == 7 && code.starts_with("Numpad") && digit_at(6)) return "Num " + code.substr(6);
    if (code.size() >= 2 && code.size() <= 3 && code[0] == 'F' && digit_at(1)) return code;
    // "BracketLeft" -> "Bracket Left"
    std::string out;
    for (std::size_t i = 0; i < code.size(); ++i) {
        if (i > 0 && upper_at(i) && std::islower(static_cast<unsigned char>(code[i - 1]))) out += ' ';
        out += code[i];
    }
    return out;
}

// "× · A", "L1 · LB + L2 · LT", "Not set" (pad.ts, padLabel). ponytail: pad.ts says "✕", which none of the launcher's
// fonts has (the browser took it from the system's); "×" until a symbol font ships.
std::string pad_label(const std::string &binding) {
    static constexpr std::pair<const char *, const char *> kNames[] = {
        {"south", "× · A"},          {"east", "○ · B"},           {"west", "□ · X"},            {"north", "△ · Y"},
        {"left_shoulder", "L1 · LB"}, {"right_shoulder", "R1 · RB"}, {"left_trigger", "L2 · LT"}, {"right_trigger", "R2 · RT"},
        {"back", "Select · Back"},   {"start", "Start"},          {"guide", "Guide"},           {"left_stick", "L3"},
        {"right_stick", "R3"},       {"dpad_up", "D-pad ↑"},      {"dpad_down", "D-pad ↓"},     {"dpad_left", "D-pad ←"},
        {"dpad_right", "D-pad →"},
    };
    if (binding.empty()) return "Not set";
    std::string out;
    std::size_t at = 0;
    while (at <= binding.size()) {
        const std::size_t plus = std::min(binding.find('+', at), binding.size());
        const std::string source = binding.substr(at, plus - at);
        std::string name = source;
        for (const auto &[s, n] : kNames) {
            if (source == s) name = n;
        }
        out += (out.empty() ? "" : " + ") + name;
        at = plus + 1;
    }
    return out;
}

std::vector<std::string> split_plus(const std::string &s) {
    std::vector<std::string> parts;
    std::size_t at = 0;
    while (at <= s.size()) {
        const std::size_t plus = std::min(s.find('+', at), s.size());
        parts.push_back(s.substr(at, plus - at));
        at = plus + 1;
    }
    return parts;
}

// `source` pressed for `action`: no other button keeps it; one left empty takes what `action` had (pad.ts).
Json assign_source(Json pad, const std::string &action, const std::string &source) {
    const std::string previous = pad[action].as_string();
    for (auto &[other, value] : pad.object()) {
        const std::string v = value.as_string();
        if (other == action || other == "stick" || v.empty()) continue;
        const std::vector<std::string> parts = split_plus(v);
        std::string rest;
        for (const std::string &p : parts) {
            if (p != source) rest += (rest.empty() ? "" : "+") + p;
        }
        if (rest == v) continue;
        value = rest.empty() ? previous : rest;
    }
    pad[action] = source;
    return pad;
}

// A key or mouse button for `action`: the action that had it takes this one's (keys.ts, the keyboard's assign).
Json assign_key(Json keys, const std::string &action, const std::string &code) {
    if (code == "Backspace" || code == "Delete") {
        keys[action] = std::string();
        return keys;
    }
    const std::string previous = keys[action].as_string();
    for (auto &[other, value] : keys.object()) {
        if (other != action && value.as_string() == code) value = previous;
    }
    keys[action] = code;
    return keys;
}

int keys_row(Ui &ui, Layout &l, int parent, const char *title) {
    const Row r = setting_row(ui, l, parent, title, "");
    Box keys;
    keys.axis = Axis::Row;
    keys.wrap = true;
    keys.gap = 8;
    return l.add(r.row, std::move(keys));
}

} // namespace

void Shell::controls_tab(Ui &ui, Layout &l, int parent) {
    const int sec = section(ui, l, parent, "Controls");
    rise(l, sec, 0.03);
    const Row device = setting_row(ui, l, sec, "Edit the controls of", "Keyboard and controller can be used at the same time.");
    segmented(ui, l, device.row, "gs.device", {{"Keyboard"}, {"Controller"}}, controls_pad_ ? 1 : 0, [this](int i) {
        controls_pad_ = i == 1;
        recording_.clear();
        key_notice_.clear();
    });
    if (controls_pad_) pad_rows(ui, l, sec);
    else keyboard_rows(ui, l, sec);
    end_section(l, sec);
}

void Shell::keyboard_rows(Ui &ui, Layout &l, int parent) {
    const Json &keys = state_["settings"]["keys"];
    if (!recording_.empty()) {
        ui.capture([this](Ui::Input kind, const std::string &code) {
            if (kind == Ui::Input::Pad) return false;
            if (kind == Ui::Input::Key && code == "Escape") {
                recording_.clear();
                return true;
            }
            if (const char *why = kind == Ui::Input::Key ? reserved(code) : nullptr) {
                key_notice_ = key_label(code) + " is kept by the game: " + why + " Press another key, or Esc to cancel.";
                return true;
            }
            key_notice_.clear();
            set_setting("keys", assign_key(state_["settings"]["keys"], recording_, code));
            recording_.clear();
            return true;
        });
    }
    {
        const Row r = setting_row(ui, l, parent, "Keyboard", "Select an action, then press a key. Backspace clears it; Esc cancels.");
        ghost_button(ui, l, r.row, "gs.keys.defaults", "Restore defaults", [this] {
            key_notice_.clear();
            set_setting("keys", state_["keyDefaults"]);
        }, {}, GhostSize::Mid);
    }
    if (!key_notice_.empty()) {
        Box row;
        row.padding = Insets(18, 0);
        row.paint_over = [](Canvas &c, const Rect &r) { c.fill({r.x, r.bottom() - 1, r.w, 1}, 0, kLine); };
        paragraph(ui, l, l.add(parent, std::move(row)), key_notice_, body(400, 13), kWarn, 1.36f);
    }
    for (const Group &g : key_groups()) {
        const int caps = keys_row(ui, l, parent, g.title);
        for (const Binding &a : g.actions) {
            const std::string code = keys[a.id].as_string();
            const bool listening = recording_ == a.id;
            keycap(ui, l, caps, std::string("gs.key.") + a.id, a.label, listening ? "Press a key or click…" : key_label(code),
                   code.empty(), listening, [this, id = std::string(a.id), listening] {
                       key_notice_.clear();
                       recording_ = listening ? "" : id;
                   });
        }
    }
}

void Shell::pad_rows(Ui &ui, Layout &l, int parent) {
    const Json &pad = state_["settings"]["pad"];
    if (!recording_.empty()) {
        ui.capture([this](Ui::Input kind, const std::string &code) {
            if (kind == Ui::Input::Mouse) return false; // the mouse still works the page
            if (kind == Ui::Input::Key) {
                if (code == "Escape") {
                    recording_.clear();
                } else if (code == "Backspace" || code == "Delete") {
                    Json next = state_["settings"]["pad"];
                    next[recording_] = std::string();
                    set_setting("pad", std::move(next));
                    recording_.clear();
                }
                return true;
            }
            set_setting("pad", assign_source(state_["settings"]["pad"], recording_, code));
            recording_.clear();
            return true;
        });
    }
    {
        const Row r = setting_row(ui, l, parent, "Controller",
                                  ui.pads > 0 ? "Select an action, then press a controller button. Backspace clears it; Esc cancels."
                                              : "No controller detected. Connect a controller and press any button.");
        ghost_button(ui, l, r.row, "gs.pad.defaults", "Restore defaults", [this] { set_setting("pad", state_["padDefaults"]); },
                     {}, GhostSize::Mid);
    }
    for (const Group &g : pad_groups()) {
        const int caps = keys_row(ui, l, parent, g.title);
        for (const Binding &a : g.actions) {
            const std::string value = pad[a.id].as_string();
            const bool listening = recording_ == a.id;
            keycap(ui, l, caps, std::string("gs.pad.") + a.id, a.label, listening ? "Press a button…" : pad_label(value),
                   value.empty(), listening,
                   [this, id = std::string(a.id), listening] { recording_ = listening ? "" : id; });
        }
    }
    const std::string stick = pad["stick"].is_null() ? "left" : pad["stick"].as_string();
    const Row r = setting_row(ui, l, parent, "Analog stick", "Stick used to move the character.");
    static const char *kSticks[] = {"left", "right", ""};
    const int at = stick == "right" ? 1 : stick.empty() ? 2 : 0;
    segmented(ui, l, r.row, "gs.pad.stick", {{"Left stick"}, {"Right stick"}, {"None"}}, at, [this](int i) {
        Json next = state_["settings"]["pad"];
        next["stick"] = std::string(kSticks[i]);
        set_setting("pad", std::move(next));
    });
    const std::string menu_key = state_["settings"]["menuKey"].is_string() ? state_["settings"]["menuKey"].as_string() : "Escape";
    const Row mk = setting_row(ui, l, parent, "Open menu (keyboard)", "Key that opens the in-game menu.");
    static constexpr const char *kMenuKeys[] = {"Escape", "F1", "F2", "Tab"};
    int mk_at = 0;
    for (int i = 0; i < 4; ++i) {
        if (menu_key == kMenuKeys[i]) mk_at = i;
    }
    segmented(ui, l, mk.row, "gs.menuKey", {{"Esc"}, {"F1"}, {"F2"}, {"Tab"}}, mk_at,
              [this](int i) { set_setting("menuKey", Json(std::string(kMenuKeys[i]))); });

    const std::string menu_pad = state_["settings"]["menuPad"].is_string() ? state_["settings"]["menuPad"].as_string() : "start+back";
    const Row mp = setting_row(ui, l, parent, "Open menu (controller)", "Button or combo that opens the in-game menu.");
    static constexpr const char *kMenuPads[] = {"start+back", "guide", "left_stick+right_stick", "left_shoulder+right_shoulder"};
    int mp_at = 0;
    for (int i = 0; i < 4; ++i) {
        if (menu_pad == kMenuPads[i]) mp_at = i;
    }
    segmented(ui, l, mp.row, "gs.menuPad", {{"Start+Select"}, {"Guide"}, {"L3+R3"}, {"LB+RB"}}, mp_at,
              [this](int i) { set_setting("menuPad", Json(std::string(kMenuPads[i]))); });
}

} // namespace mhf::launcher::ui
