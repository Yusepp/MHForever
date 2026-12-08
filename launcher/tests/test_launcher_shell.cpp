// The native launcher's frame and Home (launcher/native/ui/shell.hpp) over a fake launcher: what the service's events
// show, what the buttons ask for, and what Back closes. Synthetic state only (no game data).

#include "check.hpp"
#include "shell.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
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
    Json select_game(const std::string &disc) override {
        st["selectedDisc"] = disc;
        return st;
    }
    void add_game() override { calls.emplace_back("add_game"); }
    void pick_executable(std::function<void(Json)> done) override { done(st); }
    bool play(const std::string &id) override {
        calls.push_back("play " + id);
        return true;
    }
    void copy_text(const std::string &text) override { calls.push_back("copy " + text); }
    void export_identity(std::function<void(bool)> done) override { done(true); }
    Json update_info() override { return nullptr; }
    Json install_update() override {
        calls.emplace_back("install_update");
        Json r;
        r["started"] = true;
        return r;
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

    void frame(ui::Shell &shell, double step = 1.0 / 30) {
        now += step;
        layout.clear();
        u.begin(now);
        ui::Box root;
        root.width = 1280;
        root.height = 800;
        const int r = layout.add(-1, root);
        shell.build(u, layout, r);
        layout.run({0, 0, 1280, 800});
        u.finish(layout);
        canvas.begin(px, 1280, 800, 1.0f);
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
        std::fprintf(f, "P6\n1280 800\n255\n");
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
    MHF_CHECK(shell.launch_phase() == "failed" && h.shown("launch.close"));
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

} // namespace

int main() {
    test_add_copy();
    test_play();
    test_frame();
    test_rooms();
    test_update();
    return mhf::test::finish("launcher_shell");
}
