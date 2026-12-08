#pragma once

// The shell's Backend in the launcher: the Service, with SDL's file dialogs and clipboard. Service events reach the
// shell on the window's thread (App::post).

#include "app.hpp"
#include "service.hpp"
#include "shell.hpp"

#include <filesystem>
#include <functional>
#include <optional>
#include <string>

namespace mhf::launcher::ui {

class ServiceBackend final : public Backend {
public:
    // `events` gets the service's events on the window's thread.
    ServiceBackend(App &app, std::function<void(const Json &)> events);
    ~ServiceBackend() override = default;

    void start() { service_.start(); }

    [[nodiscard]] Json state() override { return service_.state(); }
    Json set_settings(const Json &partial) override { return service_.set_settings(partial); }
    Json select_game(const std::string &disc_id) override { return service_.select_game(disc_id); }
    void add_game() override;
    void pick_executable(std::function<void(Json)> done) override;
    bool play(const std::string &game_id) override { return service_.play(game_id); }
    void copy_text(const std::string &text) override;
    void export_identity(std::function<void(bool)> done) override;
    [[nodiscard]] Json update_info() override { return service_.update_info(); }
    Json install_update() override { return service_.install_update(); }
    [[nodiscard]] std::string friend_code() override { return {}; } // the friends identity comes with phase 6
    [[nodiscard]] std::string new_room_code() override;
    [[nodiscard]] double unix_now() override;

private:
    // A file chosen in SDL's dialog (nothing: cancelled), on the window's thread.
    using Chosen = std::function<void(std::optional<std::filesystem::path>)>;
    void open_file(const char *title, const char *filter_name, const char *patterns, Chosen chosen);
    void save_file(const char *default_name, Chosen chosen);

    App &app_;
    Service service_;
};

} // namespace mhf::launcher::ui
