#pragma once

// The shell's Backend in the launcher: the Service, with SDL's file dialogs and clipboard. Service events reach the
// shell on the window's thread (App::post).

#include "app.hpp"
#include "friends/network.hpp"
#include "service.hpp"
#include "shell.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>

namespace mhf::launcher::ui {

class ServiceBackend final : public Backend {
public:
    // `events` gets the service's events on the window's thread.
    ServiceBackend(App &app, std::function<void(const Json &)> events);
    // Replies still on their way (a ping, an update check) are dropped from here on.
    ~ServiceBackend() override;

    // The service's work, and the friends network (with the identity's key and the relays in the settings).
    void start();

    [[nodiscard]] Json state() override { return service_.state(); }
    Json set_settings(const Json &partial) override { return service_.set_settings(partial); }
    Json set_pseudonym(const std::string &name) override { return service_.set_pseudonym(name); }
    Json select_game(const std::string &disc_id) override { return service_.select_game(disc_id); }
    void add_game() override;
    void pick_executable(std::function<void(Json)> done) override;
    bool play(const std::string &game_id) override { return service_.play(game_id); }
    void copy_text(const std::string &text) override;
    void export_identity(std::function<void(bool)> done) override;
    [[nodiscard]] Json update_info() override { return service_.update_info(); }
    void check_update(std::function<void(Json)> done) override;
    void saves_folder(bool reset, std::function<void(Json)> done) override;
    void probe_server(const std::string &server, std::function<void(Json)> done) override;
    Json install_update() override { return service_.install_update(); }
    Json remove_game(const std::string &id) override { return service_.remove_game(id); }
    void text_font(bool choose, std::function<void(Json)> done) override;
    void texture_pack(const std::string &mode, std::function<void(Json)> done) override;
    Json helixsr(const std::string &mode) override { return service_.helixsr(mode); }
    Json cpu_sensor(const std::string &mode) override { return service_.cpu_sensor(mode); }
    void fdx_data(std::function<void(Json)> done) override;
    void scan_saves(const std::string &game, std::function<void(Json)> done) override;
    Json import_saves() override { return service_.import_saves(); }
    Json set_friends(const Json &friends, const Json &blocked) override { return service_.set_friends(friends, blocked); }
    void set_game_friends(const Json &entries) override { service_.set_game_friends(entries); }
    void friends_sync(const Json &relays, const Json &friends, const Json &blocked, const Json &status) override;
    void friends_add_window(bool open) override;
    void friends_add(const std::string &code) override;
    void friends_cancel_search(const std::string &code) override;
    void friends_accept(const std::string &key) override;
    void friends_invite(const std::string &key, const std::string &server, const std::string &room) override;
    [[nodiscard]] std::string friend_code() override { return friend_code_; }
    [[nodiscard]] std::string new_room_code() override;
    [[nodiscard]] double unix_now() override;

private:
    // A file chosen in SDL's dialog (nothing: cancelled), on the window's thread.
    using Chosen = std::function<void(std::optional<std::filesystem::path>)>;
    void open_file(const char *title, const char *filter_name, const char *patterns, Chosen chosen);
    void save_file(const char *default_name, Chosen chosen);
    void open_folder(const char *title, Chosen chosen);
    // A command for the friends network, on its thread (dropped when there is no network).
    void to_network(std::function<void(friends::Network &)> command);
    // A Service reply, from its own thread, brought to the window's thread while the backend lives.
    [[nodiscard]] Service::Reply later(std::function<void(Json)> done);

    // Where replies from detached threads go: the App, until the backend is destroyed.
    struct Gate {
        std::mutex mutex;
        App *app = nullptr;
    };

    App &app_;
    std::shared_ptr<Gate> gate_;
    std::function<void(const Json &)> events_;
    Service service_;
    std::string friend_code_;
    // Last: it says goodbye to the friends (up to 1.5 s) before the rest goes.
    std::unique_ptr<friends::Client> friends_;
};

} // namespace mhf::launcher::ui
