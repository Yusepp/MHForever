#include "psp_frontend.hpp"

#include "dialog_overlay.hpp"
#include <SDL3/SDL_keyboard.h>
#include <SDL3/SDL_video.h>
#include "backends/vulkan/vk_backend.hpp"
#include "game_overlay_policy.hpp"
#include "graphics_levels.hpp"
#include "perf_monitor.hpp"
#include "base/resolution.hpp"
#include "host/haptics.hpp"
#include "host/keymap.hpp"
#include "host/padmap.hpp"
#include "host/sdl_host.hpp"
#include "net/room_code.hpp"
#include "overlay/menu.hpp"
#include "mhf/psp/dialog.hpp"
#include "mhf/psp/host.hpp"

#include <atomic>
#include <bit>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>

#include <algorithm>
#include <cstring>
#include <array>
#include <cmath>
#include <condition_variable>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <mutex>
#include <optional>
#include <thread>
#include <vector>

namespace mhf::psp {

// The menu's keys from a gamepad: presses, with the repeat of a held direction.
struct MenuPad {
    bool up{}, down{}, left{}, right{}, accept{}, back{}, prev{}, next{};
    std::uint64_t repeat_at_ms[4]{};
};

[[nodiscard]] std::uint64_t steady_ms() noexcept {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

// Where the hunting horn's songs go (overlay/song_panel.hpp): the point (x, y) of the 480x272 canvas that the card's
// point (ax, ay) sits on (0 left or top, 1 right or bottom). The places stay out of the HUD's way at its size
// (gl_backend.cpp, size_hud, where its parts were measured at full size: the health and stamina bars down to y 26, the
// clock and the sharpness down to y 41, up to four name plates from y 54, the minimap's square from x 316, the item bar
// from y 196). Next to the sheet is under the bars, its top left corner right of the horn's note sheet (which ends at x
// 247): a longer language makes the card grow to the right, never over the sheet.
struct SongAnchor {
    float x, y, ax, ay;
};
SongAnchor song_anchor(const overlay::SongSpot &spot, int hud_size) {
    const float s = static_cast<float>(hud_size) / 100.0f;
    switch (spot.place) {
    case overlay::SongPlace::bottom_left: break;
    case overlay::SongPlace::under_names: return {6.0f, 136.0f * s + 6.0f, 0.0f, 0.0f};
    case overlay::SongPlace::top_middle: return {240.0f, 50.0f, 0.5f, 0.0f};
    case overlay::SongPlace::next_to_sheet: return {249.0f, 26.0f * s + 3.0f, 0.0f, 0.0f};
    case overlay::SongPlace::custom: return {static_cast<float>(spot.x), static_cast<float>(spot.y), 0.0f, 0.0f};
    }
    return {6.0f, 266.0f, 0.0f, 1.0f};
}

struct Frontend::Impl {
    host::SdlHost host;
    void publish_window_pixels(int width, int height) {
        auto *window = static_cast<SDL_Window *>(host.window_handle());
        if (!gpu || !window) return;
        const auto flags = SDL_GetWindowFlags(window);
        const auto pixels = width > 0 && height > 0 && (flags & SDL_WINDOW_MINIMIZED) == 0
                                ? (static_cast<std::uint64_t>(width) << 32u) | static_cast<std::uint32_t>(height)
                                : 0u;
        live.window_pixels.store(pixels, std::memory_order_relaxed);
    }
    std::vector<std::uint32_t> frame = std::vector<std::uint32_t>(480 * 272);
    std::uint64_t last_vblank{};
    std::uint64_t last_audio_us{};
    double audio_owed{};        // frames of real time not yet handed to the device (keeps the fraction of a frame)
    bool audio_primed{};
    // MHF_AUDIO_LOG=1: how well the output device is fed (why the sound may click), printed every 5 s.
    struct AudioStats {
        std::uint64_t polls{}, empty{}, lost_us{}, longest_gap_us{}, dropped{}, min_queued{~0ull}, sum_queued{};
        std::uint64_t last_print_us{};
    } audio_stats;
    // The in-game menu (docs/07-launcher-ux.md section 3c): Escape (or the guide button) opens it over the running game.
    overlay::Menu menu;
    bool menu_shots_done = false; // MHF_MENU_SHOTS
    std::unique_ptr<overlay::MenuRenderer> menu_renderer; // worker thread (GL path) or the emulation thread (software)
    std::optional<overlay::MenuView> menu_pending;        // for the worker (guarded by dialog_mutex)
    int overlay_pixel_w{1920}, overlay_pixel_h{1088};    // the size the menu and the dialogs are shown at (dialog_mutex)
    std::atomic<bool> menu_open{false};
    bool menu_confirming_quit{};
    bool snap_key_down{false};
    bool mark_key_down{false};
    unsigned marks{0};
    std::unique_ptr<overlay::MenuRenderer> menu_layouter; // the mouse needs to know where everything is drawn
    bool menu_requested{};
    bool guide_down{};
    std::string menu_key{"Escape"};
    std::string menu_pad_binding{"start+back"};
    // The open menu between polls (step_menu).
    std::chrono::steady_clock::time_point menu_started;
    overlay::MenuLayout menu_layout;
    std::uint64_t menu_layout_version{~0ull}, menu_shown_version{~0ull};
    int menu_dragging{-1}, menu_pointer_row{-1};
    // Touch and the scroll bar in the menu (step_menu): a finger taps a row when it lifts, but once it moves it scrolls
    // the rows, and a flick goes on scrolling and slows down. Positions are the menu's logical units.
    struct MenuTouch {
        bool down = false, panning = false, on_bar = false;
        float down_x = 0, down_y = 0, last_y = 0;
        double last_time = 0; // the last move's time (MouseEvent::time)
        float speed = 0;      // the flick: logical units a second, positive down
        std::chrono::steady_clock::time_point fling_at;
    } menu_touch;
    bool menu_bar_dragging{}; // the scroll bar's thumb is held
    float menu_bar_y{};       // where the pointer holding it was
    MenuPad menu_pad;
    std::vector<std::uint32_t> soft_menu; // software path: the menu's picture, 480x272
    double music_volume{100}, sfx_volume{100};
    bool fine_volume = false;
    host::KeyBindings keys; // what the Controls tab edits; the host reads them on every poll
    host::PadBindings pad;
    int capture_id{};       // the Controls row waiting for a key or a button, 0 when none
    std::filesystem::path controls_file; // where a change is written for the launcher (empty: not at all)
    // Friends in the Online tab, as the launcher writes them (friends_file) and what the player does with them
    // (friend_actions_file); empty: no friends shown.
    struct Friend {
        bool invite{};       // an invite from this friend, else the friend and where they are
        std::string key, name, state, server, room;
    };
    std::filesystem::path friends_file, friend_actions_file;
    std::vector<Friend> friends;
    // The Friends section (the launcher's drawer, in the game): the player's code and whether friends can add them now
    // (`me`, known once the launcher writes it), requests to be friends, and the codes the player is looking for.
    struct Me {
        bool known{};
        std::string code;      // 16 characters
        std::int64_t add_until{}; // Unix seconds: "Let friends add me" lasts until then; 0 off
        int relays{};          // relays connected
    };
    struct Request {
        std::string key, code, name;
    };
    struct Search {
        std::string code, state; // "searching", "sent" or "notfound"
    };
    Me me;
    std::vector<Request> requests;
    std::vector<Search> searches;
    std::string friend_typed;    // the Friends section's code field
    int typing_field{};          // the field the keyboard types into: kJoinRoom or kAddFriend
    std::string friend_removing; // the friend whose row asks "Remove?"
    std::string friends_note;    // what the last action in the Friends section did
    bool friends_expanded{}; // the Online tab shows every friend online, not five
    // Friends invited lately (by key): their row says so and its button waits, so one invite goes out per press.
    std::map<std::string, std::chrono::steady_clock::time_point> invited;
    // The hall the game is in (Runtime::adhoc_hall), looked at once a second while the menu is open, and the player's name.
    Runtime::AdhocHall hall;
    std::chrono::steady_clock::time_point last_network_warning{};
    std::map<std::string_view, int> relay_times;
    std::atomic<bool> relay_check_done{false};
    std::string nickname;
    std::chrono::steady_clock::time_point hall_looked{};
    std::filesystem::file_time_type friends_time{};
    std::chrono::steady_clock::time_point friends_looked{};
    // The Online tab (docs/14-rooms-and-friends.md section 3.4): the private room, read from the runtime when the menu
    // opens. `last_room` brings a code back when the player returns to private halls.
    bool online{}, room_known{};
    bool can_go_online{}; // the game has ad hoc play (its product code): the Online tab is shown, offline too
    std::string room, last_room, room_note, server;
    // Whose room is whose, as far as this session knows: the codes the player made are theirs on any server (nobody
    // else has them); a friend's room is theirs only on the server it was joined on (room_key), as elsewhere the same
    // code is another room, without them.
    std::set<std::string> own_rooms;
    std::map<std::string, std::string> friend_rooms;
    // Joining a friend's room: the code as typed (keyboard) or picked (the code keyboard, for controllers).
    std::string code_typed;
    bool code_typing{}, code_keyboard{}; // the keyboard types into the code field; the on-screen one is up (controller)
    bool menu_pad_used{}; // the last key came from a controller: its hints, and the code keyboard for typing
    std::string title;
    LiveSettings live; // what the menu changes while the game runs
    bool open{};
    bool gpu{};
    std::optional<GraphicsBackend> requested_backend;
    GraphicsBackend backend{GraphicsBackend::Vulkan};
    int render_scale{4};
    bool smooth_textures{};
    int target_fps{0};
    int frame_gen{0}; // 0 = Off, 2..4 = x2..x4
    bool frame_gen_known{};
    // The performance overlay: where (LiveSettings::perf.corner, 0 while off) and how it shows. Runs while on and the
    // GPU renderer draws.
    PerfMonitor::Style perf_style;
    bool perf_known{}; // from the launcher or the Display tab: the controls file keeps it
    std::atomic<int> gpu_state{0};
    // System dialogs drawn over the game. Drawing one takes a few tens of milliseconds at 4x, so a worker thread
    // does it; the emulation thread only hands over the latest view.
    std::unique_ptr<DialogOverlay> dialogs;
    OverlayImage overlay;                    // GL path (GE thread reads it)
    std::mutex soft_mutex;
    std::vector<std::uint32_t> soft_overlay; // software path, 480x272
    std::uint64_t dialog_version{~0ull};
    std::atomic<bool> dialog_visible{false};
    std::mutex dialog_mutex;
    std::condition_variable dialog_cv;
    std::optional<DialogView> dialog_pending;
    // A notice over the game (friends who came into the player's room or left it), drawn by the worker: a title and a
    // line, or an empty title to take it down; shown for a few seconds while no menu or system dialog is up.
    struct Notice {
        std::string title, detail;
    };
    std::optional<Notice> notice_pending;
    std::chrono::steady_clock::time_point notice_until{};
    bool notice_shown{};
    std::vector<std::string> in_my_room; // the keys of the friends playing in the player's room, last time looked
    // The hunting horn's songs (set_song_panel), drawn by the worker at the player's place while the quest HUD is up.
    // Only the newest matters: `songs` from the host, `songs_shown` what the worker was last asked to show (std::nullopt:
    // nothing), `songs_pending` the worker's next job (an empty view takes them down).
    struct SongsView {
        overlay::SongPanel panel;
        std::optional<overlay::HudBar> bar;
        overlay::SongSpot spot;
        int hud_size{}, width{}, height{};
        bool placing{};
        float aspect{}; // widescreen: the stretched picture's shape (0: the PSP's)
        bool operator==(const SongsView &) const = default;
    };
    std::optional<overlay::SongSpot> song_spot; // where the player wants them (std::nullopt: the songs are off)
    bool songs_offered{}; // offer_songs: the Game tab turns them on and off
    bool songs_on{true};  // and they are on
    std::vector<Frontend::GameOption> game_options; // add_game_option: the QoL tab's options of the game
    std::vector<Frontend::GameAction> game_actions; // add_game_action: interactive rows in the QoL tab
    std::mutex haptics_mutex;
    host::HapticsMixer haptics;
    std::atomic<int> rumble_level{2}; // 0=Off, 1=Low, 2=Medium, 3=High
    std::atomic<bool> haptics_pending{false};
    bool rumble_active{};
    bool rumble_menu_was_open{};
    std::uint64_t last_rumble_ms{};
    std::optional<PerfMonitor::Style> last_perf_style;
    std::string qol_note;                           // transient feedback line shown in the QoL tab subtitle
    std::function<bool()> mouse_look;               // set_mouse_look
    bool hud_size_changed{}; // the Display tab changed the HUD's size: the controls file keeps it
    bool scale_changed{};    // the Display tab changed internal resolution: the controls file keeps it
    bool fullscreen_changed{}; // the Display tab changed fullscreen: the controls file keeps it
    bool smooth_changed{};   // the Graphics tab changed texture smoothing: the controls file keeps it
    bool widescreen_known{}; // widescreen came from the launcher or the Display tab changed it: the controls file keeps it
    bool pack_filter_changed{}; // the Graphics tab changed the texture pack's mipmaps or anisotropic filtering: kept too
    bool shadows_known{}; // the old projected shadows' settings came from the launcher: the controls file keeps them
    bool vulkan_lighting_known{}; // enhanced Vulkan lighting or its per-effect toggles came from the launcher or Vulkan tab
    // The game supports it (it called set_widescreen: camera hooks): only then does the Display tab offer it. A game
    // without them (Freedom) would get a stretched picture.
    bool widescreen_offered{};
    bool game_hint_input_latched = false;
    std::optional<overlay::HudBar> hud_bar;
    bool hud_bar_published{}; // overlay.mutex; relevant only while the quest overlay owns the picture
    std::string game_hint;
    std::vector<overlay::HintSprite> game_hint_sprites;
    std::optional<overlay::SongPanel> songs;
    std::optional<overlay::SongPanel> songs_seen; // the last songs the host gave, for moving them from the menu
    // Moving the songs (the Game tab's "Move them anywhere"): where the card's top left corner is now, and the mouse's
    // grip on it while a button is held.
    std::atomic<bool> song_placing{false};
    bool song_placing_requested{};
    float song_x{}, song_y{}, song_grip_x{}, song_grip_y{};
    bool song_dragging{};
    MenuPad song_pad;
    std::chrono::steady_clock::time_point song_placing_started;
    std::optional<SongsView> songs_shown;
    std::optional<std::optional<SongsView>> songs_pending; // dialog_mutex
    std::chrono::steady_clock::time_point quest_hud_seen{};
    std::chrono::steady_clock::time_point songs_last_check{};
    std::vector<std::int16_t> audio_mix_buf_;
    // Whose picture the overlay holds (written with overlay.mutex held): the songs give way to everything else and only
    // ever take down their own picture.
    std::shared_ptr<const std::vector<std::uint32_t>> game_image, game_image_shown;
    int game_image_w = 480, game_image_h = 272;
    std::vector<std::uint32_t> songs_pixels; // protected by overlay.mutex
    int songs_w = 0, songs_h = 0;
    float songs_aspect = 0.0f;
    bool songs_active = false;
    std::atomic<bool> game_input_suppressed{false};
    std::atomic<std::uint32_t> game_button_clear{0};
    std::atomic<std::uint32_t> game_button_force{0};
    std::atomic<bool> game_text_input{false};
    std::mutex game_key_mutex;
    std::vector<Frontend::GameTextEvent> game_key_events;
    std::atomic<std::uint32_t> raw_buttons{0};
    mutable std::mutex raw_state_mutex;
    ControllerState raw_state;
    using OverlayOwner = mhf::psp::OverlayOwner;
    std::atomic<OverlayOwner> overlay_owner{OverlayOwner::none};
    bool dialog_stop{};
    std::filesystem::path font_directory;

    // Premultiplied-alpha Porter-Duff src-over composite of `src` onto `dst` (centered 16:9 if sizes differ).
    static void composite_over(std::vector<std::uint32_t> &dst, int dw, int dh,
                               const std::vector<std::uint32_t> &src, int sw, int sh) {
        if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
        auto blend_px = [](std::uint32_t &d, std::uint32_t s) {
            if (s == 0u) return;
            const std::uint32_t sa = s >> 24u;
            if (sa == 255u || d == 0u) {
                d = s;
                return;
            }
            const std::uint32_t inv = 255u - sa;
            const std::uint32_t dr = d & 0xFFu, dg = (d >> 8u) & 0xFFu, db = (d >> 16u) & 0xFFu, da = d >> 24u;
            const std::uint32_t sr = s & 0xFFu, sg = (s >> 8u) & 0xFFu, sb = (s >> 16u) & 0xFFu;
            const std::uint32_t r = std::min<std::uint32_t>(255u, sr + (dr * inv + 127u) / 255u);
            const std::uint32_t g = std::min<std::uint32_t>(255u, sg + (dg * inv + 127u) / 255u);
            const std::uint32_t b = std::min<std::uint32_t>(255u, sb + (db * inv + 127u) / 255u);
            const std::uint32_t a = std::min<std::uint32_t>(255u, sa + (da * inv + 127u) / 255u);
            d = r | (g << 8u) | (b << 16u) | (a << 24u);
        };
        if (dw == sw && dh == sh) {
            const std::size_t n = std::min(dst.size(), src.size());
            for (std::size_t i = 0; i < n; ++i) blend_px(dst[i], src[i]);
            return;
        }
        // Fit 480:272 source centered inside destination (handles widescreen overlays cleanly).
        const int fit_w = std::min(dw, dh * 480 / 272);
        const int fit_h = std::max(1, fit_w * 272 / 480);
        const int ox = (dw - fit_w) / 2;
        const int oy = (dh - fit_h) / 2;
        for (int y = 0; y < fit_h; ++y) {
            const int sy = std::min(sh - 1, (y * sh) / fit_h);
            const int dy = oy + y;
            if (dy < 0 || dy >= dh) continue;
            const std::size_t srow = static_cast<std::size_t>(sy) * static_cast<std::size_t>(sw);
            const std::size_t drow = static_cast<std::size_t>(dy) * static_cast<std::size_t>(dw);
            for (int x = 0; x < fit_w; ++x) {
                const int sx = std::min(sw - 1, (x * sw) / fit_w);
                const std::uint32_t s = src[srow + static_cast<std::size_t>(sx)];
                if (s == 0u) continue;
                const int dx = ox + x;
                if (dx >= 0 && dx < dw) blend_px(dst[drow + static_cast<std::size_t>(dx)], s);
            }
        }
    }

    // Publishes the combined songs/HUD-bar + game_image overlay; caller holds overlay.mutex.
    void publish_quest_and_game_locked() {
        const bool have_game = game_image != nullptr && !song_placing;
        if (songs_active) {
            overlay.pixels = songs_pixels;
            if (have_game) {
                composite_over(overlay.pixels, songs_w, songs_h, *game_image, game_image_w, game_image_h);
                game_image_shown = game_image;
            } else {
                game_image_shown.reset();
            }
            overlay.width = songs_w;
            overlay.height = songs_h;
            overlay.aspect = songs_aspect;
            overlay.visible = true;
            overlay_owner = OverlayOwner::songs;
            ++overlay.generation;
        } else if (have_game) {
            overlay.pixels = *game_image;
            overlay.width = game_image_w;
            overlay.height = game_image_h;
            overlay.aspect = 0.0f;
            overlay.visible = true;
            overlay_owner = OverlayOwner::game;
            game_image_shown = game_image;
            ++overlay.generation;
        } else {
            overlay.pixels.clear();
            overlay.width = 0;
            overlay.height = 0;
            overlay.aspect = 0.0f;
            overlay.visible = false;
            overlay_owner = OverlayOwner::none;
            game_image_shown.reset();
            ++overlay.generation;
        }
    }

    void dialog_worker() {
        std::vector<std::uint32_t> worker_pixels;
        for (;;) {
            DialogView view;
            std::optional<overlay::MenuView> menu_view;
            {
                std::unique_lock lock(dialog_mutex);
                dialog_cv.wait(lock, [&] {
                    return dialog_stop || dialog_pending.has_value() || menu_pending.has_value() || notice_pending.has_value() ||
                           songs_pending.has_value();
                });
                if (dialog_stop) return;
                if (notice_pending && !menu_pending && !dialog_pending) {
                    const Notice notice = std::move(*notice_pending);
                    notice_pending.reset();
                    const int width = overlay_pixel_w, height = overlay_pixel_h;
                    lock.unlock();
                    worker_pixels.clear();
                    if (!notice.title.empty()) {
                        if (!menu_renderer) menu_renderer = std::make_unique<overlay::MenuRenderer>(font_directory);
                        menu_renderer->render_notice(notice.title, notice.detail, width, height, worker_pixels);
                    }
                    std::lock_guard overlay_lock(overlay.mutex);
                    // A menu or a dialog that came meanwhile keeps the screen, and taking the notice down leaves
                    // whatever replaced it.
                    const bool down = notice.title.empty();
                    if (menu_open || dialog_visible) continue;
                    if (down) {
                        if (overlay_owner == OverlayOwner::notice) publish_quest_and_game_locked();
                    } else {
                        std::swap(overlay.pixels, worker_pixels);
                        overlay.width = width;
                        overlay.aspect = 0.0f;
                        overlay.height = height;
                        overlay.visible = true;
                        overlay_owner = OverlayOwner::notice;
                        ++overlay.generation;
                    }
                    continue;
                }
                if (songs_pending && !menu_pending && !dialog_pending) {
                    const std::optional<SongsView> songs_view = std::move(*songs_pending);
                    songs_pending.reset();
                    lock.unlock();
                    worker_pixels.clear();
                    if (songs_view) {
                        if (!menu_renderer) menu_renderer = std::make_unique<overlay::MenuRenderer>(font_directory);
                        SongAnchor a = song_anchor(songs_view->spot, songs_view->hud_size);
                        // Widescreen: the canvas is wider than 480. The spots by the HUD keep their distance from the left
                        // edge (the HUD moved there); the middle and the player's own spot move with the middle.
                        const auto place = songs_view->spot.place;
                        if (songs_view->aspect > 0.0f && (place == overlay::SongPlace::top_middle || place == overlay::SongPlace::custom)) {
                            a.x += (272.0f * songs_view->aspect - 480.0f) * 0.5f;
                        }
                        menu_renderer->render_song_panel(songs_view->panel, a.x, a.y, a.ax, a.ay, songs_view->width, songs_view->height,
                                                         worker_pixels, songs_view->placing,
                                                         songs_view->bar ? &*songs_view->bar : nullptr,
                                                         static_cast<float>(songs_view->hud_size) / 100.0f);
                    }
                    std::lock_guard overlay_lock(overlay.mutex);
                    std::swap(songs_pixels, worker_pixels);
                    songs_w = songs_view ? songs_view->width : 0;
                    songs_h = songs_view ? songs_view->height : 0;
                    songs_aspect = songs_view ? songs_view->aspect : 0.0f;
                    songs_active = songs_view.has_value();
                    hud_bar_published = songs_view && songs_view->bar.has_value();
                    const bool free = overlay_owner == OverlayOwner::none || overlay_owner == OverlayOwner::songs ||
                                      overlay_owner == OverlayOwner::game;
                    if (!menu_open && !dialog_visible && free) {
                        publish_quest_and_game_locked();
                    }
                    continue;
                }
                if (menu_pending) { // the menu first: it covers the game
                    menu_view = std::move(menu_pending);
                    menu_pending.reset();
                } else {
                    view = std::move(*dialog_pending);
                    dialog_pending.reset();
                }
            }
            if (menu_view) {
                if (!menu_renderer) menu_renderer = std::make_unique<overlay::MenuRenderer>(font_directory);
                int width = 1920, height = 1088;
                {
                    std::lock_guard lock(dialog_mutex);
                    width = overlay_pixel_w;
                    height = overlay_pixel_h;
                }
                worker_pixels.clear();
                menu_renderer->render(*menu_view, width, height, worker_pixels, false);
                std::lock_guard lock(overlay.mutex);
                if (menu_open) { // the menu may have been closed while this was drawn
                    std::swap(overlay.pixels, worker_pixels);
                    overlay.width = width;
                    overlay.aspect = 0.0f;
                    overlay.height = height;
                    if (!overlay.visible) overlay.visible = true;
                    overlay_owner = OverlayOwner::menu;
                    ++overlay.generation;
                }
                continue;
            }
            if (!dialogs) dialogs = std::make_unique<DialogOverlay>(font_directory);
            const bool visible = view.kind != DialogView::Kind::None;
            if (gpu_state == 1) {
                int width = 1920, height = 1088; // the size it is shown at: not stretched, so sharp
                {
                    std::lock_guard lock(dialog_mutex);
                    width = overlay_pixel_w;
                    height = overlay_pixel_h;
                }
                worker_pixels.clear();
                if (visible) dialogs->render(view, width, height, worker_pixels);
                std::lock_guard lock(overlay.mutex);
                // The worker may finish after a menu opened or the dialog changed.
                if (menu_open || visible != dialog_visible) continue;
                if (!visible) {
                    if (overlay_owner == OverlayOwner::dialog) publish_quest_and_game_locked();
                    continue;
                }
                std::swap(overlay.pixels, worker_pixels);
                overlay.width = width;
                overlay.aspect = 0.0f;
                overlay.height = height;
                overlay.visible = true;
                overlay_owner = OverlayOwner::dialog;
                ++overlay.generation;
            } else {
                std::vector<std::uint32_t> pixels;
                if (visible) dialogs->render(view, 1, pixels);
                std::lock_guard lock(soft_mutex);
                soft_overlay = std::move(pixels);
            }
        }
    }
    void ensure_dialog_thread(const Runtime &rt) {
        if (font_directory.empty()) font_directory = rt.options().font_directory;
        if (!dialog_thread.joinable()) dialog_thread = std::jthread([this] { dialog_worker(); });
    }
    Runtime *runtime{};
    std::optional<PerfMonitor> perf_monitor; // after `live`, which it uses
    std::jthread relay_check;
    std::jthread dialog_thread; // last: reads dialog_mutex, menu_renderer and overlay
};

Frontend::Frontend() : impl_(std::make_unique<Impl>()) {}
Frontend::~Frontend() {
    if (impl_->dialog_thread.joinable()) {
        {
            std::lock_guard lock(impl_->dialog_mutex);
            impl_->dialog_stop = true;
        }
        impl_->dialog_cv.notify_all();
        impl_->dialog_thread.join();
    }
    // Clear the host poll callback before tearing down `impl_` so Runtime never dereferences a dangling `Impl*`.
    if (impl_->runtime != nullptr) {
        impl_->runtime->kernel_host_poll({});
        if (impl_->gpu) stop_gpu_backend(*impl_->runtime);
    }
}

void Frontend::set_graphics_backend(GraphicsBackend backend) { impl_->requested_backend = backend; }

bool Frontend::open(const char *title, bool hidden, int scale, bool gpu, int render_scale, bool fullscreen,
                    bool smooth_textures, int target_fps) {
    const GraphicsBackend chosen =
        impl_->requested_backend.value_or(gpu ? GraphicsBackend::Vulkan : GraphicsBackend::Software);
    host::HostOptions o;
    o.title = title;
    o.hidden = hidden;
    o.scale = scale;
    o.graphics_api = chosen == GraphicsBackend::Vulkan ? host::GraphicsApi::Vulkan : host::GraphicsApi::Software;
    impl_->backend = chosen;
    impl_->gpu = (chosen != GraphicsBackend::Software);
    impl_->render_scale = render_scale;
    impl_->smooth_textures = smooth_textures;
    impl_->target_fps = target_fps;
    impl_->live.frame_gen.store(impl_->frame_gen, std::memory_order_relaxed);
    impl_->title = title;
    impl_->open = impl_->host.open(o);
    if (impl_->open && fullscreen && !hidden) impl_->host.toggle_fullscreen();
    if (impl_->open && impl_->gpu) {
        int width = 0, height = 0;
        impl_->host.window_pixel_size(width, height);
        impl_->publish_window_pixels(width, height);
    }
    return impl_->open;
}

void Frontend::set_controls_file(const std::string &path) { impl_->controls_file = std::filesystem::path(path); }

void Frontend::set_menu_bindings(const std::string &key_code, const std::string &pad_combo) {
    impl_->menu_key = key_code;
    impl_->menu_pad_binding = pad_combo;
    impl_->host.set_menu_bindings(key_code, pad_combo);
}

void Frontend::set_texture_pack(const std::string &folder, const std::string &game_id, bool mipmaps, int anisotropy) {
    impl_->live.texture_pack_folder = folder;
    impl_->live.texture_pack_game = game_id;
    impl_->live.texture_pack_mipmaps = mipmaps;
    impl_->live.texture_pack_anisotropy = std::clamp(anisotropy, 1, 16);
}

void Frontend::set_shadow_zone_suns(std::vector<std::pair<std::string, std::array<float, 3>>> suns) { impl_->live.shadow_zone_suns = std::move(suns); }
void Frontend::set_shadow_cave_zones(std::vector<std::string> zones) { impl_->live.shadow_cave_zones = std::move(zones); }

void Frontend::set_shadow_zones(std::vector<std::string> names, std::vector<std::pair<std::uint32_t, int>> textures) {
    impl_->live.shadow_zone_names = std::move(names);
    impl_->live.shadow_zone_textures = std::move(textures);
}

void Frontend::set_lighting_location(std::uint16_t stage, int zone) {
    const auto location = (std::uint32_t{stage} << 16) | static_cast<std::uint16_t>(zone + 1);
    impl_->live.lighting_location.store(location, std::memory_order_relaxed);
}

void Frontend::set_shadow_zone_biomes(std::vector<std::pair<std::uint8_t, bool>> biomes) {
    impl_->live.shadow_zone_biomes = std::move(biomes);
}

void Frontend::set_shadow_zone_mist_profiles(std::vector<GroundMistProfile> profiles) {
    impl_->live.shadow_zone_mist_profiles = std::move(profiles);
}

void Frontend::set_material_registry(std::vector<MaterialRegistryEntry> entries) {
    impl_->live.material_registry = std::move(entries);
}

void Frontend::set_hud(int size) { impl_->live.hud_size = std::clamp(size, 50, 100); }

void Frontend::set_widescreen(bool on) {
    impl_->live.widescreen = on;
    impl_->widescreen_known = true;
    impl_->widescreen_offered = true;
}

float Frontend::game_aspect() const { return impl_->live.wide_aspect.load(std::memory_order_relaxed); }

void Frontend::set_shadows(bool on, bool whole_map, int quality, int darkness) {
    impl_->live.shadow = on;
    impl_->live.shadow_whole_map = whole_map;
    impl_->live.shadow_quality = std::clamp(quality, 0, 2);
    impl_->live.shadow_strength = static_cast<float>(std::clamp(darkness, 0, 100)) / 100.0f;
    impl_->shadows_known = true;
}

void Frontend::set_enhanced_lighting(bool on) {
    impl_->live.enhanced_lighting.store(on, std::memory_order_relaxed);
    impl_->vulkan_lighting_known = true;
}

void Frontend::set_vulkan_effects_mask(std::uint32_t mask) {
    impl_->live.vulkan_effects_mask.store(mask & LiveSettings::kVkEffectAll, std::memory_order_relaxed);
    impl_->vulkan_lighting_known = true;
}

void Frontend::set_upscaler(int mode, int quality) {
    impl_->live.upscaler_mode.store(LiveSettings::normalize_upscaler(mode), std::memory_order_relaxed);
    impl_->live.fsr_quality.store(std::clamp(quality, 0, 5), std::memory_order_relaxed);
    impl_->vulkan_lighting_known = true;
}

void Frontend::set_dynamic_res(bool enabled, int min_pct) {
    impl_->live.dynamic_res.store(enabled, std::memory_order_relaxed);
    impl_->live.dynamic_res_min.store(LiveSettings::normalize_dynamic_res_min(min_pct), std::memory_order_relaxed);
    impl_->vulkan_lighting_known = true;
}

void Frontend::set_frame_gen(int mode) {
    const int norm = LiveSettings::normalize_frame_gen(mode);
    impl_->frame_gen = norm;
    impl_->frame_gen_known = true;
    impl_->live.frame_gen.store(norm, std::memory_order_relaxed);
}

void Frontend::set_perf_overlay(const PerfOverlaySettings &settings) {
    impl_->live.perf.corner = std::clamp(settings.corner, 0, 6);
    PerfMonitor::Style &style = impl_->perf_style;
    style.level = static_cast<overlay::PerfLevel>(std::clamp(settings.level, 0, 3));
    style.kernel_metrics = settings.kernel_metrics;
    style.size = std::clamp(settings.size, 20, 140);
    style.saturation = std::clamp(settings.saturation, 0, 100);
    style.opacity = std::clamp(settings.opacity, 0, 100);
    impl_->perf_known = true;
}

void Frontend::set_aa_mode(int mode) {
    impl_->live.aa_mode.store(LiveSettings::normalize_aa_mode(mode), std::memory_order_relaxed);
    impl_->vulkan_lighting_known = true;
}

void Frontend::set_scene_camera(const SceneCamera &camera) {
    std::lock_guard<std::mutex> lock(impl_->live.semantic_mutex);
    impl_->live.scene_camera = camera;
}

void Frontend::set_render_camera(const RenderCameraInput &camera) {
    std::lock_guard<std::mutex> lock(impl_->live.semantic_mutex);
    auto &inputs = impl_->live.render_cameras;
    inputs[camera.flip % inputs.size()] = camera;
}

void Frontend::set_semantic_frame(const SemanticSceneFrame &frame) {
    std::lock_guard<std::mutex> lock(impl_->live.semantic_mutex);
    impl_->live.semantic_frame = frame;
}


void Frontend::offer_songs(bool on, overlay::SongSpot spot) {
    impl_->song_spot = spot;
    impl_->songs_offered = true;
    impl_->songs_on = on;
}

void Frontend::add_game_option(GameOption option) { impl_->game_options.push_back(std::move(option)); }
void Frontend::add_game_action(GameAction action) { impl_->game_actions.push_back(std::move(action)); }

void Frontend::set_rumble_level(int level) {
    const int clamped = std::clamp(level, 0, 3);
    impl_->rumble_level.store(clamped, std::memory_order_relaxed);
    if (clamped == 0) {
        std::lock_guard lock(impl_->haptics_mutex);
        impl_->haptics.clear();
    }
}

void Frontend::trigger_haptic(float low, float high, float left_trigger, float right_trigger, std::uint32_t duration_ms) {
    if (impl_->rumble_level.load(std::memory_order_relaxed) <= 0 || duration_ms == 0u) return;
    std::lock_guard lock(impl_->haptics_mutex);
    impl_->haptics.trigger({low, high, left_trigger, right_trigger, duration_ms}, steady_ms());
    impl_->haptics_pending.store(true, std::memory_order_release);
}

void Frontend::set_mouse_look(std::function<bool()> wanted) { impl_->mouse_look = std::move(wanted); }

bool Frontend::game_input_blocked() const {
    return impl_->menu_open || impl_->song_placing || impl_->dialog_visible || impl_->game_hint_input_latched;
}

void Frontend::set_hud_bar(std::optional<overlay::HudBar> bar) { impl_->hud_bar = std::move(bar); }

bool Frontend::hud_bar_visible() const {
    auto &impl = *impl_;
    if (!impl.hud_bar || impl.gpu_state != 1 || impl.menu_open || impl.dialog_visible || impl.song_placing ||
        impl.notice_shown || !impl.live.quest_hud.load(std::memory_order_relaxed)) return false;
    std::lock_guard lock(impl.overlay.mutex);
    return impl.hud_bar_published && impl.overlay_owner == Impl::OverlayOwner::songs;
}

void Frontend::set_game_hint(std::string hint, std::vector<overlay::HintSprite> sprites) {
    impl_->game_hint = std::move(hint);
    impl_->game_hint_sprites = std::move(sprites);
}

void Frontend::set_game_input_suppressed(bool suppressed) {
    impl_->game_input_suppressed.store(suppressed, std::memory_order_relaxed);
}

void Frontend::set_game_button_overrides(std::uint32_t clear_mask, std::uint32_t force_mask) {
    impl_->game_button_clear.store(clear_mask, std::memory_order_relaxed);
    impl_->game_button_force.store(force_mask, std::memory_order_relaxed);
}

void Frontend::set_game_text_input(bool active) {
    const bool prev = impl_->game_text_input.exchange(active, std::memory_order_relaxed);
    if (!active && prev) {
        std::lock_guard lock(impl_->game_key_mutex);
        impl_->game_key_events.clear();
    }
}

std::vector<Frontend::GameTextEvent> Frontend::take_game_key_events() {
    std::lock_guard lock(impl_->game_key_mutex);
    return std::exchange(impl_->game_key_events, {});
}

std::uint32_t Frontend::raw_buttons() const {
    return impl_->raw_buttons.load(std::memory_order_relaxed);
}

ControllerState Frontend::raw_controller() const {
    std::lock_guard lock(impl_->raw_state_mutex);
    return impl_->raw_state;
}

std::pair<int, int> Frontend::overlay_size() const {
    if (impl_->gpu_state != 1) return {480, 272};
    int w = 0, h = 0;
    impl_->host.window_pixel_size(w, h);
    if (w <= 0 || h <= 0) {
        const Resolution r = native_resolution(impl_->render_scale);
        return {std::min(r.width, 1920), std::min(r.height, 1088)};
    }
    // Match the 480:272 aspect at native window pixel resolution (up to 4x = 1920x1088 for crisp fast Painter redraws).
    const int fit_w = std::min(w, h * 480 / 272);
    const int target_w = std::clamp(fit_w, 480, 1920);
    const int target_h = std::max(272, target_w * 272 / 480);
    return {target_w, target_h};
}

void Frontend::set_game_overlay(std::shared_ptr<const std::vector<std::uint32_t>> image, int width, int height) {
    if (width <= 0 || height <= 0 || (image && image->size() != static_cast<std::size_t>(width) * static_cast<std::size_t>(height))) {
        image.reset();
    }
    Impl &impl = *impl_;
    std::lock_guard lock(impl.overlay.mutex);
    if (impl.gpu_state != 1) {
        impl.game_image = std::move(image);
        impl.game_image_w = width;
        impl.game_image_h = height;
        return;
    }
    const bool unchanged = (image == impl.game_image_shown && width == impl.game_image_w && height == impl.game_image_h);
    impl.game_image = std::move(image);
    impl.game_image_w = width;
    impl.game_image_h = height;
    const auto owner = impl.overlay_owner.load();
    if (impl.menu_open || impl.dialog_visible || impl.song_placing ||
        owner == Impl::OverlayOwner::menu || owner == Impl::OverlayOwner::dialog || owner == Impl::OverlayOwner::notice) {
        return;
    }
    if (unchanged && ((impl.game_image && (owner == Impl::OverlayOwner::game || owner == Impl::OverlayOwner::songs)) ||
                      (!impl.game_image && (owner == Impl::OverlayOwner::none || (owner == Impl::OverlayOwner::songs && impl.songs_active))))) {
        return;
    }
    impl.publish_quest_and_game_locked();
}

void Frontend::set_song_panel(std::optional<overlay::SongPanel> panel) {
    if (panel) impl_->songs_seen = panel;
    impl_->songs = std::move(panel);
}

void Frontend::set_friends_files(const std::string &friends, const std::string &actions) {
    impl_->friends_file = std::filesystem::path(friends);
    impl_->friend_actions_file = std::filesystem::path(actions);
}

template <typename KeyBindings, typename PadBindings>
void Frontend::set_bindings(const KeyBindings &keys, const PadBindings &pad) {
    impl_->keys = keys;
    impl_->pad = pad;
    impl_->host.set_keymap(keys);
    impl_->host.set_padmap(pad);
}

// The game's keyboard and controller bindings (mhfu --keymap, --padmap); the homebrew runner never instantiates it.
template void Frontend::set_bindings<host::KeyBindings, host::PadBindings>(const host::KeyBindings &, const host::PadBindings &);

namespace {

constexpr auto kInviteWait = std::chrono::seconds(30); // an invited friend's row says so this long

std::uint32_t expand(std::uint32_t v, unsigned bits) {
    return bits == 5 ? (v << 3u) | (v >> 2u) : bits == 6 ? (v << 2u) | (v >> 4u) : v | (v << 4u);
}

// Where the overlays are shown, in pixels: the window letterboxed to the PSP's 480:272, as the GL backend draws them.
void shown_size(const host::SdlHost &host, int &width, int &height) {
    int pixel_w = 0, pixel_h = 0;
    host.window_pixel_size(pixel_w, pixel_h);
    if (pixel_w <= 0 || pixel_h <= 0) {
        width = 1920;
        height = 1088;
        return;
    }
    constexpr float kAspect = 480.0f / 272.0f;
    float fw = static_cast<float>(pixel_w), fh = static_cast<float>(pixel_h);
    if (fw / fh > kAspect) fw = fh * kAspect;
    else fh = fw / kAspect;
    // Keep text readable in small windows (>= 725p) and cap CPU rasterization/staging at 1440p on 4K+ displays.
    constexpr int kMinH = 725, kMaxH = 1440;
    height = std::clamp(static_cast<int>(std::lround(fh)), kMinH, kMaxH);
    width = static_cast<int>(std::lround(static_cast<float>(height) * kAspect));
}

void copy_frame(Runtime &rt, std::vector<std::uint32_t> &out) {
    const auto &d = display_state(rt);
    if (d.framebuffer == 0) {
        std::fill(out.begin(), out.end(), 0xFF000000u);
        return;
    }
    auto &mem = rt.memory();
    const std::uint32_t bpp = d.pixel_format == 3 ? 4u : 2u;
    const std::uint8_t *base = mem.raw_pointer(d.framebuffer, static_cast<std::size_t>(d.stride) * 271u * bpp + 480u * bpp);
    if (base == nullptr) {
        std::fill(out.begin(), out.end(), 0xFF000000u);
        return;
    }
    for (std::uint32_t y = 0; y < 272; ++y) {
        const std::uint8_t *row = base + static_cast<std::size_t>(y) * d.stride * bpp;
        for (std::uint32_t x = 0; x < 480; ++x) {
            std::uint32_t c;
            if (d.pixel_format == 3) {
                std::memcpy(&c, row + x * 4u, 4);
            } else {
                std::uint16_t p16;
                std::memcpy(&p16, row + x * 2u, 2);
                const std::uint32_t p = p16;
                std::uint32_t r, g, b;
                if (d.pixel_format == 0) { r = expand(p & 31u, 5); g = expand((p >> 5u) & 63u, 6); b = expand((p >> 11u) & 31u, 5); }
                else if (d.pixel_format == 1) { r = expand(p & 31u, 5); g = expand((p >> 5u) & 31u, 5); b = expand((p >> 10u) & 31u, 5); }
                else { r = expand(p & 15u, 4); g = expand((p >> 4u) & 15u, 4); b = expand((p >> 8u) & 15u, 4); }
                c = r | (g << 8u) | (b << 16u);
            }
            out[y * 480 + x] = c | 0xFF000000u;
        }
    }
}

bool look_at_friends(Frontend::Impl &impl);

// While the game runs (no menu): a notice when friends come into the player's private room or leave it, so that
// joining someone's room, or a friend joining the player's, says so at once instead of only once both are in the
// Gathering Hall. The friends are the launcher's (look_at_friends); the room and the server are the game's own.
void watch_friends(Frontend::Impl &impl, Runtime &rt) {
    const auto now = std::chrono::steady_clock::now();
    if (impl.notice_shown && now >= impl.notice_until) {
        impl.notice_shown = false;
        std::lock_guard lock(impl.dialog_mutex);
        impl.notice_pending = Frontend::Impl::Notice{};
        impl.dialog_cv.notify_one();
    }
    static thread_local std::chrono::steady_clock::time_point last_check{};
    if (now - last_check < std::chrono::milliseconds(250)) return;
    last_check = now;
    if (impl.gpu_state == 1 && !impl.dialog_visible && !impl.notice_shown &&
        now - impl.last_network_warning > std::chrono::seconds(30) && rt.adhoc_warning()) {
        impl.last_network_warning = now;
        impl.notice_until = now + std::chrono::seconds(3);
        impl.notice_shown = true;
        impl.ensure_dialog_thread(rt);
        std::lock_guard lock(impl.dialog_mutex);
        impl.notice_pending = Frontend::Impl::Notice{"Unstable connection", "Check relay timing in Online."};
        impl.dialog_cv.notify_one();
        return;
    }
    const bool changed = look_at_friends(impl);
    const std::string room = rt.adhoc_room(), server = rt.adhoc_server();
    std::vector<std::string> here;
    if (!room.empty()) {
        for (const auto &f : impl.friends) {
            if (!f.invite && f.state == "playing" && f.room == room && f.server == server) here.push_back(f.key);
        }
    }
    if (!changed && here == impl.in_my_room) return;
    std::vector<std::string> came, left;
    const auto name_of = [&](const std::string &key) {
        for (const auto &f : impl.friends) {
            if (f.key == key && !f.name.empty()) return f.name;
        }
        return std::string("A friend");
    };
    for (const auto &k : here) {
        if (std::find(impl.in_my_room.begin(), impl.in_my_room.end(), k) == impl.in_my_room.end()) came.push_back(name_of(k));
    }
    for (const auto &k : impl.in_my_room) {
        if (std::find(here.begin(), here.end(), k) == here.end()) left.push_back(name_of(k));
    }
    impl.in_my_room = here;
    if ((came.empty() && left.empty()) || impl.gpu_state != 1 || impl.dialog_visible) return;
    const auto names_of = [](const std::vector<std::string> &list) {
        std::string out = list.front();
        for (std::size_t i = 1; i < list.size(); ++i) out += (i + 1 == list.size() ? " and " : ", ") + list[i];
        return out;
    };
    Frontend::Impl::Notice notice;
    if (!came.empty()) {
        notice.title = names_of(came) + (came.size() == 1 ? " is in your room" : " are in your room");
        notice.detail = rt.adhoc_in_hall() ? "Private room " + format_adhoc_room_code(room) + ": you meet in the Gathering Hall."
                                           : "Private room " + format_adhoc_room_code(room) + ": enter the Gathering Hall to meet.";
    } else {
        notice.title = names_of(left) + " left your room";
        notice.detail = "Private room " + format_adhoc_room_code(room) + ".";
    }
    impl.notice_shown = true;
    impl.notice_until = now + std::chrono::seconds(5);
    impl.ensure_dialog_thread(rt);
    std::lock_guard lock(impl.dialog_mutex);
    impl.notice_pending = std::move(notice);
    impl.dialog_cv.notify_one();
}

// While the game runs (no menu): the hunting horn's songs over the quest HUD. They show while the drawing thread finds the
// HUD (a flip without it, a loading screen or a cut scene, hides them after a moment) and nothing else is over the game;
// they come back by themselves once a notice, a dialog or the menu is gone.
void show_songs(Frontend::Impl &impl, Runtime &rt) {
    using Owner = Frontend::Impl::OverlayOwner;
    const auto now = std::chrono::steady_clock::now();
    const bool quest_hud = impl.live.quest_hud.load(std::memory_order_relaxed);
    if (quest_hud) impl.quest_hud_seen = now;
    if (!impl.song_placing && now - impl.songs_last_check < std::chrono::milliseconds(16)) return;
    impl.songs_last_check = now;
    const bool hud = now - impl.quest_hud_seen < std::chrono::milliseconds(300);
    // What to show: the songs being moved, wherever the game is; else the host's songs at their place, over the quest HUD.
    const overlay::SongPanel *panel = nullptr;
    overlay::SongSpot spot;
    if (impl.song_placing && impl.songs_seen) {
        panel = &*impl.songs_seen;
        spot = {overlay::SongPlace::custom, static_cast<int>(impl.song_x), static_cast<int>(impl.song_y)};
    } else if (impl.songs && impl.song_spot && impl.songs_on && hud &&impl.gpu_state == 1 && !impl.dialog_visible && !impl.notice_shown) {
        panel = &*impl.songs;
        spot = *impl.song_spot;
    }
    std::optional<overlay::SongPanel> combined;
    if ((!impl.game_hint.empty() || !impl.game_hint_sprites.empty()) && hud && impl.gpu_state == 1 && !impl.dialog_visible &&
        !impl.notice_shown && !impl.song_placing) {
        combined = panel ? *panel : overlay::SongPanel{};
        combined->hint = impl.game_hint;
        combined->hint_sprites = impl.game_hint_sprites;
        panel = &*combined;
    }
    const auto *bar = impl.hud_bar && quest_hud && impl.gpu_state == 1 && !impl.dialog_visible &&
                      !impl.notice_shown && !impl.song_placing ? &*impl.hud_bar : nullptr;
    static const overlay::SongPanel empty_panel;
    if (panel == nullptr && bar != nullptr) panel = &empty_panel;
    int width = 0, height = 0;
    // Widescreen: over the stretched picture, so that they stay by the quest HUD at the window's edge.
    const float aspect = impl.live.wide_aspect.load(std::memory_order_relaxed);
    if (panel != nullptr) {
        std::lock_guard lock(impl.dialog_mutex);
        shown_size(impl.host, impl.overlay_pixel_w, impl.overlay_pixel_h);
        width = impl.overlay_pixel_w;
        height = impl.overlay_pixel_h;
        if (aspect > 0.0f) {
            int pixel_w = 0, pixel_h = 0;
            impl.host.window_pixel_size(pixel_w, pixel_h);
            if (pixel_w > 0 && pixel_h > 0) {
                float fw = static_cast<float>(pixel_w), fh = static_cast<float>(pixel_h);
                if (fw / fh > aspect) fw = fh * aspect;
                else fh = fw / aspect;
                height = std::clamp(static_cast<int>(std::lround(fh)), 725, 1440);
                width = std::clamp(static_cast<int>(std::lround(static_cast<float>(height) * aspect)), 480, 5120);
            }
        }
    }
    const int hud_size = impl.live.hud_size.load();
    const auto &shown = impl.songs_shown;
    const bool same_bar = shown && (bar ? shown->bar && *shown->bar == *bar : !shown->bar);
    const bool same = panel == nullptr ? !shown
                                       : same_bar && shown->panel == *panel && shown->spot == spot && shown->hud_size == hud_size &&
                                             shown->width == width && shown->height == height && shown->placing == impl.song_placing &&
                                             shown->aspect == aspect;
    // Asked again when the screen lost them to something that is gone now (the overlay is free).
    const bool lost = panel != nullptr && impl.overlay_owner == Owner::none;
    if (same && !lost) return;
    std::optional<Frontend::Impl::SongsView> want;
    if (panel != nullptr) {
        want = Frontend::Impl::SongsView{*panel, bar ? std::optional(*bar) : std::nullopt, spot, hud_size, width, height,
                                         impl.song_placing, aspect};
    }
    {
        std::lock_guard lock(impl.dialog_mutex);
        if (same && impl.songs_pending) return; // lost, but asked again already and not drawn yet
        impl.songs_pending = want;
    }
    impl.songs_shown = std::move(want);
    impl.ensure_dialog_thread(rt);
    impl.dialog_cv.notify_one();
}

// Keys, text and the redraw of the system dialogs (mhf/psp/dialog.hpp).
void update_dialogs(Frontend::Impl &impl, Runtime &rt) {
    const bool open = current_dialog(rt).kind != DialogView::Kind::None;
    const bool game_typing = !open && impl.game_text_input.load(std::memory_order_relaxed);
    for (const auto &k : impl.host.take_key_events()) {
        using K = host::KeyEvent::Kind;
        if (!open) {
            if (game_typing) {
                std::lock_guard lock(impl.game_key_mutex);
                using G = Frontend::GameTextEvent::Kind;
                if (k.kind == K::Text) impl.game_key_events.push_back({G::Text, k.text});
                else if (k.kind == K::Backspace) impl.game_key_events.push_back({G::Backspace, {}});
                else if (k.kind == K::Enter) impl.game_key_events.push_back({G::Enter, {}});
                else if (k.kind == K::Escape) impl.game_key_events.push_back({G::Escape, {}});
                continue;
            }
            if (k.kind == K::Escape && (impl.menu_key.empty() || impl.menu_key == "Escape")) impl.menu_requested = true;
            continue;
        }
        switch (k.kind) {
        case K::Text: dialog_text(rt, k.text); break;
        case K::Enter: dialog_key(rt, DialogKey::Enter); break;
        case K::Escape: dialog_key(rt, DialogKey::Escape); break;
        case K::Backspace: dialog_key(rt, DialogKey::Backspace); break;
        case K::Left: dialog_key(rt, DialogKey::Left); break;
        case K::Right: dialog_key(rt, DialogKey::Right); break;
        case K::Up: dialog_key(rt, DialogKey::Up); break;
        case K::Down: dialog_key(rt, DialogKey::Down); break;
        case K::PrevTab:
        case K::NextTab: break;
        }
    }
    impl.host.set_text_input(dialog_wants_text(rt) || game_typing);
    const DialogView &view = current_dialog(rt);
    if (view.version == impl.dialog_version) return;
    impl.dialog_version = view.version;
    impl.dialog_visible = view.kind != DialogView::Kind::None;
    impl.ensure_dialog_thread(rt);
    {
        std::lock_guard lock(impl.dialog_mutex);
        impl.dialog_pending = view; // only the newest view matters
        shown_size(impl.host, impl.overlay_pixel_w, impl.overlay_pixel_h);
    }
    impl.dialog_cv.notify_one();
}

enum MenuId {
    kResume = 1, kQuit, kQuitYes, kQuitNo, kMusic, kSfx, kScale, kFrameGen, kFps, kFullscreen, kSmooth, kTexturePack, kHudSize, kSongPlace, kSongMove, kPadStick, kMenuKey, kMenuPad, kRestoreKeys, kRestorePad,
    kHalls, kRoomCode, kJoinRoom, kServer, kFriendsMore, kSongsOn, kPackMipmaps, kAnisotropy, kWidescreen,
    kVkPreset, kVkFsrMode, kVkFsrQuality, kVkDynamicRes, kVkDynamicResMin, kVkAaMode, kVkAo, kVkContactShadows, kVkVolumetricFog, kVkBloom, kVkSsgi, kVkSpecular, kVkSoftParticles, kVkFxaa, kVkVignette, kVkKillcamDof,
    kVkSunShadows, kVkDynamicLights,
    // These IDs follow effect bit positions. Bit 12 was retired.
    kVkFroxelFog = kVkAo + 13, kVkRayTracing, kVkWaterReflections, kVkWeather, kVkCombatVfx,
    kVkTemporalFilter, kVkSoftShadows, kVkColorGrading, kVkRtGi, kVkRtGiContact, kVkTessellation,
    kPerfOverlay, kPerfLevel, kPerfKernelMetrics, kPerfSize, kPerfSaturation, kPerfOpacity, kFriendCode, kAddFriend,
    kFineVolume, kCheckRelays,
    kVkLevelBase // + an index into kGraphicsLadders: its level choice
};
constexpr int kGameOptionBase = 3000; // the QoL tab's options of the game: kGameOptionBase + an index into Impl::game_options
constexpr int kFriendBase = 4000; // the Online tab's friend rows: kFriendBase + an index into Impl::friends
constexpr int kGameActionBase = 5000; // the QoL tab's interactive actions: kGameActionBase + an index into Impl::game_actions
// The Friends tab's rows: a friend (an index into Impl::friends), a request (Impl::requests), a search (Impl::searches).
constexpr int kFriendsTabBase = 6000, kRequestBase = 7000, kSearchBase = 8000;

// The ad hoc servers the Online section offers: the launcher's list (launcher/native/ui/servers.hpp, keep the
// two alike).
struct AdhocServerChoice {
    std::string_view host, name, location;
};
constexpr AdhocServerChoice kServers[] = {
    {"socom.cc", "Socom", "France, the busiest"},
    {"psp.mgn.pub", "MGN", "United States, has a Monster Hunter community"},
    {"adhoc.gamesnexus.ovh", "Games Nexus", "Italy"},
    {"psi-hate.com", "Psi-Hate", "United States"},
    {"cat.wjg.jp", "Neko PSP", "Japan"},
};

// A private room is a code on a server: the same code elsewhere is another room.
std::string room_key(const std::string &server, const std::string &room) { return server + " " + room; }

// Whose the current room is: "" the player's own, else the friend's name; nothing when the game does not know.
std::optional<std::string> room_owner(const Frontend::Impl &impl) {
    if (impl.own_rooms.contains(impl.room)) return std::string();
    const auto f = impl.friend_rooms.find(room_key(impl.server, impl.room));
    if (f != impl.friend_rooms.end()) return f->second;
    return std::nullopt;
}

// A server's name in the list, else its address.
std::string server_name(const std::string &host) {
    for (const AdhocServerChoice &s : kServers) {
        if (s.host == host) return std::string(s.name);
    }
    return host;
}

// The friends the launcher wrote: "friend|invite <tab> key <tab> state <tab> server <tab> room <tab> name" per line.
// Anything that does not read as one is skipped.
// What the launcher writes for the game (Launcher::write_game_friends), a line each, fields split by tabs:
//   friend|invite  key  state  server  room  name
//   me             code  add-until (Unix seconds, 0 off)  relays connected
//   request        key  code  name
//   search         code  state
// Older launchers write only the first kind; older games skip the others.
struct FriendsFile {
    std::vector<Frontend::Impl::Friend> friends;
    Frontend::Impl::Me me;
    std::vector<Frontend::Impl::Request> requests;
    std::vector<Frontend::Impl::Search> searches;
};

bool hex_key(const std::string &key) {
    return key.size() == 64 && std::all_of(key.begin(), key.end(), [](char c) { return std::isxdigit(static_cast<unsigned char>(c)) != 0; });
}

FriendsFile read_friends(const std::filesystem::path &file) {
    FriendsFile out;
    std::ifstream in(file, std::ios::binary);
    int lines = 0;
    for (std::string line; std::getline(in, line) && ++lines <= 256;) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::vector<std::string> field;
        for (std::size_t start = 0;;) {
            const std::size_t tab = line.find('\t', start);
            field.push_back(line.substr(start, tab == std::string::npos ? std::string::npos : tab - start));
            if (tab == std::string::npos || field.size() == 6) break;
            start = tab + 1;
        }
        const std::string &kind = field[0];
        if ((kind == "friend" || kind == "invite") && field.size() == 6 && out.friends.size() < 64) {
            Frontend::Impl::Friend f;
            f.invite = kind == "invite";
            f.key = field[1];
            f.state = field[2];
            f.server = field[3];
            f.room = field[4];
            f.name = field[5].substr(0, 48);
            const bool server_ok = f.server.size() <= 253 && std::all_of(f.server.begin(), f.server.end(), [](char c) {
                return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '.' || c == '-' || c == '_' || c == ':';
            });
            const bool room_ok = f.room.empty() || adhoc_room_code(f.room) == f.room;
            const bool state_ok = f.state == "offline" || f.state == "launcher" || f.state == "playing";
            if (hex_key(f.key) && server_ok && room_ok && state_ok) out.friends.push_back(std::move(f));
        } else if (kind == "me" && field.size() >= 4 && mhf::net::normalize_friend_code(field[1]) == field[1]) {
            out.me.known = true;
            out.me.code = field[1];
            out.me.add_until = std::strtoll(field[2].c_str(), nullptr, 10);
            out.me.relays = std::atoi(field[3].c_str());
        } else if (kind == "request" && field.size() >= 4 && hex_key(field[1]) && out.requests.size() < 16) {
            out.requests.push_back({field[1], mhf::net::normalize_friend_code(field[2]), field[3].substr(0, 48)});
        } else if (kind == "search" && field.size() >= 3 && mhf::net::normalize_friend_code(field[1]) == field[1] && out.searches.size() < 16 &&
                   (field[2] == "searching" || field[2] == "sent" || field[2] == "notfound")) {
            out.searches.push_back({field[1], field[2]});
        }
    }
    return out;
}

// Tells the launcher what the player did in the menu: "invite", "dismiss", "accept", "decline", "block" or "remove" a
// key; "add" or "cancel" a code; "open" or "close" (with "-") the time friends can add the player.
void friend_action(const std::filesystem::path &file, const char *action, const std::string &arg) {
    if (file.empty()) return;
    std::ofstream out(file, std::ios::binary | std::ios::app);
    out << action << ' ' << arg << '\n';
}

// The Controls tab: one Binding row per key action (ids from kKeyBase, in the order of host::kKeyActions) and per pad button
// (from kPadBase, in the order of host::kPadActions).
constexpr int kKeyBase = 1000, kPadBase = 2000;
constexpr std::string_view kActionLabels[] = {"Cross", "Circle", "Square", "Triangle", "L", "R", "Start", "Select",
                                              "D-pad Up", "D-pad Down", "D-pad Left", "D-pad Right",
                                              "Stick Up", "Stick Down", "Stick Left", "Stick Right"};
constexpr std::size_t kPadButtons = 12; // the pad actions before the stick
constexpr std::string_view kStickChoices[] = {"left", "right", ""};

constexpr int kFrameGenChoices[] = {0, 1, 2, 3, 4}; // Off, Auto, x2..x4

constexpr int kUpscalerChoices[] = {0, LiveSettings::kUpscalerFsr4}; // the menu's upscaler_mode values: Off, FSR4
constexpr int kDynamicResMinChoices[] = {50, 60, 70, 80, 90};      // minimum dynamic resolution scale (percent)
constexpr int kFpsChoices[] = {0, 1, 30, 60, 90, 120, 144, 180, 200, 240, 360}; // Off, Auto, or a cap on native frames
constexpr int kHudSizes[] = {100, 90, 80, 70, 60, 50};      // percent of the size the game draws its HUD at
constexpr int kAnisotropyLevels[] = {1, 2, 4, 8, 16};       // a texture pack's anisotropic filtering, 1 being off

// The on-screen keyboard for a friend's room code (with a controller): these characters, then Delete and Join.
constexpr std::string_view kCodeAlphabet = mhf::net::kRoomCodeAlphabet;
constexpr int kCodeDelete = static_cast<int>(kCodeAlphabet.size()), kCodeJoin = kCodeDelete + 1;

overlay::MenuItem menu_item(overlay::MenuItem::Kind kind, int id, std::string label, int value = 0) {
    overlay::MenuItem item;
    item.kind = kind;
    item.id = id;
    item.label = std::move(label);
    item.value = value;
    return item;
}

// The sidebar's heading and the key hints, which follow what the player uses: keyboard or controller.
void menu_heading(overlay::MenuView &v, const Frontend::Impl &impl) {
    v.title = "MHForever";
    const std::size_t dash = impl.title.find(" - ");
    v.subtitle = dash == std::string::npos ? std::string() : impl.title.substr(dash + 3);
    if (impl.capture_id != 0) v.hint = "Press the new key or button  |  Backspace removes it  |  Esc cancels";
    else if (impl.code_keyboard) v.hint = impl.typing_field == kAddFriend ? "A types  |  B closes the keyboard  |  Add when the code is complete"
                                                                            : "A types  |  B closes the keyboard  |  Join when the code is complete";
    else if (impl.code_typing) v.hint = impl.typing_field == kAddFriend ? "Type the code  |  Enter adds  |  Esc stops typing"
                                                                        : "Type the code  |  Enter joins  |  Esc stops typing";
    else if (impl.menu_pad_used) v.hint = "A choose  |  B back  |  LB RB sections";
    else v.hint = "Arrows move  |  Enter choose  |  Q E sections  |  Esc back to the game";
}

// A friend's row (Online and Friends sections): where they are, and Join, Invite or their invite's answers.
overlay::MenuItem friend_row(const Frontend::Impl &impl, std::size_t i, int id) {
    using Kind = overlay::MenuItem::Kind;
    const Frontend::Impl::Friend &f = impl.friends[i];
    const std::string place = f.server.empty() ? "offline, on their own"
                                               : (f.room.empty() ? "public halls on " : "private room " + format_adhoc_room_code(f.room) + " on ") +
                                                     server_name(f.server);
    overlay::MenuItem row = menu_item(Kind::Person, id, f.name.empty() ? "Friend" : f.name, f.invite || f.state != "offline" ? 1 : 0);
    if (f.invite) {
        row.detail = "Invites you: " + place;
        if (impl.online) row.actions.push_back("Join");
        row.actions.push_back("Not now");
        row.primary_action = 0;
    } else if (f.state == "offline") {
        row.detail = "Offline";
    } else {
        const bool here = f.server == impl.server && f.room == impl.room;
        row.detail = f.state == "launcher" ? "In the launcher" : here ? "Playing, with you: " + place : "Playing, " + place;
        if (impl.online && f.state == "playing" && !f.server.empty() && !here) row.actions.push_back("Join");
        const auto sent = impl.invited.find(f.key);
        const bool waiting = sent != impl.invited.end() && std::chrono::steady_clock::now() - sent->second < kInviteWait;
        if (waiting) row.detail = "Invite sent · " + row.detail;
        if (!impl.server.empty() && !here) row.actions.push_back(waiting ? "Invited" : "Invite");
    }
    return row;
}

// Unix seconds now (the launcher's add window ends at one).
std::int64_t unix_now() {
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// The Friends section: the launcher's Friends drawer in the game (docs/14-rooms-and-friends.md section 4.3). The
// launcher keeps the connection to the relays; the game shows what it writes and tells it what the player does.
overlay::MenuTab menu_friends(const Frontend::Impl &impl) {
    using Kind = overlay::MenuItem::Kind;
    std::size_t waiting = impl.requests.size();
    for (const auto &f : impl.friends) waiting += f.invite ? 1 : 0;
    overlay::MenuTab tab{"Friends", {}, "Add friends, answer them and see where they play.", waiting > 0 ? std::to_string(waiting) : ""};
    if (!impl.me.known) {
        tab.items.push_back(menu_item(Kind::Info, 0, "Adding friends here needs the launcher of this version. Your friends are below."));
    } else {
        const std::int64_t left = impl.me.add_until - unix_now();
        overlay::MenuItem code = menu_item(Kind::Banner, kFriendCode, "Your friend code");
        code.text = mhf::net::format_friend_code(impl.me.code);
        code.actions = {"Copy", left > 0 ? "Stop" : "Let friends add me"};
        code.primary_action = left > 0 ? 0 : 1;
        tab.items.push_back(code);
        if (left > 0) {
            char time[16];
            std::snprintf(time, sizeof time, "%d:%02d", static_cast<int>(left / 60), static_cast<int>(left % 60));
            tab.items.push_back(menu_item(Kind::Info, 0, std::string("Friends can add you with your code for ") + time + "."));
        }
        if (impl.me.relays == 0) tab.items.push_back(menu_item(Kind::Info, 0, "Not connected to the friends network yet."));

        const std::string typed = mhf::net::normalize_friend_code(impl.friend_typed);
        const bool own = !typed.empty() && typed == impl.me.code;
        const bool typing = (impl.code_typing || impl.code_keyboard) && impl.typing_field == kAddFriend;
        overlay::MenuItem add = menu_item(Kind::Text, kAddFriend, "Add a friend", typing ? 1 : 0);
        add.text = impl.friend_typed;
        add.placeholder = impl.menu_pad_used ? "Press A to enter their code" : "Type or paste their code, like 0V0A-XKBA-SJZ1-VV98";
        if (typing && impl.code_keyboard) {
            for (const char c : kCodeAlphabet) add.keys.emplace_back(1, c);
            add.keys.emplace_back("Delete");
            add.keys.emplace_back("Add");
        }
        add.actions = {"Paste", "Add"};
        add.primary_action = typed.empty() || own ? -1 : 1;
        tab.items.push_back(add);
        tab.items.push_back(menu_item(Kind::Info, 0, own ? "That is your own code."
                                                         : "Your friend chooses \"Let friends add me\" first, then you add their code."));
        for (std::size_t i = 0; i < impl.searches.size(); ++i) {
            const auto &s = impl.searches[i];
            overlay::MenuItem row = menu_item(Kind::Person, kSearchBase + static_cast<int>(i), mhf::net::format_friend_code(s.code));
            row.detail = s.state == "searching" ? "Looking for them…"
                       : s.state == "sent"      ? "Request sent, waiting for them to accept"
                                                : "Not found: ask them to choose \"Let friends add me\"";
            row.actions = {s.state == "searching" ? "Cancel" : "OK"};
            tab.items.push_back(row);
        }
    }
    if (!impl.friends_note.empty()) tab.items.push_back(menu_item(Kind::Info, 0, impl.friends_note));

    if (!impl.requests.empty()) {
        tab.items.push_back(menu_item(Kind::Heading, 0, "Requests"));
        for (std::size_t i = 0; i < impl.requests.size(); ++i) {
            const auto &r = impl.requests[i];
            overlay::MenuItem row = menu_item(Kind::Person, kRequestBase + static_cast<int>(i),
                                              (r.name.empty() ? std::string("Someone") : r.name) + " wants to be your friend", 1);
            row.detail = mhf::net::format_friend_code(r.code);
            row.actions = {"Accept", "Decline", "Block"};
            row.primary_action = 0;
            tab.items.push_back(row);
        }
    }

    // Invites first, then who is online, then the rest.
    tab.items.push_back(menu_item(Kind::Heading, 0, "Your friends"));
    for (const int pass : {0, 1, 2}) {
        for (std::size_t i = 0; i < impl.friends.size(); ++i) {
            const auto &f = impl.friends[i];
            if ((pass == 0) != f.invite || (pass == 1 && f.state == "offline") || (pass == 2 && f.state != "offline")) continue;
            overlay::MenuItem row = friend_row(impl, i, kFriendsTabBase + static_cast<int>(i));
            if (!f.invite && f.key == impl.friend_removing) {
                row.detail = "Remove " + (f.name.empty() ? std::string("them") : f.name) + " from your friends?";
                row.actions = {"Remove", "Keep"};
                row.primary_action = 1;
            } else if (!f.invite) {
                row.actions.push_back("Remove…");
            }
            tab.items.push_back(row);
        }
    }
    if (std::none_of(impl.friends.begin(), impl.friends.end(), [](const auto &f) { return !f.invite; })) {
        tab.items.push_back(menu_item(Kind::Info, 0, impl.me.known ? "No friends yet: add one with their code above." : "No friends yet."));
    }
    return tab;
}

// The Online section's server: Offline (the halls stay on this computer), one of kServers, or one typed in the launcher.
overlay::MenuItem server_row(const Frontend::Impl &impl) {
    overlay::MenuItem server = menu_item(overlay::MenuItem::Kind::Choice, kServer, "Server", impl.server.empty() ? 0 : -1);
    server.options.emplace_back("Offline");
    for (std::size_t i = 0; i < std::size(kServers); ++i) {
        server.options.emplace_back(kServers[i].name);
        if (!impl.relay_check.joinable()) {
            const auto time = impl.relay_times.find(kServers[i].host);
            if (time != impl.relay_times.end())
                server.options.back() += time->second < 0 ? " (unavailable)" : " (" + std::to_string(time->second) + " ms)";
        }
        if (kServers[i].host == impl.server) {
            server.value = static_cast<int>(i) + 1;
            server.detail = std::string(kServers[i].location);
        }
    }
    if (server.value < 0) { // one typed in the launcher
        server.value = static_cast<int>(server.options.size());
        server.options.push_back(impl.server);
    }
    return server;
}

void add_servers(overlay::MenuTab &tab, const Frontend::Impl &impl) {
    tab.items.push_back(server_row(impl));
    const bool checking = impl.relay_check.joinable();
    auto row = menu_item(overlay::MenuItem::Kind::Button, kCheckRelays, checking ? "Checking relays..." : "Compare relays");
    row.detail = "Time one TCP connection to each listed relay. No login or server change.";
    tab.items.push_back(row);
    if (!checking && !impl.relay_times.empty()) {
        std::string results;
        for (const auto &s : kServers) {
            const int ms = impl.relay_times.at(s.host);
            if (!results.empty()) results += "   ";
            results += std::string(s.name) + (ms < 0 ? " unavailable" : " " + std::to_string(ms) + " ms");
        }
        tab.items.push_back(menu_item(overlay::MenuItem::Kind::Info, 0, results));
    }
}

// The Online section: public halls (everyone on the server, PPSSPP and PSP players too) or a private room's halls.
// Offline, only the server to go online with.
overlay::MenuTab menu_online(const Frontend::Impl &impl) {
    using Kind = overlay::MenuItem::Kind;
    if (!impl.online) {
        overlay::MenuTab tab{"Online", {}, "Choose a server to meet other players in the Gathering Hall.", "Offline"};
        add_servers(tab, impl);
        if (!impl.room_note.empty()) tab.items.push_back(menu_item(Kind::Info, 0, impl.room_note));
        return tab;
    }
    const bool private_room = !impl.room.empty();
    overlay::MenuTab tab{"Online", {}, "Choose who you meet in the Gathering Hall.", private_room ? "Private" : "Public"};
    overlay::MenuItem halls = menu_item(Kind::Choice, kHalls, "", private_room ? 1 : 0);
    halls.options = {"Public halls", "Private room"};
    halls.option_details = {"Everyone on the server, including PSP and PPSSPP players.", "Only friends with your room code."};
    tab.items.push_back(halls);

    // Friends: invites first, then who is online; five at most unless the player asks for all.
    if (!impl.friends_file.empty()) {
        tab.items.push_back(menu_item(Kind::Heading, 0, "Friends"));
        std::vector<overlay::MenuItem> rows;
        int offline = 0;
        for (std::size_t i = 0; i < impl.friends.size(); ++i) {
            const Frontend::Impl::Friend &f = impl.friends[i];
            if (!f.invite && f.state == "offline") {
                ++offline;
                continue;
            }
            rows.push_back(friend_row(impl, i, kFriendBase + static_cast<int>(i)));
        }
        constexpr std::size_t kShown = 5;
        for (std::size_t i = 0; i < rows.size() && (impl.friends_expanded || i < kShown); ++i) tab.items.push_back(rows[i]);
        if (rows.size() > kShown) {
            overlay::MenuItem more = menu_item(Kind::Button, kFriendsMore, impl.friends_expanded ? "Show fewer friends" : "Show all friends online (" + std::to_string(rows.size()) + ")");
            tab.items.push_back(more);
        }
        if (impl.friends.empty()) {
            tab.items.push_back(menu_item(Kind::Info, 0, "Add friends in the Friends section: here you see where they play, join them and invite them."));
        } else if (offline > 0) {
            tab.items.push_back(menu_item(Kind::Info, 0, std::to_string(offline) + (offline == 1 ? " friend is" : " friends are") + " offline."));
        }
    }

    // The private room: its code, who is in it, where the player stands, and joining another one by code.
    if (private_room) {
        tab.items.push_back(menu_item(Kind::Heading, 0, "")); // a line between the parts
        const std::optional<std::string> owner = room_owner(impl);
        const std::string title = !owner ? "Private room" : owner->empty() ? "Your room" : *owner + "'s room";
        overlay::MenuItem code = menu_item(Kind::Banner, kRoomCode, title);
        code.text = format_adhoc_room_code(impl.room);
        // Someone else's room: Leave makes a room of the player's own. Their own: New code does the same.
        const bool mine = owner && owner->empty();
        code.actions = {"Copy", mine ? "New code" : "Leave"};
        code.primary_action = 0;
        tab.items.push_back(code);
        const bool in_room = impl.hall.in && impl.hall.room == impl.room;
        overlay::MenuItem you = menu_item(Kind::Person, 0, impl.nickname, 1);
        you.detail = in_room ? "You, in the Gathering Hall" : "You";
        tab.items.push_back(you);
        std::vector<std::string> listed{impl.nickname};
        if (in_room) {
            for (const std::string &name : impl.hall.players) {
                overlay::MenuItem player = menu_item(Kind::Person, 0, name.empty() ? "Hunter" : name, 1);
                player.detail = "In your hall";
                tab.items.push_back(player);
                listed.push_back(name);
            }
        }
        for (const Frontend::Impl::Friend &f : impl.friends) { // friends in the room, in another hall or in the village
            if (f.invite || f.state != "playing" || f.server != impl.server || f.room != impl.room) continue;
            if (std::find(listed.begin(), listed.end(), f.name) != listed.end()) continue;
            overlay::MenuItem player = menu_item(Kind::Person, 0, f.name.empty() ? "Friend" : f.name, 1);
            player.detail = "In this room, not in your hall";
            tab.items.push_back(player);
            listed.push_back(f.name);
        }
        std::string status;
        if (in_room) {
            const std::size_t others = impl.hall.players.size();
            status = others == 0 ? "In the Gathering Hall, alone so far. Friends join with the code " + format_adhoc_room_code(impl.room) + "."
                                 : "In the Gathering Hall with " + std::to_string(others) + (others == 1 ? " other player." : " other players.");
        } else if (impl.hall.in) {
            status = "You are still in a public hall: you enter room " + format_adhoc_room_code(impl.room) + " once you leave it and enter again.";
        } else {
            status = "In the village. Enter the Gathering Hall to meet the players of this room.";
        }
        tab.items.push_back(menu_item(Kind::Info, 0, status));
        // The note change_room() leaves ("... you see the halls of room X") says what the status above says already.
        if (!impl.room_note.empty() && impl.room_note.find("halls of room") == std::string::npos) {
            tab.items.push_back(menu_item(Kind::Info, 0, impl.room_note));
        }
        const bool typing = (impl.code_typing || impl.code_keyboard) && impl.typing_field == kJoinRoom;
        overlay::MenuItem join = menu_item(Kind::Text, kJoinRoom, "Join another room", typing ? 1 : 0);
        join.text = impl.code_typed;
        join.placeholder = impl.menu_pad_used ? "Press A to enter a room code" : "Type or paste a code, like K7QF-29XM";
        if (typing && impl.code_keyboard) {
            for (const char c : kCodeAlphabet) join.keys.emplace_back(1, c);
            join.keys.emplace_back("Delete");
            join.keys.emplace_back("Join");
        }
        join.actions = {"Paste", "Join"};
        join.primary_action = adhoc_room_code(impl.code_typed).empty() ? -1 : 1;
        tab.items.push_back(join);
    } else if (!impl.room_note.empty()) {
        tab.items.push_back(menu_item(Kind::Info, 0, impl.room_note));
    }

    tab.items.push_back(menu_item(Kind::Heading, 0, ""));
    add_servers(tab, impl);
    if (!impl.hall.diagnostics.empty()) {
        tab.items.push_back(menu_item(Kind::Heading, 0, "Network diagnostics"));
        tab.items.push_back(menu_item(Kind::Info, 0, impl.hall.diagnostics));
    }
    return tab;
}

overlay::MenuView menu_main(const Frontend::Impl &impl) {
    using Kind = overlay::MenuItem::Kind;
    overlay::MenuView v;
    menu_heading(v, impl);

    overlay::MenuItem resume = menu_item(Kind::Button, kResume, "Back to the game");
    resume.detail = impl.online ? "The game keeps running while this menu is open." : "Esc also resumes.";
    overlay::MenuItem quit = menu_item(Kind::Button, kQuit, "Quit the game");
    quit.detail = "Return to the launcher. Unsaved progress will be lost.";
    quit.danger = true;
    overlay::MenuTab game{"Game", {resume, quit}, v.subtitle, {}};

    // Dedicated Gameplay QoL tab (mirrors the Vulkan tab layout with category headings).
    overlay::MenuTab qol{"QoL", {}, impl.qol_note.empty() ? "Changes apply immediately." : impl.qol_note, {}};
    std::string last_category;
    for (std::size_t i = 0; i < impl.game_options.size(); ++i) {
        const Frontend::GameOption &o = impl.game_options[i];
        // Shown while its switch is on, and that switch's own switch (the mouse's sensitivity needs the mouse camera,
        // which needs the analog camera).
        bool shown = true;
        for (const std::string *with_setting = &o.shown_with; shown && !with_setting->empty();) {
            const auto with = std::ranges::find(impl.game_options, *with_setting, &Frontend::GameOption::setting);
            if (with == impl.game_options.end()) break;
            shown = with->value != 0;
            with_setting = &with->shown_with;
        }
        if (!shown) continue;
        if (!o.category.empty() && o.category != last_category) {
            qol.items.push_back(menu_item(Kind::Heading, 0, o.category));
            last_category = o.category;
        }
        const auto kind = !o.choices.empty() ? Kind::Choice : (o.slider ? Kind::Slider : Kind::Toggle);
        overlay::MenuItem row = menu_item(kind, kGameOptionBase + static_cast<int>(i), o.label, o.value);
        row.detail = o.detail;
        if (!o.choices.empty()) {
            row.options = o.choices;
        } else if (o.slider) {
            row.min = o.min;
            row.max = o.max;
            row.step = o.step;
        }
        qol.items.push_back(row);
    }
    for (std::size_t i = 0; i < impl.game_actions.size(); ++i) {
        const Frontend::GameAction &a = impl.game_actions[i];
        if (!a.shown_with.empty()) {
            const auto with = std::ranges::find(impl.game_options, a.shown_with, &Frontend::GameOption::setting);
            if (with != impl.game_options.end() && with->value == 0) continue;
        }
        if (!a.category.empty() && a.category != last_category) {
            qol.items.push_back(menu_item(Kind::Heading, 0, a.category));
            last_category = a.category;
        }
        overlay::MenuItem row = menu_item(a.choices.empty() ? Kind::Button : Kind::Choice,
                                          kGameActionBase + static_cast<int>(i), a.label, a.value);
        row.detail = a.detail;
        row.options = a.choices;
        row.enabled = !a.enabled || a.enabled();
        qol.items.push_back(std::move(row));
    }
    if (impl.song_spot && impl.songs_offered) { // the songs can be shown: the player turns them on and off here
        qol.items.push_back(menu_item(Kind::Heading, 0, "Hunting horn songs"));
        overlay::MenuItem on = menu_item(Kind::Toggle, kSongsOn, "Show hunting horn songs", impl.songs_on ? 1 : 0);
        on.detail = "Shows the horn's songs, the song being played and active effects during quests.";
        qol.items.push_back(on);
    }
    if (impl.song_spot && impl.songs_on) { // the hunting horn's songs are on (the launcher's setting, or the switch above)
        if (!impl.songs_offered) qol.items.push_back(menu_item(Kind::Heading, 0, "Hunting horn songs"));
        // A spot of the player's own selects none of the places.
        const bool own = impl.song_spot->place == overlay::SongPlace::custom;
        overlay::MenuItem place = menu_item(Kind::Choice, kSongPlace, "Position", own ? -1 : static_cast<int>(impl.song_spot->place));
        for (const std::string_view label : overlay::kSongPlaceLabels) place.options.emplace_back(label);
        place.detail = own ? "Custom position." : "Position of the song list during quests.";
        qol.items.push_back(place);
        overlay::MenuItem move = menu_item(Kind::Button, kSongMove, "Move them anywhere");
        move.detail = impl.songs_seen ? "Drag with the mouse, or use the arrow keys or the D-pad."
                                      : "Available after a quest with a hunting horn.";
        move.enabled = impl.songs_seen.has_value() && impl.gpu_state == 1; // only the GPU renderer shows them
        qol.items.push_back(move);
    }

    const auto volume_slider = [&](int id, const char *label, double volume) {
        auto row = menu_item(Kind::Slider, id, label, static_cast<int>(std::lround(volume * 10)));
        row.percent_tenths = true;
        row.max = 1000;
        row.step = impl.fine_volume ? 1 : 10;
        return row;
    };
    overlay::MenuTab audio{"Audio", {volume_slider(kMusic, "Music", impl.music_volume),
                                     volume_slider(kSfx, "Sound effects", impl.sfx_volume),
                                     menu_item(Kind::Toggle, kFineVolume, "Fine adjustment (0.1%)", impl.fine_volume)},
                           "Changes apply immediately. Default step is 1%.", {}};

    overlay::MenuItem scale = menu_item(Kind::Choice, kScale, "Internal resolution", resolution_order_index(impl.render_scale));
    for (int n = 0; n < kResolutionTierCount; ++n) scale.options.push_back(resolution_name(resolution_scale_at(n)));
    const Resolution res = native_resolution(impl.render_scale, impl.live.wide_aspect.load(std::memory_order_relaxed));
    const bool fsr_on = LiveSettings::normalize_upscaler(impl.live.upscaler_mode.load(std::memory_order_relaxed)) != 0;
    scale.detail = std::to_string(res.width) + " x " + std::to_string(res.height) +
                   (fsr_on ? " (FSR4 output)" : "");
    overlay::MenuItem fg = menu_item(Kind::Choice, kFrameGen, "Frame generation");
    int fg_index = 0;
    for (std::size_t i = 0; i < std::size(kFrameGenChoices); ++i) {
        const int mode = kFrameGenChoices[i];
        fg.options.push_back(mode == 0 ? "Off" : mode == 1 ? "Auto" : "x" + std::to_string(mode));
        if (mode == impl.frame_gen) fg_index = static_cast<int>(i);
    }
    fg.value = fg_index;
    fg.detail = "Adds generated frames between real native frames. Auto fills every screen refresh, whatever the real frame rate; x2..x4 show that many frames per real frame.";
    // Held to the refresh, a high multiplier leaves fewer real frames.
    const int hz = impl.live.display_hz.load(std::memory_order_relaxed);
    if (impl.frame_gen >= 2 && (impl.target_fps == 0 || (hz > 0 && impl.target_fps > hz))) {
        fg.detail += " The frame rate limit lets them pass the screen's refresh: less input delay, less even motion. "
                     "Set the limit to Auto for the smoothest picture.";
    } else if (impl.frame_gen >= 2 && hz > 0) {
        fg.detail += " On this " + std::to_string(hz) + " Hz screen x" + std::to_string(impl.frame_gen) +
                     " renders up to " + std::to_string(hz / impl.frame_gen) +
                     " real fps; Auto keeps as many as the GPU can render.";
    }
    overlay::MenuItem fps = menu_item(Kind::Choice, kFps, "Frame rate limit");
    int fps_index = 0;
    for (std::size_t i = 0; i < std::size(kFpsChoices); ++i) {
        const int rate = kFpsChoices[i];
        fps.options.push_back(rate == 1 ? "Auto" : rate == 0 ? "Off" : (std::to_string(rate) + " fps"));
        // A cap between the choices (from --fps) shows as the next lower one.
        if (rate == impl.target_fps || (impl.target_fps >= 30 && rate >= 30 && rate <= impl.target_fps)) {
            fps_index = static_cast<int>(i);
        }
    }
    fps.value = fps_index;
    fps.detail = impl.target_fps == 1
                     ? "Auto: on a G-SYNC/FreeSync (VRR) screen, a cap just under its refresh (171 at 180 Hz) for the lowest "
                       "latency without tearing; otherwise as fast as the GPU allows."
                 : impl.target_fps == 0
                     ? "Off: no limit, as fast as the GPU allows; each refresh shows the newest frame."
                     : "Caps the frames shown, generated ones included: x2 at 120 fps renders 60 real frames.";
    const bool vk_tab_shown = impl.backend == GraphicsBackend::Vulkan && impl.gpu_state == 1;
    overlay::MenuTab video{vk_tab_shown ? "Display" : "Video",
                           {scale, menu_item(Kind::Toggle, kFullscreen, "Fullscreen",
                                             impl.host.window_rect().fullscreen ? 1 : 0)},
                           "Changes apply immediately.", {}};
    if (impl.gpu_state == 1 && impl.widescreen_offered) { // the GPU renderer stretches the picture; the software one draws the PSP's screen as it is
        overlay::MenuItem wide = menu_item(Kind::Toggle, kWidescreen, "Widescreen", impl.live.widescreen ? 1 : 0);
        wide.detail = "Fills wide windows and screens with a wider view.";
        video.items.push_back(wide);
    }
    if (vk_tab_shown) {
        const bool fsr_loaded = impl.live.fsr_plugin_loaded.load(std::memory_order_relaxed);
        const std::uint32_t upscalers = impl.live.upscalers_available.load(std::memory_order_relaxed);
        const int fsr_mode = LiveSettings::normalize_upscaler(impl.live.upscaler_mode.load(std::memory_order_relaxed));
        const int shown_index = fsr_mode != 0 ? 1 : 0;
        const int fsr_qual = std::clamp(impl.live.fsr_quality.load(std::memory_order_relaxed), 0, 5);
        overlay::MenuItem fsr_item = menu_item(Kind::Choice, kVkFsrMode, "Upscaling", fsr_loaded ? shown_index : 0);
        if (fsr_loaded) {
            // (HelixSR's, which the launcher installs)
            static constexpr const char *kUpscalers[] = {"Off", "FSR4"};
            static constexpr const char *kUpscalerDetails[] = {
                "Renders at display resolution; pick an upscaler to render the 3D at a lower one.",
                "HelixSR's FSR 4: a light FSR 4 network, fast on integrated GPUs."};
            for (int i = 0; i < 2; ++i) {
                std::string name = kUpscalers[i];
                if (!(upscalers & (1u << kUpscalerChoices[i]))) name += " (install in launcher)";
                fsr_item.options.push_back(std::move(name));
            }
            fsr_item.detail = kUpscalerDetails[shown_index];
        } else {
            fsr_item.options = {"Off (no plugin)"};
            fsr_item.detail = "Install FSR4 from the launcher (Settings > Display > Upscaling).";
        }
        video.items.push_back(std::move(fsr_item));
        if (fsr_loaded && fsr_mode != 0) {
            overlay::MenuItem fq_item = menu_item(Kind::Choice, kVkFsrQuality, "Upscaling quality", fsr_qual);
            fq_item.options = {"Native AA", "Ultra Quality", "Quality", "Balanced", "Performance", "Ultra Perf"};
            fq_item.detail = "Internal 3D render scale before upscaling to display resolution.";
            video.items.push_back(std::move(fq_item));
        }
        const bool drs_on = impl.live.dynamic_res.load(std::memory_order_relaxed);
        overlay::MenuItem drs_item = menu_item(Kind::Toggle, kVkDynamicRes, "Dynamic resolution", drs_on ? 1 : 0);
        drs_item.detail =
            "Scales 3D render resolution automatically to hold target FPS; 2D HUD and text stay native resolution.";
        video.items.push_back(std::move(drs_item));
        if (drs_on) {
            const int min_pct = LiveSettings::normalize_dynamic_res_min(
                impl.live.dynamic_res_min.load(std::memory_order_relaxed));
            int min_idx = 2;
            int best_diff = 1000;
            for (int i = 0; i < 5; ++i) {
                const int d = std::abs(kDynamicResMinChoices[i] - min_pct);
                if (d < best_diff) {
                    best_diff = d;
                    min_idx = i;
                }
            }
            overlay::MenuItem drs_min_item = menu_item(Kind::Choice, kVkDynamicResMin, "Min resolution scale", min_idx);
            drs_min_item.options = {"50%", "60%", "70%", "80%", "90%"};
            drs_min_item.detail = "Lowest scale Dynamic resolution can drop to under heavy GPU load.";
            video.items.push_back(std::move(drs_min_item));
        }
        static constexpr const char *kAaDetails[3] = {
            "No anti-aliasing (sharpest native pixels).",
            "FXAA: fast edge smoothing before the 2D HUD; slightly softens textures.",
            "SMAA: reconstructs edge shapes before the 2D HUD; keeps textures sharp.",
        };
        const int aa_mode = LiveSettings::normalize_aa_mode(impl.live.aa_mode.load(std::memory_order_relaxed));
        const bool fsr_resolves_aa = fsr_loaded && fsr_mode != 0;
        overlay::MenuItem aa_item = menu_item(Kind::Choice, kVkAaMode, "Anti-aliasing", aa_mode);
        aa_item.options = {"Off", "FXAA", "SMAA"};
        aa_item.enabled = !fsr_resolves_aa;
        aa_item.detail = fsr_resolves_aa ? "The upscaler anti-aliases; turn upscaling off to choose a method."
                                         : kAaDetails[aa_mode];
        video.items.push_back(std::move(aa_item));
    }
    video.items.push_back(fps);
    video.items.push_back(fg);
    // Texture filtering and the pack: in the Graphics tab when there is one.
    std::vector<overlay::MenuItem> textures;
    textures.push_back(menu_item(Kind::Toggle, kSmooth, "Smooth textures", impl.live.smooth_textures ? 1 : 0));
    textures.back().detail = "Applies bilinear filtering to the game's textures.";
    if (!impl.live.texture_pack_folder.empty()) {
        overlay::MenuItem pack = menu_item(Kind::Toggle, kTexturePack, "Texture pack", impl.live.texture_pack ? 1 : 0);
        pack.detail = "Replaces the game's textures with the selected pack.";
        textures.push_back(pack);
    }
    if (!impl.live.texture_pack_folder.empty() && impl.live.texture_pack) { // its filtering, shown only while it is on
        overlay::MenuItem mips = menu_item(Kind::Toggle, kPackMipmaps, "Texture pack mipmaps", impl.live.texture_pack_mipmaps ? 1 : 0);
        mips.detail = "Smooths distant textures and reduces shimmering.";
        textures.push_back(mips);
        overlay::MenuItem aniso = menu_item(Kind::Choice, kAnisotropy, "Anisotropic filtering");
        for (std::size_t i = 0; i < std::size(kAnisotropyLevels); ++i) {
            aniso.options.push_back(kAnisotropyLevels[i] == 1 ? std::string("Off") : std::to_string(kAnisotropyLevels[i]) + "x");
            if (kAnisotropyLevels[i] <= impl.live.texture_pack_anisotropy) aniso.value = static_cast<int>(i);
        }
        aniso.detail = "Sharpens textures viewed at an angle.";
        textures.push_back(aniso);
    }
    if (!vk_tab_shown) video.items.insert(video.items.end(), textures.begin(), textures.end());
    overlay::MenuItem hud = menu_item(Kind::Choice, kHudSize, "HUD scale");
    for (std::size_t i = 0; i < std::size(kHudSizes); ++i) {
        hud.options.push_back(std::to_string(kHudSizes[i]) + "%");
        if (kHudSizes[i] == impl.live.hud_size) hud.value = static_cast<int>(i);
    }
    hud.detail = "Size of the quest HUD.";
    video.items.push_back(hud);
    // Its own tab, as QoL: only the GPU renderer draws it; its settings unfold while it is on, as Steam's.
    overlay::MenuTab perf_tab{"Perf. Monitor", {}, "Frame rates and hardware use, shown while playing. Changes apply immediately.", {}};
    if (impl.gpu_state == 1) {
        const PerfMonitor::Style &perf = impl.perf_style;
        perf_tab.items.push_back(menu_item(Kind::Heading, 0, "Performance monitor"));
        overlay::MenuItem monitor = menu_item(Kind::Choice, kPerfOverlay, "Show performance monitor", impl.live.perf.corner.load());
        monitor.options = {"Off", "Top-left", "Top-center", "Top-right", "Bottom-right", "Bottom-center", "Bottom-left"};
        monitor.detail = "Hidden while this menu is open.";
        perf_tab.items.push_back(monitor);
        if (impl.live.perf.corner.load() != 0) {
            const int level = static_cast<int>(perf.level);
            overlay::MenuItem detail = menu_item(Kind::Choice, kPerfLevel, "Performance detail level", level);
            detail.options = {"FPS", "FPS details", "CPU & GPU", "Full details"};
            detail.detail = level == 0 ? "The frame rate alone."
                            : level == 1 ? "FSR4 and FG when at work, then FPS with AVG, MAX, 1% low and the frame time."
                            : level == 2 ? "Adds CPU and GPU use."
                                         : "Adds clocks, temperatures, VRAM and RAM.";
            perf_tab.items.push_back(detail);
#if defined(_WIN32)
            if (level >= 3) { // Windows reads the CPU temperature only through a kernel driver
                overlay::MenuItem kernel = menu_item(Kind::Toggle, kPerfKernelMetrics, "Enable kernel driver based metrics (CPU Temperature)",
                                                     perf.kernel_metrics ? 1 : 0);
                kernel.detail = "Uses the PawnIO driver and MHForever's sensor service, installed from the launcher's settings.";
                perf_tab.items.push_back(kernel);
            }
#endif
            perf_tab.items.push_back(menu_item(Kind::Heading, 0, "Appearance"));
            const auto slider = [&](int id, const char *label, int value, int min, int max) {
                overlay::MenuItem row = menu_item(Kind::Slider, id, label, value);
                row.min = min;
                row.max = max;
                row.step = 10;
                perf_tab.items.push_back(row);
            };
            slider(kPerfSize, "Text size scaling", perf.size, 20, 140);
            slider(kPerfSaturation, "Text contrast/saturation", perf.saturation, 0, 100);
            slider(kPerfOpacity, "Background opacity", perf.opacity, 0, 100);
        }
    }
    overlay::MenuTab controls{"Controls", {menu_item(Kind::Heading, 0, "Keyboard")}, "Select an action, then press the new key or button.", {}};
    for (std::size_t i = 0; i < host::kKeyActions.size(); ++i) {
        const int id = kKeyBase + static_cast<int>(i);
        overlay::MenuItem row = menu_item(Kind::Binding, id, std::string(kActionLabels[i]), impl.capture_id == id ? 1 : 0);
        row.text = host::key_label(*host::key_binding(impl.keys, host::kKeyActions[i]));
        controls.items.push_back(row);
    }
    controls.items.push_back(menu_item(Kind::Button, kRestoreKeys, "Restore keyboard defaults"));
    controls.items.push_back(menu_item(Kind::Heading, 0, "Controller"));
    for (std::size_t i = 0; i < kPadButtons; ++i) {
        const int id = kPadBase + static_cast<int>(i);
        overlay::MenuItem row = menu_item(Kind::Binding, id, std::string(kActionLabels[i]), impl.capture_id == id ? 1 : 0);
        row.text = host::pad_label(*host::pad_binding(impl.pad, host::kPadActions[i]));
        controls.items.push_back(row);
    }
    overlay::MenuItem stick = menu_item(Kind::Choice, kPadStick, "Analog stick");
    stick.options = {"Left stick", "Right stick", "None"};
    for (std::size_t i = 0; i < std::size(kStickChoices); ++i) {
        if (impl.pad.stick == kStickChoices[i]) stick.value = static_cast<int>(i);
    }
    controls.items.push_back(stick);
    {
        static constexpr const char *kMenuKeyCodes[] = {"Escape", "F1", "F2", "Tab"};
        overlay::MenuItem mk = menu_item(Kind::Choice, kMenuKey, "Open menu (keyboard)");
        mk.options = {"Esc", "F1", "F2", "Tab"};
        mk.value = 0;
        for (int i = 0; i < 4; ++i) {
            if (impl.menu_key == kMenuKeyCodes[i]) mk.value = i;
        }
        controls.items.push_back(std::move(mk));
        static constexpr const char *kMenuPadCombos[] = {"start+back", "guide", "left_stick+right_stick", "left_shoulder+right_shoulder"};
        overlay::MenuItem mp = menu_item(Kind::Choice, kMenuPad, "Open menu (controller)");
        mp.options = {"Start+Select", "Guide", "L3+R3", "LB+RB"};
        mp.value = 0;
        for (int i = 0; i < 4; ++i) {
            if (impl.menu_pad_binding == kMenuPadCombos[i]) mp.value = i;
        }
        controls.items.push_back(std::move(mp));
    }
    controls.items.push_back(menu_item(Kind::Button, kRestorePad, "Restore controller defaults"));
    v.tabs = {game};
    if (!qol.items.empty()) v.tabs.push_back(std::move(qol));
    v.tabs.push_back(audio);
    v.tabs.push_back(video);
    if (impl.backend == GraphicsBackend::Vulkan && impl.gpu_state == 1) {
        const bool lit_on = impl.live.enhanced_lighting.load(std::memory_order_relaxed);
        const std::uint32_t mask = impl.live.vulkan_effects_mask.load(std::memory_order_relaxed);
        const bool rq_ok = impl.live.ray_query_supported.load(std::memory_order_relaxed);
        const int preset_val = graphics_preset(lit_on, mask);
        const bool custom = preset_val == static_cast<int>(kGraphicsPresets.size());
        overlay::MenuTab vk_tab{"Graphics", {}, "Changes apply immediately.",
                                custom ? "Custom" : kGraphicsPresets[static_cast<std::size_t>(preset_val)].name};
        overlay::MenuItem preset_item = menu_item(Kind::Choice, kVkPreset, "Quality preset", preset_val);
        for (const GraphicsPreset &p : kGraphicsPresets) preset_item.options.push_back(p.name);
        if (custom) preset_item.options.push_back("Custom");
        preset_item.detail = custom ? kCustomPresetHelp : kGraphicsPresets[static_cast<std::size_t>(preset_val)].help;
        vk_tab.items.push_back(std::move(preset_item));
        // Original's look has none of them: a preset turns them on.
        for (std::size_t li = 0; li < kGraphicsLadders.size(); ++li) {
            const GraphicsLadder &ladder = *kGraphicsLadders[li];
            const int level = lit_on ? ladder_level(ladder, mask) : 0;
            overlay::MenuItem item = menu_item(Kind::Choice, kVkLevelBase + static_cast<int>(li), ladder.label,
                                               level < 0 ? ladder.count : level);
            for (int i = 0; i < ladder.count; ++i) {
                const GraphicsLevel &lv = ladder.levels[static_cast<std::size_t>(i)];
                item.options.push_back(std::string(lv.name) + ((lv.bits & kVkEffectRayTracing) && !rq_ok ? " (N/A)" : ""));
            }
            if (level < 0) item.options.push_back("Custom");
            item.enabled = lit_on;
            item.detail = !lit_on    ? "Pick a preset to turn on the added lighting."
                          : level < 0 ? "A custom mix: pick a level."
                                      : ladder.levels[static_cast<std::size_t>(level)].help;
            if (lit_on && level >= 0 && (ladder.levels[static_cast<std::size_t>(level)].bits & kVkEffectRayTracing) &&
                !rq_ok) {
                item.detail = "Not available: needs a GPU/driver with VK_KHR_ray_query support.";
            }
            vk_tab.items.push_back(std::move(item));
        }
        if (lit_on) {
            vk_tab.items.push_back(menu_item(Kind::Heading, 0, "Effects"));
            for (const GraphicsEffect &e : kGraphicsEffects) {
                overlay::MenuItem item = menu_item(Kind::Toggle, kVkAo + std::countr_zero(static_cast<std::uint32_t>(e.bit)),
                                                   e.label, (mask & e.bit) != 0u ? 1 : 0);
                item.detail = e.help;
                vk_tab.items.push_back(std::move(item));
            }
        }
        vk_tab.items.push_back(menu_item(Kind::Heading, 0, "Textures"));
        vk_tab.items.insert(vk_tab.items.end(), textures.begin(), textures.end());
        v.tabs.push_back(std::move(vk_tab));
    }
    if (!perf_tab.items.empty()) v.tabs.push_back(std::move(perf_tab));
    v.tabs.push_back(controls);
    if (impl.can_go_online) v.tabs.push_back(menu_online(impl));
    if (!impl.friends_file.empty()) v.tabs.push_back(menu_friends(impl));
    return v;
}

overlay::MenuView menu_confirm_quit(const Frontend::Impl &impl) {
    using Kind = overlay::MenuItem::Kind;
    overlay::MenuView v;
    menu_heading(v, impl);
    overlay::MenuItem yes = menu_item(Kind::Button, kQuitYes, "Quit without saving");
    yes.danger = true;
    v.tabs = {overlay::MenuTab{"Quit the game?", {menu_item(Kind::Button, kQuitNo, "Keep playing"), yes},
                               "Unsaved progress will be lost.", {}}};
    return v;
}

// MHF_MENU_SHOTS=<dir> (a developer check that every label fits): once the game runs, writes each section of the menu,
// scrolled through, and the quit question as raw premultiplied RGBA files, named <view>-<section>-<page>-<w>x<h>.rgba,
// at a large and a small window.
void dump_menu_shots(Frontend::Impl &impl, const std::filesystem::path &dir) {
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    overlay::MenuRenderer renderer(impl.font_directory);
    const auto shoot = [&](const char *name, overlay::MenuView view) {
        overlay::Menu menu;
        menu.set(std::move(view));
        for (int t = 0; t < static_cast<int>(menu.view().tabs.size()); ++t) {
            menu.click_tab(t);
            menu.scroll_by(-1e6f, renderer.layout(menu.view())); // each section from its top
            menu.sync_scroll(0.0f);
            for (int page = 0; page < 20; ++page) {
                const overlay::MenuLayout layout = renderer.layout(menu.view());
                // The size shown_size gives a 1920x1080 and a 1280x800 window: every window gets the same layout.
                for (const auto [w, h] : {std::pair{1920, 1088}, std::pair{1280, 725}}) {
                    std::vector<std::uint32_t> pixels;
                    if (!renderer.render(menu.view(), w, h, pixels, true)) return;
                    char file[96];
                    std::snprintf(file, sizeof file, "%s-%02d-%02d-%dx%d.rgba", name, t, page, w, h);
                    std::ofstream(dir / file, std::ios::binary)
                        .write(reinterpret_cast<const char *>(pixels.data()),
                               static_cast<std::streamsize>(pixels.size() * sizeof(std::uint32_t)));
                }
                if (layout.scroll >= layout.max_scroll) break;
                menu.scroll_by(layout.content.h * 0.8f, layout);
                menu.sync_scroll(std::min(layout.max_scroll, layout.scroll + layout.content.h * 0.8f));
            }
        }
    };
    shoot("main", menu_main(impl));
    shoot("quit", menu_confirm_quit(impl));
    std::fprintf(stderr, "[menu-shots] written to %s\n", dir.string().c_str());
}

// When the launcher asked for it, writes what the player chose in the menu (bindings, volumes, room) where it will find
// it: the choice then survives the session (the launcher folds the file into its settings).
void save_controls(const Frontend::Impl &impl) {
    if (impl.controls_file.empty()) return;
    std::error_code ec;
    std::filesystem::path temp = impl.controls_file;
    temp += ".tmp";
    {
        std::ofstream out(temp, std::ios::trunc);
        if (!out) {
            std::fprintf(stderr, "[frontend] could not open the temporary controls file\n");
            return;
        }
        out << "keymap=" << host::format_keymap(impl.keys) << "\npadmap=" << host::format_padmap(impl.pad) << "\n";
        out << "menu-key=" << impl.menu_key << "\nmenu-pad=" << impl.menu_pad_binding << "\n";
        out << "music-volume=" << impl.music_volume << "\nsfx-volume=" << impl.sfx_volume << "\n";
        if (impl.song_spot) out << "horn-songs-place=" << overlay::format_song_spot(*impl.song_spot) << "\n";
        if (impl.songs_offered) out << "horn-songs=" << (impl.songs_on ? "true" : "false") << "\n";
        if (impl.hud_size_changed) out << "hud-size=" << impl.live.hud_size.load() << "\n";
        if (impl.scale_changed) out << "option.scale=" << impl.render_scale << "\n";
        if (impl.fullscreen_changed) out << "option.fullscreen=" << (impl.host.window_rect().fullscreen ? "true" : "false") << "\n";
        if (impl.smooth_changed) out << "option.smoothTextures=" << (impl.live.smooth_textures.load() ? "true" : "false") << "\n";
        if (impl.widescreen_known) out << "option.widescreen=" << (impl.live.widescreen ? "true" : "false") << "\n";
        if (impl.pack_filter_changed) {
            out << "option.packMipmaps=" << (impl.live.texture_pack_mipmaps ? "true" : "false") << "\n";
            out << "option.anisotropy=" << impl.live.texture_pack_anisotropy.load() << "\n";
        }
        if (impl.shadows_known) {
            out << "option.projectedShadows=" << (impl.live.shadow ? "true" : "false") << "\n";
            out << "option.wholeMapShadows=" << (impl.live.shadow_whole_map ? "true" : "false") << "\n";
            out << "option.shadowQuality=" << impl.live.shadow_quality.load() << "\n";
            out << "option.shadowDarkness=" << static_cast<int>(impl.live.shadow_strength * 100.0f + 0.5f) << "\n";
        }
        if (impl.perf_known) {
            const PerfMonitor::Style &perf = impl.perf_style;
            out << "option.perfOverlay=" << impl.live.perf.corner.load() << "\n";
            out << "option.perfOverlayLevel=" << static_cast<int>(perf.level) << "\n";
            out << "option.perfOverlayKernelMetrics=" << (perf.kernel_metrics ? "true" : "false") << "\n";
            out << "option.perfOverlaySize=" << perf.size << "\n";
            out << "option.perfOverlaySaturation=" << perf.saturation << "\n";
            out << "option.perfOverlayOpacity=" << perf.opacity << "\n";
        }
        if (impl.frame_gen_known) {
            out << "option.frameGen=" << impl.frame_gen << "\n";
            out << "option.fps=" << impl.target_fps << "\n";
        }
        if (impl.vulkan_lighting_known) {
            const std::uint32_t m = impl.live.vulkan_effects_mask.load(std::memory_order_relaxed);
            out << "option.aaMode=" << impl.live.aa_mode.load(std::memory_order_relaxed) << "\n";
            out << "option.upscaler=" << impl.live.upscaler_mode.load(std::memory_order_relaxed) << "\n";
            out << "option.fsrQuality=" << impl.live.fsr_quality.load(std::memory_order_relaxed) << "\n";
            out << "option.dynamicRes=" << (impl.live.dynamic_res.load(std::memory_order_relaxed) ? "true" : "false") << "\n";
            out << "option.dynamicResMin=" << LiveSettings::normalize_dynamic_res_min(
                impl.live.dynamic_res_min.load(std::memory_order_relaxed)) << "\n";
            out << "option.enhancedLighting=" << (impl.live.enhanced_lighting ? "true" : "false") << "\n";
            for (const auto &[key, bit] : kVulkanEffectSettings) {
                out << "option." << key << "=" << ((m & bit) ? "true" : "false") << "\n";
            }
        }
        for (const Frontend::GameOption &o : impl.game_options) {
            out << "option." << o.setting << "=";
            if (o.slider || !o.choices.empty()) out << o.value << "\n";
            else out << (o.value != 0 ? "true" : "false") << "\n";
        }
        if (impl.room_known) out << "room=" << impl.room << "\n" << "server=" << impl.server << "\n"; // the launcher offers them next time
        out.close();
        if (!out) {
            std::fprintf(stderr, "[frontend] could not write the controls file\n");
            std::filesystem::remove(temp, ec);
            return;
        }
    }
    std::filesystem::rename(temp, impl.controls_file, ec); // replaces the previous file in one step
    if (ec) std::fprintf(stderr, "[frontend] could not save the controls: %s\n", ec.message().c_str());
}

// Applies the bindings at once and saves them for the launcher.
void apply_bindings(Frontend::Impl &impl) {
    impl.host.set_keymap(impl.keys);
    impl.host.set_padmap(impl.pad);
    save_controls(impl);
}

// Applies the volumes at once and saves them for the launcher, which otherwise starts the game with its own again.
void apply_volumes(Frontend::Impl &impl, Runtime &rt) {
    rt.set_volumes(impl.music_volume, impl.sfx_volume);
    save_controls(impl);
}

// Shows the menu's main view again.
void show_main(Frontend::Impl &impl) { impl.menu.set(menu_main(impl)); }

// Starts or stops the performance overlay as its settings ask, and hands them over.
void sync_perf_monitor(Frontend::Impl &impl, const Runtime &rt) {
    if (impl.live.perf.corner.load() == 0 || impl.gpu_state != 1) {
        impl.perf_monitor.reset();
        impl.last_perf_style.reset();
        return;
    }
    PerfMonitor::Style style = impl.perf_style;
    style.hidden = impl.menu_open.load();
    if (impl.perf_monitor) {
        if (!impl.last_perf_style ||
            impl.last_perf_style->level != style.level ||
            impl.last_perf_style->kernel_metrics != style.kernel_metrics ||
            impl.last_perf_style->size != style.size ||
            impl.last_perf_style->saturation != style.saturation ||
            impl.last_perf_style->opacity != style.opacity ||
            impl.last_perf_style->hidden != style.hidden) {
            impl.perf_monitor->set_style(style);
            impl.last_perf_style = style;
        }
    } else {
        impl.perf_monitor.emplace(impl.live, rt.options().font_directory, style);
        impl.last_perf_style = style;
    }
}

// Builds the view shown again (its hints follow the keyboard or the controller).
void refresh_menu(Frontend::Impl &impl) {
    if (impl.menu_confirming_quit) impl.menu.set(menu_confirm_quit(impl));
    else impl.menu.set(menu_main(impl));
}

// Gives the game another room ("" for the public halls) and says when it applies.
void change_room(Frontend::Impl &impl, Runtime &rt, const std::string &room) {
    impl.room = room;
    if (!room.empty()) impl.last_room = room;
    rt.set_adhoc_room(room);
    const std::string where = room.empty() ? "the public halls" : "the halls of room " + format_adhoc_room_code(room);
    impl.room_note = rt.adhoc_in_hall() ? "You are in a hall now: you see " + where + " once you leave it and enter again."
                                        : "Next time you enter the Gathering Hall you see " + where + ".";
    apply_bindings(impl);
    refresh_menu(impl);
}

// Reads the launcher's friends file again when it changed (at most once a second). True when the list changed, or
// when an invite's wait ended (the row shows Invite again).
bool look_at_friends(Frontend::Impl &impl) {
    if (impl.friends_file.empty()) return false;
    const auto now = std::chrono::steady_clock::now();
    if (now - impl.friends_looked < std::chrono::seconds(1)) return false;
    impl.friends_looked = now;
    // An invite's wait running out, or the time friends can add the player counting down, shows in the menu.
    const bool waited = std::erase_if(impl.invited, [&](const auto &i) { return now - i.second >= kInviteWait; }) > 0 ||
                        impl.me.add_until > 0;
    if (impl.me.add_until > 0 && impl.me.add_until <= unix_now()) impl.me.add_until = 0;
    std::error_code ec;
    const auto time = std::filesystem::last_write_time(impl.friends_file, ec);
    if (ec || time == impl.friends_time) return waited;
    impl.friends_time = time;
    FriendsFile file = read_friends(impl.friends_file);
    impl.friends = std::move(file.friends);
    impl.me = std::move(file.me);
    impl.requests = std::move(file.requests);
    impl.searches = std::move(file.searches);
    return true;
}

// Looks at the hall the game is in (at most once a second). True when who is there changed.
bool look_at_hall(Frontend::Impl &impl, Runtime &rt) {
    const auto now = std::chrono::steady_clock::now();
    if (now - impl.hall_looked < std::chrono::seconds(1)) return false;
    impl.hall_looked = now;
    Runtime::AdhocHall hall = rt.adhoc_hall();
    if (hall.in == impl.hall.in && hall.room == impl.hall.room && hall.players == impl.hall.players && hall.diagnostics == impl.hall.diagnostics) return false;
    impl.hall = std::move(hall);
    return true;
}

// Gives the game another ad hoc server and says when it applies.
void change_server(Frontend::Impl &impl, Runtime &rt, const std::string &host) {
    impl.server = host;
    rt.set_adhoc_server(host);
    if (!impl.online && !host.empty()) { // going online: the room the game keeps (the public halls unless one was set)
        impl.room = rt.adhoc_room();
        if (!impl.room.empty()) impl.last_room = impl.room;
        impl.room_known = true;
        impl.hall_looked = {};
    }
    impl.online = !host.empty();
    const std::string name = host.empty() ? "offline play" : server_name(host);
    const std::string where = host.empty() ? "the Gathering Hall stays on this computer" : "you meet the players on " + name;
    impl.room_note = rt.adhoc_server_pending() ? "You are in a hall or a quest now: you move to " + name + " once you leave it."
                                               : "Next time you enter the Gathering Hall " + where + ".";
    apply_bindings(impl);
}

// A friend's row in the Online tab: Join their room (or their invite), Invite them to the player's, or put an invite away.
void friend_pressed(Frontend::Impl &impl, Runtime &rt, std::size_t index, const std::string &action) {
    if (index >= impl.friends.size()) return;
    const Frontend::Impl::Friend f = impl.friends[index];
    const std::string name = f.name.empty() ? "your friend" : f.name;
    if (action == "Join") {
        if (f.invite) friend_action(impl.friend_actions_file, "dismiss", f.key);
        if (f.server != impl.server) change_server(impl, rt, f.server);
        const std::string server_note = impl.room_note;
        const std::string room = room_key(f.server, f.room);
        if (!f.room.empty() && !impl.friend_rooms.contains(room)) impl.friend_rooms[room] = f.name.empty() ? "Your friend" : f.name;
        change_room(impl, rt, f.room);
        if (rt.adhoc_server_pending()) impl.room_note = server_note;
        impl.room_note = "Joining " + name + ". " + impl.room_note;
        std::erase_if(impl.friends, [&](const Frontend::Impl::Friend &x) { return x.invite && x.key == f.key; });
    } else if (action == "Invite" || action == "Invited") {
        // A press on "Invited" sends again only once the wait is over (the row was drawn before it ended).
        const auto now = std::chrono::steady_clock::now();
        const auto sent = impl.invited.find(f.key);
        if (sent != impl.invited.end() && now - sent->second < kInviteWait) return;
        impl.invited[f.key] = now;
        friend_action(impl.friend_actions_file, "invite", f.key);
        impl.room_note = "Invite sent to " + name + ".";
    } else if (action == "Not now") {
        friend_action(impl.friend_actions_file, "dismiss", f.key);
        std::erase_if(impl.friends, [&](const Frontend::Impl::Friend &x) { return x.invite && x.key == f.key; });
    }
    refresh_menu(impl);
}

// The code field the keyboard types into: the room's (Online) or a friend's (Friends).
std::string &typed_code(Frontend::Impl &impl) { return impl.typing_field == kAddFriend ? impl.friend_typed : impl.code_typed; }
std::size_t code_length(const Frontend::Impl &impl) { return impl.typing_field == kAddFriend ? 16 : 8; }

// A row of the Friends section: a friend's (as in Online, and Remove), a request's or a search's.
void friends_tab_pressed(Frontend::Impl &impl, Runtime &rt, int id, const std::string &action) {
    if (id >= kSearchBase) {
        const auto i = static_cast<std::size_t>(id - kSearchBase);
        if (i >= impl.searches.size()) return;
        friend_action(impl.friend_actions_file, "cancel", impl.searches[i].code);
        impl.searches.erase(impl.searches.begin() + static_cast<std::ptrdiff_t>(i));
    } else if (id >= kRequestBase) {
        const auto i = static_cast<std::size_t>(id - kRequestBase);
        if (i >= impl.requests.size()) return;
        const Frontend::Impl::Request r = impl.requests[i];
        const std::string name = r.name.empty() ? "them" : r.name;
        if (action == "Accept") {
            friend_action(impl.friend_actions_file, "accept", r.key);
            impl.friends_note = "You and " + name + " are friends now.";
        } else if (action == "Block") {
            friend_action(impl.friend_actions_file, "block", r.key);
            impl.friends_note = "Blocked: " + name + " can no longer ask you.";
        } else {
            friend_action(impl.friend_actions_file, "decline", r.key);
            impl.friends_note.clear();
        }
        impl.requests.erase(impl.requests.begin() + static_cast<std::ptrdiff_t>(i));
    } else {
        const auto i = static_cast<std::size_t>(id - kFriendsTabBase);
        if (i >= impl.friends.size()) return;
        const std::string key = impl.friends[i].key;
        if (action == "Remove…") {
            impl.friend_removing = key;
        } else if (action == "Keep") {
            impl.friend_removing.clear();
        } else if (action == "Remove") {
            friend_action(impl.friend_actions_file, "remove", key);
            impl.friends_note = (impl.friends[i].name.empty() ? std::string("Your friend") : impl.friends[i].name) + " is no longer your friend.";
            impl.friend_removing.clear();
            std::erase_if(impl.friends, [&](const Frontend::Impl::Friend &f) { return f.key == key; });
        } else {
            return friend_pressed(impl, rt, i, action); // Join, Invite, Not now
        }
    }
    refresh_menu(impl);
}

// Typing into a code field (`field`: kJoinRoom or kAddFriend) with the keyboard, or not.
void set_code_typing(Frontend::Impl &impl, bool on, int field = kJoinRoom) {
    if (impl.code_typing == on && !impl.code_keyboard && (!on || impl.typing_field == field)) return;
    if (on) impl.typing_field = field;
    impl.code_typing = on;
    impl.code_keyboard = false;
    impl.host.set_text_input(on);
    refresh_menu(impl);
}

// The on-screen keyboard under the code field, for a controller; the keyboard types meanwhile too.
void set_code_keyboard(Frontend::Impl &impl, bool on, int field = kJoinRoom) {
    if (on) impl.typing_field = field;
    impl.code_keyboard = on;
    impl.code_typing = false;
    impl.host.set_text_input(on);
    refresh_menu(impl);
}

// Joins the room whose code was typed or picked.
void join_typed_room(Frontend::Impl &impl, Runtime &rt) {
    const std::string code = adhoc_room_code(impl.code_typed);
    impl.code_typing = false;
    impl.code_keyboard = false;
    impl.host.set_text_input(false);
    if (code.empty()) {
        impl.room_note = "That is not a room code: 8 letters and digits, like K7QF-29XM.";
        refresh_menu(impl);
        return;
    }
    impl.code_typed.clear();
    change_room(impl, rt, code);
}

// One more character of a code `length` characters long: a dash comes by itself after every four (typed ones are
// skipped).
void type_code_char(std::string &typed, char c, std::size_t length) {
    const auto chars = static_cast<std::size_t>(std::count_if(typed.begin(), typed.end(), [](char x) { return x != '-'; }));
    if (c == '-' || chars >= length) return;
    if (chars > 0 && chars % 4 == 0 && typed.back() != '-') typed.push_back('-');
    typed.push_back(c);
}

// Asks the launcher to look for the friend whose code was typed or picked.
void add_typed_friend(Frontend::Impl &impl) {
    const std::string code = mhf::net::normalize_friend_code(impl.friend_typed);
    impl.code_typing = false;
    impl.code_keyboard = false;
    impl.host.set_text_input(false);
    if (code.empty()) {
        impl.friends_note = "That is not a friend code: 16 letters and digits, like 0V0A-XKBA-SJZ1-VV98.";
    } else if (code == impl.me.code) {
        impl.friends_note = "That is your own code.";
    } else {
        friend_action(impl.friend_actions_file, "add", code);
        if (std::none_of(impl.searches.begin(), impl.searches.end(), [&](const auto &x) { return x.code == code; })) {
            impl.searches.push_back({code, "searching"}); // until the launcher says more
        }
        impl.friend_typed.clear();
        impl.friends_note.clear();
    }
    refresh_menu(impl);
}

// The code typed or picked: Enter or the keyboard's last key.
void submit_code(Frontend::Impl &impl, Runtime &rt) {
    if (impl.typing_field == kAddFriend) add_typed_friend(impl);
    else join_typed_room(impl, rt);
}

// One character less, and the dash with it.
void erase_code_char(std::string &typed) {
    if (!typed.empty()) typed.pop_back();
    if (!typed.empty() && typed.back() == '-') typed.pop_back();
}

void end_capture(Frontend::Impl &impl) {
    if (impl.capture_id == 0) return;
    impl.capture_id = 0;
    impl.host.set_capture(false);
    refresh_menu(impl);
}

// Gives `value` to `action`. No other action keeps it: one that had it takes what this one had. A pad button may hold
// several sources ("left_shoulder+left_trigger"): the new one is taken out of those lists.
template <typename Bindings, typename Lookup>
void assign_binding(Bindings &bindings, Lookup binding_of, std::string_view action, const std::string &value, bool pad) {
    std::string *slot = binding_of(bindings, action);
    if (slot == nullptr) return;
    const std::string previous = *slot;
    if (!value.empty()) {
        const std::size_t count = pad ? kPadButtons : host::kKeyActions.size();
        for (std::size_t i = 0; i < count; ++i) {
            std::string *other = binding_of(bindings, pad ? host::kPadActions[i] : host::kKeyActions[i]);
            if (other == nullptr || other == slot) continue;
            if (!pad) {
                if (*other == value) *other = previous;
                continue;
            }
            std::string rest;
            bool found = false;
            std::size_t start = 0;
            while (start <= other->size()) {
                const std::size_t plus = other->find('+', start);
                const std::string part = other->substr(start, plus == std::string::npos ? std::string::npos : plus - start);
                if (part == value) found = true;
                else if (!part.empty()) rest += (rest.empty() ? "" : "+") + part;
                if (plus == std::string::npos) break;
                start = plus + 1;
            }
            if (found) *other = rest.empty() ? previous : rest;
        }
    }
    *slot = value;
}

// What the player pressed while a Controls row waited for it.
void handle_capture(Frontend::Impl &impl) {
    const bool pad_row = impl.capture_id >= kPadBase;
    const std::size_t index = static_cast<std::size_t>(impl.capture_id - (pad_row ? kPadBase : kKeyBase));
    for (const host::CapturedInput &c : impl.host.take_captured()) {
        if (c.pad != pad_row) continue; // a keyboard row takes a key, a controller row a button
        if (!c.pad && c.name == "Escape") {
            end_capture(impl);
            return;
        }
        if (!c.pad && c.name == "F11") continue; // the game keeps it for fullscreen
        std::string value = c.name;
        if (!c.pad && (c.name == "Backspace" || c.name == "Delete")) value.clear();
        if (pad_row) {
            assign_binding(impl.pad, [](host::PadBindings &b, std::string_view a) { return host::pad_binding(b, a); }, host::kPadActions[index], value, true);
        } else {
            assign_binding(impl.keys, [](host::KeyBindings &b, std::string_view a) { return host::key_binding(b, a); }, host::kKeyActions[index], value, false);
        }
        apply_bindings(impl);
        end_capture(impl);
        return;
    }
}

// What the menu reported (a key, a click, a drag). False once the menu should close.
bool menu_handle(Frontend::Impl &impl, Runtime &rt, const overlay::Menu::Event &e) {
    switch (e.kind) {
    case overlay::Menu::Event::Kind::Back:
        if (impl.code_typing || impl.code_keyboard) {
            set_code_typing(impl, false);
            return true;
        }
        if (impl.menu_confirming_quit) {
            impl.menu_confirming_quit = false;
            show_main(impl);
            return true;
        }
        return false;
    case overlay::Menu::Event::Kind::Activated:
        switch (e.id) {
        case kResume: return false;
        case kSongMove: // the menu closes, and the songs are moved over the game
            impl.song_placing_requested = impl.songs_seen.has_value() && impl.gpu_state == 1;
            return false;
        case kQuit:
            impl.menu_confirming_quit = true;
            impl.menu.set(menu_confirm_quit(impl));
            return true;
        case kQuitNo:
            impl.menu_confirming_quit = false;
            show_main(impl);
            return true;
        case kQuitYes:
            rt.exit_program_from_host(0);
            return false;
        case kRestoreKeys:
            impl.keys = host::KeyBindings{};
            apply_bindings(impl);
            refresh_menu(impl);
            return true;
        case kRestorePad:
            impl.pad = host::PadBindings{};
            apply_bindings(impl);
            refresh_menu(impl);
            return true;
        case kCheckRelays:
            if (!impl.relay_check.joinable()) {
                impl.relay_check = std::jthread([&impl](std::stop_token stop) {
                    for (const auto &server : kServers) {
                        if (stop.stop_requested()) return;
                        impl.relay_times[server.host] = check_adhoc_relay(std::string(server.host), stop);
                    }
                    impl.relay_check_done = true;
                });
                refresh_menu(impl);
            }
            return true;
        case kFriendsMore:
            impl.friends_expanded = !impl.friends_expanded;
            refresh_menu(impl);
            return true;
        case kRoomCode:
            if (e.action == 1) { // New code, or Leave someone's room: a private room of the player's own
                const std::optional<std::string> owner = room_owner(impl);
                const std::string left = !owner || owner->empty() ? std::string() : *owner + "'s room";
                const std::string fresh = new_adhoc_room_code();
                impl.own_rooms.insert(fresh);
                change_room(impl, rt, fresh);
                if (!left.empty()) impl.room_note = "You left " + left + ". This room is yours: only those you give its code to come in.";
                refresh_menu(impl);
            } else {
                impl.host.set_clipboard_text(format_adhoc_room_code(impl.room));
                impl.room_note = "Copied " + format_adhoc_room_code(impl.room) + ". Send it to your friends.";
                refresh_menu(impl);
            }
            return true;
        case kJoinRoom:
            if (e.action == 0) { // Paste
                const std::string clip = impl.host.clipboard_text();
                const std::string code = adhoc_room_code(clip);
                impl.code_typed = code.empty() ? clip.substr(0, 9) : format_adhoc_room_code(code);
                if (code.empty()) impl.room_note = "The clipboard holds no room code (8 letters and digits, like K7QF-29XM).";
                refresh_menu(impl);
            } else if (e.action == 1) {
                join_typed_room(impl, rt);
            } else if (impl.menu_pad_used && !impl.menu.view().pointer) { // the field, with a controller: a keyboard pops up
                set_code_keyboard(impl, !(impl.code_keyboard && impl.typing_field == kJoinRoom), kJoinRoom);
            } else { // with the keyboard or the mouse: type into it
                set_code_typing(impl, !(impl.code_typing && impl.typing_field == kJoinRoom), kJoinRoom);
            }
            return true;
        case kAddFriend:
            if (e.action == 0) { // Paste
                const std::string clip = impl.host.clipboard_text();
                const std::string code = mhf::net::normalize_friend_code(clip);
                impl.friend_typed = code.empty() ? clip.substr(0, 19) : mhf::net::format_friend_code(code);
                impl.friends_note = code.empty() ? "The clipboard holds no friend code (16 letters and digits)." : "";
                refresh_menu(impl);
            } else if (e.action == 1) {
                add_typed_friend(impl);
            } else if (impl.menu_pad_used && !impl.menu.view().pointer) {
                set_code_keyboard(impl, !(impl.code_keyboard && impl.typing_field == kAddFriend), kAddFriend);
            } else {
                set_code_typing(impl, !(impl.code_typing && impl.typing_field == kAddFriend), kAddFriend);
            }
            return true;
        case kFriendCode:
            if (e.action == 0 || e.action < 0) { // Copy (the card itself too)
                impl.host.set_clipboard_text(mhf::net::format_friend_code(impl.me.code));
                impl.friends_note = "Copied your friend code " + mhf::net::format_friend_code(impl.me.code) + ".";
            } else if (impl.me.add_until > unix_now()) { // Stop
                friend_action(impl.friend_actions_file, "close", "-");
                impl.me.add_until = 0;
                impl.friends_note.clear();
            } else { // Let friends add me, for ten minutes (the launcher's window)
                friend_action(impl.friend_actions_file, "open", "-");
                impl.me.add_until = unix_now() + 600;
                impl.friends_note = "Give your friend your code: they add it within ten minutes.";
            }
            refresh_menu(impl);
            return true;
        default:
            if (e.id >= kFriendsTabBase && e.id < kSearchBase + 1000 && e.action >= 0) {
                const auto &rows = impl.menu.view().items();
                const auto row = std::find_if(rows.begin(), rows.end(), [&](const overlay::MenuItem &m) { return m.id == e.id; });
                if (row != rows.end() && e.action < static_cast<int>(row->actions.size())) {
                    friends_tab_pressed(impl, rt, e.id, row->actions[static_cast<std::size_t>(e.action)]);
                }
            } else if (e.id >= kFriendBase && e.id < kFriendBase + 1000 && e.action >= 0) {
                const auto &rows = impl.menu.view().items();
                const auto row = std::find_if(rows.begin(), rows.end(), [&](const overlay::MenuItem &m) { return m.id == e.id; });
                if (row != rows.end() && e.action < static_cast<int>(row->actions.size())) {
                    friend_pressed(impl, rt, static_cast<std::size_t>(e.id - kFriendBase), row->actions[static_cast<std::size_t>(e.action)]);
                }
            } else if (e.id >= kGameActionBase && e.id < kGameActionBase + static_cast<int>(impl.game_actions.size())) {
                Frontend::GameAction &a = impl.game_actions[static_cast<std::size_t>(e.id - kGameActionBase)];
                if (a.choices.empty() && (!a.enabled || a.enabled()) && a.triggered) {
                    impl.qol_note = a.triggered(a.value);
                    refresh_menu(impl);
                }
            } else if (e.id >= kKeyBase && e.id < kPadBase + static_cast<int>(kPadButtons)) { // a Controls row: wait for the new key or button
                const bool same = impl.capture_id == e.id;
                impl.capture_id = same ? 0 : e.id;
                impl.host.set_capture(!same);
                refresh_menu(impl);
            }
            return true;
        }
    case overlay::Menu::Event::Kind::Key: // the on-screen keyboard of a code field
        if (e.value == kCodeJoin) {
            submit_code(impl, rt);
            return true;
        }
        if (e.value == kCodeDelete) erase_code_char(typed_code(impl));
        else if (e.value >= 0 && e.value < kCodeDelete) type_code_char(typed_code(impl), kCodeAlphabet[static_cast<std::size_t>(e.value)], code_length(impl));
        refresh_menu(impl);
        return true;
    case overlay::Menu::Event::Kind::Changed:
        if (e.id >= kGameActionBase && e.id < kGameActionBase + static_cast<int>(impl.game_actions.size())) {
            Frontend::GameAction &a = impl.game_actions[static_cast<std::size_t>(e.id - kGameActionBase)];
            if (!a.choices.empty()) {
                a.value = std::clamp(e.value, 0, static_cast<int>(a.choices.size()) - 1);
                if (a.triggered) impl.qol_note = a.triggered(a.value);
                refresh_menu(impl);
            }
            return true;
        }
        if (e.id >= kGameOptionBase && e.id < kGameOptionBase + static_cast<int>(impl.game_options.size())) {
            Frontend::GameOption &o = impl.game_options[static_cast<std::size_t>(e.id - kGameOptionBase)];
            if (!o.choices.empty()) o.value = std::clamp(e.value, 0, static_cast<int>(o.choices.size()) - 1);
            else o.value = o.slider ? std::clamp(e.value, o.min, o.max) : (e.value != 0 ? 1 : 0);
            if (o.changed) o.changed(o.value);
            save_controls(impl); // the launcher keeps it for the next time
            if (!o.slider && o.choices.empty()) refresh_menu(impl); // rows shown with this switch come and go
            return true;
        }
        switch (e.id) {
        case kFineVolume: impl.fine_volume = e.value != 0; refresh_menu(impl); break;
        case kMusic: impl.music_volume = e.value / 10.0; apply_volumes(impl, rt); break;
        case kSfx: impl.sfx_volume = e.value / 10.0; apply_volumes(impl, rt); break;
        case kFullscreen:
            impl.host.toggle_fullscreen();
            impl.fullscreen_changed = true;
            save_controls(impl);
            break;
        case kSmooth:
            impl.live.smooth_textures = e.value != 0;
            impl.smooth_changed = true;
            save_controls(impl);
            break;
        case kTexturePack:
            impl.live.texture_pack = e.value != 0;
            refresh_menu(impl); // its mipmaps and anisotropic filtering show with it
            break;
        case kPackMipmaps:
            impl.live.texture_pack_mipmaps = e.value != 0;
            impl.pack_filter_changed = true;
            save_controls(impl); // the launcher keeps it for the next time
            break;
        case kAnisotropy:
            if (e.value >= 0 && e.value < static_cast<int>(std::size(kAnisotropyLevels))) {
                impl.live.texture_pack_anisotropy = kAnisotropyLevels[e.value];
                impl.pack_filter_changed = true;
                save_controls(impl);
            }
            break;
        case kVkPreset:
            if (e.value >= 0 && e.value < static_cast<int>(kGraphicsPresets.size())) { // (not Custom)
                const std::uint32_t m = impl.live.vulkan_effects_mask.load(std::memory_order_relaxed);
                impl.live.enhanced_lighting.store(kGraphicsPresets[static_cast<std::size_t>(e.value)].lighting,
                                                  std::memory_order_relaxed);
                impl.live.vulkan_effects_mask.store(with_preset(m, e.value), std::memory_order_relaxed);
                impl.vulkan_lighting_known = true;
                save_controls(impl);
            }
            refresh_menu(impl);
            break;
        case kVkLevelBase:
        case kVkLevelBase + 1:
        case kVkLevelBase + 2: {
            const GraphicsLadder &ladder = *kGraphicsLadders[static_cast<std::size_t>(e.id - kVkLevelBase)];
            if (e.value >= 0 && e.value < ladder.count) { // (not Custom)
                const std::uint32_t m = impl.live.vulkan_effects_mask.load(std::memory_order_relaxed);
                impl.live.vulkan_effects_mask.store(with_level(ladder, m, e.value), std::memory_order_relaxed);
                impl.vulkan_lighting_known = true;
                save_controls(impl);
            }
            refresh_menu(impl);
            break;
        }
        case kVkFsrMode: {
            const int mode = kUpscalerChoices[std::clamp(e.value, 0, 1)];
            if (impl.live.fsr_plugin_loaded.load(std::memory_order_relaxed) &&
                (impl.live.upscalers_available.load(std::memory_order_relaxed) & (1u << mode))) {
                impl.live.upscaler_mode.store(mode, std::memory_order_relaxed);
                impl.vulkan_lighting_known = true;
                save_controls(impl);
            }
            refresh_menu(impl); // (an upscaler that isn't here: back to the one in use)
            break;
        }
        case kVkFsrQuality:
            impl.live.fsr_quality.store(std::clamp(e.value, 0, 5), std::memory_order_relaxed);
            impl.vulkan_lighting_known = true;
            save_controls(impl);
            break;
        case kVkDynamicRes:
            impl.live.dynamic_res.store(e.value != 0, std::memory_order_relaxed);
            impl.vulkan_lighting_known = true;
            save_controls(impl);
            refresh_menu(impl);
            break;
        case kVkDynamicResMin:
            impl.live.dynamic_res_min.store(kDynamicResMinChoices[std::clamp(e.value, 0, 4)], std::memory_order_relaxed);
            impl.vulkan_lighting_known = true;
            save_controls(impl);
            break;
        case kVkAaMode:
            impl.live.aa_mode.store(LiveSettings::normalize_aa_mode(e.value), std::memory_order_relaxed);
            impl.vulkan_lighting_known = true;
            save_controls(impl);
            refresh_menu(impl);
            break;
        case kVkAo:
        case kVkContactShadows:
        case kVkVolumetricFog:
        case kVkBloom:
        case kVkSsgi:
        case kVkSpecular:
        case kVkSoftParticles:
        case kVkFxaa:
        case kVkVignette:
        case kVkKillcamDof:
        case kVkSunShadows:
        case kVkDynamicLights:
        case kVkFroxelFog:
        case kVkRayTracing:
        case kVkWaterReflections:
        case kVkWeather:
        case kVkCombatVfx:
        case kVkTemporalFilter:
        case kVkSoftShadows:
        case kVkColorGrading:
        case kVkRtGi:
        case kVkRtGiContact:
        case kVkTessellation: {
            const std::uint32_t bit = 1u << static_cast<unsigned>(e.id - kVkAo);
            std::uint32_t m = impl.live.vulkan_effects_mask.load(std::memory_order_relaxed);
            if (e.value != 0) m |= bit;
            else m &= ~bit;
            impl.live.vulkan_effects_mask.store(settle_vk_mask(m), std::memory_order_relaxed);
            impl.vulkan_lighting_known = true;
            save_controls(impl);
            refresh_menu(impl); // keeps the Quality preset indicator in sync
            break;
        }
        case kWidescreen:
            impl.live.widescreen = e.value != 0;
            impl.widescreen_known = true;
            save_controls(impl); // the launcher keeps it for the next time
            break;
        case kPerfOverlay:
        case kPerfLevel:
        case kPerfKernelMetrics:
        case kPerfSize:
        case kPerfSaturation:
        case kPerfOpacity: {
            PerfMonitor::Style &perf = impl.perf_style;
            if (e.id == kPerfOverlay) impl.live.perf.corner = std::clamp(e.value, 0, 6);
            else if (e.id == kPerfLevel) perf.level = static_cast<overlay::PerfLevel>(std::clamp(e.value, 0, 3));
            else if (e.id == kPerfKernelMetrics) perf.kernel_metrics = e.value != 0;
            else if (e.id == kPerfSize) perf.size = std::clamp(e.value, 20, 140);
            else if (e.id == kPerfSaturation) perf.saturation = std::clamp(e.value, 0, 100);
            else perf.opacity = std::clamp(e.value, 0, 100);
            impl.perf_known = true;
            save_controls(impl);
            if (e.id == kPerfOverlay || e.id == kPerfLevel) refresh_menu(impl); // the rows that apply show
            break;
        }
        case kHudSize:
            if (e.value >= 0 && e.value < static_cast<int>(std::size(kHudSizes))) {
                impl.live.hud_size = kHudSizes[e.value];
                impl.hud_size_changed = true;
                save_controls(impl); // the launcher keeps the size for the next time
            }
            break;
        case kSongsOn:
            impl.songs_on = e.value != 0;
            save_controls(impl);
            refresh_menu(impl); // the place and "Move them anywhere" show with the songs
            break;
        case kSongPlace:
            if (e.value >= 0 && e.value < static_cast<int>(overlay::kSongPlaceNames.size())) {
                impl.song_spot = overlay::SongSpot{static_cast<overlay::SongPlace>(e.value)};
                save_controls(impl); // the launcher keeps the place for the next time
            }
            break;
        case kScale:
            impl.render_scale = resolution_scale_at(e.value);
            impl.live.scale = impl.render_scale; // the drawing thread applies it at the next picture
            impl.scale_changed = true;
            save_controls(impl);
            refresh_menu(impl);                  // the size shown beside the label follows
            break;
        case kServer:
            if (e.value >= 0 && e.value <= static_cast<int>(std::size(kServers))) { // 0 Offline, then kServers
                change_server(impl, rt, e.value == 0 ? std::string() : std::string(kServers[static_cast<std::size_t>(e.value) - 1].host));
                if (impl.online && !impl.room.empty()) impl.room_note += " Your friends have to choose " + server_name(impl.server) + " too.";
                refresh_menu(impl);
            }
            break;
        case kHalls:
            if (e.value == 0) change_room(impl, rt, "");
            else if (!impl.last_room.empty()) change_room(impl, rt, impl.last_room);
            else {
                const std::string fresh = new_adhoc_room_code();
                impl.own_rooms.insert(fresh);
                change_room(impl, rt, fresh);
            }
            break;
        case kPadStick:
            impl.pad.stick = std::string(kStickChoices[std::clamp(e.value, 0, static_cast<int>(std::size(kStickChoices)) - 1)]);
            apply_bindings(impl);
            break;
        case kMenuKey: {
            static constexpr const char *kMenuKeyCodes[] = {"Escape", "F1", "F2", "Tab"};
            impl.menu_key = kMenuKeyCodes[std::clamp(e.value, 0, 3)];
            impl.host.set_menu_bindings(impl.menu_key, impl.menu_pad_binding);
            save_controls(impl);
            break;
        }
        case kMenuPad: {
            static constexpr const char *kMenuPadCombos[] = {"start+back", "guide", "left_stick+right_stick", "left_shoulder+right_shoulder"};
            impl.menu_pad_binding = kMenuPadCombos[std::clamp(e.value, 0, 3)];
            impl.host.set_menu_bindings(impl.menu_key, impl.menu_pad_binding);
            save_controls(impl);
            break;
        }
        case kFrameGen:
            impl.frame_gen = kFrameGenChoices[std::clamp(e.value, 0, static_cast<int>(std::size(kFrameGenChoices)) - 1)];
            impl.frame_gen_known = true;
            impl.live.frame_gen.store(impl.frame_gen, std::memory_order_relaxed);
            save_controls(impl);
            refresh_menu(impl); // the detail tells whether the new mode fits the screen
            break;
        case kFps:
            impl.target_fps = kFpsChoices[std::clamp(e.value, 0, static_cast<int>(std::size(kFpsChoices)) - 1)];
            impl.live.fps.store(impl.target_fps, std::memory_order_relaxed);
            save_controls(impl);
            refresh_menu(impl); // the detail explains the new choice
            break;
        default: break;
        }
        return true;
    case overlay::Menu::Event::Kind::None: break;
    }
    return true;
}

bool menu_press(Frontend::Impl &impl, Runtime &rt, overlay::Menu::Key key) { return menu_handle(impl, rt, impl.menu.press(key)); }

// A position over the window (fractions) as a point of the menu's 480x272 canvas, which sits letterboxed in the window.
void menu_point(const host::SdlHost::WindowRect &window, float nx, float ny, float &x, float &y) {
    const float picture = 480.0f / 272.0f;
    const float aspect = window.height > 0 ? static_cast<float>(window.width) / static_cast<float>(window.height) : picture;
    float fw = 1.0f, fh = 1.0f;
    if (aspect > picture) fw = picture / aspect;
    else fh = aspect / picture;
    x = (nx - (1.0f - fw) * 0.5f) / fw * 480.0f;
    y = (ny - (1.0f - fh) * 0.5f) / fh * 272.0f;
}

void menu_pad_keys(MenuPad &state, const host::GamepadState &g, std::uint64_t now_ms, std::vector<overlay::Menu::Key> &out) {
    using Key = overlay::Menu::Key;
    const bool dir[4] = {g.up || g.left_y < -0.6f, g.down || g.left_y > 0.6f, g.left || g.left_x < -0.6f, g.right || g.left_x > 0.6f};
    bool *held[4] = {&state.up, &state.down, &state.left, &state.right};
    const Key keys[4] = {Key::Up, Key::Down, Key::Left, Key::Right};
    for (int i = 0; i < 4; ++i) {
        if (dir[i] && !*held[i]) {
            out.push_back(keys[i]);
            state.repeat_at_ms[i] = now_ms + 350;
        } else if (dir[i] && now_ms >= state.repeat_at_ms[i]) {
            out.push_back(keys[i]);
            state.repeat_at_ms[i] = now_ms + 70;
        }
        *held[i] = dir[i];
    }
    if (g.south && !state.accept) out.push_back(Key::Accept);
    if ((g.east || g.start || g.guide) && !state.back) out.push_back(Key::Back);
    if (g.left_shoulder && !state.prev) out.push_back(Key::PrevTab);
    if (g.right_shoulder && !state.next) out.push_back(Key::NextTab);
    state.accept = g.south;
    state.back = g.east || g.start || g.guide;
    state.prev = g.left_shoulder;
    state.next = g.right_shoulder;
}

// The in-game menu does not pause the game: it runs behind the menu, without input, so that the other players of an
// ad hoc session keep hearing from this one (a paused PSP drops out of the quest), and the clock never jumps. `open_menu`
// puts it up, `step_menu` runs on every poll of the emulation thread until the player goes back to the game or quits,
// and `close_menu` takes it down. The menu is drawn as an overlay over the running game.
void open_menu(Frontend::Impl &impl, Runtime &rt) {
    if (impl.font_directory.empty()) impl.font_directory = rt.options().font_directory;
    if (impl.gpu_state == 1) impl.ensure_dialog_thread(rt);
    impl.menu_confirming_quit = false;
    impl.can_go_online = !rt.options().adhoc_product_code.empty();
    impl.server = rt.adhoc_server();
    impl.online = !impl.server.empty();
    impl.code_keyboard = false;
    impl.code_typing = false;
    impl.friends_note.clear();
    impl.friend_removing.clear();
    if (impl.online) {
        impl.room = rt.adhoc_room();
        if (!impl.room.empty()) impl.last_room = impl.room;
        impl.room_known = true;
        impl.room_note.clear();
    }
    impl.friends_looked = {};
    look_at_friends(impl);
    impl.nickname = rt.options().adhoc_nickname;
    impl.hall_looked = {};
    if (impl.online) look_at_hall(impl, rt);
    impl.menu.set(menu_main(impl));
    impl.menu_open = true;
    {
        std::lock_guard lock(impl.overlay.mutex);
        impl.overlay.continuous = impl.gpu_state == 1;
    }
    // The drawing thread may be asleep with nothing to wait for: it has to see the menu to start drawing it.
    if (impl.gpu_state == 1) wake_gpu_backend(rt);
    (void)impl.host.take_key_events();
    impl.host.set_text_input(false);
    impl.host.set_mouse_events(true);
    impl.host.show_cursor(true);
    if (!impl.menu_layouter) impl.menu_layouter = std::make_unique<overlay::MenuRenderer>(impl.font_directory);
    impl.menu_started = std::chrono::steady_clock::now();
    impl.menu_layout_version = ~0ull;
    impl.menu_shown_version = ~0ull;
    impl.menu_dragging = -1;
    impl.menu_pointer_row = -1;
    impl.menu_touch = {};
    impl.menu_bar_dragging = false;
    impl.menu_pad = MenuPad{};
    impl.menu_pad.accept = impl.menu_pad.back = impl.menu_pad.prev = impl.menu_pad.next = true; // what is held now must not act in the menu
}

void close_menu(Frontend::Impl &impl) {
    impl.host.set_mouse_events(false);
    impl.host.set_text_input(false);
    impl.code_typing = false;
    impl.code_keyboard = false;
    impl.capture_id = 0;
    impl.host.set_capture(false);
    impl.game_hint_input_latched = impl.host.input().east;
    impl.menu_open = false;
    {
        std::lock_guard lock(impl.overlay.mutex);
        impl.overlay.continuous = false;
        // Game overlays such as the smithy tree and key marker only redraw on a state change.
        if (impl.gpu_state == 1) impl.publish_quest_and_game_locked();
    }
    {
        std::lock_guard lock(impl.dialog_mutex);
        impl.menu_pending.reset();
    }
    impl.soft_menu.clear();
    impl.dialog_version = ~0ull; // a system dialog the game opened meanwhile is drawn now
    impl.menu_requested = false;
    impl.guide_down = true; // the guide button that closed the menu is still down: it must not reopen it
}

// Moving the hunting horn's songs (the Game tab's "Move them anywhere"): the game runs on without input, the card
// shows where it is, and the mouse drags it, the arrows and the D-pad nudge it; Enter or A keeps the spot (a place of
// the player's own, saved for the launcher), Esc or B leaves it where it was.
void start_song_placing(Frontend::Impl &impl) {
    impl.song_placing_requested = false;
    if (!impl.songs_seen || !impl.song_spot) return;
    if (!impl.menu_layouter) impl.menu_layouter = std::make_unique<overlay::MenuRenderer>(impl.font_directory);
    const auto [w, h] = impl.menu_layouter->song_panel_size(*impl.songs_seen);
    const SongAnchor a = song_anchor(*impl.song_spot, impl.live.hud_size.load());
    impl.song_x = std::clamp(a.x - w * a.ax, 1.0f, 479.0f - w);
    impl.song_y = std::clamp(a.y - h * a.ay, 1.0f, 271.0f - h);
    impl.song_placing = true;
    impl.song_dragging = false;
    impl.song_pad = MenuPad{};
    impl.song_pad.accept = impl.song_pad.back = true; // the button that chose it in the menu is still down
    impl.song_placing_started = std::chrono::steady_clock::now();
    (void)impl.host.take_key_events();
    (void)impl.host.take_mouse_events();
    impl.host.set_mouse_events(true);
    impl.host.show_cursor(true);
}

void step_song_placing(Frontend::Impl &impl) {
    using Key = overlay::Menu::Key;
    std::vector<Key> keys;
    for (const auto &k : impl.host.take_key_events()) {
        using K = host::KeyEvent::Kind;
        switch (k.kind) {
        case K::Up: keys.push_back(Key::Up); break;
        case K::Down: keys.push_back(Key::Down); break;
        case K::Left: keys.push_back(Key::Left); break;
        case K::Right: keys.push_back(Key::Right); break;
        case K::Enter: keys.push_back(Key::Accept); break;
        case K::Escape:
        case K::Backspace: keys.push_back(Key::Back); break;
        default: break;
        }
    }
    const auto since = std::chrono::steady_clock::now() - impl.song_placing_started;
    menu_pad_keys(impl.song_pad, impl.host.input(), static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(since).count()), keys);
    const auto [w, h] = impl.menu_layouter->song_panel_size(*impl.songs_seen);
    bool keep = false, cancel = false;
    for (const Key key : keys) {
        constexpr float kStep = 2.0f;
        switch (key) {
        case Key::Up: impl.song_y -= kStep; break;
        case Key::Down: impl.song_y += kStep; break;
        case Key::Left: impl.song_x -= kStep; break;
        case Key::Right: impl.song_x += kStep; break;
        case Key::Accept: keep = true; break;
        case Key::Back: cancel = true; break;
        default: break;
        }
    }
    const host::SdlHost::WindowRect window = impl.host.window_rect();
    for (const auto &m : impl.host.take_mouse_events()) {
        float x = 0.0f, y = 0.0f;
        menu_point(window, m.x, m.y, x, y);
        if (m.kind == host::MouseEvent::Kind::Down) {
            impl.song_dragging = x >= impl.song_x && x <= impl.song_x + w && y >= impl.song_y && y <= impl.song_y + h;
            impl.song_grip_x = x - impl.song_x;
            impl.song_grip_y = y - impl.song_y;
        } else if (m.kind == host::MouseEvent::Kind::Move && impl.song_dragging) {
            impl.song_x = x - impl.song_grip_x;
            impl.song_y = y - impl.song_grip_y;
        } else if (m.kind == host::MouseEvent::Kind::Up) {
            impl.song_dragging = false;
        }
    }
    impl.song_x = std::clamp(impl.song_x, 1.0f, 479.0f - w);
    impl.song_y = std::clamp(impl.song_y, 1.0f, 271.0f - h);
    if (!keep && !cancel) return;
    if (keep) {
        impl.song_spot = overlay::SongSpot{overlay::SongPlace::custom, static_cast<int>(std::lround(impl.song_x)), static_cast<int>(std::lround(impl.song_y))};
        save_controls(impl); // the launcher keeps the spot for the next time
    }
    impl.song_placing = false;
    impl.song_dragging = false;
    impl.host.set_mouse_events(false);
    impl.guide_down = true; // a button that ended it must not open the menu
}

// One poll with the menu open: its keys, the gamepad and the mouse, then its picture when it changed. False once the
// menu has closed.
bool step_menu(Frontend::Impl &impl, Runtime &rt) {
    using Key = overlay::Menu::Key;
    bool open = true;
    const bool friends_changed = look_at_friends(impl);
    if (impl.capture_id == 0 && impl.relay_check_done.exchange(false)) {
        impl.relay_check.join();
        refresh_menu(impl);
    }
    const bool hall_changed = impl.online && look_at_hall(impl, rt);
    if ((friends_changed || hall_changed) && impl.capture_id == 0) refresh_menu(impl); // who is online and in the hall, as it changes
    const bool capturing = impl.capture_id != 0; // a Controls row waits for a key or a button: nothing else acts
    std::vector<Key> keys;
    bool typed = false;
    for (const auto &k : impl.host.take_key_events()) {
        if (capturing) continue;
        using K = host::KeyEvent::Kind;
        if (impl.code_typing || impl.code_keyboard) { // typing a code: the keyboard writes, Enter joins or adds, Esc stops
            if (k.kind == K::Text) {
                for (const char raw : k.text) {
                    const char c = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
                    if ((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9')) type_code_char(typed_code(impl), c, code_length(impl));
                }
                typed = true;
            } else if (k.kind == K::Backspace) {
                erase_code_char(typed_code(impl));
                typed = true;
            } else if (k.kind == K::Enter) {
                submit_code(impl, rt);
            } else if (k.kind == K::Escape) {
                set_code_typing(impl, false);
            }
            continue;
        }
        switch (k.kind) {
        case K::Up: keys.push_back(Key::Up); break;
        case K::Down: keys.push_back(Key::Down); break;
        case K::Left: keys.push_back(Key::Left); break;
        case K::Right: keys.push_back(Key::Right); break;
        case K::Enter: keys.push_back(Key::Accept); break;
        case K::Escape:
        case K::Backspace: keys.push_back(Key::Back); break;
        case K::PrevTab: keys.push_back(Key::PrevTab); break;
        case K::NextTab: keys.push_back(Key::NextTab); break;
        case K::Text: break;
        }
    }
    if (typed) refresh_menu(impl);
    const std::size_t from_keyboard = keys.size();
    const auto since = std::chrono::steady_clock::now() - impl.menu_started;
    MenuPad &pad_state = impl.menu_pad;
    if (capturing) {
        handle_capture(impl);
        // What is held when the capture ends (the button just assigned) must not act in the menu.
        if (impl.capture_id == 0) pad_state.accept = pad_state.back = pad_state.prev = pad_state.next = pad_state.up = pad_state.down = pad_state.left = pad_state.right = true;
    } else {
        // The pads only: the keyboard's keys arrive as key events, and its bindings (arrows on the D-pad, Enter on
        // Start) would act a second time.
        menu_pad_keys(pad_state, impl.host.input(false), static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(since).count()), keys);
    }
    if (!keys.empty()) { // the hints and the way to type a code follow the last thing used
        const bool pad = keys.size() > from_keyboard;
        if (pad != impl.menu_pad_used) {
            impl.menu_pad_used = pad;
            refresh_menu(impl);
        }
    }
    for (const Key key : keys) {
        if (!menu_press(impl, rt, key)) {
            open = false;
            break;
        }
    }
    // The mouse: hover selects, a click acts, a held button drags a slider, the wheel scrolls; the scroll
    // bar's thumb drags the rows. A finger: see Impl::MenuTouch.
    const auto mouse = impl.host.take_mouse_events();
    overlay::MenuLayout &layout = impl.menu_layout;
    const auto fresh_layout = [&impl, &layout] {
        if (impl.menu.view().version == impl.menu_layout_version) return;
        layout = impl.menu_layouter->layout(impl.menu.view());
        impl.menu_layout_version = impl.menu.view().version;
    };
    auto &touch = impl.menu_touch;
    if (open && touch.speed != 0 && !touch.down) { // a flick going on
        const auto now = std::chrono::steady_clock::now();
        const float dt = std::clamp(std::chrono::duration<float>(now - touch.fling_at).count(), 0.0f, 0.1f);
        touch.fling_at = now;
        fresh_layout();
        impl.menu.scroll_by(touch.speed * dt, layout);
        touch.speed *= std::exp(-4.0f * dt);
        if (std::abs(touch.speed) < 8.0f) touch.speed = 0;
    }
    if (open && !mouse.empty()) {
        if (impl.menu.view().version != impl.menu_layout_version) {
            fresh_layout();
            impl.menu.sync_scroll(layout.scroll);
        }
        const host::SdlHost::WindowRect window = impl.host.window_rect();
        using Hit = overlay::MenuLayout::Hit;
        // A click, or a tap when the finger lifts.
        const auto press = [&](const Hit &hit) {
            const auto &rows = impl.menu.view().items();
            const bool on_field = hit.kind == Hit::Kind::Row && hit.index >= 0 && hit.index < static_cast<int>(rows.size()) &&
                                  rows[static_cast<std::size_t>(hit.index)].kind == overlay::MenuItem::Kind::Text;
            const bool on_keypad = hit.kind == Hit::Kind::Key || hit.kind == Hit::Kind::Keypad;
            if ((impl.code_typing || impl.code_keyboard) && !on_field && !on_keypad && hit.kind != Hit::Kind::Action) {
                set_code_typing(impl, false); // a click elsewhere stops typing
            }
            bool still = true;
            switch (hit.kind) {
            case Hit::Kind::Key: still = menu_handle(impl, rt, impl.menu.click_key(hit.sub)); break;
            case Hit::Kind::Keypad:
            case Hit::Kind::Scrollbar: break;
            case Hit::Kind::Resume:
            case Hit::Kind::Close: still = false; break;
            case Hit::Kind::Tab: impl.menu.click_tab(hit.index); break;
            case Hit::Kind::Option: still = menu_handle(impl, rt, impl.menu.click_option(hit.index, hit.sub)); break;
            case Hit::Kind::Action: still = menu_handle(impl, rt, impl.menu.click_action(hit.index, hit.sub)); break;
            case Hit::Kind::Row:
                if (on_field && (impl.code_typing || impl.code_keyboard)) break; // already typing there
                still = menu_handle(impl, rt, impl.menu.click_row(hit.index, hit.along, hit.on_bar));
                if (hit.on_bar) impl.menu_dragging = hit.index;
                break;
            case Hit::Kind::None: break;
            }
            return still;
        };
        for (const auto &m : mouse) {
            float x = 0.0f, y = 0.0f;
            menu_point(window, m.x, m.y, x, y);
            const Hit hit = layout.hit(x, y);
            if (m.kind == host::MouseEvent::Kind::Move) {
                impl.menu.set_pointer(true);
                if (impl.menu_bar_dragging) {
                    if (layout.scroll_travel > 0) impl.menu.scroll_by((y - impl.menu_bar_y) * layout.max_scroll / layout.scroll_travel, layout);
                    impl.menu_bar_y = y;
                    fresh_layout();
                    continue;
                }
                if (m.touch && touch.down && !touch.on_bar) {
                    constexpr float kSlop = 3.0f; // about 8 px at 1280 px wide: a tap's wobble
                    if (!touch.panning && std::hypot(x - touch.down_x, y - touch.down_y) > kSlop) {
                        touch.panning = true;
                        touch.last_y = y;
                        touch.last_time = m.time;
                        touch.speed = 0;
                    }
                    if (touch.panning) {
                        const float dy = touch.last_y - y; // the rows follow the finger
                        impl.menu.scroll_by(dy, layout);
                        fresh_layout();
                        const double dt = std::max(m.time - touch.last_time, 1e-3);
                        touch.speed = 0.6f * touch.speed + 0.4f * static_cast<float>(dy / dt);
                        touch.last_y = y;
                        touch.last_time = m.time;
                        continue;
                    }
                }
                impl.menu_pointer_row = hit.kind == Hit::Kind::Row || hit.kind == Hit::Kind::Option || hit.kind == Hit::Kind::Action ? hit.index : -1;
                if (hit.kind == Hit::Kind::Key) impl.menu.hover_key(hit.sub);
                if (impl.menu_dragging >= 0 && impl.menu_dragging < static_cast<int>(layout.bars.size())) {
                    const auto &bar = layout.bars[static_cast<std::size_t>(impl.menu_dragging)];
                    if (bar.w > 0) open = menu_handle(impl, rt, impl.menu.drag_slider(impl.menu_dragging, (x - bar.x) / bar.w)) && open;
                } else if (hit.kind == Hit::Kind::Row || hit.kind == Hit::Kind::Option) {
                    impl.menu.hover_row(hit.index);
                } else if (hit.kind == Hit::Kind::Action) {
                    impl.menu.hover_row(hit.index, hit.sub);
                }
            } else if (m.kind == host::MouseEvent::Kind::Down) {
                impl.menu.set_pointer(true);
                touch.speed = 0; // a finger on moving rows stops them
                if (impl.capture_id != 0) { // a click elsewhere gives up the assignment
                    end_capture(impl);
                    continue;
                }
                if (hit.kind == Hit::Kind::Scrollbar) {
                    impl.menu_bar_dragging = true;
                    impl.menu_bar_y = y;
                    continue;
                }
                if (m.touch) { // the finger acts when it lifts, unless it moves; a slider's track follows it at once
                    touch = {.down = true, .panning = false, .on_bar = hit.kind == Hit::Kind::Row && hit.on_bar, .down_x = x,
                             .down_y = y, .last_y = y, .last_time = m.time, .speed = 0, .fling_at = {}};
                    if (hit.kind == Hit::Kind::Row || hit.kind == Hit::Kind::Option) impl.menu.hover_row(hit.index);
                    if (touch.on_bar) open = press(hit) && open;
                    continue;
                }
                open = press(hit) && open;
            } else if (m.kind == host::MouseEvent::Kind::Up) {
                impl.menu_dragging = -1;
                impl.menu_bar_dragging = false;
                if (m.touch && touch.down) {
                    touch.down = false;
                    if (touch.panning) { // too slow, or held still before lifting: no flick
                        touch.panning = false;
                        if (std::abs(touch.speed) < 60.0f || m.time - touch.last_time > 0.1) touch.speed = 0;
                        touch.fling_at = std::chrono::steady_clock::now();
                    } else if (!touch.on_bar) {
                        open = press(layout.hit(touch.down_x, touch.down_y)) && open;
                    }
                }
            } else if (m.kind == host::MouseEvent::Kind::Wheel) {
                // The wheel always scrolls (as in a browser): a slider passing under the pointer is not changed.
                constexpr float kNotch = 28.0f; // about a row a notch, as Menu::scroll
                impl.menu.scroll_by(-m.amount * kNotch, layout);
                fresh_layout(); // the next notch scrolls from here
            }
            if (!open) break;
        }
        impl.menu_layout_version = ~0ull; // the rows may have moved
    }
    // The menu is drawn at the size the window shows it (letterboxed to 480:272, in pixels), so it is never stretched:
    // stretched, its text blurs. A resized window draws it again.
    bool resized = false;
    {
        std::lock_guard lock(impl.dialog_mutex);
        const int was_w = impl.overlay_pixel_w, was_h = impl.overlay_pixel_h;
        shown_size(impl.host, impl.overlay_pixel_w, impl.overlay_pixel_h);
        resized = was_w != impl.overlay_pixel_w || was_h != impl.overlay_pixel_h;
    }
    if (open && (resized || impl.menu.view().version != impl.menu_shown_version)) {
        impl.menu_shown_version = impl.menu.view().version;
        if (impl.gpu_state == 1) {
            {
                std::lock_guard lock(impl.dialog_mutex);
                impl.menu_pending = impl.menu.view();
            }
            impl.dialog_cv.notify_one();
        } else { // the software path blends it over every picture it presents
            if (!impl.menu_renderer) impl.menu_renderer = std::make_unique<overlay::MenuRenderer>(impl.font_directory);
            impl.menu_renderer->render(impl.menu.view(), 1, impl.soft_menu);
        }
    }
    if (!open) close_menu(impl);
    return open;
}

ControllerState map_input(const host::GamepadState &g) {
    ControllerState s;
    auto set = [&](bool on, std::uint32_t bit) { if (on) s.buttons |= bit; };
    set(g.south, buttons::kCross);
    set(g.east, buttons::kCircle);
    set(g.west, buttons::kSquare);
    set(g.north, buttons::kTriangle);
    set(g.left_shoulder, buttons::kLTrigger);
    set(g.right_shoulder, buttons::kRTrigger);
    set(g.start, buttons::kStart);
    set(g.select, buttons::kSelect);
    set(g.up, buttons::kUp);
    set(g.down, buttons::kDown);
    set(g.left, buttons::kLeft);
    set(g.right, buttons::kRight);
    s.dpad_buttons = s.buttons & (buttons::kUp | buttons::kDown | buttons::kLeft | buttons::kRight);
    // The PSP has no right stick: it drives the D-pad, which is what the game uses for its camera (docs/07-launcher-ux.md §5).
    constexpr float kRightStickThreshold = 0.5f;
    set(g.right_y < -kRightStickThreshold, buttons::kUp);
    set(g.right_y > kRightStickThreshold, buttons::kDown);
    set(g.right_x < -kRightStickThreshold, buttons::kLeft);
    set(g.right_x > kRightStickThreshold, buttons::kRight);
    auto axis = [](float v) { return static_cast<std::uint8_t>(std::clamp(128.0f + v * 127.0f, 0.0f, 255.0f)); };
    s.lx = axis(g.left_x);
    s.ly = axis(g.left_y);
    s.right_stick_x = std::clamp(g.right_x, -1.0f, 1.0f);
    s.right_stick_y = std::clamp(g.right_y, -1.0f, 1.0f);
    s.right_stick_click = g.right_stick_click;
    return s;
}

} // namespace

void Frontend::attach(Runtime &rt, std::function<void()> extra) {
    Impl *impl = impl_.get();
    Runtime *runtime = &rt;
    impl->runtime = runtime;
    impl->music_volume = rt.options().music_volume;
    impl->sfx_volume = rt.options().sfx_volume;
    impl->live.smooth_textures = impl->smooth_textures;
    if (std::error_code ec; rt.options().custom_font.empty() || !std::filesystem::is_regular_file(rt.options().custom_font, ec)) {
        // Kaneda's HD text is drawn over Liberation Sans: with a font of the player's, the text is drawn from that font.
        const std::u8string folder = (rt.options().font_directory / "hd-text").u8string();
        impl->live.builtin_textures_folder.assign(folder.begin(), folder.end());
    }
    if (impl->gpu && impl->open) {
        set_gpu_backend_factory(rt, [impl, runtime]() -> std::unique_ptr<gpu::Backend> {
            auto backend = make_vk_backend(static_cast<SDL_Window *>(impl->host.window_handle()), impl->render_scale,
                                           runtime->memory(), impl->smooth_textures, &impl->overlay, impl->target_fps,
                                           &impl->live);
            if (!backend) {
                std::fprintf(stderr, "[frontend] Vulkan initialization failed\n");
                impl->live.gpu_failed.store(true, std::memory_order_release);
            }
            impl->gpu_state = backend ? 1 : 2;
            return backend;
        });
    } else {
        impl->gpu_state = 2;
    }
    rt.kernel_host_poll([impl, runtime, extra]() {
        if (impl->live.gpu_failed.load(std::memory_order_acquire)) {
            runtime->exit_program_from_host(1);
            return;
        }
        if (impl->open) {
            if (!impl->host.poll()) {
                runtime->exit_program_from_host(0);
                return;
            }
            // Widescreen: the shape the game draws its 3D at, the window's (from the PSP's 480:272 up to 32:9). Only the
            // GPU renderer stretches the picture; a window narrower than 480:272 keeps the game as it is.
            {
                float aspect = 0.0f;
                int pixel_w = 0, pixel_h = 0;
                impl->host.window_pixel_size(pixel_w, pixel_h);
                impl->publish_window_pixels(pixel_w, pixel_h);
                if (impl->live.widescreen.load(std::memory_order_relaxed) && impl->gpu_state == 1 && pixel_w > 0 && pixel_h > 0) {
                    const float window = static_cast<float>(pixel_w) / static_cast<float>(pixel_h);
                    if (window > 480.0f / 272.0f * 1.01f) aspect = std::min(window, 32.0f / 9.0f);
                }
                impl->live.wide_aspect.store(aspect, std::memory_order_relaxed);
            }
            sync_perf_monitor(*impl, *runtime);
            if (!impl->friends_file.empty()) {
                static auto cloud_toast_looked = std::chrono::steady_clock::time_point{};
                const auto now_t = std::chrono::steady_clock::now();
                if (now_t - cloud_toast_looked >= std::chrono::seconds(1)) {
                    cloud_toast_looked = now_t;
                    const std::filesystem::path toast_path = impl->friends_file.parent_path() / "cloud_toast.txt";
                    std::error_code tec;
                    if (std::filesystem::is_regular_file(toast_path, tec)) {
                        std::string title, msg;
                        {
                            std::ifstream tin(toast_path);
                            if (std::getline(tin, title)) {
                                std::getline(tin, msg);
                            }
                        } // close handle before remove() so Windows does not refuse deletion
                        std::filesystem::remove(toast_path, tec);
                        if (!title.empty()) {
                            if (title.back() == '\r') title.pop_back();
                            if (!msg.empty() && msg.back() == '\r') msg.pop_back();
                            post_toast(*runtime, std::move(title), std::move(msg));
                        }
                    }
                }
            }
            const host::GamepadState pad = impl->host.input();
            if (!pad.east) impl->game_hint_input_latched = false;
            // Mouse look holds the mouse only while the game has the input: a menu, a system dialog or moving the
            // songs lets it go (the in-game menu is used with the mouse).
            impl->host.set_relative_mouse(!impl->menu_open && !impl->song_placing && impl->mouse_look && impl->mouse_look() &&
                                          current_dialog(*runtime).kind == DialogView::Kind::None);
            // No buttons, but the mouse's motion as it stands (it no longer moves while let go), so hooks that take
            // its difference see no jump when the game has the input again.
            ControllerState idle;
            impl->host.mouse_motion(idle.mouse_x, idle.mouse_y);
            if (impl->menu_open || impl->song_placing) {
                std::lock_guard lock(impl->raw_state_mutex);
                impl->raw_state = idle;
            }
            if (impl->menu_open) {
                set_controller_state(*runtime, idle); // the menu has the input, the game runs on without it
                step_menu(*impl, *runtime);
                if (!impl->menu_open && impl->song_placing_requested) start_song_placing(*impl);
            } else if (impl->song_placing) {
                set_controller_state(*runtime, idle); // moving the songs has the input, as the menu does
                step_song_placing(*impl);
                show_songs(*impl, *runtime);
            } else {
                ControllerState state = map_input(pad);
                impl->raw_buttons.store(state.buttons, std::memory_order_relaxed);
                {
                    std::lock_guard lock(impl->raw_state_mutex);
                    impl->raw_state = state;
                }
                // A held Circle that closed the menu belongs to the menu until released.
                if (impl->game_hint_input_latched) state.buttons &= ~buttons::kCircle;
                impl->host.mouse_motion(state.mouse_x, state.mouse_y);
                const bool suppressed = impl->game_input_suppressed.load(std::memory_order_relaxed);
                if (!suppressed) {
                    state.buttons = (state.buttons & ~impl->game_button_clear.load(std::memory_order_relaxed)) |
                                    impl->game_button_force.load(std::memory_order_relaxed);
                }
                const bool *kb = SDL_GetKeyboardState(nullptr);
                const bool f10_now = kb && kb[SDL_SCANCODE_F10];
                if (f10_now && !impl->snap_key_down) {
                    request_input_tape_snap(*runtime);
                }
                impl->snap_key_down = f10_now;
                // F9 or L3+R3 stamps the log so a moment in play (a menu, a stutter) can be found in the pace summary.
                const bool f9_now = (kb && kb[SDL_SCANCODE_F9]) || pad.mark;
                if (f9_now && !impl->mark_key_down) {
                    std::fprintf(stderr, "[mark] n=%u\n", ++impl->marks);
                    std::fflush(stderr);
                }
                impl->mark_key_down = f9_now;
                set_controller_state(*runtime, suppressed ? idle : state);
                if (const std::uint64_t snap_id = take_input_tape_snap_request(*runtime); snap_id != 0u) {
                    impl->live.snap_request_frame.store(snap_id, std::memory_order_relaxed);
                }
                update_dialogs(*impl, *runtime);
                watch_friends(*impl, *runtime);
                show_songs(*impl, *runtime);
                const bool menu_pressed = pad.menu_hotkey;
                if (menu_pressed && !impl->guide_down) impl->menu_requested = true;
                impl->guide_down = menu_pressed;
                if (impl->menu_requested && current_dialog(*runtime).kind == DialogView::Kind::None) {
                    set_controller_state(*runtime, idle); // nothing stays pressed while the menu is up
                    open_menu(*impl, *runtime);
                }
                impl->menu_requested = false;
                if (static const char *shots = std::getenv("MHF_MENU_SHOTS");
                    shots && !impl->menu_shots_done && impl->gpu_state == 1 && runtime->now_us() > 30'000'000u) {
                    impl->menu_shots_done = true;
                    dump_menu_shots(*impl, shots);
                }
            }
            {
                const std::uint64_t now_ms = steady_ms();
                if (impl->menu_open && !impl->rumble_menu_was_open) {
                    std::lock_guard lock(impl->haptics_mutex);
                    impl->haptics.clear();
                    impl->haptics_pending.store(false, std::memory_order_relaxed);
                }
                impl->rumble_menu_was_open = impl->menu_open;
                const float scale = host::rumble_level_scale(impl->rumble_level.load(std::memory_order_relaxed));
                if (scale <= 0.0f) {
                    if (impl->rumble_active) {
                        impl->host.rumble(0u, 0u, 0u, 0u, 0u);
                        impl->rumble_active = false;
                        impl->haptics_pending.store(false, std::memory_order_relaxed);
                    }
                } else if (impl->rumble_active || impl->haptics_pending.load(std::memory_order_acquire)) {
                    if (now_ms >= impl->last_rumble_ms + 16u || !impl->rumble_active) {
                        host::HapticSample sample{};
                        {
                            std::lock_guard lock(impl->haptics_mutex);
                            sample = impl->haptics.sample(now_ms, scale);
                            if (!sample.active) impl->haptics_pending.store(false, std::memory_order_relaxed);
                        }
                        if (sample.active) {
                            impl->last_rumble_ms = now_ms;
                            impl->host.rumble(sample.low, sample.high, sample.left_trigger, sample.right_trigger, 60u);
                            impl->rumble_active = true;
                        } else if (impl->rumble_active) {
                            impl->last_rumble_ms = now_ms;
                            impl->host.rumble(0u, 0u, 0u, 0u, 0u);
                            impl->rumble_active = false;
                        }
                    }
                }
            }
            const std::uint64_t now = runtime->now_us();
            const std::uint64_t vblank = now / kVblankPeriodUs;
            if (vblank != impl->last_vblank && impl->gpu_state == 2) {
                impl->last_vblank = vblank;
                copy_frame(*runtime, impl->frame);
                refresh_game_overlay(impl->frame, impl->game_image, impl->menu_open || impl->dialog_visible || impl->song_placing,
                                     [&] { if (extra) extra(); });
                if (impl->menu_open) {
                    blend_over(impl->frame, impl->soft_menu);
                } else if (impl->dialog_visible) {
                    std::lock_guard lock(impl->soft_mutex);
                    blend_over(impl->frame, impl->soft_overlay);
                }
                impl->host.present(impl->frame.data(), 480, 272, 480);
            } else if (extra) {
                extra();
            }
            // Audio: hand the device the output for the real time elapsed since the last poll.
            const std::uint64_t elapsed = now - impl->last_audio_us;
            if (elapsed >= 5000) {
                impl->last_audio_us = now;
                // The time since the last poll in frames, keeping the fraction: truncating it every few milliseconds
                // starved the device by ~0.2 % (a click every time its queue ran empty). The queue is steered toward
                // kAudioCushion frames by a few frames per poll, so the device clock and ours cannot drift apart.
                constexpr std::int64_t kAudioCushion = 1764; // 40 ms
                if (!impl->audio_primed) { // start with the cushion filled with silence
                    impl->audio_primed = true;
                    const std::vector<std::int16_t> silence(static_cast<std::size_t>(kAudioCushion) * 2, 0);
                    impl->host.queue_audio(silence.data(), static_cast<std::size_t>(kAudioCushion));
                }
                impl->audio_owed += static_cast<double>(elapsed) * 44100.0 / 1'000'000.0;
                const std::uint64_t wanted = static_cast<std::uint64_t>(impl->audio_owed);
                const std::int64_t queued_now = static_cast<std::int64_t>(impl->host.queued_audio_frames());
                const std::int64_t steer = std::clamp((kAudioCushion - queued_now) / 128, std::int64_t{-2}, std::int64_t{2});
                const std::int64_t target = std::max<std::int64_t>(static_cast<std::int64_t>(wanted) + steer, 0);
                const auto frames = static_cast<std::size_t>(std::min<std::int64_t>(target, 4096));
                impl->audio_owed -= static_cast<double>(wanted);
                if (wanted > 4096u) impl->audio_owed = 0.0; // a long stall: the rest of that time is gone
                static const bool log_audio = std::getenv("MHF_AUDIO_LOG") != nullptr;
                if (log_audio) {
                    auto &st = impl->audio_stats;
                    const std::uint64_t queued = impl->host.queued_audio_frames();
                    ++st.polls;
                    st.empty += queued == 0 ? 1u : 0u;
                    st.min_queued = std::min(st.min_queued, queued);
                    st.sum_queued += queued;
                    st.longest_gap_us = std::max(st.longest_gap_us, elapsed);
                    if (wanted > frames + 2u) st.lost_us += (wanted - frames) * 1'000'000u / 44100u; // time never mixed
                    if (queued > 44100u / 5u) ++st.dropped;                                       // chunk thrown away
                    if (now - st.last_print_us >= 5'000'000u) {
                        if (st.last_print_us != 0 && st.polls > 0) {
                            std::fprintf(stderr,
                                         "[audio] 5 s: polls %llu, device queue empty at %llu, queue min %llu / avg %llu frames, "
                                         "longest gap %llu ms, mixed-away time %llu ms, chunks dropped %llu\n",
                                         static_cast<unsigned long long>(st.polls), static_cast<unsigned long long>(st.empty),
                                         static_cast<unsigned long long>(st.min_queued == ~0ull ? 0 : st.min_queued),
                                         static_cast<unsigned long long>(st.sum_queued / st.polls),
                                         static_cast<unsigned long long>(st.longest_gap_us / 1000u),
                                         static_cast<unsigned long long>(st.lost_us / 1000u),
                                         static_cast<unsigned long long>(st.dropped));
                        }
                        st = {};
                        st.min_queued = ~0ull;
                        st.last_print_us = now;
                    }
                }
                impl->audio_mix_buf_.resize(frames * 2);
                const std::size_t produced = mix_audio(*runtime, impl->audio_mix_buf_.data(), frames);
                if (produced > 0) impl->host.queue_audio(impl->audio_mix_buf_.data(), produced);
            }
        }
        if (!impl->open && extra) extra();
    });
}

} // namespace mhf::psp
