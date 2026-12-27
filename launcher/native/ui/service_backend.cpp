#include "service_backend.hpp"

#include "platform.hpp"

#include <SDL3/SDL_clipboard.h>
#include <SDL3/SDL_dialog.h>
#include <SDL3/SDL_misc.h>

#include <array>
#include <cctype>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string_view>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// windows.h first
#include <shellapi.h>
#endif

namespace mhf::launcher::ui {

namespace {

// What a dialog's callback needs: SDL calls it once, from any thread, and the filter must live until then.
struct Pending {
    std::shared_ptr<ServiceBackend::Gate> gate;
    std::function<void(std::optional<std::filesystem::path>)> chosen;
    std::string filter_name, patterns;
    SDL_DialogFileFilter filter{};
};

void SDLCALL on_chosen(void *userdata, const char *const *files, int) {
    std::unique_ptr<Pending> p(static_cast<Pending *>(userdata));
    std::optional<std::filesystem::path> file;
    if (files != nullptr && files[0] != nullptr) file = platform::from_utf8(files[0]);
    const std::lock_guard lock(p->gate->mutex);
    if (p->gate->app == nullptr) return;
    p->gate->app->post([gate = p->gate, chosen = std::move(p->chosen), file = std::move(file)] {
        const std::lock_guard ui_lock(gate->mutex);
        if (gate->app != nullptr) chosen(file);
    });
}

} // namespace

ServiceBackend::ServiceBackend(App &app, std::function<void(const Json &)> events)
    : app_(app),
      gate_([&app] {
          auto gate = std::make_shared<Gate>();
          gate->app = &app;
          return gate;
      }()),
      events_(std::move(events)),
      service_(
          platform::executable_dir(),
          [gate = gate_, events = events_](const Json &e) {
              const std::lock_guard lock(gate->mutex);
              if (gate->app != nullptr) gate->app->post([events, e] { events(e); });
          },
          [gate = gate_] {
              const std::lock_guard lock(gate->mutex);
              if (gate->app != nullptr) {
                  gate->app->post([gate] {
                      const std::lock_guard inner(gate->mutex);
                      if (gate->app != nullptr) gate->app->quit();
                  });
              }
          }) {}

void ServiceBackend::start() {
    service_.start();
    // The network's events come to the window's thread, drained there in one go.
    link_ = std::make_unique<friends::Link>(service_.state(), [this, gate = gate_] {
        const std::lock_guard lock(gate->mutex);
        if (gate->app == nullptr) return;
        gate->app->post([this, gate] {
            const std::lock_guard inner(gate->mutex);
            if (gate->app == nullptr || !link_) return;
            for (Json &e : link_->take()) {
                Json wrapped;
                wrapped["type"] = "friends";
                wrapped["event"] = std::move(e);
                events_(wrapped);
            }
        });
    });
}

ServiceBackend::~ServiceBackend() {
    const std::lock_guard lock(gate_->mutex);
    gate_->app = nullptr;
}

Service::Reply ServiceBackend::later(std::function<void(Json)> done) {
    return [gate = gate_, done = std::move(done)](const Json &reply) {
        const std::lock_guard lock(gate->mutex);
        if (gate->app != nullptr) gate->app->post([done, reply] { done(reply); });
    };
}

void ServiceBackend::check_update(std::function<void(Json)> done) { service_.check_update(later(std::move(done))); }

void ServiceBackend::probe_server(const std::string &server, std::function<void(Json)> done) {
    service_.probe_server(server, later(std::move(done)));
}

void ServiceBackend::cloud_ping(std::function<void(Json)> done) { service_.cloud_ping(later(std::move(done))); }

void ServiceBackend::cloud_sync_now(const std::string &game_id, std::function<void(Json)> done) {
    service_.cloud_sync_now(game_id, later(std::move(done)));
}

void ServiceBackend::cloud_resolve(const std::string &game_id, const std::string &slot_key, const std::string &choice,
                                   bool launch_after, std::function<void(Json)> done) {
    service_.cloud_resolve(game_id, slot_key, choice, launch_after, later(std::move(done)));
}

void ServiceBackend::saves_folder(bool reset, std::function<void(Json)> done) {
    if (reset) return done(service_.saves_folder(std::nullopt, true));
    open_folder("Choose where to keep your saves",
                [this, done = std::move(done)](auto folder) { done(service_.saves_folder(folder, false)); });
}

void ServiceBackend::open_folder(const char *title, Chosen chosen) {
    auto p = std::make_unique<Pending>(Pending{gate_, std::move(chosen), {}, {}});
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, app_.window());
    SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, title);
    Pending *raw = p.release(); // on_chosen takes it back
    SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFOLDER, on_chosen, raw, props);
    SDL_DestroyProperties(props);
}

void ServiceBackend::open_file(const char *title, const char *filter_name, const char *patterns, Chosen chosen) {
    auto p = std::make_unique<Pending>(Pending{gate_, std::move(chosen), filter_name, patterns});
    p->filter = {p->filter_name.c_str(), p->patterns.c_str()};
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, app_.window());
    SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, title);
    SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_FILTERS_POINTER, &p->filter);
    SDL_SetNumberProperty(props, SDL_PROP_FILE_DIALOG_NFILTERS_NUMBER, 1);
    Pending *raw = p.release(); // on_chosen takes it back
    SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFILE, on_chosen, raw, props);
    SDL_DestroyProperties(props);
}

void ServiceBackend::save_file(const char *default_name, Chosen chosen) {
    auto p = std::make_unique<Pending>(Pending{gate_, std::move(chosen), {}, {}});
    Pending *raw = p.release();
    SDL_ShowSaveFileDialog(on_chosen, raw, app_.window(), nullptr, 0, default_name);
}

void ServiceBackend::add_game() {
    if (service_.busy()) return;
    open_file("Choose your copy of the game", "PSP disc images", "iso;cso", [this](auto file) {
        if (file) service_.add_game(*file);
    });
}

void ServiceBackend::pick_executable(std::function<void(Json)> done) {
    open_file("Locate the decrypted executable (developer build)", "Executables", "BIN;bin;elf;prx",
              [this, done = std::move(done)](auto file) { done(file ? service_.set_executable(*file) : service_.state()); });
}

void ServiceBackend::text_font(bool choose, std::function<void(Json)> done) {
    if (!choose) return done(service_.text_font("default", std::nullopt));
    open_file("Choose a font", "Fonts", "ttf;otf;ttc;TTF;OTF",
              [this, done = std::move(done)](auto file) { done(service_.text_font("choose", file)); });
}

// Only 'review' asks for a folder, and only when there is a copy to give the pack to (main.cpp's on_texture_pack).
void ServiceBackend::texture_pack(const std::string &mode, std::function<void(Json)> done) {
    if (mode != "review" || service_.disc_id_for("").empty()) return done(service_.texture_pack(mode, std::nullopt));
    open_folder("Choose the texture pack's folder",
                [this, done = std::move(done)](auto folder) { done(service_.texture_pack("review", folder)); });
}

void ServiceBackend::fdx_data(std::function<void(Json)> done) {
    open_folder("Choose the FDXDAT folder from your Freedom DX download",
                [this, done = std::move(done)](auto folder) { done(service_.fdx_data(folder)); });
}

// Asks for a folder only when there is a copy to import into.
void ServiceBackend::scan_saves(const std::string &game, std::function<void(Json)> done) {
    if (service_.disc_id_for(game).empty()) return done(service_.scan_saves(game, std::nullopt));
    open_folder("Choose the folder that holds your saves (PSP/SAVEDATA, or PPSSPP's memory stick folder)",
                [this, game, done = std::move(done)](auto folder) { done(service_.scan_saves(game, folder)); });
}

void ServiceBackend::copy_text(const std::string &text) { SDL_SetClipboardText(text.c_str()); }

void ServiceBackend::show_file(const std::string &file) {
    const std::filesystem::path path = platform::from_utf8(file);
#if defined(_WIN32)
    // Explorer opens the folder with the file selected.
    const std::wstring args = L"/select,\"" + path.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
#else
    // The folder, as a file:// URL (each byte that is not plain, percent-encoded).
    std::string url = "file://";
    for (const unsigned char c : platform::to_utf8(path.parent_path())) {
        if (std::isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~') {
            url.push_back(static_cast<char>(c));
        } else {
            static constexpr char kHex[] = "0123456789ABCDEF";
            url += '%';
            url += kHex[c >> 4];
            url += kHex[c & 15];
        }
    }
    SDL_OpenURL(url.c_str());
#endif
}

void ServiceBackend::export_identity(std::function<void(bool)> done) {
    save_file("mhforever-identity.json",
              [this, done = std::move(done)](auto file) { done(file && service_.export_identity(*file)); });
}

std::string ServiceBackend::new_room_code() {
    static constexpr std::string_view kAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";
    std::array<std::uint8_t, 8> bytes{};
    platform::random_bytes(bytes.data(), bytes.size());
    std::string code;
    for (const std::uint8_t b : bytes) code.push_back(kAlphabet[b & 31]);
    return code;
}

double ServiceBackend::unix_now() { return static_cast<double>(std::time(nullptr)); }

} // namespace mhf::launcher::ui
