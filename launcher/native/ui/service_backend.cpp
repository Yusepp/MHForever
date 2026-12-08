#include "service_backend.hpp"

#include "platform.hpp"

#include <SDL3/SDL_clipboard.h>
#include <SDL3/SDL_dialog.h>

#include <array>
#include <cstdint>
#include <ctime>
#include <memory>
#include <string_view>

namespace mhf::launcher::ui {

namespace {

// What a dialog's callback needs: SDL calls it once, from any thread, and the filter must live until then.
struct Pending {
    App *app;
    std::function<void(std::optional<std::filesystem::path>)> chosen;
    std::string filter_name, patterns;
    SDL_DialogFileFilter filter{};
};

void SDLCALL on_chosen(void *userdata, const char *const *files, int) {
    std::unique_ptr<Pending> p(static_cast<Pending *>(userdata));
    std::optional<std::filesystem::path> file;
    if (files != nullptr && files[0] != nullptr) file = platform::from_utf8(files[0]);
    App *app = p->app;
    app->post([chosen = std::move(p->chosen), file = std::move(file)] { chosen(file); });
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
          [&app, events = events_](const Json &e) { app.post([events, e] { events(e); }); },
          [&app] { app.post([&app] { app.quit(); }); }) {}

void ServiceBackend::start() {
    service_.start();
    const Json state = service_.state();
    const auto secret = friends::key_of(state["nostrKey"].as_string());
    if (!secret) return;
    {
        const friends::Crypto crypto;
        const auto pub = crypto.public_key(*secret);
        if (!pub) return;
        friend_code_ = friends::format_friend_code(friends::friend_code_of(*pub));
    }
    std::vector<std::string> relays;
    for (const Json &r : state["settings"]["friendRelays"].as_array()) relays.push_back(r.as_string());
    // The network's events come to the window's thread, drained there in one go.
    friends_ = std::make_unique<friends::Client>(*secret, std::move(relays), [this, gate = gate_] {
        const std::lock_guard lock(gate->mutex);
        if (gate->app == nullptr) return;
        gate->app->post([this] {
            for (Json &e : friends_->take()) {
                Json wrapped;
                wrapped["type"] = "friends";
                wrapped["event"] = std::move(e);
                events_(wrapped);
            }
        });
    });
}

void ServiceBackend::to_network(std::function<void(friends::Network &)> command) {
    if (friends_) friends_->post(std::move(command));
}

void ServiceBackend::friends_sync(const Json &relays, const Json &friends, const Json &blocked, const Json &status) {
    std::vector<std::string> urls, keys;
    for (const Json &r : relays.as_array()) urls.push_back(r.as_string());
    for (const Json &b : blocked.as_array()) keys.push_back(b.as_string());
    std::vector<friends::Friend> list;
    for (const Json &f : friends.as_array()) {
        list.push_back({f["key"].as_string(), f["name"].as_string(), static_cast<std::int64_t>(f["added"].as_number())});
    }
    friends::Status s;
    s.name = status["name"].as_string();
    s.playing = status["playing"].as_bool();
    s.game = status["game"].as_string();
    s.region = status["region"].as_string();
    s.server = status["server"].as_string();
    s.room = status["room"].as_string();
    to_network([urls = std::move(urls), keys = std::move(keys), list = std::move(list), s = std::move(s)](friends::Network &n) {
        n.set_relays(urls);
        n.set_friends(list, keys);
        n.set_status(s);
    });
}

void ServiceBackend::friends_add_window(bool open) {
    to_network([open](friends::Network &n) {
        if (open) n.open_add_window();
        else n.close_add_window();
    });
}

void ServiceBackend::friends_add(const std::string &code) {
    to_network([code](friends::Network &n) { n.add(code); });
}

void ServiceBackend::friends_cancel_search(const std::string &code) {
    to_network([code](friends::Network &n) { n.cancel_search(code); });
}

void ServiceBackend::friends_accept(const std::string &key) {
    to_network([key](friends::Network &n) { n.accept(key); });
}

void ServiceBackend::friends_invite(const std::string &key, const std::string &server, const std::string &room) {
    to_network([key, server, room](friends::Network &n) { n.invite(key, server, room); });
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

void ServiceBackend::saves_folder(bool reset, std::function<void(Json)> done) {
    if (reset) return done(service_.saves_folder(std::nullopt, true));
    open_folder("Choose where to keep your saves",
                [this, done = std::move(done)](auto folder) { done(service_.saves_folder(folder, false)); });
}

void ServiceBackend::open_folder(const char *title, Chosen chosen) {
    auto p = std::make_unique<Pending>(Pending{&app_, std::move(chosen), {}, {}});
    SDL_PropertiesID props = SDL_CreateProperties();
    SDL_SetPointerProperty(props, SDL_PROP_FILE_DIALOG_WINDOW_POINTER, app_.window());
    SDL_SetStringProperty(props, SDL_PROP_FILE_DIALOG_TITLE_STRING, title);
    Pending *raw = p.release(); // on_chosen takes it back
    SDL_ShowFileDialogWithProperties(SDL_FILEDIALOG_OPENFOLDER, on_chosen, raw, props);
    SDL_DestroyProperties(props);
}

void ServiceBackend::open_file(const char *title, const char *filter_name, const char *patterns, Chosen chosen) {
    auto p = std::make_unique<Pending>(Pending{&app_, std::move(chosen), filter_name, patterns});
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
    auto p = std::make_unique<Pending>(Pending{&app_, std::move(chosen), {}, {}});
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
