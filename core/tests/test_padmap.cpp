// Controller bindings: the names the launcher stores, and the SDL inputs the desktop host reads (no game data needed).

#include "host/haptics.hpp"
#include "host/padmap.hpp"
#include "host/padmap_sdl.hpp"

#include "check.hpp"

#include <string>
#include <vector>

int main() {
    using namespace mhf::host;

    // Defaults are what the game has always read from a controller.
    const PadBindings defaults;
    MHF_CHECK(defaults.south == "south");
    MHF_CHECK(defaults.select == "back");
    MHF_CHECK(defaults.left_shoulder == "left_shoulder+left_trigger");
    MHF_CHECK(defaults.stick == "left");
    MHF_CHECK(kPadActions.size() == 13);
    for (const std::string_view action : kPadActions) {
        const std::string *value = pad_binding(defaults, action);
        MHF_CHECK(value != nullptr && !value->empty());
    }
    MHF_CHECK(pad_binding(defaults, "jump") == nullptr);

    // A padmap only changes what it names; an empty value unbinds.
    const PadBindings parsed = parse_padmap(" south = east , start=guide,stick=,north=,jump=south ");
    MHF_CHECK(parsed.south == "east");
    MHF_CHECK(parsed.start == "guide");
    MHF_CHECK(parsed.stick.empty());
    MHF_CHECK(parsed.north.empty());
    MHF_CHECK(parsed.east == defaults.east);

    // Formatting then parsing gives the same bindings back, in the order of kPadActions.
    MHF_CHECK(parse_padmap(format_padmap(parsed)) == parsed);
    MHF_CHECK(format_padmap(defaults).rfind("south=south,east=east", 0) == 0);
    MHF_CHECK(parse_padmap(format_padmap(defaults)) == defaults);
    MHF_CHECK(parse_padmap("") == defaults);

    // Resolving: names become SDL inputs, an unbound button stays empty, an unknown name falls back to the default.
    PadBindings custom;
    custom.south = "dpad_up+right_trigger";
    custom.east = "";
    custom.west = "nonsense";
    custom.stick = "right";
    std::vector<std::string> unknown;
    const PadMapping mapping = resolve_padmap(custom, &unknown);
    MHF_CHECK(mapping.buttons[0].count == 2);
    MHF_CHECK(mapping.buttons[0].list[0].button == SDL_GAMEPAD_BUTTON_DPAD_UP);
    MHF_CHECK(mapping.buttons[0].list[1].trigger && mapping.buttons[0].list[1].axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER);
    MHF_CHECK(mapping.buttons[1].count == 0);
    MHF_CHECK(mapping.buttons[2].count == 1 && mapping.buttons[2].list[0].button == SDL_GAMEPAD_BUTTON_WEST);
    MHF_CHECK(unknown.size() == 1 && unknown[0] == "nonsense");
    MHF_CHECK(mapping.stick_x == SDL_GAMEPAD_AXIS_RIGHTX && mapping.stick_y == SDL_GAMEPAD_AXIS_RIGHTY);

    const PadMapping standard = resolve_padmap(defaults);
    MHF_CHECK(standard.buttons[4].count == 2); // L: shoulder button or trigger
    MHF_CHECK(standard.stick_x == SDL_GAMEPAD_AXIS_LEFTX);
    PadBindings no_stick;
    no_stick.stick.clear();
    MHF_CHECK(resolve_padmap(no_stick).stick_x == SDL_GAMEPAD_AXIS_INVALID);

    // Names of buttons, both ways, and the labels players read.
    MHF_CHECK(name_for_button(SDL_GAMEPAD_BUTTON_SOUTH) == "south");
    MHF_CHECK(name_for_button(SDL_GAMEPAD_BUTTON_DPAD_LEFT) == "dpad_left");
    MHF_CHECK(name_for_button(SDL_GAMEPAD_BUTTON_MISC1).empty());
    MHF_CHECK(pad_label("south") == "A (Cross)");
    MHF_CHECK(pad_label("left_shoulder+left_trigger") == "LB (L1) + LT (L2)");
    MHF_CHECK(pad_label("") == "Not set");

    // HapticsMixer: quadratic decay, overlapping max-mix, scaling, and clear.
    MHF_CHECK(rumble_level_scale(0) == 0.0f);
    MHF_CHECK(rumble_level_scale(1) > 0.0f && rumble_level_scale(1) < rumble_level_scale(2));
    MHF_CHECK(rumble_level_scale(2) < rumble_level_scale(3) && rumble_level_scale(3) == 1.0f);
    MHF_CHECK(rumble_level_scale(99) == 0.0f);

    HapticsMixer haptics;
    MHF_CHECK(!haptics.sample(1000u, 1.0f).active);
    haptics.trigger({1.0f, 0.5f, 0.25f, 0.75f, 200u}, 1000u);
    const HapticSample start = haptics.sample(1000u, 1.0f);
    MHF_CHECK(start.active && start.low == 65535u && start.high > 32000u && start.right_trigger > start.left_trigger);
    const HapticSample mid = haptics.sample(1100u, 1.0f); // t = 0.5 -> env = 0.25
    MHF_CHECK(mid.active && mid.low > 16000u && mid.low < 17000u);
    haptics.trigger({0.2f, 1.0f, 0.0f, 0.0f, 100u}, 1100u); // overlaps: high dominates, low stays from first pulse
    const HapticSample overlap = haptics.sample(1100u, 1.0f);
    MHF_CHECK(overlap.active && overlap.low == mid.low && overlap.high == 65535u);
    MHF_CHECK(!haptics.sample(1100u, 0.0f).active);
    MHF_CHECK(!haptics.sample(1200u, 1.0f).active); // both expired
    haptics.trigger({1.0f, 1.0f, 1.0f, 1.0f, 500u}, 2000u);
    haptics.clear();
    MHF_CHECK(!haptics.sample(2050u, 1.0f).active);

    return mhf::test::finish("host_padmap");
}
