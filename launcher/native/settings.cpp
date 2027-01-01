#include "settings.hpp"
#include "vulkan_effects.hpp"

#include "launcher.hpp"
#include "fuc_config.hpp"
#include "host/keymap.hpp"
#include "host/padmap.hpp"
#include "net/room_code.hpp"
#include "overlay/song_panel.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <tuple>

namespace mhf::launcher {
namespace {

// The launcher's own settings: everything else is kept per copy of a game.
bool is_launcher_setting(const std::string &key) {
    return key == "copyImage" || key == "adhocServer" || key == "adhocRoom" || key == "checkUpdates" ||
           key == "friendRelays" || key == "cloudSaveEnabled" || key == "cloudSaveUrl" || key == "cloudSaveToken" ||
           key == "cloudSaveDevice";
}

Json make_default_settings() {
    Json s;
    s["scale"] = 4;
    s["graphicsBackend"] = "vulkan";
    s["aaMode"] = 1; // 0 = Off, 1 = FXAA, 2 = SMAA (older 2 = MSAA 4x and 3 = TAA load as SMAA); unused while FSR is on
    s["enhancedLighting"] = false; // Vulkan compute GTAO, volumetric fog/sun shafts, bloom, rim light
    for (const auto &[key, bit] : psp::kVulkanEffectSettings) s[key] = (psp::kVkEffectDefault & bit) != 0;
    s["upscaler"] = 0;   // 0 = Off (Native), 2 = FSR4 (HelixSR's)
    s["fsrQuality"] = 2; // 0 = Native AA, 1 = Ultra Quality, 2 = Quality, 3 = Balanced, 4 = Performance, 5 = Ultra Perf
    s["dynamicRes"] = false;   // automatic GPU-driven 3D resolution scaling (HUD stays native resolution)
    s["dynamicResMin"] = 70;   // minimum dynamic resolution scale (percent, 50..90)
    s["fullscreen"] = false;
    s["smoothTextures"] = false;
    s["packMipmaps"] = true; // texture packs: mip levels made for images that ship none (softer far away, no shimmer)
    s["anisotropy"] = 16;     // texture packs: anisotropic filtering, 1 (off), 2, 4, 8 or 16
    s["projectedShadows"] = false; // projected shadows from the game's light (the in-game menu changes them too)
    s["wholeMapShadows"] = true;   // the scenery casts as well as the hunter and monsters
    s["shadowQuality"] = 0;        // 0 low, 1 medium, 2 high: the size of the shadow map
    s["shadowDarkness"] = 50;      // 0..100: 50 is each zone as tuned
    s["fps"] = 1; // frame rate limit on native frames: 1 = Auto (a cap just under a VRR refresh), 0 = Off (uncapped), or a 30..360 cap
    s["fpsAuto"] = true; // Auto was offered: the old default, 0, has moved to it once
    s["frameGen"] = 0; // frame generation: 0 = Off, 1 = Auto (one frame per refresh), 2..4 = x2..x4 frames per real frame
    s["hudSize"] = 100; // the quest HUD's size in percent, 50..100 in steps of 10
    // The performance overlay, with Steam's monitor's settings (psp::PerfOverlaySettings); the in-game menu changes it
    // too. Where: 0 Off, 1 top-left, 2 top-center, 3 top-right, 4 bottom-right, 5 bottom-center, 6 bottom-left. Detail
    // 0..3: FPS single value, FPS details, CPU & GPU, full details. Text size 20..140 percent, contrast and background
    // opacity 0..100, in steps of 10.
    s["perfOverlay"] = 0;
    s["perfOverlayLevel"] = 0;
    s["perfOverlayKernelMetrics"] = false; // Windows: CPU temperature through PawnIO and the sensor service
    s["perfOverlaySize"] = 100;
    s["perfOverlaySaturation"] = 100;
    s["perfOverlayOpacity"] = 100;
    s["widescreen"] = false; // the 3D fills a window wider than the PSP's screen (the in-game menu changes it too)
    s["trueWeaponValues"] = false; // menus show attack and element without the game's display multipliers
    s["fastSupplyBox"] = false; // the supply box takes the next button soon after a take-out
    s["questAutoclear"] = false; // hold L + R + Select for 2 seconds during a quest to complete it
    s["smithyBrowse"] = false; // the smithy's lists scroll with the R (materials) or Info panel open
    s["smithyLayout"] = false; // and with Info open, Info on the left, the list and its materials on the right
    s["analogCamera"] = false; // the right stick turns and tilts the camera by how far it is pushed
    s["analogCameraTurnSpeed"] = 100; // and how fast, in percent of a full push: 50..200 in steps of 10
    s["analogCameraTiltSpeed"] = 100;
    s["mouseCamera"] = false;     // with the analog camera: the mouse turns and tilts it too
    s["mouseCameraSpeed"] = 100;  // its sensitivity in percent: 25..300 in steps of 25
    s["rumble"] = 2;              // controller haptics intensity: 0=Off, 1=Low, 2=Medium, 3=High
    s["gatheringAssistance"] = false; // nearby indicators and automatic pickaxe/bug-net/bait selection
    s["gatheringCues"] = 0; // FUComplete: a glow in mining cracks and insects over bug spots: 0 off, 1 subtle, 2 clear
    s["infiniteGatheringTools"] = false; // temporary high-tier pickaxe, bug net, and bait without carrying them
    s["questBoxIcons"] = false; // contextual icons near base camp Blue Supply Box and Red Delivery Box
    s["modernCarving"] = false; // holding Circle repeats gathering, carving, mining, and bug-catching
    s["invulnerableCarveQuest"] = false; // ignores hits, roars and wind while carving after Quest Clear
    s["backwardRoll"] = false; // allows rolling backward out of attacks instead of snapping to a side roll
    s["betterSharpness"] = false; // segmented gauge next to the sharpness icon
    s["keyQuestMarkers"] = false; // a gold key beside progression quests
    s["hornSongs"] = false; // the hunting horn's songs over the quest HUD
    s["hornSongsPlace"] = "next-to-sheet"; // and where: a place's name, or "custom:X,Y" (overlay/song_panel.hpp)
    s["guildQuestScaling"] = false; // dynamic 1P-4P scaling for large-monster HP and part stagger in Guild quests
    s["skipQuestClearTimer"] = false; // hold Select after Quest Clear to fast-forward 60s timer
    s["itemPouchLoadouts"] = false; // save/load Item & Armor Sets from Item Box in Village/Hall
    s["smithyTrees"] = false; // hold Select at the smithy for weapon trees and armor sets
    s["capturableIndicator"] = false; // cyan minimap dot when monster is capturable
    s["questStartTracker"] = false; // reveal large monsters on the map for the first 60s of each quest
    s["infiniteWhetstone"] = false; // sharpen without consuming Whetstones
    s["damageNumbers"] = false; // World/Rise/Wilds-style floating damage numbers
    s["radialMenu"] = true;     // hold L in a quest for a right-stick radial item wheel
    s["comboBooksFromBox"] = false; // 100% combine rate once all 5 Books of Combos are owned
    s["infinitePaintballs"] = false; // throw Paintballs without consuming them
    s["copyImage"] = false; // keep a copy of the disc image in the data directory
    s["checkUpdates"] = true; // ask GitHub for a newer release when the launcher starts
    s["musicVolume"] = 100;
    s["sfxVolume"] = 100;
    s["menuKey"] = "Escape";
    s["menuPad"] = "start+back";
    // The language the game speaks and reads: empty keeps the game's own language screen at every start, and one of
    // the languages of the disc makes the game start in it (the game's screen is answered, see `--language` in
    // docs/06-mhfu-module.md). The regional releases offer their own set, so anything else is ignored.
    s["language"] = "";
    // FUComplete's own options, for FUComplete copies only (fuc_config.hpp). Its true raw display follows
    // "trueWeaponValues", and its minimap size is never offered: the HUD size above does that for the whole HUD.
    s["fucSaveRegion"] = fuc::kSaveRegions[1]; // which release's saves it loads (FUComplete's own default)
    s["fucDosAudio"] = false;
    s["fucFov"] = fuc::kFieldsOfView[0];
    s["fucCamera"] = 4; // starting vertical camera position in quests, 1 (lowest) to 5 (highest)
    s["fucHornTweak"] = false;
    s["fucLaoEarlyKill"] = false;
    s["fucFullChest"] = false;
    s["fucDrinkBuff"] = false;
    // Freedom DX's own options, for Freedom DX copies only (fdx_config.hpp); its minimap scale is never offered either.
    for (const char *key : {"fdxHoldToGather", "fdxTrueRaw", "fdxLaoEarlyKill", "fdxSnsDebuff", "fdxFileReplacer", "fdxFelyneSkills",
                            "fdxDrinkBuff", "fdxInstantSupply", "fdxOfflineTreasure"})
        s[key] = false;
    s["fdxDosBonus"] = 0; // 0 off, 1 with the blue Poogie outfit, 2 the pink one
    s["fdxFov"] = 95;     // the game's field of view
    s["fdxCamera"] = 4;   // starting vertical camera position in quests, 1 (lowest) to 5 (highest)
    // Keyboard bindings (docs/07-launcher-ux.md section 5). Values are UI Events codes, so they name the key's
    // position rather than the character printed on it, and they are the same on every keyboard layout.
    const host::KeyBindings defaults;
    Json keys;
    for (const std::string_view action : host::kKeyActions) {
        if (const std::string *key = host::key_binding(defaults, action)) keys[std::string(action)] = *key;
    }
    s["keys"] = keys;
    // Controller bindings: SDL gamepad names (docs/07-launcher-ux.md section 5), joined with '+' when several press the button.
    const host::PadBindings pad_defaults;
    Json pad;
    for (const std::string_view action : host::kPadActions) {
        if (const std::string *source = host::pad_binding(pad_defaults, action)) pad[std::string(action)] = *source;
    }
    s["pad"] = pad;
    s["adhocServer"] = ""; // PSP ad hoc server for online play ("host" or "host:port"); empty: offline
    s["adhocRoom"] = "";   // private room code (docs/14-rooms-and-friends.md section 3); empty: the public halls
    // The public Nostr relays friends meet through (docs/14 section 4.3): each forwards the ephemeral events the friends
    // list uses (checked 2026-10-30) and says in its NIP-11 document that it takes public notes.
    Json relays(Json::Array{});
    for (const char *url : {"wss://nos.lol", "wss://relay.primal.net", "wss://nostr.mom", "wss://offchain.pub", "wss://relay.nostr.net"}) {
        relays.array().push_back(url);
    }
    s["friendRelays"] = relays;
    s["cloudSaveEnabled"] = false;
    s["cloudSaveUrl"] = "";
    s["cloudSaveToken"] = "";
    s["cloudSaveDevice"] = "";
    return s;
}

// An empty string is a pad button the player left without a source; otherwise every part must be a known one. The stick
// is "left", "right" or empty.
bool valid_pad_value(std::string_view action, const std::string &value) {
    if (value.empty()) return true;
    if (action == "stick") return value == "left" || value == "right";
    std::size_t start = 0;
    int parts = 0;
    while (start <= value.size()) {
        const std::size_t plus = value.find('+', start);
        const std::string_view part = std::string_view(value).substr(start, plus == std::string::npos ? std::string::npos : plus - start);
        if (++parts > 4 || std::find(host::kPadSources.begin(), host::kPadSources.end(), part) == host::kPadSources.end()) return false;
        if (plus == std::string::npos) break;
        start = plus + 1;
    }
    return true;
}

// An empty string is a button the player left without a key; anything else must look like a UI Events code.
bool valid_key_code(const std::string &code) {
    if (code.size() > 24) return false;
    return std::all_of(code.begin(), code.end(),
                       [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0; });
}

// Only insert missing defaults. Existing values and unknown keys belong to the player.
bool fill_missing(Json &settings, const Json &defaults) {
    auto &fields = settings.object();
    bool changed = false;
    for (const auto &[key, value] : defaults.as_object()) {
        if (fields.try_emplace(key, value).second) changed = true;
    }
    return changed;
}

bool migrate_display(Json &settings) {
    const Json &stored = settings; // lookups must leave absent per-copy overrides absent
    bool changed = false;
    if (stored["graphicsBackend"].is_string() && stored["graphicsBackend"].as_string() != "vulkan") {
        settings["graphicsBackend"] = "vulkan";
        changed = true;
    }
    if (stored["frameGen"].is_number()) {
        const double value = stored["frameGen"].as_number();
        const double mode = std::clamp(std::round(value), 0.0, 4.0);
        if (value != mode) {
            settings["frameGen"] = mode;
            changed = true;
        }
    }
    if (stored["fsrMode"].is_number()) {
        if (!stored["upscaler"].is_number()) settings["upscaler"] = stored["fsrMode"].as_number() == 0 ? 0 : 2;
        settings.object().erase("fsrMode");
        changed = true;
    }
    if (stored["upscaler"].is_number() && stored["upscaler"].as_number() != 0 && stored["upscaler"].as_number() != 2) {
        settings["upscaler"] = 2;
        changed = true;
    }
    if (settings.object().erase("vkPbrMaterials") != 0) changed = true;
    if (settings.object().erase("nativeRender") != 0) changed = true; // the native render clock is always on now
    // Before Auto (0.19.2) the default was Uncapped, and earlier a 30 fps limit that held native frames at the game's
    // own rate: both move to Auto once, so a later choice of Off or 30 stays. A copy without its own limit is left
    // alone (the defaults fill the launcher's own).
    if (stored["fps"].is_number() && !stored["fpsAuto"].is_bool()) {
        if (stored["fps"].as_number() < 60.0) settings["fps"] = 1;
        settings["fpsAuto"] = true;
        changed = true;
    }
    return changed;
}

bool upgrade_copy(Json &settings) {
    bool changed = migrate_display(settings);
    for (const char *binding : {"keys", "pad"}) {
        if (settings.has(binding) && settings[binding].is_object() &&
            fill_missing(settings[binding], default_settings()[binding])) changed = true;
    }
    return changed;
}

} // namespace

const Json &default_settings() {
    static const Json defaults = make_default_settings();
    return defaults;
}

bool upgrade_settings(Json &data) {
    Json &global = data["settings"];
    bool changed = upgrade_copy(global);
    if (fill_missing(global, default_settings())) changed = true;
    for (auto &[disc, settings] : data["gameSettings"].object()) {
        if (settings.is_object() && upgrade_copy(settings)) changed = true;
    }
    return changed;
}

// What a copy of a game uses: its own settings, over what the launcher.json "settings" hold (the values every copy started
// from, and what a launcher.json from before the per-copy settings has).
Json settings_for(const Json &data, const std::string &disc_id) {
    Json s = data["settings"];
    const Json &own = data["gameSettings"][disc_id];
    if (own.is_object()) {
        for (const auto &[k, v] : own.as_object()) s[k] = v;
    }
    return s;
}

// The settings a copy keeps for itself (launcher.json "gameSettings"), started from the launcher's "settings" as
// apply_settings() starts them.
Json &own_settings(Json &data, const std::string &disc_id) {
    Json &all = data["gameSettings"];
    if (!all[disc_id].is_object()) {
        Json seed = data["settings"];
        if (seed.is_object()) {
            for (const auto &[k, v] : data["settings"].as_object()) {
                if (is_launcher_setting(k)) seed.object().erase(k);
            }
        } else {
            seed = Json(Json::Object{});
        }
        all[disc_id] = seed;
    }
    return all[disc_id];
}

// "host" or "host:port": letters, digits, dots, dashes and underscores, and a port from 1 to 65535. Empty is "offline".
bool valid_server(const std::string &text) {
    if (text.empty()) return true;
    if (text.size() > 253) return false;
    const std::size_t colon = text.find(':');
    const std::string host = text.substr(0, colon);
    if (host.empty()) return false;
    if (!std::all_of(host.begin(), host.end(), [](char c) { return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '-' || c == '_'; })) {
        return false;
    }
    if (colon == std::string::npos) return true;
    const std::string port = text.substr(colon + 1);
    if (port.empty() || port.size() > 5 || !std::all_of(port.begin(), port.end(), [](char c) { return c >= '0' && c <= '9'; })) return false;
    const int value = std::stoi(port);
    return value >= 1 && value <= 65535;
}

void Launcher::apply_settings(const std::string &disc_id, const Json &partial) {
    Json &launcher_settings = data_["settings"];
    // The copy's settings start as what the launcher.json "settings" hold, so nobody loses what they had set.
    Json &s = !disc_id.empty() ? own_settings(data_, disc_id) : launcher_settings;
    const auto num = [&](const char *key, double lo, double hi) {
        if (partial[key].is_number()) s[key] = std::clamp(std::round(partial[key].as_number()), lo, hi);
    };
    num("scale", 1, 11); // resolution tiers (11 = 900p, sorted between 720p and 1080p in UI)
    if (partial["fps"].is_number()) { // 1 = Auto, 0 = Off (uncapped), or a 30..360 fps cap on native frames
        const double v = std::round(partial["fps"].as_number());
        s["fps"] = v == 1.0 ? 1.0 : (v <= 0.0) ? 0.0 : std::clamp(v, 30.0, 360.0);
        s["fpsAuto"] = true; // a choice made with Auto on offer: never migrated
    }
    num("frameGen", 0, 4); // Off, Auto, x2..x4
    for (const char *key : {"musicVolume", "sfxVolume"}) {
        if (partial[key].is_number()) s[key] = std::round(std::clamp(partial[key].as_number(), 0.0, 100.0) * 10) / 10;
    }
    num("shadowQuality", 0, 2);
    num("shadowDarkness", 0, 100);
    num("aaMode", 0, 2);
    num("perfOverlay", 0, 6);
    num("perfOverlayLevel", 0, 3);
    for (const auto &[key, lo, hi] : {std::tuple{"perfOverlaySize", 2.0, 14.0}, std::tuple{"perfOverlaySaturation", 0.0, 10.0},
                                      std::tuple{"perfOverlayOpacity", 0.0, 10.0}}) { // the in-game menu's steps of 10
        if (partial[key].is_number()) s[key] = std::clamp(std::round(partial[key].as_number() / 10.0), lo, hi) * 10.0;
    }
    if (partial["hudSize"].is_number()) { // the in-game menu's steps: 50, 60, ... 100
        s["hudSize"] = std::clamp(std::round(partial["hudSize"].as_number() / 10.0), 5.0, 10.0) * 10.0;
    }
    for (const char *key : {"analogCameraTurnSpeed", "analogCameraTiltSpeed"}) { // 50, 60, ... 200
        if (partial[key].is_number()) s[key] = std::clamp(std::round(partial[key].as_number() / 10.0), 5.0, 20.0) * 10.0;
    }
    if (partial["mouseCameraSpeed"].is_number()) { // 25, 50, ... 300
        s["mouseCameraSpeed"] = std::clamp(std::round(partial["mouseCameraSpeed"].as_number() / 25.0), 1.0, 12.0) * 25.0;
    }
    num("rumble", 0, 3);
    num("gatheringCues", 0, 2);
    if (partial["anisotropy"].is_number()) { // 1 (off), 2, 4, 8 or 16: the nearest power of two
        const double level = std::clamp(partial["anisotropy"].as_number(), 1.0, 16.0);
        s["anisotropy"] = std::exp2(std::round(std::log2(level)));
    }
    for (const char *key : {"fullscreen", "smoothTextures", "packMipmaps", "projectedShadows", "wholeMapShadows", "enhancedLighting",
                            "dynamicRes", "widescreen", "perfOverlayKernelMetrics", "trueWeaponValues", "fastSupplyBox", "guildQuestScaling", "questAutoclear", "smithyBrowse", "smithyLayout",
                            "analogCamera", "mouseCamera", "hornSongs", "gatheringAssistance", "infiniteGatheringTools", "questBoxIcons", "modernCarving", "invulnerableCarveQuest", "backwardRoll", "keyQuestMarkers", "betterSharpness",
                            "skipQuestClearTimer", "itemPouchLoadouts", "smithyTrees", "capturableIndicator", "questStartTracker", "infiniteWhetstone", "damageNumbers", "radialMenu", "comboBooksFromBox", "infinitePaintballs",
                            "fucDosAudio", "fucHornTweak", "fucLaoEarlyKill", "fucFullChest",
                            "fucDrinkBuff", "fdxHoldToGather", "fdxTrueRaw", "fdxLaoEarlyKill", "fdxSnsDebuff", "fdxFileReplacer",
                            "fdxFelyneSkills", "fdxDrinkBuff", "fdxInstantSupply", "fdxOfflineTreasure"}) {
        if (partial[key].is_bool()) s[key] = partial[key];
    }
    for (const auto &effect : psp::kVulkanEffectSettings) {
        const Json &value = partial[effect.key];
        if (value.is_bool()) s[effect.key] = value;
    }
    num("fucCamera", 1, 5);
    if (partial["upscaler"].is_number()) s["upscaler"] = std::round(partial["upscaler"].as_number()) > 0 ? 2 : 0;
    num("fsrQuality", 0, 5);
    num("dynamicResMin", 50, 90);
    num("fdxDosBonus", 0, 2);
    num("fdxFov", 0, 255);
    num("fdxCamera", 1, 5);
    const auto set_choice = [&](const char *key, const auto &choices) {
        const Json &value = partial[key];
        if (value.is_string() && std::ranges::find(choices, value.as_string()) != choices.end()) s[key] = value;
    };
    set_choice("fucSaveRegion", fuc::kSaveRegions);
    set_choice("fucFov", fuc::kFieldsOfView);
    if (partial["hornSongsPlace"].is_string() && overlay::parse_song_spot(partial["hornSongsPlace"].as_string())) {
        s["hornSongsPlace"] = partial["hornSongsPlace"];
    }

    if (partial["language"].is_string()) {
        const std::string language = partial["language"].as_string();
        for (const char *known : {"", "en", "fr", "de", "es", "it"}) {
            if (language == known) {
                s["language"] = language;
                break;
            }
        }
    }
    if (partial["copyImage"].is_bool()) launcher_settings["copyImage"] = partial["copyImage"];
    if (partial["checkUpdates"].is_bool()) launcher_settings["checkUpdates"] = partial["checkUpdates"];
    if (partial["cloudSaveEnabled"].is_bool()) launcher_settings["cloudSaveEnabled"] = partial["cloudSaveEnabled"];
    if (partial["cloudSaveUrl"].is_string()) launcher_settings["cloudSaveUrl"] = partial["cloudSaveUrl"];
    if (partial["cloudSaveToken"].is_string()) launcher_settings["cloudSaveToken"] = partial["cloudSaveToken"];
    if (partial["cloudSaveDevice"].is_string()) launcher_settings["cloudSaveDevice"] = partial["cloudSaveDevice"];
    if (partial["menuKey"].is_string()) s["menuKey"] = partial["menuKey"];
    if (partial["menuPad"].is_string()) s["menuPad"] = partial["menuPad"];
    if (partial["adhocServer"].is_string() && valid_server(partial["adhocServer"].as_string())) launcher_settings["adhocServer"] = partial["adhocServer"];
    if (partial["adhocRoom"].is_string()) { // "" or a valid code; anything else is ignored
        const std::string text = partial["adhocRoom"].as_string(), code = net::normalize_room_code(text);
        if (text.empty() || !code.empty()) launcher_settings["adhocRoom"] = code;
    }
    if (partial["friendRelays"].is_array()) { // wss:// addresses only, at most 8; a list with any other is ignored
        const auto &list = partial["friendRelays"].as_array();
        const bool valid = list.size() <= 8 && std::all_of(list.begin(), list.end(), [](const Json &r) {
            const std::string url = r.as_string();
            return url.size() > 6 && url.size() <= 200 && url.rfind("wss://", 0) == 0 &&
                   std::all_of(url.begin(), url.end(), [](char c) { return c > 0x20 && c < 0x7F && c != '"' && c != '\\'; });
        });
        if (valid) launcher_settings["friendRelays"] = partial["friendRelays"];
    }
    if (partial["keys"].is_object()) {
        Json &keys = s["keys"];
        for (const auto &[action, value] : partial["keys"].as_object()) {
            const bool known = std::any_of(host::kKeyActions.begin(), host::kKeyActions.end(),
                                           [&](std::string_view name) { return action == name; });
            if (!known || !value.is_string()) continue;
            const std::string code = value.as_string();
            if (!valid_key_code(code)) continue;
            keys[action] = code;
        }
    }
    if (partial["pad"].is_object()) {
        Json &pad = s["pad"];
        for (const auto &[action, value] : partial["pad"].as_object()) {
            const bool known = std::any_of(host::kPadActions.begin(), host::kPadActions.end(),
                                           [&](std::string_view name) { return action == name; });
            if (!known || !value.is_string() || !valid_pad_value(action, value.as_string())) continue;
            pad[action] = value.as_string();
        }
    }
    save();
}

} // namespace mhf::launcher
