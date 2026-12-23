// Launcher core tests (no game data needed). With MHF_TEST_ISO set to the player's ULES01213 image, also checks that
// a real copy is identified and verified (label requires_game_data; never run in CI).

#include "fdx_config.hpp"
#include "fuc_config.hpp"
#include "hash.hpp"
#include "install/installer.hpp"
#include "json.hpp"
#include "launcher.hpp"
#include "param_sfo.hpp"
#include "platform.hpp"
#include "service.hpp"
#include "updater.hpp"
#include "crash_report.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>
#include <chrono>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>
#include <string>

using namespace mhf::launcher;
namespace fs = std::filesystem;

static int failures = 0;
#define CHECK(cond)                                                                                                    \
    do {                                                                                                               \
        if (!(cond)) {                                                                                                 \
            std::fprintf(stderr, "FAILED %s:%d: %s\n", __FILE__, __LINE__, #cond);                                     \
            ++failures;                                                                                                \
        }                                                                                                              \
    } while (0)

static std::string sha1_of(const std::string &s) {
    Sha1 h;
    h.update(s.data(), s.size());
    const auto d = h.finish();
    return to_hex(d.data(), d.size());
}
static std::string sha256_of(const std::string &s) {
    Sha256 h;
    h.update(s.data(), s.size());
    const auto d = h.finish();
    return to_hex(d.data(), d.size());
}

int main(int argc, char **argv) {
    // The process test below starts this same program and expects it to return this code.
    if (argc > 2 && std::string(argv[1]) == "--exit-code") {
        std::printf("child ran\n");
        return std::atoi(argv[2]);
    }

    // Hashes: FIPS 180 test vectors.
    CHECK(sha1_of("abc") == "a9993e364706816aba3e25717850c26c9cd0d89d");
    CHECK(sha1_of("") == "da39a3ee5e6b4b0d3255bfef95601890afd80709");
    CHECK(sha1_of("abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq") ==
          "84983e441c3bd26ebaae4aa1f95129e5e54670f1");
    CHECK(sha256_of("abc") == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(sha256_of(std::string(1000, 'a')) == "41edece42d63e8d9bf515a9ba6932e1c20cbc9f5a5d134645adb5db1b9737ea3");

    // JSON round trip, escapes and UTF-8.
    auto parsed = Json::parse(R"({"a":[1,2.5,true,null,"x\"y\\zé\n"],"b":{"c":"ñ"}})");
    CHECK(parsed.has_value());
    if (parsed) {
        CHECK((*parsed)["a"].as_array().size() == 5);
        CHECK((*parsed)["a"].as_array()[4].as_string() == "x\"y\\z\xc3\xa9\n");
        CHECK((*parsed)["b"]["c"].as_string() == "\xc3\xb1");
        auto again = Json::parse(parsed->dump());
        CHECK(again.has_value() && again->dump() == parsed->dump());
    }
    CHECK(!Json::parse("{\"a\":}").has_value());
    CHECK(!Json::parse("[1,2").has_value());
    CHECK(!Json::parse(std::string(200, '[')).has_value()); // depth limit
    for (const char *bad : {"1-2", "01", "1.", ".5", "+1", "1e", "\"a\x01" "b\""}) CHECK(!Json::parse(bad).has_value());
    CHECK(Json::parse("-1.5e2")->as_number() == -150.0);
    CHECK(Json::parse(R"("\ud83d\ude00")")->as_string() == "\xF0\x9F\x98\x80");
    CHECK(Json::parse(R"("a\ud800b")")->as_string() == "a\xEF\xBF\xBD" "b"); // a lone surrogate becomes U+FFFD
    CHECK(Json::parse(R"("\ud800\n")")->as_string() == "\xEF\xBF\xBD\n");

    // PARAM.SFO parsing of a synthetic table.
    {
        std::vector<std::uint8_t> sfo(0x60, 0);
        sfo[1] = 'P'; sfo[2] = 'S'; sfo[3] = 'F';
        sfo[4] = 1;
        sfo[8] = 0x24;  // key table
        sfo[12] = 0x30; // data table
        sfo[16] = 1;    // one entry
        // entry: key offset 0, format 0x0204, length 10, max 16, data offset 0
        sfo[20] = 0; sfo[22] = 0x04; sfo[23] = 0x02; sfo[24] = 10; sfo[28] = 16;
        const char key[] = "DISC_ID";
        std::copy(key, key + 8, sfo.begin() + 0x24);
        const char value[] = "ULES01213";
        std::copy(value, value + 10, sfo.begin() + 0x30);
        auto p = mhf::psp::ParamSfo::parse(sfo);
        CHECK(p.has_value() && p->string("DISC_ID") == "ULES01213");
        // A patched value longer than its stated length still reads to its NUL, within its reserved space.
        const char longer[] = "ULJM05500-FUC";
        std::copy(longer, longer + 14, sfo.begin() + 0x30);
        p = mhf::psp::ParamSfo::parse(sfo);
        CHECK(p.has_value() && p->string("DISC_ID") == "ULJM05500-FUC");
        sfo[28] = 12; // reserved space shorter than the text: cut there
        p = mhf::psp::ParamSfo::parse(sfo);
        CHECK(p.has_value() && p->string("DISC_ID") == "ULJM05500-FU");
        sfo[16] = 200; // entries beyond the buffer
        CHECK(!mhf::psp::ParamSfo::parse(sfo).has_value());
    }

    // Catalog comes from games/*/regions/*.toml.
    bool found = false;
    for (const auto &e : catalog()) found |= std::string(e.disc_id) == "ULES01213" && !e.dumps.empty();
    CHECK(found);

    // State, settings clamping, identity persistence.
    const fs::path dir = fs::temp_directory_path() / "mhf_launcher_test";
    fs::remove_all(dir);
    fs::create_directories(dir);

    // Processes: the launcher starts the game in its own folder and collects its output. The child changes directory
    // before it starts the program, so a relative program path has to keep working (Linux, where the launcher is often
    // run from the folder it was unzipped in).
    {
        const fs::path base = dir / "process";
        fs::create_directories(base);
        const fs::path log = base / "child.log";
        std::error_code ec;
        fs::path program = fs::relative(fs::path(argv[0]), fs::current_path(), ec);
        if (ec) program = fs::path(argv[0]);
        std::string error;
        auto child = platform::Process::start(program, {"--exit-code", "7"}, base, log, error);
        CHECK(child.has_value());
        if (child) CHECK(child->wait() == 7);
        CHECK(error.empty());
        std::ifstream in(log);
        std::string line;
        std::getline(in, line);
        CHECK(line == "child ran");
    }

    // HKDF-SHA256 with an empty salt: RFC 5869 test case 3 (the first 32 bytes of its output).
    {
        const std::string ikm(22, '\x0b');
        const auto okm = hkdf_sha256(ikm.data(), ikm.size(), "");
        CHECK(to_hex(okm.data(), okm.size()) == "8da4e775a563c18f715f802a063c5a31b8a11f5c5ee1879ec3454e5f3c738d2d");
    }

    std::string code;
    {
        Launcher l(dir, dir);
        Json s = l.state();
        code = s["nostrKey"].as_string(); // the friends identity, derived from the seed
        CHECK(std::regex_match(code, std::regex("^[0-9a-f]{64}$")));
        CHECK(s["friends"].as_array().empty() && s["blocked"].as_array().empty());
        CHECK(s["settings"]["friendRelays"].as_array().size() == 5);
        // Friends: what is not a friend is dropped, a key listed twice is kept once, the list survives a restart.
        Json friends(Json::Array{}), blocked(Json::Array{});
        Json one;
        one["key"] = std::string(64, 'a');
        one["name"] = "Rathalos\x01 rider";
        one["added"] = 1761800000;
        friends.array().push_back(one);
        friends.array().push_back(one);
        Json bad;
        bad["key"] = std::string(64, 'G');
        friends.array().push_back(bad);
        blocked.array().push_back(std::string(64, 'b'));
        blocked.array().push_back("not a key");
        l.set_friends(friends, blocked);
        const Json after = l.state();
        CHECK(after["friends"].as_array().size() == 1 && after["friends"].as_array()[0]["name"].as_string() == "Rathalos rider");
        CHECK(after["blocked"].as_array().size() == 1);
        // Relays: wss:// only, else the list is ignored.
        Json relays;
        relays["friendRelays"] = Json(Json::Array{Json("wss://relay.example.org")});
        l.set_settings(relays);
        CHECK(l.state()["settings"]["friendRelays"].as_array().size() == 1);
        relays["friendRelays"] = Json(Json::Array{Json("http://relay.example.org")});
        l.set_settings(relays);
        CHECK(l.state()["settings"]["friendRelays"].as_array()[0].as_string() == "wss://relay.example.org");
        CHECK(s["pseudonym"].as_string() == "Hunter");
        Json partial;
        partial["scale"] = 11;
        partial["musicVolume"] = -5;
        partial["fullscreen"] = true;
        partial["fps"] = 100; // any cap from 30 to 360, 1 for Auto or 0 for Off
        l.set_settings(partial);
        const std::string prefix(45, 'a');
        l.set_pseudonym(prefix + "🐈");
        CHECK(l.state()["pseudonym"].as_string() == prefix);
        friends.array()[0]["name"] = prefix + "猫x";
        l.set_friends(friends, blocked);
        CHECK(l.state()["friends"].as_array()[0]["name"].as_string() == prefix + "猫");
        friends.array()[0]["name"] = "Rathalos rider";
        l.set_friends(friends, blocked);
        l.set_pseudonym("Rathalos\x01Slayer");
        s = l.state();
        CHECK(s["settings"]["scale"].as_number() == 10);
        CHECK(s["settings"]["musicVolume"].as_number() == 0);
        CHECK(s["settings"]["fullscreen"].as_bool());
        CHECK(s["settings"]["fps"].as_number() == 100);
        Json fast;
        fast["fps"] = 500;
        l.set_settings(fast);
        CHECK(l.state()["settings"]["fps"].as_number() == 360);
        Json uncapped;
        uncapped["fps"] = 0;
        l.set_settings(uncapped);
        CHECK(l.state()["settings"]["fps"].as_number() == 0); // Off chosen after Auto came stays Off
        Json automatic;
        automatic["fps"] = 1;
        l.set_settings(automatic);
        CHECK(l.state()["settings"]["fps"].as_number() == 1);
        Json slow;
        slow["fps"] = 5;
        l.set_settings(slow);
        CHECK(l.state()["settings"]["fps"].as_number() == 30);
        Json back;
        back["fps"] = 90;
        l.set_settings(back);
        // HUD size: the in-game menu's steps of 10, from 50 to 100.
        CHECK(l.state()["settings"]["hudSize"].as_number() == 100);
        Json hud;
        hud["hudSize"] = 73;
        l.set_settings(hud);
        CHECK(l.state()["settings"]["hudSize"].as_number() == 70);
        Json tiny;
        tiny["hudSize"] = 10;
        l.set_settings(tiny);
        CHECK(l.state()["settings"]["hudSize"].as_number() == 50);
        // True weapon values: off by default, a bool turns it on, anything else is ignored.
        CHECK(!s["settings"]["trueWeaponValues"].as_bool(true));
        Json true_values;
        true_values["trueWeaponValues"] = true;
        l.set_settings(true_values);
        CHECK(l.state()["settings"]["trueWeaponValues"].as_bool());
        true_values["trueWeaponValues"] = "no";
        l.set_settings(true_values);
        CHECK(l.state()["settings"]["trueWeaponValues"].as_bool());
        // Fast supply box: off by default, a bool turns it on, anything else is ignored.
        CHECK(!l.state()["settings"]["fastSupplyBox"].as_bool(true));
        Json fast_box;
        fast_box["fastSupplyBox"] = true;
        l.set_settings(fast_box);
        CHECK(l.state()["settings"]["fastSupplyBox"].as_bool());
        fast_box["fastSupplyBox"] = "no";
        l.set_settings(fast_box);
        CHECK(l.state()["settings"]["fastSupplyBox"].as_bool());
        // Quest auto-clear: off by default, a bool turns it on, anything else is ignored.
        CHECK(!l.state()["settings"]["questAutoclear"].as_bool(true));
        Json autoclear;
        autoclear["questAutoclear"] = true;
        l.set_settings(autoclear);
        CHECK(l.state()["settings"]["questAutoclear"].as_bool());
        autoclear["questAutoclear"] = "no";
        l.set_settings(autoclear);
        CHECK(l.state()["settings"]["questAutoclear"].as_bool());
        // Smithy browsing: off by default, a bool turns it on, anything else is ignored.
        CHECK(!l.state()["settings"]["smithyBrowse"].as_bool(true));
        Json smithy;
        smithy["smithyBrowse"] = true;
        l.set_settings(smithy);
        CHECK(l.state()["settings"]["smithyBrowse"].as_bool());
        smithy["smithyBrowse"] = "no";
        l.set_settings(smithy);
        CHECK(l.state()["settings"]["smithyBrowse"].as_bool());
        // Smithy trees: off by default, a bool turns it on.
        CHECK(!l.state()["settings"]["smithyTrees"].as_bool(true));
        Json trees;
        trees["smithyTrees"] = true;
        l.set_settings(trees);
        CHECK(l.state()["settings"]["smithyTrees"].as_bool());
        // Smithy layout: off by default, a bool turns it on, anything else is ignored.
        CHECK(!l.state()["settings"]["smithyLayout"].as_bool(true));
        Json layout;
        layout["smithyLayout"] = true;
        l.set_settings(layout);
        CHECK(l.state()["settings"]["smithyLayout"].as_bool());
        layout["smithyLayout"] = "no";
        l.set_settings(layout);
        CHECK(l.state()["settings"]["smithyLayout"].as_bool());
        // Analog camera: off by default, a bool turns it on, anything else is ignored.
        CHECK(!l.state()["settings"]["analogCamera"].as_bool(true));
        Json camera;
        camera["analogCamera"] = true;
        l.set_settings(camera);
        CHECK(l.state()["settings"]["analogCamera"].as_bool());
        camera["analogCamera"] = "no";
        l.set_settings(camera);
        CHECK(l.state()["settings"]["analogCamera"].as_bool());
        // Its turn and tilt speeds: 100% by default, kept to 50..200 in steps of 10.
        CHECK(l.state()["settings"]["analogCameraTurnSpeed"].as_number() == 100);
        CHECK(l.state()["settings"]["analogCameraTiltSpeed"].as_number() == 100);
        Json speeds;
        speeds["analogCameraTurnSpeed"] = 147;
        speeds["analogCameraTiltSpeed"] = 500;
        l.set_settings(speeds);
        CHECK(l.state()["settings"]["analogCameraTurnSpeed"].as_number() == 150);
        CHECK(l.state()["settings"]["analogCameraTiltSpeed"].as_number() == 200);
        speeds["analogCameraTurnSpeed"] = 10;
        speeds["analogCameraTiltSpeed"] = 100;
        l.set_settings(speeds);
        CHECK(l.state()["settings"]["analogCameraTurnSpeed"].as_number() == 50);
        CHECK(l.state()["settings"]["analogCameraTiltSpeed"].as_number() == 100);
        // Mouse camera: off by default, a bool turns it on; its sensitivity 100% by default, kept to 25..300 in steps of 25.
        CHECK(!l.state()["settings"]["mouseCamera"].as_bool(true));
        CHECK(l.state()["settings"]["mouseCameraSpeed"].as_number() == 100);
        Json mouse;
        mouse["mouseCamera"] = true;
        mouse["mouseCameraSpeed"] = 140;
        l.set_settings(mouse);
        CHECK(l.state()["settings"]["mouseCamera"].as_bool());
        CHECK(l.state()["settings"]["mouseCameraSpeed"].as_number() == 150);
        mouse["mouseCamera"] = "no";
        mouse["mouseCameraSpeed"] = 1000;
        l.set_settings(mouse);
        CHECK(l.state()["settings"]["mouseCamera"].as_bool());
        CHECK(l.state()["settings"]["mouseCameraSpeed"].as_number() == 300);
        mouse["mouseCameraSpeed"] = 0;
        l.set_settings(mouse);
        CHECK(l.state()["settings"]["mouseCameraSpeed"].as_number() == 25);
        // Texture pack filtering: mipmaps on and anisotropy 16x by default; anisotropy snaps to 1, 2, 4, 8 or 16.
        CHECK(l.state()["settings"]["packMipmaps"].as_bool());
        CHECK(l.state()["settings"]["anisotropy"].as_number() == 16);
        Json filtering;
        filtering["packMipmaps"] = true;
        filtering["anisotropy"] = 5;
        l.set_settings(filtering);
        CHECK(l.state()["settings"]["packMipmaps"].as_bool());
        CHECK(l.state()["settings"]["anisotropy"].as_number() == 4);
        filtering["anisotropy"] = 0;
        l.set_settings(filtering);
        CHECK(l.state()["settings"]["anisotropy"].as_number() == 1);
        filtering["anisotropy"] = 64;
        l.set_settings(filtering);
        CHECK(l.state()["settings"]["anisotropy"].as_number() == 16);
        filtering["packMipmaps"] = false;
        l.set_settings(filtering);
        CHECK(!l.state()["settings"]["packMipmaps"].as_bool(true));
        // Projected shadows: off, whole map, low quality and darkness 50 by default; quality 0..2, darkness 0..100.
        CHECK(!l.state()["settings"]["projectedShadows"].as_bool(true));
        CHECK(l.state()["settings"]["wholeMapShadows"].as_bool(false));
        CHECK(l.state()["settings"]["shadowQuality"].as_number() == 0);
        CHECK(l.state()["settings"]["shadowDarkness"].as_number() == 50);
        Json shadows;
        shadows["projectedShadows"] = true;
        shadows["wholeMapShadows"] = false;
        shadows["shadowQuality"] = 7;
        shadows["shadowDarkness"] = -20;
        l.set_settings(shadows);
        CHECK(l.state()["settings"]["projectedShadows"].as_bool());
        CHECK(!l.state()["settings"]["wholeMapShadows"].as_bool(true));
        CHECK(l.state()["settings"]["shadowQuality"].as_number() == 2);
        CHECK(l.state()["settings"]["shadowDarkness"].as_number() == 0);
        shadows["projectedShadows"] = false;
        shadows["wholeMapShadows"] = true;
        shadows["shadowQuality"] = 0;
        shadows["shadowDarkness"] = 50;
        l.set_settings(shadows);
        // Widescreen: off by default, a bool turns it on.
        CHECK(!l.state()["settings"]["widescreen"].as_bool(true));
        Json wide;
        wide["widescreen"] = true;
        l.set_settings(wide);
        CHECK(l.state()["settings"]["widescreen"].as_bool());
        wide["widescreen"] = "yes";
        l.set_settings(wide);
        CHECK(l.state()["settings"]["widescreen"].as_bool()); // not a bool: unchanged
        wide["widescreen"] = false;
        l.set_settings(wide);
        CHECK(!l.state()["settings"]["gatheringAssistance"].as_bool(true));
        Json gathering;
        gathering["gatheringAssistance"] = true;
        l.set_settings(gathering);
        CHECK(l.state()["settings"]["gatheringAssistance"].as_bool());
        gathering["gatheringAssistance"] = "no";
        l.set_settings(gathering);
        CHECK(l.state()["settings"]["gatheringAssistance"].as_bool());
        // Key quest markers are opt-in, accept only booleans and survive the game's settings round trip.
        CHECK(!l.state()["settings"]["keyQuestMarkers"].as_bool(true));
        Json markers;
        markers["keyQuestMarkers"] = true;
        l.set_settings(markers);
        CHECK(l.state()["settings"]["keyQuestMarkers"].as_bool());
        markers["keyQuestMarkers"] = "false";
        l.set_settings(markers);
        CHECK(l.state()["settings"]["keyQuestMarkers"].as_bool());
        CHECK(!l.state()["settings"]["betterSharpness"].as_bool(true));
        Json sharpness;
        sharpness["betterSharpness"] = true;
        l.set_settings(sharpness);
        CHECK(l.state()["settings"]["betterSharpness"].as_bool());
        sharpness["betterSharpness"] = "false";
        l.set_settings(sharpness);
        CHECK(l.state()["settings"]["betterSharpness"].as_bool());
        // Hunting horn songs: off by default, a bool turns them on, anything else is ignored.
        CHECK(!l.state()["settings"]["guildQuestScaling"].as_bool(true));
        Json guild_scale;
        guild_scale["guildQuestScaling"] = true;
        l.set_settings(guild_scale);
        CHECK(l.state()["settings"]["guildQuestScaling"].as_bool());
        guild_scale["guildQuestScaling"] = "no";
        l.set_settings(guild_scale);
        CHECK(l.state()["settings"]["guildQuestScaling"].as_bool());
        guild_scale["guildQuestScaling"] = false;
        l.set_settings(guild_scale);
        CHECK(!l.state()["settings"]["guildQuestScaling"].as_bool(true));

        CHECK(!l.state()["settings"]["hornSongs"].as_bool(true));
        Json horn;
        horn["hornSongs"] = true;
        l.set_settings(horn);
        CHECK(l.state()["settings"]["hornSongs"].as_bool());
        horn["hornSongs"] = "no";
        l.set_settings(horn);
        CHECK(l.state()["settings"]["hornSongs"].as_bool());
        // Their place: next to the horn's note sheet by default, one of the known names, anything else ignored.
        CHECK(l.state()["settings"]["hornSongsPlace"].as_string() == "next-to-sheet");
        Json place;
        place["hornSongsPlace"] = "bottom-left";
        l.set_settings(place);
        CHECK(l.state()["settings"]["hornSongsPlace"].as_string() == "bottom-left");
        place["hornSongsPlace"] = "middle";
        l.set_settings(place);
        CHECK(l.state()["settings"]["hornSongsPlace"].as_string() == "bottom-left");
        place["hornSongsPlace"] = "custom:120,200"; // dragged there in the game
        l.set_settings(place);
        CHECK(l.state()["settings"]["hornSongsPlace"].as_string() == "custom:120,200");
        place["hornSongsPlace"] = "custom:900,20"; // off the screen
        l.set_settings(place);
        CHECK(l.state()["settings"]["hornSongsPlace"].as_string() == "custom:120,200");
        CHECK(s["pseudonym"].as_string() == "RathalosSlayer");

        // Language: one of the disc's languages, or "ask" (empty) for the game's own language screen. Anything else is
        // ignored, as the game ignores a language its disc does not offer.
        CHECK(l.state()["settings"]["language"].as_string().empty());
        Json spanish;
        spanish["language"] = "es";
        l.set_settings(spanish);
        CHECK(l.state()["settings"]["language"].as_string() == "es");
        Json unknown_language;
        unknown_language["language"] = "xx";
        l.set_settings(unknown_language);
        CHECK(l.state()["settings"]["language"].as_string() == "es");
        Json not_a_language;
        not_a_language["language"] = 3;
        l.set_settings(not_a_language);
        CHECK(l.state()["settings"]["language"].as_string() == "es");

        // Keyboard bindings: defaults, a change, a button left without a key, and input the launcher ignores.
        s = l.state();
        CHECK(s["settings"]["keys"]["south"].as_string() == "KeyK");
        CHECK(s["settings"]["keys"]["stick_up"].as_string() == "KeyW");
        Json keys;
        keys["south"] = "KeyZ";
        keys["select"] = "";                  // deliberately unbound
        keys["jump"] = "KeyP";                // not a button of the pad
        keys["north"] = std::string(40, 'X'); // not a key code
        keys["start"] = 5;                    // not a string
        Json edited;
        edited["keys"] = keys;
        l.set_settings(edited);
        const Json state = l.state(); // a copy: the members of a temporary would not outlive this line
        const Json &saved = state["settings"]["keys"];
        CHECK(saved["south"].as_string() == "KeyZ");
        CHECK(saved["select"].as_string().empty());
        CHECK(saved["north"].as_string() == "KeyI");
        CHECK(saved["start"].as_string() == "Enter");
        CHECK(!saved.has("jump"));

        // The online server: an address is kept, anything else is refused.
        CHECK(state["settings"]["adhocServer"].as_string().empty());
        for (const char *bad : {"has space", "a/b", ":27312", "host:", "host:0", "host:70000", "host:12x", "ho$t"}) {
            Json bad_edit;
            bad_edit["adhocServer"] = bad;
            l.set_settings(bad_edit);
            CHECK(l.state()["settings"]["adhocServer"].as_string().empty());
        }
        Json server_edit;
        server_edit["adhocServer"] = "relay.example.org:27400";
        l.set_settings(server_edit);
        CHECK(l.state()["settings"]["adhocServer"].as_string() == "relay.example.org:27400");

        // The private room: a code is kept in the game's form, anything else is refused, "" goes back to the public halls.
        CHECK(state["settings"]["adhocRoom"].as_string().empty());
        Json room_edit;
        room_edit["adhocRoom"] = "k7qf-29xm";
        l.set_settings(room_edit);
        CHECK(l.state()["settings"]["adhocRoom"].as_string() == "K7QF29XM");
        for (const char *bad : {"K7QF29X", "K7QF29XMM", "K7QF29XU", "room"}) {
            Json bad_edit;
            bad_edit["adhocRoom"] = bad;
            l.set_settings(bad_edit);
            CHECK(l.state()["settings"]["adhocRoom"].as_string() == "K7QF29XM");
        }
        room_edit["adhocRoom"] = "";
        l.set_settings(room_edit);
        CHECK(l.state()["settings"]["adhocRoom"].as_string().empty());

        // Controller bindings: defaults, a change with several sources, an unbound button, and input the launcher ignores.
        CHECK(state["settings"]["pad"]["south"].as_string() == "south");
        CHECK(state["settings"]["pad"]["left_shoulder"].as_string() == "left_shoulder+left_trigger");
        CHECK(state["padDefaults"]["select"].as_string() == "back");
        Json pad;
        pad["south"] = "dpad_up+right_trigger";
        pad["east"] = "";                // deliberately unbound
        pad["west"] = "banana";          // not a source
        pad["north"] = "south+nothing";  // one part is not a source
        pad["start"] = 5;                // not a string
        pad["stick"] = "right";
        pad["jump"] = "south";           // not a button of the pad
        Json pad_edit;
        pad_edit["pad"] = pad;
        l.set_settings(pad_edit);
        const Json pad_state = l.state();
        const Json &pad_saved = pad_state["settings"]["pad"];
        CHECK(pad_saved["south"].as_string() == "dpad_up+right_trigger");
        CHECK(pad_saved["east"].as_string().empty());
        CHECK(pad_saved["west"].as_string() == "west");
        CHECK(pad_saved["north"].as_string() == "north");
        CHECK(pad_saved["start"].as_string() == "start");
        CHECK(pad_saved["stick"].as_string() == "right");
        CHECK(!pad_saved.has("jump"));

        // What the player changed in the game's own menu comes back through a file the game writes.
        {
            std::ofstream(l.controls_file()) << "keymap=south=KeyZ,select=,west=KeyX,start=Space,jump=KeyP,north=" << std::string(40, 'Y')
                                             << "\npadmap=south=dpad_up+right_trigger,up=south,west=banana,stick=right\nunknown=1\nroom=AB12-CD34\nserver=psp.mgn.pub"
                                             << "\nmusic-volume=41\nsfx-volume=35.7\n";
        }
        l.import_game_controls();
        const Json from_game = l.state();
        CHECK(from_game["settings"]["keys"]["west"].as_string() == "KeyX");
        CHECK(from_game["settings"]["keys"]["start"].as_string() == "Space");
        CHECK(from_game["settings"]["keys"]["north"].as_string() == "KeyI"); // not a key code: unchanged
        CHECK(from_game["settings"]["pad"]["up"].as_string() == "south");
        CHECK(from_game["settings"]["pad"]["west"].as_string() == "west");   // not a source: unchanged
        CHECK(from_game["settings"]["pad"]["stick"].as_string() == "right");
        CHECK(from_game["settings"]["adhocRoom"].as_string() == "AB12CD34"); // the room chosen in the game's Online tab
        CHECK(from_game["settings"]["adhocServer"].as_string() == "psp.mgn.pub"); // and the server
        CHECK(from_game["settings"]["musicVolume"].as_number() == 41); // the volumes set in the game's Audio tab
        CHECK(from_game["settings"]["sfxVolume"].as_number() == 35.7);
        CHECK(!fs::exists(l.controls_file())); // taken over: the file is gone
        {
            std::ofstream(l.controls_file()) << "room=\nserver=bad host!\nmusic-volume=150\nsfx-volume=loud\n"; // back to the public halls in the game
        }
        l.import_game_controls();
        CHECK(l.state()["settings"]["adhocRoom"].as_string().empty());
        CHECK(l.state()["settings"]["adhocServer"].as_string() == "psp.mgn.pub"); // not a server: unchanged
        CHECK(l.state()["settings"]["musicVolume"].as_number() == 100); // kept within 0..100
        CHECK(l.state()["settings"]["sfxVolume"].as_number() == 35.7);    // not a number: unchanged
        // The options the game's menu changes while playing come back under the launcher's names; others are ignored.
        const bool true_values_before = l.state()["settings"]["trueWeaponValues"].as_bool();
        {
            std::ofstream(l.controls_file()) << "horn-songs=true\nhud-size=70\noption.fastSupplyBox=true\noption.guildQuestScaling=true\noption.questAutoclear=true\noption.analogCamera=true\n"
                                             << "option.analogCameraTurnSpeed=140\noption.analogCameraTiltSpeed=999\n"
                                             << "option.trueWeaponValues=maybe\noption.copyImage=true\n"
                                             << "option.packMipmaps=true\noption.anisotropy=8\n"
                                             << "option.projectedShadows=true\noption.wholeMapShadows=false\n"
                                             << "option.shadowQuality=1\noption.shadowDarkness=70\n"
                                             << "option.widescreen=true\noption.gatheringAssistance=false\noption.keyQuestMarkers=false\noption.betterSharpness=false\n";
        }
        l.import_game_controls();
        CHECK(l.state()["settings"]["packMipmaps"].as_bool()); // the texture pack filtering from the Video tab
        CHECK(l.state()["settings"]["anisotropy"].as_number() == 8);
        CHECK(l.state()["settings"]["projectedShadows"].as_bool()); // the shadows' settings from the Video tab
        CHECK(!l.state()["settings"]["wholeMapShadows"].as_bool(true));
        CHECK(l.state()["settings"]["shadowQuality"].as_number() == 1);
        CHECK(l.state()["settings"]["shadowDarkness"].as_number() == 70);
        CHECK(l.state()["settings"]["widescreen"].as_bool()); // widescreen from the Video tab
        CHECK(!l.state()["settings"]["keyQuestMarkers"].as_bool(true));
        CHECK(!l.state()["settings"]["betterSharpness"].as_bool(true));
        CHECK(l.state()["settings"]["hornSongs"].as_bool());
        CHECK(l.state()["settings"]["hudSize"].as_number() == 70);
        CHECK(l.state()["settings"]["fastSupplyBox"].as_bool());
        CHECK(l.state()["settings"]["guildQuestScaling"].as_bool());
        CHECK(l.state()["settings"]["questAutoclear"].as_bool());
        CHECK(l.state()["settings"]["analogCamera"].as_bool());
        CHECK(l.state()["settings"]["analogCameraTurnSpeed"].as_number() == 140);
        CHECK(l.state()["settings"]["analogCameraTiltSpeed"].as_number() == 200); // kept within 50..200
        CHECK(l.state()["settings"]["trueWeaponValues"].as_bool() == true_values_before); // not a switch: unchanged
        CHECK(!l.state()["settings"]["copyImage"].as_bool(true));                // not one the game changes

        CHECK(!l.state()["settings"]["gatheringAssistance"].as_bool(true));
        std::ofstream(l.controls_file()) << "option.gatheringAssistance=true\n";
        l.import_game_controls();
        CHECK(l.state()["settings"]["gatheringAssistance"].as_bool());
        auto plan = l.plan_launch("mhfu");
        CHECK(!plan.error.empty()); // no game files here
    }
    {
        Launcher again(dir, dir); // reloads launcher.json
        CHECK(again.state()["nostrKey"].as_string() == code);
        CHECK(again.state()["friends"].as_array().size() == 1);
        CHECK(again.state()["settings"]["fullscreen"].as_bool());
        CHECK(again.state()["settings"]["fps"].as_number() == 90);
        CHECK(again.state()["settings"]["gatheringAssistance"].as_bool());
        CHECK(again.state()["settings"]["sfxVolume"].as_number() == 35.7); // the game's volume survives a restart
        CHECK(again.state()["settings"]["language"].as_string() == "es");
        CHECK(again.state()["settings"]["keys"]["south"].as_string() == "KeyZ");
        CHECK(again.state()["settings"]["keys"]["select"].as_string().empty());
        CHECK(again.state()["settings"]["keys"]["east"].as_string() == "KeyL");
        CHECK(again.state()["settings"]["pad"]["south"].as_string() == "dpad_up+right_trigger");
        CHECK(again.state()["settings"]["pad"]["stick"].as_string() == "right");
    }

    // launcher.json lives in the data folder; one left next to the executable by an older version is copied there once.
    {
        const fs::path base = dir / "config_base", data = dir / "config_data";
        fs::create_directories(base);
        std::ofstream(base / "launcher.json") << R"({"pseudonym": "OldHunter", "identitySeed": ")" << std::string(64, 'a')
                                              << R"("})";
        {
            Launcher l(base, data);
            CHECK(l.state()["pseudonym"].as_string() == "OldHunter");
            CHECK(fs::is_regular_file(data / "launcher.json"));
            CHECK(fs::is_regular_file(base / "launcher.json")); // the old file stays
            Json s;
            s["fullscreen"] = true;
            l.set_settings(s);
        }
        Launcher again(base, data); // the data folder's file wins from now on
        CHECK(again.state()["settings"]["fullscreen"].as_bool());
        CHECK(again.state()["pseudonym"].as_string() == "OldHunter");
    }

    // Saves live outside the launcher folder; the ones an older version left next to it are imported once, copied and
    // never overwritten or deleted.
    {
        const fs::path base = dir / "saves_base", data = dir / "saves_data";
        const fs::path old_save = base / "memstick" / "PSP" / "SAVEDATA" / "ULES01213SLOT1";
        fs::create_directories(old_save);
        std::ofstream(old_save / "DATA.BIN", std::ios::binary) << "old";
        Launcher l(base, data);
        CHECK(l.saves_dir() == data / "saves");
        l.import_legacy_saves("ULES01213");
        const fs::path stick = data / "saves" / "ULES01213"; // one memory stick per game
        const fs::path moved = stick / "PSP" / "SAVEDATA" / "ULES01213SLOT1" / "DATA.BIN";
        CHECK(fs::is_regular_file(moved));
        CHECK(fs::is_regular_file(old_save / "DATA.BIN")); // the old copy stays
        std::ofstream(moved, std::ios::binary) << "newer";  // played on after the import
        l.import_legacy_saves("ULES01213");                 // same source: nothing happens
        std::string text;
        std::ifstream(moved, std::ios::binary) >> text;
        CHECK(text == "newer");
        fs::remove(moved);
        Launcher again(base, data);
        again.import_legacy_saves("ULES01213");             // a deleted save does not come back
        CHECK(!fs::exists(moved));
        // A second old folder (another unzipped version) is imported too, without touching what exists.
        const fs::path base2 = dir / "saves_base2";
        fs::create_directories(base2 / "memstick" / "PSP" / "SAVEDATA" / "ULES01213SLOT2");
        std::ofstream(base2 / "memstick" / "PSP" / "SAVEDATA" / "ULES01213SLOT2" / "DATA.BIN") << "two";
        Launcher third(base2, data);
        third.import_legacy_saves("ULES01213");
        CHECK(fs::is_regular_file(stick / "PSP" / "SAVEDATA" / "ULES01213SLOT2" / "DATA.BIN"));
    }

    // A saves folder the player chooses: the saves are copied there, a game that already has saves there keeps them,
    // nothing is deleted, the choice survives a restart, and "default" goes back.
    {
        const fs::path base = dir / "folder_base", data = dir / "folder_data", chosen = dir / "folder_chosen";
        const fs::path save = data / "saves" / "ULES01213" / "PSP" / "SAVEDATA" / "ULES01213SLOT1" / "DATA.BIN";
        fs::create_directories(save.parent_path());
        std::ofstream(save, std::ios::binary) << "mine";
        const fs::path theirs = chosen / "ULUS10391" / "PSP" / "SAVEDATA" / "ULUS10391SLOT1" / "DATA.BIN";
        fs::create_directories(theirs.parent_path());
        std::ofstream(theirs, std::ios::binary) << "kept";
        fs::create_directories(data / "saves" / "ULUS10391" / "PSP" / "SAVEDATA" / "ULUS10391SLOT1");
        std::ofstream(data / "saves" / "ULUS10391" / "PSP" / "SAVEDATA" / "ULUS10391SLOT1" / "DATA.BIN") << "other";
        {
            Launcher l(base, data);
            CHECK(!l.state()["savesFolderCustom"].as_bool());
            const auto change = l.set_saves_folder(chosen);
            CHECK(change.changed && change.error.empty());
            CHECK(change.copied == 1); // ULES01213; ULUS10391 already had saves there
            CHECK(l.saves_dir() == chosen);
            CHECK(l.state()["savesFolderCustom"].as_bool());
            std::string text;
            std::ifstream(chosen / "ULES01213" / "PSP" / "SAVEDATA" / "ULES01213SLOT1" / "DATA.BIN", std::ios::binary) >> text;
            CHECK(text == "mine");
            std::ifstream(theirs, std::ios::binary) >> text;
            CHECK(text == "kept");
            CHECK(fs::is_regular_file(save)); // the old folder keeps its copy
            const auto inside = l.set_saves_folder(chosen / "ULES01213" / "deeper");
            CHECK(!inside.changed && !inside.error.empty());
            CHECK(l.saves_dir() == chosen);
        }
        Launcher again(base, data);
        CHECK(again.saves_dir() == chosen);
        const auto back = again.set_saves_folder({});
        CHECK(back.changed && back.error.empty());
        CHECK(again.saves_dir() == data / "saves");
        CHECK(!again.state()["savesFolderCustom"].as_bool());
    }

    // Updates: versions, the release GitHub describes, and putting the new files in place (and back on failure).
    {
        namespace up = mhf::launcher::update;
        CHECK(up::newer("v0.6.3", "0.6.2"));
        CHECK(up::newer("0.7.0", "0.6.12"));
        CHECK(up::newer("v1.0", "0.9.9"));
        CHECK(!up::newer("v0.6.2", "0.6.2"));
        CHECK(!up::newer("0.6.1", "0.6.2"));
        CHECK(!up::newer("garbage", "0.6.2"));
        const auto release = Json::parse(R"({"tag_name":"v0.6.3","html_url":"https://github.com/Mango77x/MHForever/releases/tag/v0.6.3",
            "assets":[{"name":"MHForever-0.6.3-linux-x64.tar.gz","size":100,"digest":"sha256:AAAA000000000000000000000000000000000000000000000000000000000000",
                       "browser_download_url":"https://github.com/Mango77x/MHForever/releases/download/v0.6.3/MHForever-0.6.3-linux-x64.tar.gz"},
                      {"name":"MHForever-0.6.3-windows-x64.zip","size":200,"digest":"sha256:bbbb000000000000000000000000000000000000000000000000000000000000",
                       "browser_download_url":"https://github.com/Mango77x/MHForever/releases/download/v0.6.3/MHForever-0.6.3-windows-x64.zip"}]})");
        CHECK(release.has_value());
        if (release) {
            const auto win = up::pick(*release, "windows-x64.zip");
            CHECK(win && win->version == "0.6.3" && win->archive_size == 200 && win->sha256.rfind("bbbb", 0) == 0);
            const auto lin = up::pick(*release, "linux-x64.tar.gz");
            CHECK(lin && lin->sha256.rfind("aaaa", 0) == 0); // lowercased
            CHECK(!up::pick(*release, "macos.zip"));
        }
        const auto no_digest = Json::parse(R"({"tag_name":"v0.6.3","assets":[{"name":"x-windows-x64.zip","size":1,
            "browser_download_url":"https://github.com/x.zip"}]})");
        CHECK(no_digest && !up::pick(*no_digest, "windows-x64.zip")); // no checksum, no update

        const fs::path root = dir / "update_test", app = root / "app", unpacked = root / "unpacked";
        fs::remove_all(root);
        fs::create_directories(app / "fonts");
        fs::create_directories(unpacked / "fonts");
        std::ofstream(app / "MHForever.exe") << "old launcher";
        std::ofstream(app / "fonts" / "a.ttf") << "old font";
        std::ofstream(app / "game.log") << "mine";
        std::ofstream(unpacked / "MHForever.exe") << "new launcher";
        std::ofstream(unpacked / "fonts" / "a.ttf") << "new font";
        std::ofstream(unpacked / "fonts" / "b.ttf") << "added";
        CHECK(up::install(unpacked, app).empty());
        const auto text = [](const fs::path &p) { std::ifstream in(p); std::string t; std::getline(in, t); return t; };
        CHECK(text(app / "MHForever.exe") == "new launcher");
        CHECK(text(app / "fonts" / "a.ttf") == "new font");
        CHECK(text(app / "fonts" / "b.ttf") == "added");
        CHECK(text(app / "game.log") == "mine"); // not in the archive: untouched
        CHECK(text(app / "MHForever.exe.old") == "old launcher");
        up::remove_old(app);
        CHECK(!fs::exists(app / "MHForever.exe.old") && !fs::exists(app / "fonts" / "a.ttf.old"));
        // A file that cannot be written (a folder in its place) puts everything back.
        fs::create_directories(unpacked / "zz_blocked");
        std::ofstream(unpacked / "zz_blocked" / "file") << "x";
        std::ofstream(app / "zz_blocked") << "a file where the archive has a folder";
        std::ofstream(unpacked / "MHForever.exe") << "newer launcher";
        CHECK(!up::install(unpacked, app).empty());
        CHECK(text(app / "MHForever.exe") == "new launcher"); // rolled back
        CHECK(!fs::exists(app / "MHForever.exe.old"));
        const fs::path hashed = root / "hashed.bin";
        std::ofstream(hashed, std::ios::binary) << "abc";
        CHECK(up::sha256_of(hashed) == "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        fs::remove_all(root);
    }

    // Not a disc image.
    {
        std::ofstream(dir / "junk.iso") << "not an iso";
        Launcher l(dir, dir);
        auto r = l.add_game(dir / "junk.iso", {});
        CHECK(!r.game && !r.error.empty());
    }

    // Importing saves made by a PSP or PPSSPP: found by the disc id, other versions only mentioned, nothing of the
    // player's own save ever lost.
    {
        const auto sfo_with = [](const std::string &key, const std::string &value) {
            std::vector<std::uint8_t> v(0x80, 0);
            v[1] = 'P'; v[2] = 'S'; v[3] = 'F';
            v[4] = 1;
            v[8] = 0x24;  // key table
            v[12] = 0x40; // data table
            v[16] = 1;    // one entry
            v[22] = 0x04; v[23] = 0x02; // utf-8 text
            v[24] = static_cast<std::uint8_t>(value.size() + 1);
            v[28] = 0x30;
            std::copy(key.begin(), key.end(), v.begin() + 0x24);
            std::copy(value.begin(), value.end(), v.begin() + 0x40);
            return std::string(v.begin(), v.end());
        };
        const auto put = [](const fs::path &file, const std::string &content) {
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << content;
        };
        const auto read = [](const fs::path &file) {
            std::ifstream in(file, std::ios::binary);
            return std::string(std::istreambuf_iterator<char>(in), {});
        };
        const fs::path base = dir / "saveimport";
        fs::remove_all(base);
        const fs::path stick = base / "from" / "PSP" / "SAVEDATA";
        put(stick / "ULES01213" / "PARAM.SFO", sfo_with("SAVEDATA_TITLE", "Game Data"));
        put(stick / "ULES01213" / "MHP2NDG.BIN", "encrypted data of the new save");
        put(stick / "ULES01213" / "ICON0.PNG", "icon");
        put(stick / "ULES01213" / "Thumbs.db", "junk");
        put(stick / "ULUS10391" / "PARAM.SFO", sfo_with("TITLE", "Monster Hunter Freedom Unite"));
        put(stick / "NPJH12345" / "PARAM.SFO", sfo_with("TITLE", "Another Game"));
        put(stick / "NOSFO" / "MHP2NDG.BIN", "no PARAM.SFO here");

        Launcher l(base / "app", base / "data", base / "saves");
        // The memory stick folder, its PSP/SAVEDATA folder and the save folder itself all lead to the save.
        for (const fs::path &source : {base / "from", stick, stick / "ULES01213"}) {
            const auto scan = l.scan_saves("ULES01213", source);
            CHECK(scan.found.size() == 1 && scan.found[0].folder == "ULES01213" && scan.found[0].title == "Game Data");
            CHECK(scan.note.empty() && !scan.found[0].exists);
        }
        // Only another version in the folder: nothing to import, and the player is told why.
        fs::create_directories(base / "us" / "PSP" / "SAVEDATA");
        fs::copy(stick / "ULUS10391", base / "us" / "PSP" / "SAVEDATA" / "ULUS10391", fs::copy_options::recursive);
        const auto us = l.scan_saves("ULES01213", base / "us");
        CHECK(us.found.empty() && us.note.find("ULUS10391") != std::string::npos);
        fs::create_directories(base / "empty");
        const auto nothing = l.scan_saves("ULES01213", base / "empty");
        CHECK(nothing.found.empty() && nothing.note.find("ULES01213") != std::string::npos);
        // FUComplete takes the saves of the release its Saves setting picks (North American by default), not its own id.
        {
            Launcher f(base / "fapp", base / "fdata", base / "fsaves");
            const auto na = f.scan_saves("ULJM05500-FUC", base / "us");
            CHECK(na.found.size() == 1 && na.found[0].folder == "ULUS10391" && na.note.empty());
            Json eu;
            eu["fucSaveRegion"] = "ULES01213";
            f.set_settings(eu);
            const auto other = f.scan_saves("ULJM05500-FUC", base / "us");
            CHECK(other.found.empty() && other.note.find("FUComplete > Saves") != std::string::npos);
        }

        // The first import: the files arrive (not the junk), nothing is left in the staging folder.
        const auto found = l.scan_saves("ULES01213", base / "from").found;
        auto done = l.import_saves("ULES01213", found);
        const fs::path mine = base / "saves" / "ULES01213" / "PSP" / "SAVEDATA" / "ULES01213";
        CHECK(done.error.empty() && done.imported == 1 && done.backup.empty());
        CHECK(read(mine / "MHP2NDG.BIN") == "encrypted data of the new save" && fs::exists(mine / "ICON0.PNG"));
        CHECK(!fs::exists(mine / "Thumbs.db") && !fs::exists(base / "saves" / "ULES01213" / ".import"));
        CHECK(l.scan_saves("ULES01213", base / "from").found[0].exists);

        // The second one replaces it, and the old one is kept, not deleted.
        put(mine / "MHP2NDG.BIN", "the player's own save");
        done = l.import_saves("ULES01213", found);
        CHECK(done.error.empty() && done.imported == 1 && !done.backup.empty());
        CHECK(read(mine / "MHP2NDG.BIN") == "encrypted data of the new save");
        CHECK(read(done.backup / "ULES01213" / "MHP2NDG.BIN") == "the player's own save");

        // A folder name that tries to leave the saves folder, or a folder without PARAM.SFO, is ignored.
        Launcher::SaveCandidate bad;
        bad.folder = "..";
        bad.path = stick / "ULES01213";
        Launcher::SaveCandidate nosfo;
        nosfo.folder = "NOSFO";
        nosfo.path = stick / "NOSFO";
        done = l.import_saves("ULES01213", {bad, nosfo});
        CHECK(done.imported == 0 && done.error.empty() && !fs::exists(base / "saves" / "ULES01213" / "PSP" / "SAVEDATA" / "NOSFO"));

        // The disc id of the player's copy is looked up by game id (none added in this test launcher).
        CHECK(l.disc_id_for("mhfu").empty());
    }

    // Texture packs: the review finds the pack inside the chosen folder and the ini each release uses; it is used where it
    // is or copied into the data folder (the copy before kept as a backup); removing the copy deletes it, and a pack
    // used where it is is only forgotten.
    {
        const fs::path base = dir / "texturepack";
        fs::remove_all(base);
        const auto put = [](const fs::path &file, const std::string &content) {
            fs::create_directories(file.parent_path());
            std::ofstream(file, std::ios::binary) << content;
        };
        const fs::path download = base / "MH2G_KHD";
        put(download / "MAIN" / "textures.ini", "[options]\nhash = quick\n[hashes]\n000000000000000000000001 = jp.png\n");
        put(download / "MAIN" / "textures_FU_EU.ini",
            "[options]\nhash = quick\n[hashes]\n000000000000000000000002 = eu.png\n000000000000000000000003 = gone.png\n");
        put(download / "MAIN" / "textures_FU_US.ini", "[options]\nhash = quick\n[hashes]\n000000000000000000000004 = us.png\n");
        put(download / "MAIN" / "eu.png", "png");
        put(download / "MAIN" / "jp.png", "png");
        put(download / "MAIN" / "us.png", "png");
        put(download / "ADDONS" / "readme.txt", "-");
        put(base / "nothing" / "readme.txt", "-");

        Launcher l(base / "app", base / "data", base / "saves");
        const std::string eu = "ULES01213", us = "ULUS10391";
        const Json none = l.review_texture_pack(eu, base / "nothing");
        CHECK(!none["ok"].as_bool() && !none["error"].as_string().empty());
        // Each release gets the ini for it.
        const Json review = l.review_texture_pack(eu, download);
        CHECK(review["ok"].as_bool() && fs::path(review["folder"].as_string()) == download / "MAIN");
        CHECK(review["ini"].as_string() == "textures_FU_EU.ini" && review["keys"].as_number() == 2 && review["missing"].as_number() == 1);
        CHECK(l.review_texture_pack(us, download)["ini"].as_string() == "textures_FU_US.ini");

        // One pack per copy, kept in its own settings.
        const auto pack_of = [&](const std::string &disc) {
            const Json data = *Json::parse([&] {
                std::ifstream in(base / "data" / "launcher.json", std::ios::binary);
                return std::string(std::istreambuf_iterator<char>(in), {});
            }());
            return data["gameSettings"][disc];
        };
        CHECK(!l.set_texture_pack(eu, base / "nothing"));
        CHECK(l.set_texture_pack(eu, download));
        CHECK(fs::path(pack_of(eu)["texturePack"].as_string()) == download / "MAIN" && pack_of(eu)["texturePackEnabled"].as_bool());
        CHECK(pack_of(eu)["texturePackSummary"].as_string().find("textures_FU_EU.ini") != std::string::npos);
        CHECK(!pack_of(us)["texturePack"].is_string());
        l.set_texture_pack_enabled(eu, false);
        CHECK(!pack_of(eu)["texturePackEnabled"].as_bool());

        std::string error;
        double last = 0;
        CHECK(l.install_texture_pack(eu, download, [&last](double share, const std::string &) { last = share; return true; }, error));
        CHECK(error.empty() && last == 1.0 && fs::exists(l.installed_texture_pack(eu) / "textures_FU_EU.ini"));
        CHECK(fs::path(pack_of(eu)["texturePack"].as_string()) == l.installed_texture_pack(eu));
        // A second copy keeps the first as a backup; a cancelled one leaves the pack in use as it was.
        CHECK(l.install_texture_pack(eu, download, [](double, const std::string &) { return true; }, error));
        CHECK(fs::exists(base / "data" / "textures" / ".backup"));
        CHECK(!l.install_texture_pack(eu, download, [](double, const std::string &) { return false; }, error) && error == "Cancelled");
        CHECK(fs::exists(l.installed_texture_pack(eu) / "eu.png"));
        // Removing MHForever's copy deletes it; the download is untouched, and the other copy's settings too.
        CHECK(l.set_texture_pack(us, download));
        CHECK(l.set_texture_pack(eu, {}));
        CHECK(!fs::exists(l.installed_texture_pack(eu)) && fs::exists(download / "MAIN" / "eu.png"));
        CHECK(!pack_of(eu)["texturePack"].is_string() && pack_of(us)["texturePack"].is_string());
        // A pack used where it is is only forgotten.
        CHECK(l.set_texture_pack(us, {}) && fs::exists(download / "MAIN" / "textures.ini"));
    }

    // Friends in the game's Online tab: the launcher writes only what reads as a friend or an invite; the game's actions
    // come back once, and only "invite" or "dismiss" with a key.
    {
        const fs::path g = dir / "game_friends";
        fs::create_directories(g);
        Launcher l(g, g);
        Json entries(Json::Array{});
        Json good;
        good["kind"] = "friend";
        good["key"] = std::string(64, 'c');
        good["name"] = "Rath\tian";
        good["state"] = "playing";
        good["server"] = "socom.cc";
        good["room"] = "K7QF29XM";
        entries.array().push_back(good);
        Json bad = good;
        bad["room"] = "K7QF-29XM"; // not the stored form
        entries.array().push_back(bad);
        Json invite = good;
        invite["kind"] = "invite";
        entries.array().push_back(invite);
        l.write_game_friends(entries);
        std::ifstream in(l.game_friends_file());
        std::string line1, line2, line3;
        std::getline(in, line1);
        std::getline(in, line2);
        CHECK(line1 == "friend\t" + std::string(64, 'c') + "\tplaying\tsocom.cc\tK7QF29XM\tRathian");
        CHECK(line2.rfind("invite\t", 0) == 0 && !std::getline(in, line3));
        in.close();
#if defined(__linux__)
        const auto temp = l.game_friends_file().string() + ".tmp";
        fs::create_symlink("/dev/full", temp);
        CHECK(!l.write_game_friends(entries));
        CHECK(!fs::is_symlink(l.game_friends_file()));
        CHECK(!fs::exists(temp));
        fs::remove(temp);
        if (fs::is_symlink(l.game_friends_file())) fs::remove(l.game_friends_file());
#endif
        std::ofstream(l.friend_actions_file()) << "invite " << std::string(64, 'c') << "\nrm -rf /\ndismiss nothex\n";
        const auto actions = l.take_friend_actions();
        CHECK(actions.size() == 1 && actions[0].first == "invite");
        CHECK(l.take_friend_actions().empty() && !fs::exists(l.friend_actions_file()));
    }

    // The game's Friends tab: the player's code, requests and searches are written; adding by code, answering and the
    // add window come back, codes normalized, anything malformed dropped.
    {
        const fs::path g = dir / "game_friends_tab";
        fs::create_directories(g);
        Launcher l(g, g);
        Json entries(Json::Array{});
        Json me;
        me["kind"] = "me";
        me["code"] = "0v0a-xkba-sjz1-vv98";
        me["addUntil"] = 1800000000.0;
        me["relays"] = 2.0;
        entries.array().push_back(me);
        Json request;
        request["kind"] = "request";
        request["key"] = std::string(64, 'd');
        request["code"] = "PEPX-M27Q-92JR-4R1V";
        request["name"] = "Nargacuga";
        entries.array().push_back(request);
        Json search;
        search["kind"] = "search";
        search["code"] = "PEPXM27Q92JR4R1V";
        search["state"] = "sent";
        entries.array().push_back(search);
        Json odd = search;
        odd["state"] = "hacked";
        entries.array().push_back(odd);
        l.write_game_friends(entries);
        std::ifstream in(l.game_friends_file());
        std::string line;
        std::vector<std::string> lines;
        while (std::getline(in, line)) lines.push_back(line);
        CHECK(lines.size() == 3);
        CHECK(lines.size() == 3 && lines[0] == "me\t0V0AXKBASJZ1VV98\t1800000000\t2");
        CHECK(lines.size() == 3 && lines[1] == "request\t" + std::string(64, 'd') + "\tPEPXM27Q92JR4R1V\tNargacuga");
        CHECK(lines.size() == 3 && lines[2] == "search\tPEPXM27Q92JR4R1V\tsent");
        in.close();
        std::ofstream(l.friend_actions_file()) << "add pepx-m27q-92jr-4r1v\naccept " << std::string(64, 'd') << "\nopen -\nadd short\n"
                                               << "open now\nremove " << std::string(64, 'e') << "\n";
        const auto actions = l.take_friend_actions();
        CHECK(actions.size() == 4);
        CHECK(actions.size() == 4 && actions[0].first == "add" && actions[0].second == "PEPXM27Q92JR4R1V");
        CHECK(actions.size() == 4 && actions[1].first == "accept" && actions[2].first == "open" && actions[3].first == "remove");
    }

    // An identity seed that is not 64 hex digits (a launcher.json edited by hand) is replaced, never read as one.
    {
        const fs::path broken = dir / "broken_seed";
        fs::create_directories(broken);
        std::ofstream(broken / "launcher.json") << "{\"identitySeed\": \"" << std::string(64, 'z') << "\"}";
        Launcher l(broken, broken);
        CHECK(std::regex_match(l.state()["nostrKey"].as_string(), std::regex("^[0-9a-f]{64}$")));
    }

    // A failed write must never destroy the saved state. Putting a directory where save() wants its temporary file makes
    // the write fail the same way a full disk does.
    {
        const fs::path blocked = dir / "blocked";
        fs::create_directories(blocked);
        std::string blocked_code;
        {
            Launcher l(blocked, blocked);
            blocked_code = l.state()["nostrKey"].as_string();
        }
        fs::create_directories(blocked / "launcher.json.tmp");
        {
            Launcher l(blocked, blocked);
            l.set_pseudonym("Changed"); // save() cannot write
        }
        fs::remove_all(blocked / "launcher.json.tmp");
        CHECK(fs::is_regular_file(blocked / "launcher.json"));
        Launcher after(blocked, blocked);
        CHECK(after.state()["nostrKey"].as_string() == blocked_code); // same identity, not a fresh one
        CHECK(after.state()["pseudonym"].as_string() == "Hunter");      // the previous file is intact
    }

    // Each region has its own program: the European disc starts mhfu, the North American one mhfu-us.
    {
        const fs::path base = dir / "region_base", data = dir / "region_data";
        fs::create_directories(base);
        fs::create_directories(data);
        const fs::path image = base / "disc.iso";
        std::ofstream(image) << "x";
#if defined(_WIN32)
        const char *eu = "mhfu.exe", *us = "mhfu-us.exe";
#else
        const char *eu = "mhfu", *us = "mhfu-us";
#endif
        std::ofstream(base / eu) << "eu program";
        std::ofstream(data / "launcher.json") << R"({"games": [{"discId": "ULUS10391", "isoPath": ")"
                                              << image.generic_string() << R"("}]})";
        Launcher l(base, data);
        const auto plan = l.plan_launch("mhfu");
        CHECK(plan.error.find(us) != std::string::npos); // the missing program is the US one, not the EU one
        std::ofstream(base / us) << "us program";
        const auto with_us = l.plan_launch("mhfu");
        CHECK(with_us.error.find(us) == std::string::npos); // found now; what is still missing is the executable

        // Two copies in the library: the Library chooses which one Home, Play and the saves use, and it is remembered.
        fs::remove(base / us);
        std::ofstream(data / "launcher.json") << R"({"games": [{"discId": "ULES01213", "isoPath": ")" << image.generic_string()
                                              << R"("}, {"discId": "ULUS10391", "isoPath": ")" << image.generic_string() << R"("}]})";
        Launcher two(base, data);
        CHECK(two.state()["selectedDisc"].as_string() == "ULES01213"); // nothing chosen yet: the first playable copy
        CHECK(two.disc_id_for("mhfu") == "ULES01213");
        CHECK(two.plan_launch("mhfu").error.find(us) == std::string::npos);
        CHECK(two.select_game("ULUS10391"));
        CHECK(!two.select_game("ULJM05500")); // not in the library
        CHECK(two.state()["selectedDisc"].as_string() == "ULUS10391");
        CHECK(two.disc_id_for("mhfu") == "ULUS10391");
        CHECK(two.plan_launch("mhfu").error.find(us) != std::string::npos);
        // Video, audio and controls belong to the copy: changing them for North America leaves Europe as it was.
        Json eu_start;
        const double eu_scale = two.state()["settings"]["scale"].as_number(); // the copy's own (Europe) values are the defaults
        Json change;
        change["scale"] = 2;
        change["musicVolume"] = 30;
        change["copyImage"] = true; // the launcher's own setting, shared by every copy
        two.set_settings(change);
        CHECK(two.state()["settings"]["scale"].as_number() == 2);
        CHECK(two.select_game("ULES01213"));
        CHECK(two.state()["settings"]["scale"].as_number() == eu_scale);
        CHECK(two.state()["settings"]["musicVolume"].as_number() == 100);
        CHECK(two.state()["settings"]["copyImage"].as_bool());
        CHECK(two.select_game("ULUS10391"));
        CHECK(two.state()["settings"]["scale"].as_number() == 2 && two.state()["settings"]["musicVolume"].as_number() == 30);
        Launcher again(base, data); // survives a restart
        CHECK(again.state()["selectedDisc"].as_string() == "ULUS10391");
        again.remove_game("ULUS10391"); // one copy only: the other region stays
        CHECK(again.state()["games"].as_array().size() == 1 && again.state()["selectedDisc"].as_string() == "ULES01213");
    }

    // The Japanese disc speaks only Japanese and has no language screen: a language chosen for its copy never reaches
    // the game.
    {
        const fs::path base = dir / "japan_base", data = dir / "japan_data";
        fs::create_directories(base);
        fs::create_directories(data);
        const fs::path image = base / "disc.iso";
        std::ofstream(image) << "x";
        const CatalogEntry *japan = nullptr;
        for (const auto &e : catalog()) {
            if (std::string(e.disc_id) == "ULJM05500") japan = &e;
        }
        CHECK(japan != nullptr);
        if (japan) {
            std::ofstream(base / "ULJM05500_EBOOT.BIN", std::ios::binary) << std::string(japan->dev_executable_size, '\0');
#if defined(_WIN32)
            std::ofstream(base / "mhfu-jp.exe") << "jp program";
#else
            std::ofstream(base / "mhfu-jp") << "jp program";
#endif
            std::ofstream(data / "launcher.json") << R"({"games": [{"discId": "ULJM05500", "isoPath": ")"
                                                  << image.generic_string() << R"("}]})";
            Launcher l(base, data);
            Json english;
            english["language"] = "en";
            l.set_settings(english);
            const auto plan = l.plan_launch("mhfu");
            CHECK(plan.error.empty());
            CHECK(std::find(plan.args.begin(), plan.args.end(), "--language") == plan.args.end());
            // Offline launches also need a stable address when going online
            // from the game menu. A second instance must get a distinct one.
            const auto arg = [](const Launcher::LaunchPlan &launch, const char *key) {
                const auto it = std::find(launch.args.begin(), launch.args.end(), key);
                return it == launch.args.end() || it + 1 == launch.args.end() ? std::string{} : it[1];
            };
            const auto instance = [](const char *name) {
#if defined(_WIN32)
                _putenv_s("MHF_ADHOC_INSTANCE", name ? name : "");
#else
                if (name) setenv("MHF_ADHOC_INSTANCE", name, 1);
                else unsetenv("MHF_ADHOC_INSTANCE");
#endif
            };
            const char *env = std::getenv("MHF_ADHOC_INSTANCE");
            const std::string saved = env ? env : "";
            instance("ConsoleOne");
            const auto first = l.plan_launch("mhfu");
            CHECK(arg(first, "--adhoc-mac").starts_with("02:"));
            CHECK(arg(first, "--adhoc-mac") == arg(l.plan_launch("mhfu"), "--adhoc-mac"));
            instance("ConsoleTwo");
            const auto second = l.plan_launch("mhfu");
            CHECK(arg(second, "--adhoc-nick") == "ConsoleTwo");
            CHECK(arg(first, "--adhoc-mac") != arg(second, "--adhoc-mac"));
            CHECK(arg(first, "--name") == arg(second, "--name"));
            instance(saved.empty() ? nullptr : saved.c_str());
            // Offline (no ad hoc server), friends still show in the game's menu: they meet through the relays.
            CHECK(std::find(plan.args.begin(), plan.args.end(), "--adhoc-server") == plan.args.end());
            CHECK(std::find(plan.args.begin(), plan.args.end(), "--friends-file") != plan.args.end());
            CHECK(std::find(plan.args.begin(), plan.args.end(), "--friend-actions-file") != plan.args.end());
            const auto fps = std::find(plan.args.begin(), plan.args.end(), "--fps"); // Auto by default
            CHECK(fps != plan.args.end() && fps + 1 != plan.args.end() && fps[1] == "auto");
        }
    }

    // Freedom (mhf1) has no frame rate limit: no --fps, which its released programs cannot read as "auto".
    {
        const fs::path base = dir / "freedom_fps", data = base / "data";
        fs::create_directories(data);
        const fs::path image = base / "disc.iso";
        std::ofstream(image) << "x";
        const CatalogEntry *freedom = nullptr;
        for (const auto &e : catalog()) {
            if (std::string(e.disc_id) == "ULES00318") freedom = &e;
        }
        CHECK(freedom != nullptr);
        if (freedom) {
            std::ofstream(base / "ULES00318_EBOOT.BIN", std::ios::binary) << std::string(freedom->dev_executable_size, '\0');
#if defined(_WIN32)
            std::ofstream(base / "mhf1.exe") << "freedom program";
#else
            std::ofstream(base / "mhf1") << "freedom program";
#endif
            std::ofstream(data / "launcher.json") << R"({"games": [{"discId": "ULES00318", "isoPath": ")"
                                                  << image.generic_string() << R"("}]})";
            Launcher l(base, data);
            Json settings;
            settings["rumble"] = 3;
            l.set_settings(settings);
            const auto plan = l.plan_launch(freedom->game);
            CHECK(std::find(plan.args.begin(), plan.args.end(), "--rumble") == plan.args.end());
            CHECK(plan.error.empty());
            CHECK(std::find(plan.args.begin(), plan.args.end(), "--fps") == plan.args.end());
        }
    }

    // Launch arguments and saved choices for every Unite edition, using synthetic files only.
    for (const auto &edition : catalog()) {
        if (std::string_view(edition.game) != "mhfu") continue;
        const fs::path base = dir / (std::string("gathering_") + edition.disc_id), data = base / "data";
        fs::create_directories(data);
        const fs::path image = base / "disc.iso";
        std::ofstream(image) << "synthetic image";
        std::ofstream(base / (std::string(edition.disc_id) + "_EBOOT.BIN"), std::ios::binary)
            << std::string(edition.dev_executable_size, '\0');
        const std::string_view disc = edition.disc_id;
        std::string program = disc == "ULUS10391" ? "mhfu-us" : disc == "ULJM05500" ? "mhfu-jp"
                              : disc == "ULJM05500-FUC" ? "mhfu-fuc" : "mhfu";
#if defined(_WIN32)
        program += ".exe";
#endif
        std::ofstream(base / program) << "synthetic program";
        std::ofstream(data / "launcher.json") << "{\"games\":[{\"discId\":\"" << edition.disc_id
            << "\",\"isoPath\":\"" << image.generic_string() << "\"}]}";
        if (std::string_view(edition.edition) == "fuc") {
            const fs::path stick = data / "saves" / edition.disc_id;
            fs::create_directories(fuc::save_folder(stick));
            std::ofstream(fuc::save_folder(stick) / "CONFIG.BIN", std::ios::binary) << std::string(64, '\0');
        }
        Launcher l(base, data);
        for (bool enabled : {false, true, false}) {
            Json gathering;
            gathering["gatheringAssistance"] = enabled;
            gathering["betterSharpness"] = enabled;
            l.set_settings(gathering);
            const auto plan = l.plan_launch("mhfu");
            CHECK(plan.error.empty());
            CHECK((std::find(plan.args.begin(), plan.args.end(), "--gathering-indicators") != plan.args.end()) == enabled);
            CHECK((std::find(plan.args.begin(), plan.args.end(), "--auto-gathering-tools") != plan.args.end()) == enabled);
            CHECK((std::find(plan.args.begin(), plan.args.end(), "--better-sharpness") != plan.args.end()) == enabled);
            Launcher again(base, data);
            CHECK(again.state()["settings"]["gatheringAssistance"].as_bool() == enabled);
            CHECK(again.state()["settings"]["betterSharpness"].as_bool() == enabled);
        }
    }

    // FUComplete's options go into its CONFIG.BIN, byte by byte, and its minimap size always stays at its default.
    {
        std::vector<std::uint8_t> config(64, 0);
        config[0x17] = 2; // 50%, as a player may have set it in FUComplete's own tool
        fuc::Options options;
        options.save_region = 2;
        options.true_raw = true;
        options.fov = 3;
        options.camera = 0;
        options.drink_buff = true;
        CHECK(fuc::apply(config, options));
        CHECK(config[0x11] == 2 && config[0x12] == 1 && config[0x13] == 0);
        CHECK(config[0x14] == 0x8F && config[0x15] == 0x3F);
        CHECK(config[0x16] == 0 && config[0x17] == 0 && config[0x1B] == 1);
        std::vector<std::uint8_t> short_config(0x10, 0);
        CHECK(!fuc::apply(short_config, options));

        // A memory stick FUComplete already set up: only the option bytes change, the image is not read.
        const fs::path stick = dir / "fuc_stick";
        fs::create_directories(fuc::save_folder(stick));
        std::vector<std::uint8_t> stored(64, 0xEE);
        std::ofstream(fuc::save_folder(stick) / "CONFIG.BIN", std::ios::binary)
            .write(reinterpret_cast<const char *>(stored.data()), static_cast<std::streamsize>(stored.size()));
        CHECK(fuc::prepare(dir / "no_such_image.iso", stick, options).empty());
        std::ifstream in(fuc::save_folder(stick) / "CONFIG.BIN", std::ios::binary);
        const std::vector<std::uint8_t> written((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        CHECK(written.size() == 64 && written[0] == 0xEE && written[0x11] == 2 && written[0x17] == 0 && written[0x1C] == 0xEE);
        in.close();
        // A blocked staging file must leave the existing configuration intact.
        const auto part = fuc::save_folder(stick) / "CONFIG.BIN.part";
        fs::create_directory(part);
        options.save_region = 1;
        CHECK(!fuc::prepare(dir / "no_such_image.iso", stick, options).empty());
        std::ifstream kept(fuc::save_folder(stick) / "CONFIG.BIN", std::ios::binary);
        CHECK(std::vector<std::uint8_t>(std::istreambuf_iterator<char>(kept), {}) == written);
        CHECK(fs::is_directory(part));
        // A first start needs FUComplete's files from the image; without a readable one the player is told so.
        CHECK(!fuc::prepare(dir / "no_such_image.iso", dir / "fuc_empty_stick", options).empty());
    }

    {
        const auto stick = dir / "fdx_stick";
        CHECK(fdx::prepare(stick, {}).empty());
        const auto folder = fdx::save_folder(stick);
        CHECK(fs::file_size(folder / "CONFIG.BIN") == fdx::kConfigSize);
        fs::create_directory(folder / "CONFIG.BIN.part");
        fdx::Options options;
        options.hold_to_gather = true;
        CHECK(!fdx::prepare(stick, options).empty());
        CHECK(fs::is_directory(folder / "CONFIG.BIN.part"));
    }

    // Updater: version comparison (including pre-release vs release) and user-data protection during install.
    {
        CHECK(update::newer("v0.15.1", "0.15.0"));
        CHECK(update::newer("0.15.0", "0.15.0-dev.1"));
        CHECK(!update::newer("0.15.0-dev.1", "0.15.0"));
        CHECK(update::newer("0.15.0-dev.10", "0.15.0-dev.2"));
        CHECK(update::newer("0.15.0", "dev"));
        CHECK(!update::newer("0.15.0", "0.15.0"));

        const fs::path src = dir / "upd_src", dst = dir / "upd_dst";
        fs::create_directories(src / "saves");
        fs::create_directories(dst / "saves");
        std::ofstream(dst / "mhfu") << "old_bin";
        std::ofstream(dst / "launcher.json") << R"({"keep":true})";
        std::ofstream(dst / "saves" / "save.dat") << "player_save";
        std::ofstream(src / "mhfu") << "new_bin";
        std::ofstream(src / "launcher.json") << R"({"overwrite":true})";
        std::ofstream(src / "saves" / "save.dat") << "bad_overwrite";
        CHECK(update::install(src, dst).empty());
        auto slurp = [](const fs::path &p) {
            std::ifstream in(p, std::ios::binary);
            return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        };
        CHECK(slurp(dst / "mhfu") == "new_bin");
        CHECK(slurp(dst / "mhfu.old") == "old_bin");
        CHECK(slurp(dst / "launcher.json") == R"({"keep":true})");
        CHECK(slurp(dst / "saves" / "save.dat") == "player_save");
        update::remove_old(dst);
        CHECK(!fs::exists(dst / "mhfu.old"));
    }

    // Forward-compatible config migration: loading an older launcher.json keeps every user value, path, save folder,
    // and identity while filling in newly added feature defaults (including nested key/pad bindings).
    {
        const fs::path mig_data = dir / "mig_data";
        fs::create_directories(mig_data);
        const std::string seed(64, 'a');
        std::ofstream(mig_data / "launcher.json")
            << R"({"identitySeed":")" << seed
            << R"(","pseudonym":"Veteran","savesFolder":"/custom/saves","settings":{"scale":6,"widescreen":true,"nativeRender":false,"vkPbrMaterials":true,"vkFroxelFog":false,"fps":30,"keys":{"south":"KeyZ"}}})";
        Launcher migrated(dir, mig_data);
        const Json st = migrated.state();
        CHECK(st["pseudonym"].as_string() == "Veteran");
        CHECK(st["savesFolder"].as_string() == "/custom/saves");
        CHECK(st["settings"]["scale"].as_number() == 6);
        CHECK(st["settings"]["widescreen"].as_bool() == true);
        CHECK(st["settings"]["keys"]["south"].as_string() == "KeyZ");
        CHECK(!st["settings"].has("vkPbrMaterials"));
        CHECK(st["settings"].has("vkFroxelFog") && !st["settings"]["vkFroxelFog"].as_bool());
        CHECK(!st["settings"].has("nativeRender")); // the removed native render switch
        CHECK(st["settings"]["fps"].as_number() == 1); // the old 30 fps and Uncapped defaults become Auto
        CHECK(st["settings"]["fpsAuto"].as_bool());
        // A 30 fps cap chosen since Auto came stays.
        std::ofstream(mig_data / "launcher.json")
            << R"({"identitySeed":")" << seed << R"(","settings":{"fps":30,"fpsAuto":true}})";
        CHECK(Launcher(dir, mig_data).state()["settings"]["fps"].as_number() == 30);
        // Newly added defaults are populated without clobbering existing user values.
        CHECK(st["settings"]["checkUpdates"].as_bool() == true);
        CHECK(st["settings"]["itemPouchLoadouts"].is_bool());
        CHECK(st["settings"]["skipQuestClearTimer"].is_bool());
        CHECK(st["settings"]["keys"]["east"].is_string() && !st["settings"]["keys"]["east"].as_string().empty());
        // And the upgraded config was persisted cleanly to disk.
        std::ifstream in(mig_data / "launcher.json");
        const auto on_disk = Json::parse(std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>()));
        CHECK(on_disk.has_value() && (*on_disk)["identitySeed"].as_string() == seed);
        CHECK(on_disk.has_value() && (*on_disk)["settings"]["itemPouchLoadouts"].is_bool());
    }

    // The bridge and CLI report the same display modes immediately and after a restart.
    {
        const fs::path data = dir / "display_modes";
        Launcher launcher(dir, data);
        Json patch;
        patch["frameGen"] = 1e100;
        patch["upscaler"] = 1; // legacy DLSS selection
        patch["perfOverlay"] = 9;
        patch["perfOverlayLevel"] = -3;
        patch["perfOverlaySize"] = 112; // the in-game menu's steps of 10
        patch["perfOverlayOpacity"] = 400;
        launcher.set_settings(patch);
        const Json current = launcher.state()["settings"];
        CHECK(current["frameGen"].as_number() == 4);
        CHECK(current["upscaler"].as_number() == 2);
        CHECK(current["perfOverlay"].as_number() == 6 && current["perfOverlayLevel"].as_number() == 0);
        CHECK(current["perfOverlaySize"].as_number() == 110 && current["perfOverlayOpacity"].as_number() == 100);
        CHECK(!current["perfOverlayKernelMetrics"].as_bool());
        Launcher restarted(dir, data);
        CHECK(restarted.state()["settings"].dump() == current.dump());
    }

    // The player's copy (requires game data).
    if (const char *iso = std::getenv("MHF_TEST_ISO")) {
        // Identification: a developer executable of the right size is already known, so only the image is checked.
        {
            fs::create_directories(dir / "exe");
            std::ofstream(dir / "exe" / "ULES01213_EBOOT.BIN", std::ios::binary) << std::string(1910384, '\0');
            Launcher l(dir, dir / "data_identify");
            double last = 0;
            auto r = l.add_game(iso, {[&](const char *, double f) { last = f; }});
            CHECK(r.game.has_value());
            if (r.game) {
                CHECK((*r.game)["discId"].as_string() == "ULES01213");
                CHECK((*r.game)["verification"].as_string() == "verified");
            }
            CHECK(last > 0.99);
            std::printf("identified %s\n", r.game ? r.game->dump().c_str() : r.error.c_str());

            // The language reaches the game as --language, and "ask" leaves the flag out so the game keeps its own
            // language screen.
#if defined(_WIN32)
            std::ofstream(dir / "mhfu.exe") << "game program";
#else
            std::ofstream(dir / "mhfu") << "game program";
#endif
            Json chosen_language;
            chosen_language["language"] = "es";
            l.set_settings(chosen_language);
            const auto started = l.plan_launch("mhfu");
            CHECK(started.error.empty());
            const auto flag = std::find(started.args.begin(), started.args.end(), "--language");
            CHECK(flag != started.args.end());
            if (flag != started.args.end()) CHECK(flag + 1 != started.args.end() && *(flag + 1) == "es");
            Json ask;
            ask["language"] = "";
            l.set_settings(ask);
            const auto asked = l.plan_launch("mhfu");
            CHECK(std::find(asked.args.begin(), asked.args.end(), "--language") == asked.args.end());

            Json rumble;
            rumble["rumble"] = 0;
            l.set_settings(rumble);
            const auto muted = l.plan_launch("mhfu");
            const auto intensity = std::find(muted.args.begin(), muted.args.end(), "--rumble");
            CHECK(intensity != muted.args.end() && intensity + 1 != muted.args.end() && *(intensity + 1) == "0");
            CHECK(std::find(muted.args.begin(), muted.args.end(), "--gathering-cues") == muted.args.end()); // off

            Json cues;
            cues["gatheringCues"] = 2;
            l.set_settings(cues);
            const auto cued = l.plan_launch("mhfu");
            const auto cue = std::find(cued.args.begin(), cued.args.end(), "--gathering-cues");
            CHECK(cue != cued.args.end() && cue + 1 != cued.args.end() && *(cue + 1) == "2");

            // Non-default speeds reach the game even when the camera starts off.
            Json camera_speed;
            camera_speed["analogCamera"] = true;
            camera_speed["analogCameraTurnSpeed"] = 150;
            camera_speed["analogCameraTiltSpeed"] = 100;
            l.set_settings(camera_speed);
            const auto fast = l.plan_launch("mhfu");
            const auto turn = std::find(fast.args.begin(), fast.args.end(), "--analog-camera-turn-speed");
            CHECK(turn != fast.args.end());
            if (turn != fast.args.end()) CHECK(turn + 1 != fast.args.end() && *(turn + 1) == "150");
            CHECK(std::find(fast.args.begin(), fast.args.end(), "--analog-camera-tilt-speed") == fast.args.end());
            camera_speed["analogCamera"] = false;
            l.set_settings(camera_speed);
            const auto off = l.plan_launch("mhfu");
            // With the camera off the speeds still go (the in-game menu can turn it on), the switch does not.
            CHECK(std::find(off.args.begin(), off.args.end(), "--analog-camera") == off.args.end());
            CHECK(std::find(off.args.begin(), off.args.end(), "--analog-camera-turn-speed") != off.args.end());

            // Texture pack filtering reaches the game with the pack only: mipmaps when on, anisotropy when not 16x.
            const fs::path pack = dir / "launch_pack";
            fs::create_directories(pack);
            std::ofstream(pack / "textures.ini") << "[hashes]\n000000000000000000000001 = a.png\n";
            std::ofstream(pack / "a.png") << "png";
            Json filtering;
            filtering["packMipmaps"] = true;
            filtering["anisotropy"] = 4;
            l.set_settings(filtering);
            const auto no_pack = l.plan_launch("mhfu");
            CHECK(std::find(no_pack.args.begin(), no_pack.args.end(), "--pack-mipmaps") == no_pack.args.end());
            CHECK(std::find(no_pack.args.begin(), no_pack.args.end(), "--anisotropy") == no_pack.args.end());
            const std::string disc = "ULES01213";
            CHECK(l.set_texture_pack(disc, pack));
            const auto with_pack = l.plan_launch("mhfu");
            CHECK(std::find(with_pack.args.begin(), with_pack.args.end(), "--pack-mipmaps") != with_pack.args.end());
            const auto level = std::find(with_pack.args.begin(), with_pack.args.end(), "--anisotropy");
            CHECK(level != with_pack.args.end());
            if (level != with_pack.args.end()) CHECK(level + 1 != with_pack.args.end() && *(level + 1) == "4");
            CHECK(l.set_texture_pack(disc, {}));

            // The shadows' settings reach the game when they differ from its defaults, the switch only when on.
            const auto has = [](const auto &args, const char *flag) { return std::find(args.begin(), args.end(), flag) != args.end(); };
            const auto value_of = [](const auto &args, const char *flag) {
                const auto at = std::find(args.begin(), args.end(), flag);
                return at != args.end() && at + 1 != args.end() ? *(at + 1) : std::string();
            };
            Json shadows;
            shadows["projectedShadows"] = false;
            shadows["wholeMapShadows"] = true;
            shadows["shadowQuality"] = 0;
            shadows["shadowDarkness"] = 50;
            l.set_settings(shadows);
            const auto defaults = l.plan_launch("mhfu");
            CHECK(!has(defaults.args, "--projected-shadows") && !has(defaults.args, "--no-whole-map-shadows"));
            CHECK(!has(defaults.args, "--shadow-quality") && !has(defaults.args, "--shadow-darkness"));
            shadows["projectedShadows"] = true;
            shadows["wholeMapShadows"] = false;
            shadows["shadowQuality"] = 2;
            shadows["shadowDarkness"] = 30;
            l.set_settings(shadows);
            const auto chosen = l.plan_launch("mhfu");
            CHECK(has(chosen.args, "--projected-shadows") && has(chosen.args, "--no-whole-map-shadows"));
            CHECK(value_of(chosen.args, "--shadow-quality") == "2");
            CHECK(value_of(chosen.args, "--shadow-darkness") == "30");
            shadows["projectedShadows"] = false;
            l.set_settings(shadows);
            const auto off_but_kept = l.plan_launch("mhfu");
            CHECK(!has(off_but_kept.args, "--projected-shadows") && value_of(off_but_kept.args, "--shadow-quality") == "2");

            Json gathering;
            for (bool enabled : {false, true, false}) {
                gathering["gatheringAssistance"] = enabled;
                l.set_settings(gathering);
                const auto gathered = l.plan_launch("mhfu");
                CHECK(has(gathered.args, "--gathering-indicators") == enabled);
                CHECK(has(gathered.args, "--auto-gathering-tools") == enabled);
            }
            // Key quest markers reach the game only when enabled.
            Json markers;
            markers["keyQuestMarkers"] = false;
            l.set_settings(markers);
            CHECK(!has(l.plan_launch("mhfu").args, "--key-quest-markers"));
            markers["keyQuestMarkers"] = true;
            l.set_settings(markers);
            CHECK(has(l.plan_launch("mhfu").args, "--key-quest-markers"));
            markers["keyQuestMarkers"] = false;
            l.set_settings(markers);

            // Widescreen reaches the game as a switch, only when on.
            Json wide;
            wide["widescreen"] = false;
            l.set_settings(wide);
            CHECK(!has(l.plan_launch("mhfu").args, "--widescreen"));
            wide["widescreen"] = true;
            l.set_settings(wide);
            CHECK(has(l.plan_launch("mhfu").args, "--widescreen"));
            wide["widescreen"] = false;
            l.set_settings(wide);
        }
        // Executable preparation: the encrypted executable on the disc must pass the identity gate of the catalog.
        // Without a decryptor in this build the only acceptable outcome is "unavailable", never "another release".
        {
            const CatalogEntry *entry = nullptr;
            for (const auto &e : catalog()) {
                if (std::string(e.disc_id) == "ULES01213") entry = &e;
            }
            CHECK(entry != nullptr);
            if (entry) {
                const fs::path data = dir / "data_prepare";
                const auto r = install::install_from_image(iso, *entry, data, install::InstallOptions{true, false},
                                                           install::builtin_decryptor(), {});
                if (install::builtin_decryptor()) {
                    CHECK(r.error == install::InstallError::None);
                    // Byte for byte the executable the recompiled code was generated from.
                    std::ifstream in(r.executable, std::ios::binary);
                    install::Bytes bytes((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                    CHECK(install::sha1_hex(bytes) == entry->dev_executable_sha1);
                } else {
                    CHECK(r.error == install::InstallError::PreparationUnavailable);
                }
                std::printf("preparation: %s\n", r.error == install::InstallError::None ? "prepared" : r.message.c_str());
            }
        }
    }

    fs::remove_all(dir);

    // The Service: replies and events in the bridge's shapes, on a data folder of its own.
    {
        const fs::path data = dir / "service";
        std::mutex mutex;
        std::vector<Json> events;
        const auto events_of = [&](const std::string &type) {
            std::lock_guard lock(mutex);
            return static_cast<int>(std::count_if(events.begin(), events.end(),
                                                  [&](const Json &e) { return e["type"].as_string() == type; }));
        };
        const auto wait_idle = [](const mhf::launcher::Service &service) {
            for (int i = 0; i < 500 && service.busy(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        };
        auto service = std::make_unique<mhf::launcher::Service>(dir, data, [&](const Json &e) {
            std::lock_guard lock(mutex);
            events.push_back(e);
        }, [] {});
        CHECK(!service->busy());
        Json patch;
        patch["checkUpdates"] = false;
        CHECK(!service->set_settings(patch)["settings"]["checkUpdates"].as_bool());

        // No copy of the game: requests that need one say so, and ask for nothing.
        Json scan = service->scan_saves("mhfu", data);
        CHECK(!scan["picked"].as_bool() && scan["error"].as_string() == "Add your copy of the game first.");
        CHECK(service->import_saves()["imported"].as_number() == 0);
        Json pack = service->texture_pack("review", data);
        CHECK(pack["error"].as_string() == "Add your copy of the game first." && pack["state"].is_object());
        CHECK(service->texture_pack("cancel", std::nullopt)["error"].as_string().empty());
        CHECK(service->cpu_sensor("bogus")["error"].as_string() == "Unknown request.");
        CHECK(!service->fdx_data(std::nullopt).has("picked"));
        CHECK(service->text_font("choose", std::nullopt)["state"].is_object());
        CHECK(!service->saves_folder(std::nullopt, false)["picked"].as_bool());
        CHECK(service->update_info().is_null());
        CHECK(!service->install_update()["started"].as_bool());

        // A missing disc image fails verification: verifyFailed, then the state, and the service is free again.
        CHECK(service->add_game(data / "missing.iso"));
        CHECK(!service->play("mhfu")); // one at a time
        wait_idle(*service);
        CHECK(!service->busy());
        CHECK(events_of("verifyFailed") == 1 && events_of("verified") == 0 && events_of("state") >= 1);

        // A game without a copy fails to launch.
        CHECK(service->play("mhfu"));
        wait_idle(*service);
        CHECK(events_of("launchFailed") == 1 && events_of("launch") >= 1);

        // An empty server is never probed; the reply comes from another thread.
        std::mutex probe_mutex;
        std::optional<Json> probed;
        service->probe_server("", [&](const Json &ms) {
            std::lock_guard lock(probe_mutex);
            probed = ms;
        });
        for (int i = 0; i < 200; ++i) {
            {
                std::lock_guard lock(probe_mutex);
                if (probed) break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        {
            std::lock_guard lock(probe_mutex);
            CHECK(probed && probed->is_null());
        }

        // Work still running when the service goes reports to no one.
        CHECK(service->add_game(data / "missing.iso"));
        service.reset();
        const std::size_t after_reset = [&] {
            std::lock_guard lock(mutex);
            return events.size();
        }();
        std::this_thread::sleep_for(std::chrono::milliseconds(300));
        {
            std::lock_guard lock(mutex);
            CHECK(events.size() == after_reset);
        }
    }

    // Crash reports (crash_report.hpp): what a crash leaves in one zip, without what is the player's own.
    {
        namespace cr = crash_report;
        CHECK(cr::crc32("123456789") == 0xCBF43926u);
        CHECK(cr::crc32("") == 0u);
        // A stored zip: local headers, then the central directory and its end record naming both entries.
        const std::string z = cr::zip({{"a.txt", "hello"}, {"b.bin", std::string("\0\1\2", 3)}});
        CHECK(z.compare(0, 4, "PK\x03\x04") == 0);
        CHECK(z.size() >= 22 && z.compare(z.size() - 22, 4, "PK\x05\x06") == 0);
        CHECK(static_cast<unsigned char>(z[z.size() - 22 + 10]) == 2); // entries
        CHECK(z.find("hello") != std::string::npos && z.find("b.bin") != std::string::npos);

#if defined(_WIN32)
        CHECK(cr::is_crash_exit(static_cast<int>(0xC0000005u)) && cr::is_crash_exit(3) && !cr::is_crash_exit(1));
        CHECK(cr::describe_exit(static_cast<int>(0xC0000005u)) == "0xC0000005 (access violation)");
#else
        CHECK(cr::is_crash_exit(128 + 11) && cr::is_crash_exit(128 + 6) && !cr::is_crash_exit(128 + 15));
        CHECK(!cr::is_crash_exit(0) && !cr::is_crash_exit(1) && !cr::is_crash_exit(128));
        CHECK(cr::describe_exit(139) == "signal 11 (SIGSEGV, bad memory access)");
#endif
        CHECK(cr::describe_exit(1) == "code 1");

        // The home folder and the player's name come out of the texts.
#if defined(_WIN32)
        const char *home_env = std::getenv("USERPROFILE");
#else
        const char *home_env = std::getenv("HOME");
#endif
        const std::string home = home_env ? home_env : "";
        if (home.size() > 1) {
            CHECK(cr::scrub("saves in " + home + "/saves", {}) == "saves in ~/saves");
        }
        CHECK(cr::scrub("hello Rathalos99, hello", {"Rathalos99", ""}) == "hello <private>, hello");

        Json settings;
        settings["adhocRoom"] = "ABCD1234";
        settings["adhocServer"] = "play.example.net";
        settings["textFont"] = "/home/someone/fonts/f.ttf";
        settings["fps"] = 1;
        settings["language"] = "en";
        const Json clean = cr::sanitized_settings(settings);
        CHECK(clean["fps"].as_number() == 1 && clean["language"].as_string() == "en");
        CHECK(clean["textFont"].as_string() == "(a path)");
        CHECK(!clean.as_object().contains("adhocRoom") && !clean.as_object().contains("adhocServer"));

        // A report of a crashed session: the crash files go into it and leave the crash folder.
        const fs::path data = dir / "crash_data", crashes = cr::crash_folder(data);
        fs::create_directories(crashes);
        std::ofstream(crashes / "crash-mhfu-100.txt") << "MHForever crash report\nprogram: mhfu\ncrash: SIGSEGV (bad memory access)\n"
                                                        "address: 0x10\nstack:\n  " << home << "/x/mhfu(+0x10)\n";
        std::ofstream(crashes / "crash-mhfu-100.dmp", std::ios::binary) << std::string("MDMP\0\1", 6);
        std::ofstream(crashes / "unrelated.txt") << "not ours";
        CHECK(cr::pending(data));
        const fs::path log = dir / "crash_game.log";
        std::ofstream(log) << "[friends] Rathalos99 joined\n[vk] device lost\n";
        cr::Input in;
        in.data_dir = data;
        in.log = log;
        in.game = "mhfu";
        in.disc_id = "ULES01213";
        in.program = "mhfu";
        in.exit_code = 139;
        in.seconds = 900;
        in.settings = settings;
        in.private_words = {"Rathalos99"};
        const cr::Report r = cr::build(in);
        CHECK(r.error.empty() && !r.zip.empty() && fs::is_regular_file(r.zip));
        CHECK(r.what == "SIGSEGV (bad memory access)");
        CHECK(r.zip.parent_path() == cr::reports_folder(data));
        CHECK(!cr::pending(data) && fs::exists(crashes / "unrelated.txt"));
        std::ifstream zin(r.zip, std::ios::binary);
        const std::string bytes((std::istreambuf_iterator<char>(zin)), {});
        for (const char *name : {"report.txt", "game.log", "settings.json", "crash-mhfu-100.txt", "crash-mhfu-100.dmp"}) {
            CHECK(bytes.find(name) != std::string::npos);
        }
        CHECK(bytes.find("what happened: SIGSEGV (bad memory access)") != std::string::npos);
        CHECK(bytes.find("game: mhfu (ULES01213)") != std::string::npos);
        CHECK(bytes.find("device lost") != std::string::npos);
        CHECK(bytes.find("Rathalos99") == std::string::npos && bytes.find("ABCD1234") == std::string::npos);
        if (home.size() > 1) CHECK(bytes.find(home + "/") == std::string::npos);
        // Without a crash file, the exit code says what happened; only the ten newest reports stay.
        for (int i = 0; i < 12; ++i) std::ofstream(cr::reports_folder(data) / ("MHForever-crash-2000010" + std::to_string(i / 10) + "-0000" + std::to_string(i % 10) + ".zip")) << "old";
        in.private_words.clear();
        const cr::Report second = cr::build(in);
        CHECK(!second.zip.empty() && second.what == cr::describe_exit(139));
        std::size_t kept = 0;
        for (const auto &e : fs::directory_iterator(cr::reports_folder(data))) kept += e.path().extension() == ".zip" ? 1u : 0u;
        CHECK(kept == 10 && fs::exists(second.zip));

        // At start, crash files an earlier run left become a report, and the window hears of it.
        std::ofstream(crashes / "crash-MHForever-200.txt") << "MHForever crash report\ncrash: SIGABRT (abort)\n";
        std::mutex mutex;
        std::vector<Json> events;
        {
            Service service(dir / "crash_base", data, [&](const Json &e) {
                std::lock_guard lock(mutex);
                events.push_back(e);
            }, [] {});
            Json no_updates;
            no_updates["checkUpdates"] = false;
            service.set_settings(no_updates);
            service.start();
            for (int i = 0; i < 100; ++i) {
                {
                    std::lock_guard lock(mutex);
                    if (!events.empty()) break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(20));
            }
            std::lock_guard lock(mutex);
            CHECK(events.size() == 1 && events[0]["type"].as_string() == "crashed" && events[0]["earlier"].as_bool());
            CHECK(!events.empty() && events[0]["what"].as_string() == "SIGABRT (abort)");
            CHECK(!events.empty() && fs::is_regular_file(platform::from_utf8(events[0]["report"].as_string())));
        }
        // The games it starts are told where to write their crash files.
        const char *folder = std::getenv("MHF_CRASH_DIR");
        CHECK(folder != nullptr && fs::path(folder) == crashes);
    }

    if (failures == 0) std::printf("launcher tests passed\n");
    return failures == 0 ? 0 : 1;
}
