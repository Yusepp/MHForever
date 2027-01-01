#include "cloud/sync.hpp"
#include "cli.hpp"

#include "crash_report.hpp"
#include "crash/crash_handler.hpp"

#include "friends/crypto.hpp"
#include "friends/hub.hpp"
#include "launcher.hpp"
#include "platform.hpp"
#include "updater.hpp"
#include "vulkan_effects.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <csignal>
#include <ctime>
#include <memory>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <optional>
#include <string_view>
#include <thread>

namespace fs = std::filesystem;

namespace mhf::launcher::cli {
namespace {

#ifndef MHF_VERSION_STRING
#define MHF_VERSION_STRING "dev"
#endif

// The settings `--set` changes (the others, such as the controls, are changed in the game's own menu).
constexpr const char *kBoolSettings[] = {"fullscreen", "smoothTextures", "packMipmaps", "trueWeaponValues", "fastSupplyBox",
                                         "guildQuestScaling", "questAutoclear", "smithyBrowse", "smithyLayout", "analogCamera", "mouseCamera",
                                         "hornSongs", "gatheringAssistance", "infiniteGatheringTools", "questBoxIcons", "modernCarving", "invulnerableCarveQuest", "backwardRoll", "keyQuestMarkers", "betterSharpness",
                                         "skipQuestClearTimer", "itemPouchLoadouts", "smithyTrees", "capturableIndicator", "questStartTracker", "infiniteWhetstone", "damageNumbers", "radialMenu", "comboBooksFromBox", "infinitePaintballs",
                                         "projectedShadows", "wholeMapShadows", "enhancedLighting", "dynamicRes", "widescreen",
                                         "perfOverlayKernelMetrics", "cloudSaveEnabled"};

// A switch `--set` takes: those above and each Vulkan effect (vulkan_effects.hpp).
bool is_bool_setting(std::string_view name) {
    return std::ranges::find(kBoolSettings, name) != std::end(kBoolSettings) ||
           std::ranges::find(psp::kVulkanEffectSettings, name, &psp::VulkanEffectSetting::key) != std::end(psp::kVulkanEffectSettings);
}
constexpr const char *kNumberSettings[] = {"scale", "fps", "hudSize", "musicVolume", "sfxVolume",
                                           "analogCameraTurnSpeed", "analogCameraTiltSpeed", "mouseCameraSpeed", "rumble", "gatheringCues", "anisotropy",
                                           "shadowQuality", "shadowDarkness", "aaMode", "upscaler", "fsrQuality", "dynamicResMin", "frameGen",
                                           "perfOverlay", "perfOverlayLevel", "perfOverlaySize", "perfOverlaySaturation", "perfOverlayOpacity"};

void usage() {
    std::fprintf(stderr,
                 "MHForever without a window.\n\n"
                 "  --install <image.iso> [--in-place | --copy]   add your copy of the game (once)\n"
                 "  --list                                        your copies and their settings\n"
                 "  --set <name>=<value>... [--disc <disc id>]    change a copy's settings\n"
                 "        bool: fullscreen, smoothTextures, packMipmaps, trueWeaponValues, fastSupplyBox, guildQuestScaling,\n"
                 "              questAutoclear, smithyBrowse, smithyLayout, analogCamera, mouseCamera, hornSongs,\n"
                 "              gatheringAssistance, infiniteGatheringTools, questBoxIcons, modernCarving,\n"
                 "              invulnerableCarveQuest, backwardRoll, keyQuestMarkers, betterSharpness, skipQuestClearTimer,\n"
                 "              itemPouchLoadouts, smithyTrees, capturableIndicator, questStartTracker, infiniteWhetstone,\n"
                 "              damageNumbers, radialMenu, comboBooksFromBox, infinitePaintballs, projectedShadows, wholeMapShadows,\n"
                 "              enhancedLighting, vkAo, vkContactShadows, vkVolumetricFog, vkBloom, vkSsgi, vkSpecular,\n"
                 "              vkSoftParticles, vkFxaa, vkVignette, vkKillcamDof, vkSunShadows, vkDynamicLights,\n"
                 "              vkFroxelFog, vkRayTracing, vkWaterReflections, vkWeather, vkCombatVfx, vkTemporalFilter, vkSoftShadows, vkColorGrading,\n"
                 "              vkRtGi, vkRtGiContact, vkTessellation, dynamicRes, widescreen\n"
                 "        num:  scale 1-11, fps 0 (Off), 1 (Auto) or 30-360, hudSize 50-100, musicVolume 0-100, sfxVolume 0-100,\n"
                 "              analogCameraTurnSpeed 50-200, analogCameraTiltSpeed 50-200, mouseCameraSpeed 25-300, rumble 0-3,\n"
                 "              gatheringCues 0-2,\n"
                 "              anisotropy 1/2/4/8/16, shadowQuality 0-2, shadowDarkness 0-100, upscaler 0/2, fsrQuality 0-5,\n"
                 "              dynamicResMin 50-90, perfOverlay 0-6\n"
                 "  --font <font file> | default [--disc <id>]    a copy's text font (.ttf or .otf), or the default\n"
                 "  --play [<disc id>]                            start the game and wait until it ends (friends show in\n"
                 "                                                its menu while it runs)\n"
                 "  --friends                                     your friend code and your friends\n"
                 "  --add-friend <code>                           ask a friend to be friends (they open Let friends add me)\n"
                 "  --let-friends-add-me                          for ten minutes, answer whoever adds your code\n"
                 "  --remove-friend <name | code>                 remove a friend\n"
                 "  --check-update                                check GitHub releases for a newer version\n"
                 "  --update [--check]                            update MHForever (keeps saves, paths and settings)\n"
                 "  --version\n\n"
                 "The copy used is the one chosen in the launcher, else the first one that can be played; a disc id such as\n"
                 "ULES01213 (Europe), ULUS10391 (North America), ULJM05500 (Japan) or ULJM05500-FUC (FUComplete) for\n"
                 "Freedom Unite, or ULES00318 (Europe), ULUS10084 (North America), ULJM05066 (Japan) or ULES00318-FDX\n"
                 "(Freedom DX) for Freedom, picks another.\n");
}

// `--install <image.iso> [--in-place | --copy]`: the same setup as "Add my copy", without the window.
int install(const std::vector<std::string> &args) {
    fs::path iso;
    std::optional<bool> copy;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--install") continue;
        if (args[i] == "--in-place") copy = false;
        else if (args[i] == "--copy") copy = true;
        else if (!args[i].empty() && args[i][0] != '-') iso = platform::from_utf8(args[i]);
        else {
            std::fprintf(stderr, "unknown option: %s\n", args[i].c_str());
            return 2;
        }
    }
    if (iso.empty()) {
        std::fprintf(stderr, "usage: MHForever --install <image.iso> [--in-place | --copy]\n");
        return 2;
    }
    Launcher launcher(platform::executable_dir());
    if (copy) {
        Json settings;
        settings["copyImage"] = *copy;
        launcher.set_settings(settings);
    }
    mhf::launcher::Progress progress{[](const char *phase, double fraction) {
        std::fprintf(stderr, "\r%-10s %3d%%", phase, static_cast<int>(fraction * 100));
        if (fraction >= 1) std::fputc('\n', stderr);
    }};
    const auto result = launcher.add_game(iso, progress);
    if (!result.game) {
        std::fprintf(stderr, "error: %s\n", result.error.c_str());
        return 1;
    }
    std::printf("%s (%s) is ready. Image: %s\n", (*result.game)["title"].as_string().c_str(),
                (*result.game)["discId"].as_string().c_str(), (*result.game)["isoPath"].as_string().c_str());
    return 0;
}

// `--check-update` and `--update [--check]`: check GitHub releases and optionally apply the update in place.
int update(const std::vector<std::string> &args, bool check_only) {
    for (std::size_t i = 2; i < args.size(); ++i) {
        if (args[i] == "--check") {
            check_only = true;
        } else {
            std::fprintf(stderr, "unknown option: %s\n", args[i].c_str());
            return 2;
        }
    }
    Launcher launcher(platform::executable_dir());
    const fs::path work = launcher.data_dir() / "update";
    update::remove_old(platform::executable_dir());
    std::string error;
    const auto release = update::check(work, MHF_VERSION_STRING, error);
    if (!release) {
        if (!error.empty()) {
            std::fprintf(stderr, "error: %s\n", error.c_str());
            return 1;
        }
        std::printf("MHForever %s is up to date.\n", MHF_VERSION_STRING);
        return 0;
    }
    if (check_only) {
        const unsigned long long mb = (release->archive_size + 524288ull) / 1048576ull;
        if (mb > 0) {
            std::printf("Update available: MHForever %s -> %s (%llu MB)\n",
                        MHF_VERSION_STRING, release->version.c_str(), mb);
        } else {
            std::printf("Update available: MHForever %s -> %s\n",
                        MHF_VERSION_STRING, release->version.c_str());
        }
        if (!release->page.empty()) std::printf("Release: %s\n", release->page.c_str());
        std::printf("Run with --update to install (your saves, paths and settings are kept).\n");
        return 0;
    }
    std::printf("Updating MHForever %s to %s (%s)\n", MHF_VERSION_STRING, release->version.c_str(), release->archive.c_str());
    error = update::apply(*release, work, platform::executable_dir(), [](const char *phase, double fraction) {
        std::fprintf(stderr, "\r%-12s %3d%%", phase, static_cast<int>(fraction * 100));
        if (fraction >= 1.0) std::fputc('\n', stderr);
    });
    if (!error.empty()) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    std::printf("MHForever %s is installed. Your saves, paths and settings were kept.\n", release->version.c_str());
    return 0;
}

// Picks the copy the other commands work on; false (and a message) when `disc_id` is not in the library.
bool choose_copy(Launcher &launcher, const std::string &disc_id) {
    if (disc_id.empty() || launcher.select_game(disc_id)) return true;
    std::fprintf(stderr, "error: %s is not in your library (see --list)\n", disc_id.c_str());
    return false;
}

void print_copies(Launcher &launcher) {
    const Json state = launcher.state();
    const Json &games = state["games"];
    if (games.as_array().empty()) {
        std::printf("No copy of the game yet: add yours with --install <image.iso>\n");
        return;
    }
    const Json &s = state["settings"];
    for (const auto &g : games.as_array()) {
        const bool chosen = g["discId"].as_string() == state["selectedDisc"].as_string();
        std::printf("%s %s  %s, %s\n    %s\n", chosen ? "*" : " ", g["discId"].as_string().c_str(), g["title"].as_string().c_str(),
                    g["region"].as_string().c_str(), g["isoPath"].as_string().c_str());
    }
    std::printf("\nSettings of the copy marked *:\n");
    for (const char *name : kNumberSettings) {
        if (s[name].is_number()) std::printf("  %-18s %d\n", name, static_cast<int>(s[name].as_number()));
    }
    const auto print_bool = [&](const char *name) {
        if (s[name].is_bool()) std::printf("  %-18s %s\n", name, s[name].as_bool() ? "true" : "false");
    };
    for (const char *name : kBoolSettings) print_bool(name);
    for (const auto &effect : psp::kVulkanEffectSettings) print_bool(effect.key);
    if (s["graphicsBackend"].is_string()) {
        std::printf("  %-18s %s\n", "graphicsBackend", s["graphicsBackend"].as_string().c_str());
    }
}

// `--list`.
int list() {
    Launcher launcher(platform::executable_dir());
    print_copies(launcher);
    return 0;
}

// `--set name=value ... [--disc <disc id>]`.
int set(const std::vector<std::string> &args) {
    Json partial;
    std::string disc_id;
    bool any = false;
    for (std::size_t i = 1; i < args.size(); ++i) {
        const std::string &a = args[i];
        if (a == "--set") continue;
        if (a == "--disc" && i + 1 < args.size()) {
            disc_id = args[++i];
            continue;
        }
        const auto eq = a.find('=');
        if (eq == std::string::npos || eq == 0) {
            std::fprintf(stderr, "error: expected name=value, got '%s'\n", a.c_str());
            return 2;
        }
        const std::string name = a.substr(0, eq), value = a.substr(eq + 1);
        if (is_bool_setting(name)) {
            if (value == "true" || value == "on" || value == "yes" || value == "1") partial[name] = true;
            else if (value == "false" || value == "off" || value == "no" || value == "0") partial[name] = false;
            else {
                std::fprintf(stderr, "error: %s is true or false\n", name.c_str());
                return 2;
            }
        } else if (std::ranges::find(kNumberSettings, name) != std::end(kNumberSettings)) {
            char *end = nullptr;
            const long number = std::strtol(value.c_str(), &end, 10);
            if (value.empty() || *end != '\0') {
                std::fprintf(stderr, "error: %s is a whole number\n", name.c_str());
                return 2;
            }
            partial[name] = static_cast<double>(number);
        } else if (name == "cloudSaveUrl" || name == "cloudSaveToken" || name == "cloudSaveDevice" ||
                   name == "menuKey" || name == "menuPad") {
            partial[name] = value;
        } else if (name == "graphicsBackend") {
            // Vulkan is the only hardware renderer; older values are accepted and ignored.
            if (value != "opengl" && value != "vulkan" && value != "software") {
                std::fprintf(stderr, "error: graphicsBackend is always vulkan (opengl and software are ignored)\n");
                return 2;
            }
        } else {
            std::fprintf(stderr, "error: unknown setting '%s'\n", name.c_str());
            return 2;
        }
        any = true;
    }
    if (!any) {
        usage();
        return 2;
    }
    Launcher launcher(platform::executable_dir());
    if (launcher.state()["games"].as_array().empty()) {
        std::fprintf(stderr, "error: add your copy of the game first (--install <image.iso>)\n");
        return 1;
    }
    if (!choose_copy(launcher, disc_id)) return 2;
    launcher.set_settings(partial); // clamps every value to what the game accepts
    print_copies(launcher);
    return 0;
}

// `--font <font file> | default [--disc <disc id>]`: the copy's text font, as Game settings > Text font.
int font(const std::vector<std::string> &args) {
    std::string disc_id, file;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--font") continue;
        if (args[i] == "--disc" && i + 1 < args.size()) disc_id = args[++i];
        else if (!args[i].empty() && args[i][0] != '-') file = args[i];
        else {
            std::fprintf(stderr, "unknown option: %s\n", args[i].c_str());
            return 2;
        }
    }
    if (file.empty()) {
        std::fprintf(stderr, "usage: MHForever --font <font file> | default [--disc <disc id>]\n");
        return 2;
    }
    Launcher launcher(platform::executable_dir());
    if (!choose_copy(launcher, disc_id)) return 2;
    const std::string chosen = launcher.disc_id_for("");
    const std::string error = launcher.set_text_font(chosen, file == "default" ? fs::path() : platform::from_utf8(file));
    if (!error.empty()) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    const Json name = launcher.state()["settings"]["textFontName"];
    std::printf("%s: text font %s\n", chosen.c_str(), name.is_string() ? name.as_string().c_str() : "default");
    return 0;
}

// The copy played, as the window's Shell::selected_game: the chosen one, else the first that can be played.
const Json *chosen_game(const Json &state) {
    const Json &games = state["games"];
    if (!games.is_array()) return nullptr;
    const Json *first = nullptr;
    for (const Json &g : games.as_array()) {
        if (!g["supported"].as_bool()) continue;
        if (g["discId"].as_string() == state["selectedDisc"].as_string()) return &g;
        if (first == nullptr) first = &g;
    }
    return first;
}

// The player's friend code, from the identity in the launcher's state; '' before there is one.
// The friends network while the command line runs: the friends::Hub the window's Friends drawer draws, so the game's
// Friends tab works from `--play` (Steam's game mode) as from the window, and the friends commands below.
class FriendsSession final : public friends::Port {
public:
    explicit FriendsSession(Launcher &launcher)
        : launcher_(launcher), state_(launcher.state()),
          hub_(*this, state_, [](std::string text) { std::fprintf(stderr, "Friends: %s\n", text.c_str()); }),
          link_(state_, [] {}) {} // step() takes the news

    [[nodiscard]] bool running() const { return link_.running(); }
    friends::Hub &hub() { return hub_; }
    [[nodiscard]] const Json &state() const { return state_; } // as the hub last saved it
    // The launcher's state again (the game changed a setting, such as its room).
    void reload() { state_ = launcher_.state(); }
    // Takes the network's news and keeps the network (and, while `playing`, the game's menu) in step.
    void step(bool playing) {
        if (!link_.running()) return;
        for (const Json &e : link_.take()) hub_.event(e);
        hub_.frame(playing, chosen_game(state_));
    }

    Json set_friends(const Json &friends, const Json &blocked) override {
        launcher_.set_friends(friends, blocked);
        return launcher_.state();
    }
    bool set_game_friends(const Json &entries) override { return launcher_.write_game_friends(entries); }
    void friends_sync(const Json &relays, const Json &friends, const Json &blocked, const Json &status) override {
        link_.sync(relays, friends, blocked, status);
    }
    void friends_add_window(bool open) override { link_.add_window(open); }
    void friends_add(const std::string &code) override { link_.add(code); }
    void friends_cancel_search(const std::string &code) override { link_.cancel_search(code); }
    void friends_accept(const std::string &key) override { link_.accept(key); }
    void friends_invite(const std::string &key, const std::string &server, const std::string &room) override {
        link_.invite(key, server, room);
    }
    std::string friend_code() override { return link_.code(); }
    double unix_now() override { return static_cast<double>(std::time(nullptr)); }

private:
    Launcher &launcher_;
    Json state_;
    friends::Hub hub_;
    friends::Link link_; // last: it says goodbye to the friends first
};

// A friend's code, from their key; '' when the key is not one.
std::string code_of_key(const std::string &key) {
    const auto k = friends::key_of(key);
    return k ? friends::format_friend_code(friends::friend_code_of(*k)) : std::string();
}

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

// Ctrl-C ends the waiting commands (the friends are told goodbye).
volatile std::sig_atomic_t g_stop = 0;
void on_stop(int) { g_stop = 1; }

// `--friends`.
int list_friends() {
    Launcher launcher(platform::executable_dir());
    const Json state = launcher.state();
    const std::string code = friends::own_code(state);
    std::printf("Your friend code: %s\n", code.empty() ? "(none yet)" : code.c_str());
    const auto &list = state["friends"].as_array();
    if (list.empty()) {
        std::printf("No friends yet: add one with --add-friend <code> while they use Let friends add me.\n");
        return 0;
    }
    std::printf("\nFriends:\n");
    for (const Json &f : list) std::printf("  %-20s %s\n", f["name"].as_string().c_str(), code_of_key(f["key"].as_string()).c_str());
    return 0;
}

// `--add-friend <code>`: looks for the code (its owner has Let friends add me open), sends the request, and waits for
// the answer, ten minutes at most.
int add_friend(const std::vector<std::string> &args) {
    if (args.size() < 3 || friends::friend_code(args[2]).empty()) {
        std::fprintf(stderr, "usage: MHForever --add-friend XXXX-XXXX-XXXX-XXXX\n");
        return 2;
    }
    const std::string code = friends::friend_code(args[2]);
    Launcher launcher(platform::executable_dir());
    FriendsSession session(launcher);
    if (!session.running()) {
        std::fprintf(stderr, "error: no friends identity yet (open the launcher once)\n");
        return 1;
    }
    if (friends::format_friend_code(code) == session.friend_code()) {
        std::fprintf(stderr, "error: that is your own code\n");
        return 2;
    }
    std::signal(SIGINT, on_stop);
    session.step(false);
    session.hub().add_friend(code);
    std::fprintf(stderr, "Looking for %s (they open Let friends add me)... Ctrl-C stops.\n", friends::format_friend_code(code).c_str());
    const std::size_t had = session.state()["friends"].as_array().size();
    std::string said;
    const auto until = std::chrono::steady_clock::now() + std::chrono::minutes(10);
    while (g_stop == 0 && std::chrono::steady_clock::now() < until) {
        session.step(false);
        if (session.state()["friends"].as_array().size() > had) return 0; // accepted: the hub saved them and said so
        std::string state;
        for (const auto &s : session.hub().searches()) {
            if (s.code == code) state = s.state;
        }
        if (state != said) {
            said = state;
            if (state == "sent") std::fprintf(stderr, "Request sent: waiting for them to accept.\n");
            if (state == "expired") {
                std::fprintf(stderr, "Not found: they need Let friends add me open, then try again.\n");
                return 1;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    std::fprintf(stderr, said == "sent" ? "They have not answered yet.\n" : "Stopped.\n");
    return 1;
}

// `--let-friends-add-me`: for ten minutes the player's code can be found; each request is answered on the terminal.
int let_friends_add() {
    Launcher launcher(platform::executable_dir());
    FriendsSession session(launcher);
    if (!session.running()) {
        std::fprintf(stderr, "error: no friends identity yet (open the launcher once)\n");
        return 1;
    }
    std::signal(SIGINT, on_stop);
    session.step(false);
    session.hub().set_add_window(true);
    std::fprintf(stderr, "For ten minutes, friends can add %s. Ctrl-C stops.\n", session.friend_code().c_str());
    while (g_stop == 0 && session.hub().add_until() != 0) {
        session.step(false);
        if (!session.hub().requests().empty()) {
            const Json request = session.hub().requests().front();
            const std::string key = request["key"].as_string();
            std::printf("%s (%s) wants to be your friend. Accept, decline or block? [a/d/b] ", request["name"].as_string().c_str(),
                        friends::format_friend_code(request["code"].as_string()).c_str());
            std::fflush(stdout);
            char line[32] = {};
            const char answer =
                std::fgets(line, sizeof line, stdin) != nullptr ? static_cast<char>(std::tolower(static_cast<unsigned char>(line[0]))) : 'd';
            if (answer == 'a') session.hub().accept_request(key);
            else if (answer == 'b') session.hub().block_request(key);
            else session.hub().decline_request(key);
            std::printf(answer == 'a' ? "Added.\n" : answer == 'b' ? "Blocked.\n" : "Declined.\n");
            std::fflush(stdout);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    session.hub().set_add_window(false);
    return 0;
}

// `--remove-friend <name | code>`.
int remove_friend(const std::vector<std::string> &args) {
    if (args.size() < 3) {
        std::fprintf(stderr, "usage: MHForever --remove-friend <name | XXXX-XXXX-XXXX-XXXX>\n");
        return 2;
    }
    Launcher launcher(platform::executable_dir());
    const Json state = launcher.state();
    const std::string code = friends::friend_code(args[2]);
    std::vector<std::string> matches;
    for (const Json &f : state["friends"].as_array()) {
        const std::string key = f["key"].as_string();
        const bool by_code = !code.empty() && code_of_key(key) == friends::format_friend_code(code);
        if (by_code || lower(f["name"].as_string()) == lower(args[2])) matches.push_back(key);
    }
    if (matches.empty()) {
        std::fprintf(stderr, "error: no friend %s (see --friends)\n", args[2].c_str());
        return 1;
    }
    if (matches.size() > 1) {
        std::fprintf(stderr, "error: more than one friend is called %s: give their code (see --friends)\n", args[2].c_str());
        return 1;
    }
    Json::Array list;
    for (const Json &f : state["friends"].as_array()) {
        if (f["key"].as_string() != matches.front()) list.push_back(f);
    }
    launcher.set_friends(Json(std::move(list)), state["blocked"]);
    std::printf("Removed.\n");
    return 0;
}

// `--play [<disc id>]`: starts the game as the launcher's Play button does, and stays until it ends (a launcher entry in
// Steam's game mode needs the program it started to keep running). What the player changes in the game's menu is kept.
int play(const std::vector<std::string> &args) {
    std::string disc_id;
    for (std::size_t i = 1; i < args.size(); ++i) {
        if (args[i] == "--play") continue;
        if (!args[i].empty() && args[i][0] != '-') disc_id = args[i];
        else {
            std::fprintf(stderr, "unknown option: %s\n", args[i].c_str());
            return 2;
        }
    }
    Launcher launcher(platform::executable_dir());
    if (!choose_copy(launcher, disc_id)) return 2;
    const cloud::CloudConfig ccfg = launcher.cloud_config();
    const std::string cloud_disc = launcher.disc_id_for("");
    const std::string cloud_sfo = launcher.sfo_disc_id_for("");
    if (ccfg.enabled && !cloud_disc.empty() && !ccfg.server_url.empty()) {
        cloud::CloudClient client(ccfg);
        const cloud::SyncReport rep = client.sync_before_play(launcher.saves_dir(), cloud_disc, cloud_sfo);
        if (rep.offline) {
            std::fprintf(stderr, "[cloud] offline (%s); playing with local saves.\n", rep.error.c_str());
        } else if (rep.auth_error) {
            std::fprintf(stderr, "[cloud] auth error: %s\n", rep.error.c_str());
            return 1;
        } else if (!rep.conflicts.empty()) {
            std::fprintf(stderr, "[cloud] conflict detected for %s — opening MHForever to choose which save to keep.\n",
                         rep.conflicts.front().slot_key.c_str());
#if defined(_WIN32)
            const fs::path gui = platform::executable_dir() / "MHForever.exe";
#else
            const fs::path gui = platform::executable_dir() / "MHForever";
#endif
            std::error_code gec;
            if (fs::is_regular_file(gui, gec)) {
                std::string gerr;
                const fs::path glog = launcher.data_dir() / "cloud-conflict.log";
                if (auto gproc = platform::Process::start(gui, {"--resolve-cloud"}, platform::executable_dir(), glog, gerr)) {
                    while (!gproc->poll()) std::this_thread::sleep_for(std::chrono::milliseconds(100));
                    return 0;
                }
            }
            return 1;
        } else if (rep.downloaded > 0 || rep.uploaded > 0) {
            std::fprintf(stderr, "[cloud] synced (%d downloaded, %d uploaded)\n", rep.downloaded, rep.uploaded);
        } else {
            std::fprintf(stderr, "[cloud] up to date\n");
        }
    }
    auto plan = launcher.plan_launch("");
    if (!plan.error.empty()) {
        std::fprintf(stderr, "error: %s\n", plan.error.c_str());
        return 1;
    }
    std::string error;
    platform::set_env(crash::kFolderVariable, crash_report::crash_folder(launcher.data_dir())); // see crash_report.hpp
    auto process = platform::Process::start(plan.program, plan.args, plan.cwd, plan.log, error);
    if (!process) {
        std::fprintf(stderr, "error: %s\n", error.c_str());
        return 1;
    }
    std::fprintf(stderr, "Playing. The game's log is %s\n", platform::to_utf8(plan.log).c_str());
    // Friends in the game's menu, as the window's launcher keeps them while the game runs.
    FriendsSession friends(launcher);
    const auto started = std::chrono::steady_clock::now();
    auto looked = started;
    cloud::LiveSaveWatcher cloud_watcher(ccfg, launcher.saves_dir(), cloud_disc, cloud_sfo, 3000,
                                         launcher.data_dir() / "cloud_toast.txt");
    int code = 0;
    while (true) {
        if (auto exited = process->poll()) {
            code = *exited;
            break;
        }
        if (std::chrono::steady_clock::now() - looked > std::chrono::seconds(2)) {
            looked = std::chrono::steady_clock::now();
            std::error_code ec;
            if (fs::exists(launcher.controls_file(), ec)) {
                launcher.import_game_controls();
                friends.reload(); // the game may have changed its room
            }
            cloud_watcher.poll();
        }
        for (const auto &[action, key] : launcher.take_friend_actions()) friends.hub().game_action(action, key);
        friends.step(true);
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
    friends.step(false);
    const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
    if (code != 0 && (crash_report::is_crash_exit(code) || crash_report::pending(launcher.data_dir()))) {
        const auto report = crash_report::build_for(launcher, "", plan.program, plan.log, code, static_cast<std::int64_t>(seconds));
        std::fprintf(stderr, "The game crashed: %s.\n", report.what.c_str());
        if (!report.zip.empty()) {
            std::fprintf(stderr, "A crash report with its log, the settings and where it crashed is in %s\n"
                                 "Nothing was sent; share it if you want to help fix the crash.\n",
                         platform::to_utf8(report.zip).c_str());
        }
        return 1;
    }
    if (code != 0 && seconds < 10) {
        std::fprintf(stderr, "The game closed right away (%s). Its log is in %s\n", crash_report::describe_exit(code).c_str(),
                     platform::to_utf8(plan.log).c_str());
        return 1;
    }
    launcher.import_game_controls();
    if (seconds >= 5) launcher.record_session(seconds);
    if (ccfg.enabled && !cloud_disc.empty() && !ccfg.server_url.empty()) {
        cloud::CloudClient client(ccfg);
        const cloud::SyncReport rep = client.sync_after_exit(launcher.saves_dir(), cloud_disc, cloud_sfo);
        if (rep.offline) std::fprintf(stderr, "[cloud] offline on exit; changes saved locally.\n");
        else if (!rep.conflicts.empty()) std::fprintf(stderr, "[cloud] conflict on exit — open launcher to resolve.\n");
        else if (rep.uploaded > 0) std::fprintf(stderr, "[cloud] uploaded %d save(s).\n", rep.uploaded);
    }
    return 0;
}

} // namespace

bool handles(const std::string &first_argument) {
    return first_argument == "--install" || first_argument == "--check-update" || first_argument == "--update" ||
           first_argument == "--list" || first_argument == "--set" || first_argument == "--font" ||
           first_argument == "--play" || first_argument == "--friends" || first_argument == "--add-friend" ||
           first_argument == "--let-friends-add-me" || first_argument == "--remove-friend" || first_argument == "--version" ||
           first_argument == "--help" ||
           first_argument == "-h";
}

int run(const std::vector<std::string> &args) {
    if (args.size() < 2) {
        usage();
        return 2;
    }
    const std::string &mode = args[1];
    if (mode == "--install") return install(args);
    if (mode == "--check-update") return update(args, true);
    if (mode == "--update") return update(args, false);
    if (mode == "--list") return list();
    if (mode == "--set") return set(args);
    if (mode == "--font") return font(args);
    if (mode == "--play") return play(args);
    if (mode == "--friends") return list_friends();
    if (mode == "--add-friend") return add_friend(args);
    if (mode == "--let-friends-add-me") return let_friends_add();
    if (mode == "--remove-friend") return remove_friend(args);
    if (mode == "--version") {
        std::printf("MHForever %s\n", MHF_VERSION_STRING);
        return 0;
    }
    usage();
    return mode == "--help" || mode == "-h" ? 0 : 2;
}

} // namespace mhf::launcher::cli
