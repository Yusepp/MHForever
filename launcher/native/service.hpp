#pragma once

// What the launcher's window does, without the window: every request of the UI (the shell's Backend,
// ui/service_backend.cpp) and the long work behind them (verifying a copy, playing, copying a texture pack, installing HelixSR or the
// sensor service, updating). The UI keeps what is its own: file dialogs, the clipboard and how replies reach it.
//
// Replies and events are the bridge's JSON objects. Events (`{type: ...}`) come from any thread through `Events`.
//
// Threads: the long work runs on threads of its own, which share the service's state (shared_ptr), so one still
// running when the window closes (a game, a probe) never touches freed memory. Destroying the Service disconnects the
// UI first: whatever those threads report later is dropped.

#include "json.hpp"
#include "launcher.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace mhf::launcher {

class Service {
public:
    using Events = std::function<void(const Json &event)>; // any thread; must not block
    using Reply = std::function<void(const Json &reply)>;  // any thread, once

    // `quit`: the launcher should close (an update was installed and a new launcher started); any thread.
    Service(std::filesystem::path base_dir, Events events, std::function<void()> quit);
    // With a data folder of its own (tests), not the player's.
    Service(std::filesystem::path base_dir, std::filesystem::path data_dir, Events events, std::function<void()> quit);
    ~Service();
    Service(const Service &) = delete;
    Service &operator=(const Service &) = delete;

    // At start: removes what the last update replaced, and asks GitHub for a newer release when the player allows it.
    void start();

    [[nodiscard]] Json state();
    Json set_settings(const Json &partial);
    Json set_pseudonym(const std::string &name);
    Json remove_game(const std::string &id);
    Json select_game(const std::string &disc_id);
    Json set_friends(const Json &friends, const Json &blocked);
    bool set_game_friends(const Json &entries);
    // The disc id of the player's copy of `game_id`, or the chosen copy for ""; empty when there is none.
    [[nodiscard]] std::string disc_id_for(const std::string &game_id);

    // A verification or a game session is running (no other may start).
    [[nodiscard]] bool busy() const noexcept;
    // Verifies the disc image and adds it (events verify..., then verified or verifyFailed, then state). False when
    // busy.
    bool add_game(const std::filesystem::path &iso);
    // Starts the game `game` and follows it until it ends (events launch..., then exited or launchFailed). False when
    // busy. When `skip_cloud` is true, bypasses the pre-launch Cloud Save check (e.g., Play Offline).
    bool play(const std::string &game, bool skip_cloud = false);
    // Cloud Save actions (run on background threads).
    void cloud_ping(Reply done);
    void cloud_sync_now(const std::string &game, Reply done);
    void cloud_resolve(const std::string &game, const std::string &slot_key, const std::string &choice,
                       bool launch_after, Reply done);
    Json set_executable(const std::filesystem::path &file);

    // Saves of a PSP or PPSSPP: `scan_saves` looks in `folder` (nothing: the player cancelled) for those of `game`'s copy
    // and keeps what it found for `import_saves`.
    Json scan_saves(const std::string &game, const std::optional<std::filesystem::path> &folder);
    Json import_saves();
    // Settings > Storage: `folder` chosen (nothing: cancelled), or the default one with `reset`.
    Json saves_folder(const std::optional<std::filesystem::path> &folder, bool reset);
    // Texture pack modes as bridge.ts says; `folder` is the one chosen for "review" (nothing: cancelled).
    Json texture_pack(const std::string &mode, const std::optional<std::filesystem::path> &folder);
    Json helixsr(const std::string &mode);
    Json cpu_sensor(const std::string &mode);
    // Freedom DX's folder for the chosen copy (nothing: cancelled).
    Json fdx_data(const std::optional<std::filesystem::path> &folder);
    // "choose" with the file chosen (nothing: cancelled), or "default".
    Json text_font(const std::string &mode, const std::optional<std::filesystem::path> &file);
    // Writes the identity backup to `file`; true when it was written.
    bool export_identity(const std::filesystem::path &file);

    // Milliseconds to connect to an ad hoc server, or null; measured on a thread of its own.
    void probe_server(const std::string &server, Reply done);
    [[nodiscard]] Json update_info();
    void check_update(Reply done);
    Json install_update();

    struct Shared;

private:
    std::shared_ptr<Shared> shared_;
};

} // namespace mhf::launcher
