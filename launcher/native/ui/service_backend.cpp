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
      service_(
          platform::executable_dir(),
          [&app, events = std::move(events)](const Json &e) { app.post([events, e] { events(e); }); },
          [&app] { app.post([&app] { app.quit(); }); }) {}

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
