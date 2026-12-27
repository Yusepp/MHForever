// The native launcher's frame and Home (launcher/native/ui/shell.hpp) over a fake launcher: what the service's events
// show, what the buttons ask for, and what Back closes. Synthetic state only (no game data).

#include "check.hpp"
#include "shell.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <utility>
#include <string>
#include <vector>

namespace ui = mhf::launcher::ui;
using mhf::launcher::Json;

namespace {

Json parse(const char *text) {
    auto j = Json::parse(text);
    MHF_CHECK(j.has_value());
    return j ? *j : Json();
}

// The launcher, as far as the shell can tell: a state and a log of what was asked.
class FakeBackend final : public ui::Backend {
public:
    Json st = parse(R"({"version":"0.0.0","pseudonym":"Hunter","games":[],"selectedDisc":"",
        "settings":{"scale":2},"stats":{"secondsPlayed":0,"sessions":0,"lastPlayed":null},
        "executable":{"path":"","found":true}})");
    std::vector<std::string> calls;
    Json settings_sent;

    Json state() override { return st; }
    Json set_settings(const Json &partial) override {
        settings_sent = partial;
        for (const auto &[k, v] : partial.as_object()) st["settings"][k] = v;
        return st;
    }
    Json set_pseudonym(const std::string &name) override {
        st["pseudonym"] = name;
        return st;
    }
    Json select_game(const std::string &disc) override {
        st["selectedDisc"] = disc;
        return st;
    }
    void add_game() override { calls.emplace_back("add_game"); }
    void pick_executable(std::function<void(Json)> done) override { done(st); }
    bool play(const std::string &id, bool skip_cloud = false) override {
        calls.push_back(std::string(skip_cloud ? "play_offline " : "play ") + id);
        return true;
    }
    void copy_text(const std::string &text) override { calls.push_back("copy " + text); }
    void show_file(const std::string &file) override { calls.push_back("show " + file); }
    void export_identity(std::function<void(bool)> done) override { done(true); }
    Json update_info() override { return nullptr; }
    // The replies that come later, answered by the test.
    std::function<void(Json)> update_done, saves_done;
    std::vector<std::pair<std::string, std::function<void(Json)>>> probes;
    void check_update(std::function<void(Json)> done) override { update_done = std::move(done); }
    void saves_folder(bool reset, std::function<void(Json)> done) override {
        calls.emplace_back(reset ? "saves default" : "saves pick");
        saves_done = std::move(done);
    }
    void probe_server(const std::string &server, std::function<void(Json)> done) override {
        probes.emplace_back(server, std::move(done));
    }
    Json with_state() {
        Json r;
        r["state"] = st;
        return r;
    }
    Json remove_game(const std::string &id) override {
        calls.push_back("remove " + id);
        st["games"] = Json(Json::Array{});
        return st;
    }
    void text_font(bool choose, std::function<void(Json)> done) override {
        calls.emplace_back(choose ? "font choose" : "font default");
        done(with_state());
    }
    std::vector<std::string> pack_modes;
    void texture_pack(const std::string &mode, std::function<void(Json)> done) override {
        pack_modes.push_back(mode);
        done(with_state());
    }
    Json helixsr(const std::string &mode) override {
        calls.push_back("helixsr " + mode);
        return with_state();
    }
    Json cpu_sensor(const std::string &mode) override {
        calls.push_back("cpu_sensor " + mode);
        return with_state();
    }
    void fdx_data(std::function<void(Json)> done) override { done(with_state()); }
    std::function<void(Json)> scan_done;
    void scan_saves(const std::string &game, std::function<void(Json)> done) override {
        calls.push_back("scan " + game);
        scan_done = std::move(done);
    }
    Json import_saves() override {
        calls.emplace_back("import");
        return parse(R"({"imported":2,"error":"","backup":""})");
    }
    Json install_update() override {
        calls.emplace_back("install_update");
        Json r;
        r["started"] = true;
        return r;
    }
    // Friends: what the shell gives the network and the launcher.
    Json synced_status, game_friends;
    int syncs = 0;
    Json set_friends(const Json &friends, const Json &blocked) override {
        st["friends"] = friends;
        st["blocked"] = blocked;
        return st;
    }
    bool set_game_friends(const Json &entries) override {
        game_friends = entries;
        return true;
    }
    void friends_sync(const Json &, const Json &, const Json &, const Json &status) override {
        ++syncs;
        synced_status = status;
    }
    void friends_add_window(bool open) override { calls.emplace_back(open ? "add window" : "close window"); }
    void friends_add(const std::string &code) override { calls.push_back("add " + code); }
    void friends_cancel_search(const std::string &code) override { calls.push_back("cancel " + code); }
    void friends_accept(const std::string &key) override { calls.push_back("accept " + key); }
    void friends_invite(const std::string &key, const std::string &server, const std::string &room) override {
        calls.push_back("invite " + key + " " + server + " " + room);
    }
    std::string friend_code() override { return "ABCD-EFGH-JKMN-PQRS"; }
    std::string new_room_code() override { return "K7QF29XM"; }
    double unix_now() override { return 1.0e9; }
};

struct Harness {
    ui::Canvas canvas{{std::filesystem::path(MHF_FONTS_DIR) / "sora", std::filesystem::path(MHF_FONTS_DIR) / "manrope",
                       std::filesystem::path(MHF_FONTS_DIR) / "liberation-sans"}};
    ui::Ui u{canvas};
    ui::Layout layout;
    std::vector<std::uint32_t> px;
    double now = 0;
    int height = 800; // taller for a long page: everything on it can be clicked without scrolling

    void frame(ui::Shell &shell, double step = 1.0 / 30) {
        now += step;
        layout.clear();
        u.begin(now);
        ui::Box root;
        root.width = 1280;
        root.height = static_cast<float>(height);
        const int r = layout.add(-1, root);
        shell.build(u, layout, r);
        layout.run({0, 0, 1280, static_cast<float>(height)});
        u.finish(layout);
        canvas.begin(px, 1280, height, 1.0f);
        ui::draw(layout, canvas);
        canvas.end();
    }
    // Lets the transitions finish.
    void settle(ui::Shell &shell, double seconds = 1.0) {
        for (double t = 0; t < seconds; t += 1.0 / 30) frame(shell);
    }
    // With MHF_SHELL_SHOTS set, saves the last frame there as <name>.ppm (to look at, not compared).
    void shot(const char *name) const {
        const char *dir = std::getenv("MHF_SHELL_SHOTS");
        if (dir == nullptr) return;
        const std::string path = std::string(dir) + "/" + name + ".ppm";
        std::FILE *f = std::fopen(path.c_str(), "wb");
        if (f == nullptr) return;
        std::fprintf(f, "P6\n1280 %d\n255\n", height);
        for (const std::uint32_t p : px) {
            // Premultiplied over the launcher's ground colour (#0b0c10).
            const unsigned a = p >> 24, inv = 255 - a;
            const unsigned char rgb[3] = {static_cast<unsigned char>((p & 0xFF) + 0x0b * inv / 255),
                                          static_cast<unsigned char>(((p >> 8) & 0xFF) + 0x0c * inv / 255),
                                          static_cast<unsigned char>(((p >> 16) & 0xFF) + 0x10 * inv / 255)};
            std::fwrite(rgb, 1, 3, f);
        }
        std::fclose(f);
    }
    [[nodiscard]] bool shown(const char *key) const { return u.rect_of(ui::Ui::id_of(key)).w > 0; }
    void click(ui::Shell &shell, const char *key) {
        const ui::Rect r = u.rect_of(ui::Ui::id_of(key));
        if (r.w <= 0) std::fprintf(stderr, "not shown: %s\n", key);
        MHF_CHECK(r.w > 0);
        u.pointer_down(r.x + r.w / 2, r.y + r.h / 2);
        u.pointer_up(r.x + r.w / 2, r.y + r.h / 2);
        frame(shell);
    }
};

Json event(const char *text) { return parse(text); }

constexpr const char *kGame = R"({"id":"mhfu","title":"Test Game","region":"EU","market":"EU","discId":"TEST00000",
    "version":"1.00","isoPath":"","verification":"verified","supported":true})";

// No copy yet: Home offers to add one; the service's events then walk the overlay to "Copy verified".
void test_add_copy() {
    FakeBackend backend;
    ui::Shell shell(backend);
    Harness h;
    h.settle(shell);
    MHF_CHECK(h.shown("home.add") && !h.shown("home.play"));
    h.click(shell, "home.add");
    MHF_CHECK(backend.calls == std::vector<std::string>{"add_game"});

    shell.event(event(R"({"type":"verify","phase":"hashing","progress":0.5,"file":"copy.iso"})"));
    h.settle(shell, 0.5);
    h.shot("verify-hashing");
    MHF_CHECK(shell.verify_phase() == "hashing");
    shell.back(); // still checking: Back does not close it
    MHF_CHECK(shell.verify_phase() == "hashing");

    shell.event(parse((std::string(R"({"type":"verified","game":)") + kGame + "}").c_str()));
    Json state = backend.st;
    state["games"].array().push_back(parse(kGame));
    state["selectedDisc"] = "TEST00000";
    Json st;
    st["type"] = "state";
    st["state"] = state;
    shell.event(st);
    h.settle(shell, 0.5);
    MHF_CHECK(shell.verify_phase() == "done" && h.shown("verify.done"));
    h.shot("verify-done");
    // The overlay is a scope of its own: the pad lands on Done, not on the page under it.
    h.u.navigate(ui::Dir::Down, true);
    MHF_CHECK(h.u.focused() == ui::Ui::id_of("verify.done"));
    h.click(shell, "verify.done");
    h.settle(shell);
    MHF_CHECK(shell.verify_phase().empty() && !h.shown("verify.done"));
    MHF_CHECK(h.shown("home.play") && !h.shown("home.add"));
    h.shot("home-game");
}

// Play: the launch overlay follows the session and closes by itself after it.
void test_play() {
    FakeBackend backend;
    backend.st["games"].array().push_back(parse(kGame));
    backend.st["selectedDisc"] = "TEST00000";
    ui::Shell shell(backend);
    Harness h;
    h.settle(shell);
    h.click(shell, "home.play");
    MHF_CHECK(backend.calls == std::vector<std::string>{"play mhfu"} && shell.launch_phase() == "checking");
    shell.event(event(R"({"type":"launch","phase":"running"})"));
    h.settle(shell, 2);
    h.shot("launch-running");
    MHF_CHECK(shell.launch_phase() == "running");
    shell.back(); // running: stays
    MHF_CHECK(shell.launch_phase() == "running");
    shell.event(event(R"({"type":"exited","code":0,"seconds":3725})"));
    h.settle(shell, 0.8);
    h.shot("launch-exited");
    MHF_CHECK(shell.launch_phase() == "exited");
    h.settle(shell, 3);
    MHF_CHECK(shell.launch_phase().empty());

    shell.event(event(R"({"type":"launchFailed","message":"No executable.\nAdd the copy again."})"));
    h.settle(shell, 0.5);
    h.shot("launch-failed");
    MHF_CHECK(shell.launch_phase() == "failed" && h.shown("launch.close") && !h.shown("launch.report"));
    shell.back();
    MHF_CHECK(shell.launch_phase().empty());

    // A crash: the overlay says what happened, stays until closed, and opens the report's folder.
    backend.calls.clear();
    h.click(shell, "home.play");
    shell.event(event(R"({"type":"launch","phase":"running"})"));
    h.settle(shell, 2);
    shell.event(event(R"j({"type":"crashed","seconds":900,"what":"SIGSEGV (bad memory access)",
        "report":"/data/crash-reports/MHForever-crash-20261209-101500.zip","earlier":false})j"));
    h.settle(shell, 4);
    h.shot("launch-crashed");
    MHF_CHECK(shell.launch_phase() == "crashed" && h.shown("launch.report") && h.shown("launch.close"));
    h.click(shell, "launch.report");
    MHF_CHECK(backend.calls.back() == "show /data/crash-reports/MHForever-crash-20261209-101500.zip");
    MHF_CHECK(shell.launch_phase() == "crashed");
    h.click(shell, "launch.close");
    MHF_CHECK(shell.launch_phase().empty());
    // One that closed it right away has the report too.
    shell.event(event(R"({"type":"launchFailed","message":"The game closed right away.","report":"/r.zip"})"));
    h.settle(shell, 0.5);
    MHF_CHECK(shell.launch_phase() == "failed" && h.shown("launch.report"));
    shell.back();
    // Found at start, from an earlier run.
    shell.event(event(R"({"type":"crashed","what":"abort","report":"/r.zip","earlier":true})"));
    h.settle(shell, 0.5);
    h.shot("launch-crashed-earlier");
    MHF_CHECK(shell.launch_phase() == "crashed");
    shell.back();
    MHF_CHECK(shell.launch_phase().empty());
}

// Back closes the profile menu, then leaves a page for Home; the toast goes after 2.4 s.
void test_frame() {
    FakeBackend backend;
    ui::Shell shell(backend);
    Harness h;
    h.settle(shell);
    h.click(shell, "rail.settings");
    h.settle(shell);
    MHF_CHECK(shell.screen() == ui::Screen::Settings && !h.shown("home.add"));
    h.click(shell, "profile");
    h.settle(shell, 0.5);
    MHF_CHECK(shell.profile_open() && h.shown("pmenu.copy"));
    h.shot("profile-menu");
    h.click(shell, "pmenu.copy");
    MHF_CHECK(backend.calls.back() == "copy ABCD-EFGH-JKMN-PQRS" && shell.toast() == "Friend code copied");
    shell.back();
    MHF_CHECK(!shell.profile_open() && shell.screen() == ui::Screen::Settings);
    shell.back();
    MHF_CHECK(shell.screen() == ui::Screen::Home);
    h.settle(shell, 3.5);
    MHF_CHECK(shell.toast().empty());
}

// The room card: create a room on the chosen server, then go back to the public halls.
void test_rooms() {
    FakeBackend backend;
    backend.st["settings"]["adhocServer"] = "example.org";
    ui::Shell shell(backend);
    Harness h;
    h.settle(shell);
    h.click(shell, "room.create");
    MHF_CHECK(backend.settings_sent["adhocRoom"].as_string() == "K7QF29XM");
    h.settle(shell, 0.2);
    h.shot("room");
    h.click(shell, "room.copy");
    MHF_CHECK(backend.calls.back() == "copy K7QF-29XM");
    h.click(shell, "room.public");
    MHF_CHECK(backend.settings_sent["adhocRoom"].as_string().empty());
    // Join with a code typed loosely: normalized before it is kept.
    h.settle(shell, 0.2);
    h.click(shell, "room.joinwith");
    MHF_CHECK(h.u.editing());
    h.u.type("k7qf-29xm");
    h.frame(shell);
    h.u.edit_key(ui::EditKey::Enter, false);
    MHF_CHECK(backend.settings_sent["adhocRoom"].as_string() == "K7QF29XM");
}

// An update: the bar, then the overlay through to a failure that can be closed.
void test_update() {
    FakeBackend backend;
    ui::Shell shell(backend);
    Harness h;
    h.settle(shell);
    MHF_CHECK(!h.shown("update.now"));
    shell.event(event(R"({"type":"update","version":"9.9.9","page":"","size":157286400})"));
    h.settle(shell, 0.5);
    h.shot("update-bar");
    h.click(shell, "update.now");
    MHF_CHECK(backend.calls.back() == "install_update" && shell.updating_phase() == "downloading");
    shell.event(event(R"({"type":"updateFailed","message":"The download did not match."})"));
    h.settle(shell, 0.5);
    MHF_CHECK(shell.updating_phase() == "failed");
    h.click(shell, "update.close");
    MHF_CHECK(shell.updating_phase().empty());
}

// Library: a card per copy and the add card; opening a card selects that copy and goes Home.
void test_library() {
    FakeBackend backend;
    backend.st["games"].array().push_back(parse(kGame));
    Json other = parse(kGame);
    other["discId"] = "TEST00001";
    other["verification"] = "unknown";
    backend.st["games"].array().push_back(other);
    ui::Shell shell(backend);
    Harness h;
    h.settle(shell);
    h.click(shell, "rail.library");
    h.settle(shell);
    MHF_CHECK(shell.screen() == ui::Screen::Library);
    MHF_CHECK(h.shown("lib.card.mhfuTEST00000") && h.shown("lib.card.mhfuTEST00001") && h.shown("lib.add"));
    h.shot("library");
    h.click(shell, "lib.add");
    MHF_CHECK(backend.calls.back() == "add_game");
    h.click(shell, "lib.card.mhfuTEST00001");
    MHF_CHECK(shell.screen() == ui::Screen::Home && shell.state()["selectedDisc"].as_string() == "TEST00001");
}

// Settings: the name, a toggle, the saves folder, the update check and the ad hoc server with its pings.
void test_settings() {
    FakeBackend backend;
    backend.st["savesFolder"] = "/home/test/saves";
    backend.st["settings"]["copyImage"] = false;
    ui::Shell shell(backend);
    Harness h;
    h.height = 2000;
    h.settle(shell);
    h.click(shell, "rail.settings");
    h.settle(shell);
    h.shot("settings");
    MHF_CHECK(backend.probes.empty()); // offline: nothing is contacted

    h.click(shell, "settings.name");
    h.u.edit_key(ui::EditKey::End, false);
    h.u.type("X");
    h.frame(shell);
    h.u.edit_key(ui::EditKey::Enter, false);
    h.frame(shell);
    MHF_CHECK(backend.st["pseudonym"].as_string() == "HunterX" && shell.toast() == "Name saved");

    h.click(shell, "settings.copyImage");
    MHF_CHECK(backend.settings_sent["copyImage"].as_bool());

    h.click(shell, "settings.saves");
    MHF_CHECK(backend.calls.back() == "saves pick" && backend.saves_done);
    Json saved = parse(R"({"picked":true,"copied":2,"error":""})");
    saved["state"] = backend.st;
    backend.saves_done(saved);
    MHF_CHECK(shell.toast() == "Saves folder changed, saves of 2 games copied");

    h.click(shell, "settings.check");
    MHF_CHECK(backend.update_done);
    backend.update_done(parse(R"({"status":"upToDate","current":"0.0.0"})"));
    MHF_CHECK(shell.toast() == "MHForever is up to date");

    // Choosing a server measures them all; the answers show next to each.
    h.click(shell, "online.socom.cc");
    MHF_CHECK(backend.settings_sent["adhocServer"].as_string() == "socom.cc");
    h.frame(shell);
    MHF_CHECK(backend.probes.size() == 5);
    for (std::size_t i = 0; i < backend.probes.size(); ++i) backend.probes[i].second(i == 1 ? Json(nullptr) : Json(40.0 * i));
    h.settle(shell, 0.5);
    h.shot("settings-online");

    // Another server: a bad address is not kept; a good one is, and measured.
    h.click(shell, "online.custom");
    h.frame(shell);
    MHF_CHECK(h.u.editing() && h.shown("online.address"));
    h.u.type("bad host!");
    h.frame(shell);
    h.u.edit_key(ui::EditKey::Enter, false);
    h.frame(shell);
    MHF_CHECK(backend.settings_sent["adhocServer"].as_string() == "socom.cc");
    h.click(shell, "online.address");
    h.u.edit_key(ui::EditKey::SelectAll, false);
    h.u.type("my.server:7777");
    h.frame(shell);
    h.u.edit_key(ui::EditKey::Enter, false);
    h.frame(shell);
    h.frame(shell);
    MHF_CHECK(backend.settings_sent["adhocServer"].as_string() == "my.server:7777");
    MHF_CHECK(backend.probes.back().first == "my.server:7777");
}

// Game settings: tabs, the presets, FSR4's install, the overlay, a QoL switch and the saves import.
void test_game_settings() {
    FakeBackend backend;
    backend.st["games"].array().push_back(parse(kGame));
    backend.st["savesFolder"] = "/home/test/saves";
    ui::Shell shell(backend);
    Harness h;
    h.height = 3200;
    h.settle(shell);
    h.click(shell, "home.settings");
    h.settle(shell);
    MHF_CHECK(shell.screen() == ui::Screen::Game && shell.game_tab() == ui::GameTab::Graphics);
    h.shot("game-graphics");

    h.click(shell, "gs.preset.4"); // Ultra
    MHF_CHECK(backend.settings_sent["vkRayTracing"].as_bool() && backend.settings_sent["vkRtGiContact"].as_bool() &&
              backend.settings_sent["enhancedLighting"].as_bool());
    h.settle(shell, 0.5);
    MHF_CHECK(h.shown("gs.vkBloom") && h.shown("gs.preset.4") && h.shown("gs.gfxShadows.4"));
    h.shot("game-ultra");

    // A level: Shadows Low leaves only the sun's map; ray-traced GI, which needs ray tracing, drops with it.
    h.click(shell, "gs.gfxShadows.1");
    MHF_CHECK(!backend.settings_sent["vkRayTracing"].as_bool() && !backend.settings_sent["vkSoftShadows"].as_bool() &&
              !backend.settings_sent["vkRtGi"].as_bool());
    h.settle(shell, 0.3);

    h.click(shell, "gs.tab.Display");
    h.settle(shell, 0.3);
    h.click(shell, "gs.scale.3");
    MHF_CHECK(backend.settings_sent["scale"].as_number() == 11); // 900p sits between 720p and 1080p
    h.click(shell, "gs.scale.4");
    MHF_CHECK(backend.settings_sent["scale"].as_number() == 4); // 1080p keeps saved scale 4
    h.shot("game-display");

    // FSR4 chosen but missing: the license first, then the install with its progress.
    backend.st["helixsr"] = parse(R"({"fsr4":false,"installable":true})");
    h.click(shell, "gs.upscaler.1");
    MHF_CHECK(backend.settings_sent["upscaler"].as_number() == 2);
    h.frame(shell);
    h.click(shell, "gs.helixsr.ask");
    h.click(shell, "gs.helixsr.install");
    MHF_CHECK(backend.calls.back() == "helixsr install");
    shell.event(event(R"({"type":"helixsrProgress","percent":50,"text":"downloading"})"));
    h.frame(shell);
    MHF_CHECK(h.shown("gs.helixsr.cancel"));
    shell.event(event(R"({"type":"helixsrDone"})"));
    MHF_CHECK(shell.toast() == "HelixSR installed");

    h.click(shell, "gs.tab.Perf. Monitor");
    h.click(shell, "gs.perfOverlay.1");
    h.frame(shell);
    MHF_CHECK(h.shown("gs.perfOverlaySize"));

    h.click(shell, "gs.tab.Gameplay");
    h.click(shell, "gs.analogCamera");
    MHF_CHECK(backend.settings_sent["analogCamera"].as_bool());
    h.settle(shell, 0.3);
    h.shot("game-gameplay");

    h.click(shell, "gs.tab.Saves & Copy");
    h.click(shell, "gs.saves.choose");
    MHF_CHECK(backend.calls.back() == "scan mhfu" && backend.scan_done);
    backend.scan_done(parse(R"({"picked":true,"found":[{"folder":"ULES01213DATA","title":"Test save","exists":true}]})"));
    h.frame(shell);
    h.shot("game-copy");
    h.click(shell, "gs.saves.import");
    MHF_CHECK(backend.calls.back() == "import");
    h.click(shell, "gs.copy.remove");
    MHF_CHECK(backend.calls.back() == "remove TEST00000" && shell.toast() == "Copy removed from the library");
}

// Controls: recording a key swaps it with the action that had it; reserved keys and Esc; the pad the same way.
void test_controls() {
    FakeBackend backend;
    backend.st["games"].array().push_back(parse(kGame));
    backend.st["settings"]["keys"] = parse(R"({"south":"KeyK","east":"KeyJ"})");
    backend.st["settings"]["pad"] = parse(R"({"south":"south","east":"east","stick":"left"})");
    ui::Shell shell(backend);
    Harness h;
    h.height = 2000;
    h.settle(shell);
    h.click(shell, "home.settings");
    h.settle(shell);
    h.click(shell, "gs.tab.Controls");
    h.settle(shell, 0.3);
    h.click(shell, "gs.key.south");
    MHF_CHECK(shell.recording() == "south" && h.u.capturing());
    h.u.captured(ui::Ui::Input::Key, "F11");
    h.frame(shell);
    MHF_CHECK(shell.recording() == "south");
    h.shot("controls-keys");
    h.u.captured(ui::Ui::Input::Key, "KeyJ");
    MHF_CHECK(shell.recording().empty());
    MHF_CHECK(backend.settings_sent["keys"]["south"].as_string() == "KeyJ" &&
              backend.settings_sent["keys"]["east"].as_string() == "KeyK");
    h.frame(shell);
    MHF_CHECK(!h.u.capturing());
    h.click(shell, "gs.key.east");
    h.u.captured(ui::Ui::Input::Key, "Escape");
    MHF_CHECK(shell.recording().empty());

    h.click(shell, "gs.device.1");
    h.settle(shell, 0.3);
    h.click(shell, "gs.pad.south");
    MHF_CHECK(!h.u.captured(ui::Ui::Input::Mouse, "Mouse1")); // the mouse still works the page
    MHF_CHECK(h.u.captured(ui::Ui::Input::Pad, "east"));
    MHF_CHECK(backend.settings_sent["pad"]["south"].as_string() == "east" &&
              backend.settings_sent["pad"]["east"].as_string() == "south");
    h.frame(shell);
    h.shot("controls-pad");
}

} // namespace

// Friends: the drawer from an empty list to a request accepted, a friend online, an invite and joining them.
void test_friends() {
    const std::string alice(64, 'a'), bob(64, 'b');
    FakeBackend backend;
    backend.st["games"] = Json(Json::Array{parse(kGame)});
    backend.st["friends"] = Json(Json::Array{});
    backend.st["blocked"] = Json(Json::Array{});
    backend.st["settings"]["friendRelays"] = parse(R"(["wss://relay.example"])");
    ui::Shell shell(backend);
    Harness h;
    h.height = 1100;
    h.settle(shell);
    MHF_CHECK(backend.syncs == 1 && backend.synced_status["name"].as_string() == "Hunter" &&
              !backend.synced_status["playing"].as_bool() && backend.synced_status["game"].as_string() == "Test Game");
    h.click(shell, "top.friends");
    h.settle(shell, 0.6);
    MHF_CHECK(shell.friends_open() && h.shown("friends.copy"));
    h.shot("friends-empty");

    // "Let friends add me" waits for the network, then counts down ten minutes.
    shell.event(event(R"({"type":"friends","event":{"type":"ready","key":"","code":""}})"));
    shell.event(event(R"({"type":"friends","event":{"type":"relays","connected":1}})"));
    h.frame(shell);
    h.click(shell, "friends.open");
    MHF_CHECK(backend.calls.back() == "add window" && h.shown("friends.stop"));

    // Adding by code: the own code is refused; another is sent normalized.
    h.click(shell, "friends.code");
    h.u.type("abcd efgh jkmn pqrs");
    h.frame(shell);
    MHF_CHECK(!h.shown("friends.add")); // disabled
    h.u.edit_key(ui::EditKey::Enter, false);
    MHF_CHECK(backend.calls.back() == "add window");
    h.u.edit_key(ui::EditKey::SelectAll, false);
    h.u.type("bd4v-seet-qwvb-aq4y");
    h.frame(shell);
    h.u.edit_key(ui::EditKey::Enter, false);
    MHF_CHECK(backend.calls.back() == "add BD4VSEETQWVBAQ4Y");
    shell.event(event(R"({"type":"friends","event":{"type":"search","code":"BD4VSEETQWVBAQ4Y","state":"searching"}})"));
    h.frame(shell);
    MHF_CHECK(h.shown("friends.search.BD4VSEETQWVBAQ4Y"));

    // Bob accepts; a request from Alice comes in and is accepted.
    shell.event(event(("{\"type\":\"friends\",\"event\":{\"type\":\"accepted\",\"key\":\"" + bob +
                       "\",\"name\":\"Bob\",\"added\":5,\"code\":\"BD4VSEETQWVBAQ4Y\"}}").c_str()));
    MHF_CHECK(shell.toast() == "Bob accepted your request" && backend.st["friends"].as_array().size() == 1);
    shell.event(event(("{\"type\":\"friends\",\"event\":{\"type\":\"request\",\"key\":\"" + alice +
                       "\",\"name\":\"Alice\",\"code\":\"EP6KJ9C7W3CFBRC2\"}}").c_str()));
    h.settle(shell, 0.5);
    MHF_CHECK(!h.shown("friends.search.BD4VSEETQWVBAQ4Y"));
    h.shot("friends-request");
    h.click(shell, ("friends.request." + alice + ".accept").c_str());
    MHF_CHECK(backend.calls.back() == "accept " + alice && backend.st["friends"].as_array().size() == 2);

    // Alice plays in a private room: she can be joined. With a server of his own, Bob can be invited.
    backend.st["settings"]["adhocServer"] = "socom.cc";
    Json st;
    st["type"] = "state";
    st["state"] = backend.st;
    shell.event(st);
    shell.event(event(("{\"type\":\"friends\",\"event\":{\"type\":\"presence\",\"key\":\"" + alice +
                       "\",\"presence\":{\"name\":\"Alice\",\"playing\":true,\"game\":\"Freedom Unite\",\"region\":\"Europe\","
                       "\"server\":\"psp.mgn.pub\",\"room\":\"K7QF29XM\",\"seen\":1e12}}}").c_str()));
    shell.event(event(("{\"type\":\"friends\",\"event\":{\"type\":\"presence\",\"key\":\"" + bob +
                       "\",\"presence\":{\"name\":\"Bob\",\"playing\":false,\"game\":\"\",\"region\":\"\","
                       "\"server\":\"\",\"room\":\"\",\"seen\":1e12}}}").c_str()));
    shell.event(event(("{\"type\":\"friends\",\"event\":{\"type\":\"invite\",\"from\":\"" + alice +
                       "\",\"server\":\"psp.mgn.pub\",\"room\":\"K7QF29XM\",\"seen\":1e12}}").c_str()));
    MHF_CHECK(shell.toast() == "Alice invites you to play");
    h.settle(shell, 0.5);
    h.shot("friends");
    MHF_CHECK(h.shown(("friends.row." + alice + ".join").c_str()) && h.shown(("friends.row." + bob + ".invite").c_str()));
    h.click(shell, ("friends.row." + bob + ".invite").c_str());
    MHF_CHECK(backend.calls.back() == "invite " + bob + " socom.cc ");

    // Remove asks first.
    h.click(shell, ("friends.row." + bob + ".more").c_str());
    h.click(shell, ("friends.row." + bob + ".keep").c_str());
    MHF_CHECK(backend.st["friends"].as_array().size() == 2);

    // Joining from the invite: the drawer closes and the game starts in Alice's room.
    h.click(shell, ("friends.invite." + alice + std::to_string(1e12) + ".join").c_str());
    MHF_CHECK(!shell.friends_open() && backend.settings_sent["adhocServer"].as_string() == "psp.mgn.pub" &&
              backend.settings_sent["adhocRoom"].as_string() == "K7QF29XM" && backend.calls.back() == "play mhfu");

    // While the game runs, its Online tab gets the friends; its Invite comes back here.
    shell.event(event(R"({"type":"launch","phase":"running"})"));
    h.frame(shell);
    // Two friends, then the player's code for its Friends tab.
    const auto &written = backend.game_friends.as_array();
    MHF_CHECK(backend.synced_status["playing"].as_bool() && written.size() == 3);
    MHF_CHECK(written.size() == 3 && written[2]["kind"].as_string() == "me" && written[2]["code"].as_string() == "ABCD-EFGH-JKMN-PQRS");
    shell.event(event(("{\"type\":\"gameFriend\",\"action\":\"invite\",\"key\":\"" + bob + "\"}").c_str()));
    MHF_CHECK(backend.calls.back() == "invite " + bob + " psp.mgn.pub K7QF29XM");

    // The game's Friends tab: a request shows there and is answered from it; a code is added; the add window opens.
    const std::string carol(64, 'c');
    shell.event(event(("{\"type\":\"friends\",\"event\":{\"type\":\"request\",\"key\":\"" + carol +
                       "\",\"name\":\"Carol\",\"code\":\"PEPXM27Q92JR4R1V\"}}").c_str()));
    h.frame(shell);
    MHF_CHECK(std::any_of(backend.game_friends.as_array().begin(), backend.game_friends.as_array().end(), [&](const Json &e) {
        return e["kind"].as_string() == "request" && e["key"].as_string() == carol && e["name"].as_string() == "Carol";
    }));
    shell.event(event(("{\"type\":\"gameFriend\",\"action\":\"accept\",\"key\":\"" + carol + "\"}").c_str()));
    MHF_CHECK(backend.calls.back() == "accept " + carol && backend.st["friends"].as_array().size() == 3);
    shell.event(event(R"({"type":"gameFriend","action":"add","key":"EP6KJ9C7W3CFBRC2"})"));
    MHF_CHECK(backend.calls.back() == "add EP6KJ9C7W3CFBRC2");
    shell.event(event(R"({"type":"gameFriend","action":"open","key":"-"})"));
    MHF_CHECK(backend.calls.back() == "add window");
    h.frame(shell);
    const Json *me = nullptr;
    for (const Json &e : backend.game_friends.as_array()) {
        if (e["kind"].as_string() == "me") me = &e;
    }
    MHF_CHECK(me != nullptr && (*me)["addUntil"].as_number() == 1.0e9 + 600);
    shell.event(event(("{\"type\":\"gameFriend\",\"action\":\"remove\",\"key\":\"" + carol + "\"}").c_str()));
    MHF_CHECK(backend.st["friends"].as_array().size() == 2);
    shell.back();
    MHF_CHECK(!shell.friends_open());
}

// Touch and the scrollbar: a finger that moves scrolls the page instead of pressing what it started on, a flick goes on
// scrolling, a tap still clicks; the thin scrollbar's thumb drags the page.
void test_touch_scroll() {
    FakeBackend backend;
    ui::Shell shell(backend);
    Harness h;
    h.height = 600;
    h.settle(shell);
    h.click(shell, "rail.settings");
    h.settle(shell);
    const auto top = [&] { return h.u.rect_of(ui::Ui::id_of("settings.name")).y; };
    const float y0 = top();
    MHF_CHECK(h.shown("main.scrollbar"));

    // A slow drag up of 200 px, starting on the name field: the page follows the finger, nothing is pressed.
    const std::size_t calls = backend.calls.size();
    const ui::Rect name = h.u.rect_of(ui::Ui::id_of("settings.name"));
    float x = name.x + 20, y = name.y + name.h / 2;
    h.u.input_at(h.now);
    h.u.pointer_down(x, y, true);
    for (int i = 1; i <= 20; ++i) {
        h.u.input_at(h.now + 0.02);
        h.u.pointer_move(x, y - 10.0f * i, true);
        h.frame(shell, 0.02);
    }
    h.frame(shell, 0.3); // held still: no flick
    h.u.input_at(h.now);
    h.u.pointer_up(x, y - 200, true);
    h.settle(shell, 0.3);
    const float y1 = top();
    MHF_CHECK(std::abs((y0 - y1) - 190) < 1); // the first 10 px only told a scroll from a tap
    MHF_CHECK(backend.calls.size() == calls && !h.u.state(ui::Ui::id_of("settings.name")).active);

    // A quick flick back down: it goes on after the finger lifts, further than the finger went.
    y = 300;
    h.u.input_at(h.now);
    h.u.pointer_down(x, y, true);
    for (int i = 1; i <= 4; ++i) {
        h.u.input_at(h.now + 0.01);
        h.u.pointer_move(x, y + 15.0f * i, true);
        h.frame(shell, 0.01);
    }
    h.u.input_at(h.now);
    h.u.pointer_up(x, y + 60, true);
    MHF_CHECK(h.u.panning());
    h.settle(shell, 2);
    MHF_CHECK(!h.u.panning() && top() - y1 > 100);

    // The scrollbar's thumb, dragged by the mouse 40 px down, scrolls the page further than that; the thumb is not
    // focused, and it is no stop for the keys or a screen reader.
    h.settle(shell);
    const float y2 = top();
    const ui::Rect thumb = h.u.rect_of(ui::Ui::id_of("main.scrollbar"));
    h.u.pointer_down(thumb.x + thumb.w / 2, thumb.y + 4);
    h.u.pointer_move(thumb.x + thumb.w / 2, thumb.y + 44);
    h.u.pointer_up(thumb.x + thumb.w / 2, thumb.y + 44);
    h.frame(shell);
    MHF_CHECK(y2 - top() > 40 && h.u.focused() != ui::Ui::id_of("main.scrollbar"));
    for (const auto &n : h.u.nodes()) MHF_CHECK(n.id != ui::Ui::id_of("main.scrollbar"));
    h.shot("settings-scrolled");
}

// Screen readers (access.cpp): what Ui::nodes() gives AccessKit, and its actions.
const ui::Ui::Node *node(const std::vector<ui::Ui::Node> &nodes, ui::Role role, const std::string &name) {
    for (const auto &n : nodes) {
        if (n.access.role == role && n.access.name == name) return &n;
    }
    std::fprintf(stderr, "no node: %s\n", name.c_str());
    return nullptr;
}

void test_access() {
    FakeBackend backend;
    backend.st["games"] = Json(Json::Array{parse(kGame)});
    backend.st["friends"] = Json(Json::Array{});
    backend.st["blocked"] = Json(Json::Array{});
    backend.st["settings"]["friendRelays"] = parse(R"(["wss://relay.example"])");
    ui::Shell shell(backend);
    Harness h;
    h.height = 1400;
    h.settle(shell);
    h.click(shell, "home.settings");
    h.settle(shell);
    auto nodes = h.u.nodes();
    // The rail's tabs and the page's tabs, the current one selected; a radio named by its option, grouped by its row.
    const auto *home = node(nodes, ui::Role::Tab, "Home");
    const auto *graphics = node(nodes, ui::Role::Tab, "Graphics");
    MHF_CHECK(home && home->access.checked == 0 && home->click);
    MHF_CHECK(graphics && graphics->access.checked == 1);
    const auto *ultra = node(nodes, ui::Role::Radio, "Ultra");
    MHF_CHECK(ultra && !ultra->access.description.empty());
    MHF_CHECK(node(nodes, ui::Role::Button, "Your profile") != nullptr);

    // Pressing a tab the way a reader does: it is focused and acts.
    const auto *display = node(nodes, ui::Role::Tab, "Display");
    MHF_CHECK(display != nullptr);
    const auto display_id = display ? display->id : decltype(display->id){}; // nodes is replaced below
    if (display) h.u.press(display_id);
    h.settle(shell);
    MHF_CHECK(shell.game_tab() == ui::GameTab::Display);
    nodes = h.u.nodes();
    // A switch takes the name of its settings row.
    const auto *full = node(nodes, ui::Role::Switch, "Fullscreen");
    MHF_CHECK(full && full->access.checked >= 0 && full->click);
    if (display) MHF_CHECK(h.u.focused() == display_id);

    // A slider: its value, range and step, and the reader's increment and decrement.
    if (const auto *audio = node(nodes, ui::Role::Tab, "Audio")) h.u.press(audio->id);
    h.settle(shell);
    nodes = h.u.nodes();
    const auto *music = node(nodes, ui::Role::Slider, "Music");
    MHF_CHECK(music && music->steps && music->access.value == "100" && music->access.number == 100 &&
              music->access.min == 0 && music->access.max == 100 && music->access.step == 1);
    if (music) h.u.step_id(music->id, -1);
    MHF_CHECK(backend.settings_sent["musicVolume"].as_number() == 99);

    // The Friends drawer traps the focus: only its controls are read. Its field takes text from the reader.
    h.click(shell, "top.friends");
    h.settle(shell, 0.6);
    nodes = h.u.nodes();
    MHF_CHECK(node(nodes, ui::Role::Button, "Close") != nullptr);
    MHF_CHECK(node(nodes, ui::Role::Button, "Copy friend code") != nullptr);
    bool page_left = false;
    for (const auto &n : nodes) page_left |= n.access.name == "Your profile" || n.access.name == "Music";
    MHF_CHECK(!page_left);
    const auto *code = node(nodes, ui::Role::TextInput, "Friend code");
    MHF_CHECK(code && code->text && code->text_value.empty());
    if (code) h.u.set_text(code->id, "0v0a-xkba-sjz1-vv98");
    h.frame(shell);
    nodes = h.u.nodes();
    code = node(nodes, ui::Role::TextInput, "Friend code");
    MHF_CHECK(code && code->text_value == "0v0a-xkba-sjz1-vv98");
}

int main() {
    test_add_copy();
    test_play();
    test_frame();
    test_rooms();
    test_update();
    test_library();
    test_settings();
    test_game_settings();
    test_controls();
    test_friends();
    test_touch_scroll();
    test_access();
    return mhf::test::finish("launcher_shell");
}
