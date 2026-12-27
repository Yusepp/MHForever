#pragma once

// The launcher's frame and what it keeps: the rail, the top bar with the profile menu, the
// update bar, the pages and their transitions, the toast, and the overlays for adding a copy, playing and updating.
// The launcher itself is behind a Backend (the Service with the window's dialogs and clipboard; a fake in tests).

#include "anim.hpp"
#include "friends/hub.hpp"
#include "json.hpp"
#include "layout.hpp"
#include "ui.hpp"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <utility>
#include <string>
#include <vector>

namespace mhf::launcher::ui {

using launcher::Json;

// What the pages ask of the launcher: service.hpp's requests, and the dialogs that come before some of them.
// Replies are the bridge's JSON shapes; `done` callbacks run on the window's thread.
class Backend : public friends::Port {
public:
    Backend() = default;
    virtual ~Backend() = default;
    Backend(const Backend &) = delete;
    Backend &operator=(const Backend &) = delete;

    [[nodiscard]] virtual Json state() = 0;
    virtual Json set_settings(const Json &partial) = 0;
    virtual Json set_pseudonym(const std::string &name) = 0;
    virtual Json select_game(const std::string &disc_id) = 0;
    // Asks for a disc image, then verifies and adds it (events verify..., then verified or verifyFailed).
    virtual void add_game() = 0;
    // Asks for the decrypted executable (developer builds); `done` gets the state after.
    virtual void pick_executable(std::function<void(Json)> done) = 0;
    // Starts the game (events launch..., then exited or launchFailed); false when busy.
    virtual bool play(const std::string &game_id, bool skip_cloud = false) = 0;
    // Cloud Save: ping server, manual sync check, conflict resolution.
    virtual void cloud_ping(std::function<void(Json)> done) {
        Json r;
        r["ok"] = false;
        r["error"] = "Unsupported";
        done(r);
    }
    virtual void cloud_sync_now(const std::string &game_id, std::function<void(Json)> done) {
        (void)game_id;
        Json r;
        r["ok"] = false;
        r["error"] = "Unsupported";
        done(r);
    }
    virtual void cloud_resolve(const std::string &game_id, const std::string &slot_key, const std::string &choice,
                               bool launch_after, std::function<void(Json)> done) {
        (void)game_id;
        (void)slot_key;
        (void)choice;
        (void)launch_after;
        Json r;
        r["ok"] = false;
        r["error"] = "Unsupported";
        done(r);
    }
    virtual void copy_text(const std::string &text) = 0;
    // Opens the folder `file` is in, with the file selected where the file manager can do that.
    virtual void show_file(const std::string &file) = 0;
    // Asks where, then writes the identity backup; `done` gets whether it was written.
    virtual void export_identity(std::function<void(bool)> done) = 0;
    [[nodiscard]] virtual Json update_info() = 0;
    // Asks GitHub now; `done` gets {status: available (update), upToDate (current) or error (message)}.
    virtual void check_update(std::function<void(Json)> done) = 0;
    // Settings > Storage: asks for a folder (or goes back to the default one with `reset`); `done` gets
    // {picked, copied, error, state}.
    virtual void saves_folder(bool reset, std::function<void(Json)> done) = 0;
    // Milliseconds to connect to an ad hoc server, or null; `done` runs later.
    virtual void probe_server(const std::string &server, std::function<void(Json)> done) = 0;
    // Game settings. Each reply has the state after it.
    virtual Json remove_game(const std::string &id) = 0;
    // `choose`: asks for a .ttf/.otf; otherwise back to the default font. `done` gets {picked, error, state}.
    virtual void text_font(bool choose, std::function<void(Json)> done) = 0;
    // texture_pack's modes (bridge.ts mhf_texturePack); 'review' asks for the pack's folder first.
    virtual void texture_pack(const std::string &mode, std::function<void(Json)> done) = 0;
    virtual Json helixsr(const std::string &mode) = 0;    // install or cancel: {error, state}
    virtual Json cpu_sensor(const std::string &mode) = 0; // install or uninstall: {error, state}
    // Asks for Freedom DX's FDXDAT folder: {picked, error, state}.
    virtual void fdx_data(std::function<void(Json)> done) = 0;
    // Asks for a folder of PSP or PPSSPP saves and lists what can be imported into `game` (SaveScan).
    virtual void scan_saves(const std::string &game, std::function<void(Json)> done) = 0;
    virtual Json import_saves() = 0; // SaveImportResult
    // {started}: false while a game runs or a copy is being added.
    virtual Json install_update() = 0;
    // Friends (friends::Port, hub.hpp): the list is the launcher's, the network runs behind the backend
    // and its events reach Shell::event as {type: "friends", event}.
    // A new private room code: 8 characters of Crockford base32.
    [[nodiscard]] virtual std::string new_room_code() = 0;
};

enum class Screen : std::uint8_t { Home, Library, Settings, Game };
enum class GameTab : std::uint8_t { Display, Graphics, Perf, Gameplay, Controls, Audio, Copy };

// A layer that fades out with what it showed last: `live` is what the state says, `shown` what is drawn.
template <class T> struct Fading {
    std::optional<T> live, shown;
    void set(std::optional<T> v) {
        live = std::move(v);
        if (live) shown = live;
    }
};

class Shell {
public:
    explicit Shell(Backend &backend);

    // A service event (bridge.ts's LauncherEvent), on the window's thread.
    void event(const Json &e);
    // Builds the frame into the window's root box.
    void build(Ui &ui, Layout &layout, int root);
    // B or Escape: closes the topmost layer, or goes back Home.
    void back();
    void say(std::string text);
    void go(Screen screen);
    // Starts on `screen` (the game settings at `tab`) with no transition: the screenshot option --screen.
    void start_at(Screen screen, GameTab tab = GameTab::Graphics);
    // The rail's logo: premultiplied RGBA pixels (the Canvas's format), kept by the shell.
    void set_logo(std::vector<std::uint32_t> pixels, int width, int height);

    void play();
    // What the frame shows, for tests.
    [[nodiscard]] Screen screen() const { return screen_; }
    [[nodiscard]] bool profile_open() const { return profile_open_; }
    [[nodiscard]] bool friends_open() const { return friends_open_; }
    void open_friends();
    [[nodiscard]] const std::string &toast() const { return toast_.text; }
    [[nodiscard]] const Json &state() const { return state_; }
    [[nodiscard]] std::string verify_phase() const { return verify_.live ? verify_.live->phase : ""; }
    [[nodiscard]] std::string launch_phase() const { return launch_.live ? launch_.live->phase : ""; }
    [[nodiscard]] std::string updating_phase() const { return updating_.live ? updating_.live->phase : ""; }
    [[nodiscard]] GameTab game_tab() const { return game_tab_; }
    // The action whose key or pad button is being recorded ('' none).
    [[nodiscard]] const std::string &recording() const { return recording_; }

    struct Verify {
        std::string phase; // reading, hashing, preparing, copying, done, failed
        float progress = 0;
        std::string file, message;
        Json game;
    };
    struct Launch {
        std::string phase; // cloudSync, cloudConflict, cloudOffline, checking, starting, running, exited, crashed, failed
        double started = 0, seconds = 0;
        std::string message;
        std::string report; // crashed, and failed after a crash: the crash report's zip
        std::string what;   // crashed: what happened, in a line
        bool earlier = false; // crashed: found at start, from a run before this one
        std::string game;     // cloudConflict / cloudOffline: game id to resume or retry
        Json conflicts;       // cloudConflict: array of {slotKey, localSize, localTitle, localDetail, remote}
    };
    struct Updating {
        std::string phase; // downloading, verifying, installing, ready, failed
        float progress = 0;
        std::string message;
    };

private:
    struct Toast {
        std::string text;
        int serial = 0;
        double until = 0;
        bool leaving = false;
    };
    // AnimatePresence mode="wait": the old one leaves, then the new one comes.
    struct Swap {
        int shown = 0, target = 0;
        double leaving_since = -1, entered = -1e9;
    };

    // Friends (friends.cpp): the drawer draws hub_.
    void join(const std::string &server, const std::string &room);
    void friends_drawer(Ui &ui, Layout &layout, int parent);
    void friend_cards(Ui &ui, Layout &layout, int parent);
    void friend_code_section(Ui &ui, Layout &layout, int parent);
    void add_by_code(Ui &ui, Layout &layout, int parent);
    void friend_list(Ui &ui, Layout &layout, int parent);
    void friend_row(Ui &ui, Layout &layout, int parent, const Json &f);

    // The parts of the frame (shell.cpp).
    void rail(Ui &ui, Layout &layout, int parent);
    void top_bar(Ui &ui, Layout &layout, int parent);
    void profile_menu(Ui &ui, Layout &layout, int parent);
    void update_bar(Ui &ui, Layout &layout, int parent);
    void page(Ui &ui, Layout &layout, int parent);
    void overlays(Ui &ui, Layout &layout, int parent);
    void verify_overlay(Ui &ui, Layout &layout, int parent, const Verify &v);
    void launch_overlay(Ui &ui, Layout &layout, int parent, const Launch &l);
    void update_overlay(Ui &ui, Layout &layout, int parent, const Updating &u);
    void toast_layer(Ui &ui, Layout &layout, int parent);
    void pad_hint(Ui &ui, Layout &layout, int parent);
    // Home (home.cpp).
    void home(Ui &ui, Layout &layout, int parent);
    void hero(Ui &ui, Layout &layout, int parent, const Json *game);
    void room_card(Ui &ui, Layout &layout, int parent);
    void activity_card(Ui &ui, Layout &layout, int parent);
    // Library (library.cpp).
    void library(Ui &ui, Layout &layout, int parent);
    void game_card(Ui &ui, Layout &layout, int parent, const Json &game, bool selected);
    void add_card(Ui &ui, Layout &layout, int parent, bool first);
    // Settings (settings_page.cpp).
    void settings(Ui &ui, Layout &layout, int parent);
    void online_section(Ui &ui, Layout &layout, int parent);
    void cloud_section(Ui &ui, Layout &layout, int parent);
    // Game settings (game_settings.cpp, controls.cpp).
    void game_settings(Ui &ui, Layout &layout, int parent);
    void game_tabs(Ui &ui, Layout &layout, int parent);
    void display_tab(Ui &ui, Layout &layout, int parent, bool enhanced);
    void graphics_tab(Ui &ui, Layout &layout, int parent);
    void helixsr_rows(Ui &ui, Layout &layout, int parent, int upscaler);
    void texture_pack_rows(Ui &ui, Layout &layout, int parent);
    void perf_tab(Ui &ui, Layout &layout, int parent);
    void kernel_metrics(Ui &ui, Layout &layout, int parent);
    void gameplay_tab(Ui &ui, Layout &layout, int parent, const Json *game, bool enhanced);
    void audio_tab(Ui &ui, Layout &layout, int parent);
    void copy_tab(Ui &ui, Layout &layout, int parent, const Json *game);
    void import_saves(Ui &ui, Layout &layout, int parent, const Json *game);
    void controls_tab(Ui &ui, Layout &layout, int parent);
    void keyboard_rows(Ui &ui, Layout &layout, int parent);
    void pad_rows(Ui &ui, Layout &layout, int parent);
    // A switch, a choice of several or a percent slider for one setting, in its row.
    void toggle_row(Ui &ui, Layout &layout, int parent, const std::string &key, std::string label, std::string help,
                    bool fallback = false);
    void choice_row(Ui &ui, Layout &layout, int parent, const std::string &key, std::string label, std::string help,
                    const std::vector<std::pair<Json, std::string>> &choices, const Json &fallback, bool hide_pill = false,
                    bool disabled = false);
    void percent_row(Ui &ui, Layout &layout, int parent, const std::string &key, std::string label, std::string help,
                     float min, float max, float step, float fallback);
    void set_setting(const std::string &key, Json value);
    // rise(delay): a page's part comes up from 18 px below as it fades in, 0.6 s after the page opened plus `delay`
    // (the blur is not drawn).
    void rise(Layout &layout, int box, double delay) const;

    // Actions.
    void set_settings(const Json &partial);
    void add_copy();
    void locate_executable();
    void install_update();
    void copy_code();

    // The copy Home, Settings and Play work on (bridge.ts, selectedGame); nullptr when there is none.
    [[nodiscard]] const Json *selected_game() const;
    // How far a timed transition from `since` is (0..1, eased), keeping the frames coming until it is done.
    [[nodiscard]] float timed(double since, double duration, const CubicBezier &curve, double delay = 0) const;
    [[nodiscard]] bool narrow() const { return width_ <= 720; }

    Backend &backend_;
    Json state_;
    Json update_; // UpdateInfo, or null
    Screen screen_ = Screen::Home;
    bool profile_open_ = false;
    Fading<Verify> verify_;
    Fading<Launch> launch_;
    Fading<Updating> updating_;
    double launch_closes_at_ = -1; // exited: the overlay closes by itself
    Toast toast_;
    Swap page_, title_;
    double page_mounted_ = 0; // the page's rise animations run from here
    float scroll_ = 0;
    // Home's room card.
    bool joining_ = false;
    std::string typed_;
    // Settings: what the page keeps while it is open (reset each time it opens).
    double settings_mounted_ = -1;
    std::string name_, name_seen_; // the Name field, and the pseudonym it was last set from
    bool checking_update_ = false;
    std::optional<std::string> update_note_;
    bool custom_open_ = false, measured_ = false;
    std::string custom_, custom_measured_; // the other server typed in, and the last one measured
    std::map<std::string, int> pings_;    // ms, or kMeasuring / kNoAnswer (settings_page.cpp)
    // Cloud Save settings state.
    std::string cloud_url_, cloud_token_, cloud_device_, cloud_status_;
    bool cloud_busy_ = false, cloud_ok_ = false;
    // Game settings: what the page keeps while it is open (reset each time it opens), and the installs and copies that
    // go on after it closes.
    struct Progress {
        float fraction = 0;
        std::string text;
    };
    double game_mounted_ = -1;
    GameTab game_tab_ = GameTab::Graphics;
    GameTab first_tab_ = GameTab::Graphics; // the tab the settings open at
    std::optional<Progress> helixsr_, pack_copy_;
    std::optional<std::string> sensor_busy_;
    bool helixsr_asking_ = false, pack_confirm_ = false;
    Json pack_review_;          // PackReview, or null
    std::string sensor_asking_; // install, uninstall or ''
    Json saves_scan_, saves_done_; // SaveScan and SaveImportResult, or null
    bool saves_busy_ = false;
    bool controls_pad_ = false; // editing the controller's bindings (else the keyboard's)
    std::string recording_, key_notice_;
    // Friends.
    bool friends_open_ = false;
    friends::Hub hub_{backend_, state_, [this](std::string text) { say(std::move(text)); }};
    std::string friend_menu_, add_typed_; // the friend whose Remove is asked; the code typed in
    float drawer_scroll_ = 0;
    // Hero parallax (the pointer over the hero, -0.5..0.5).
    float hero_mx_ = 0, hero_my_ = 0;

    Ui *ui_ = nullptr; // during build
    double now_ = 0;
    float width_ = 0, height_ = 0;
    std::vector<std::uint32_t> logo_;
    int logo_w_ = 0, logo_h_ = 0;
};

} // namespace mhf::launcher::ui
