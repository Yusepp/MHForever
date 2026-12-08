// The launcher's entry point: a system web view showing the embedded UI, with `mhf_*` functions bound for it
// (launcher/ui/src/bridge.ts documents the protocol). What the requests do is the Service's (service.hpp);
// its events reach the UI through `window.__mhfEvent`.

#include "cli.hpp"
#include "platform.hpp"
#include "service.hpp"

#include "webview/webview.h"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#include <shellapi.h>
#endif

extern const unsigned char kUiHtml[];
extern const std::size_t kUiHtmlSize;

namespace {

using mhf::launcher::Json;
using mhf::launcher::Service;
namespace platform = mhf::launcher::platform;
namespace fs = std::filesystem;

// The web view, while it can take calls from other threads: a probe or an update check may answer after the window
// closed, and must then find no view to dispatch to.
std::mutex g_view_mutex;
webview_t g_view{};
std::unique_ptr<Service> g_service;

// Runs `work` on the UI thread (safe from any thread); dropped once the window is gone.
template <class Work> void on_ui_thread(Work work) {
    std::lock_guard lock(g_view_mutex);
    if (g_view == nullptr) return;
    auto *payload = new Work(std::move(work));
    webview_dispatch(
        g_view,
        [](webview_t w, void *arg) {
            std::unique_ptr<Work> owned(static_cast<Work *>(arg));
            (*owned)(w);
        },
        payload);
}

void emit(const Json &event) {
    on_ui_thread([js = "window.__mhfEvent(" + event.dump() + ")"](webview_t w) { webview_eval(w, js.c_str()); });
}

Json args_of(const char *req) {
    auto parsed = Json::parse(req ? req : "[]");
    return parsed && parsed->is_array() ? *parsed : Json(Json::Array{});
}

std::string arg_string(const Json &args, std::size_t i) {
    const auto &a = args.as_array();
    return a.size() > i ? a[i].as_string() : std::string();
}

// Handlers run on the UI thread, where webview_return may be called directly.
void reply(const char *id, const Json &value) { webview_return(g_view, id, 0, value.dump().c_str()); }

// A reply from another thread.
Service::Reply reply_later(const char *id) {
    return [call = std::string(id ? id : "")](const Json &value) {
        on_ui_thread([call, text = value.dump()](webview_t w) { webview_return(w, call.c_str(), 0, text.c_str()); });
    };
}

using Handler = void (*)(const char *id, const Json &args);

void bind(const char *name, Handler handler) {
    webview_bind(
        g_view, name,
        [](const char *id, const char *req, void *arg) {
            reinterpret_cast<Handler>(arg)(id, args_of(req));
        },
        reinterpret_cast<void *>(handler));
}

void *native_window() { return webview_get_window(g_view); }

std::optional<fs::path> choose_folder(const char *title) { return platform::open_folder(native_window(), title); }

void on_get_state(const char *id, const Json &) { reply(id, g_service->state()); }

void on_set_settings(const char *id, const Json &args) {
    reply(id, g_service->set_settings(args.as_array().empty() ? Json() : args.as_array()[0]));
}

void on_set_pseudonym(const char *id, const Json &args) {
    if (!args.as_array().empty()) return reply(id, g_service->set_pseudonym(arg_string(args, 0)));
    reply(id, g_service->state());
}

void on_add_game(const char *id, const Json &) {
    Json r;
    r["started"] = false;
    if (!g_service->busy()) {
        if (const auto file = platform::open_file(native_window(), "Choose your copy of the game", "PSP disc images",
                                                  {"*.iso", "*.cso"})) {
            r["started"] = g_service->add_game(*file);
        }
    }
    reply(id, r);
}

void on_remove_game(const char *id, const Json &args) {
    if (!args.as_array().empty()) return reply(id, g_service->remove_game(arg_string(args, 0)));
    reply(id, g_service->state());
}

void on_select_game(const char *id, const Json &args) {
    if (!args.as_array().empty()) return reply(id, g_service->select_game(arg_string(args, 0)));
    reply(id, g_service->state());
}

void on_scan_saves(const char *id, const Json &args) {
    const std::string game = arg_string(args, 0);
    // Ask for a folder only when there is a copy to import into.
    const bool has_copy = !g_service->disc_id_for(game).empty();
    const auto folder = has_copy ? choose_folder("Choose the folder that holds your saves (PSP/SAVEDATA, or PPSSPP's "
                                                 "memory stick folder)")
                                 : std::nullopt;
    reply(id, g_service->scan_saves(game, folder));
}

void on_import_saves(const char *id, const Json &) { reply(id, g_service->import_saves()); }

// Settings > Storage: [] to choose a folder, ["default"] to go back to the default one.
void on_saves_folder(const char *id, const Json &args) {
    const bool reset = arg_string(args, 0) == "default";
    reply(id, g_service->saves_folder(reset ? std::nullopt : choose_folder("Choose where to keep your saves"), reset));
}

void on_texture_pack(const char *id, const Json &args) {
    const std::string mode = arg_string(args, 0);
    const bool asks = mode == "review" && !g_service->disc_id_for("").empty();
    reply(id, g_service->texture_pack(mode, asks ? choose_folder("Choose the texture pack's folder") : std::nullopt));
}

void on_helixsr(const char *id, const Json &args) { reply(id, g_service->helixsr(arg_string(args, 0))); }

void on_cpu_sensor(const char *id, const Json &args) { reply(id, g_service->cpu_sensor(arg_string(args, 0))); }

void on_pick_executable(const char *id, const Json &) {
    if (const auto file = platform::open_file(native_window(), "Locate the decrypted executable (developer build)",
                                              "Executables", {"*.BIN", "*.bin", "*.elf", "*.prx"})) {
        return reply(id, g_service->set_executable(*file));
    }
    reply(id, g_service->state());
}

void on_fdx_data(const char *id, const Json &) {
    reply(id, g_service->fdx_data(choose_folder("Choose the FDXDAT folder from your Freedom DX download")));
}

// 'choose' asks for a font file, 'default' goes back to Liberation Sans with the HD text.
void on_text_font(const char *id, const Json &args) {
    const std::string mode = arg_string(args, 0);
    const auto file = mode == "choose" ? platform::open_file(native_window(), "Choose a font", "Fonts",
                                                             {"*.ttf", "*.otf", "*.ttc", "*.TTF", "*.OTF"})
                                       : std::nullopt;
    reply(id, g_service->text_font(mode, file));
}

void on_copy_text(const char *id, const Json &args) {
    const bool ok = !args.as_array().empty() && platform::copy_to_clipboard(native_window(), arg_string(args, 0));
    reply(id, Json(ok));
}

void on_probe_server(const char *id, const Json &args) { g_service->probe_server(arg_string(args, 0), reply_later(id)); }

void on_set_friends(const char *id, const Json &args) {
    const auto &a = args.as_array();
    if (a.size() >= 2) return reply(id, g_service->set_friends(a[0], a[1]));
    reply(id, g_service->state());
}

void on_set_game_friends(const char *id, const Json &args) {
    if (!args.as_array().empty()) g_service->set_game_friends(args.as_array()[0]);
    reply(id, Json(true));
}

void on_export_identity(const char *id, const Json &) {
    Json r;
    r["saved"] = false;
    if (const auto file = platform::save_file(native_window(), "Back up my identity", "mhforever-identity.json")) {
        r["saved"] = g_service->export_identity(*file);
    }
    reply(id, r);
}

void on_update_info(const char *id, const Json &) { reply(id, g_service->update_info()); }

void on_check_update(const char *id, const Json &) { g_service->check_update(reply_later(id)); }

void on_install_update(const char *id, const Json &) { reply(id, g_service->install_update()); }

void on_play(const char *id, const Json &args) {
    Json r;
    r["started"] = g_service->play(arg_string(args, 0));
    reply(id, r);
}

#if defined(_WIN32)
// A window-subsystem program has no console of its own: borrow the one it was started from.
void attach_parent_console() {
    if (AttachConsole(ATTACH_PARENT_PROCESS)) {
        std::freopen("CONOUT$", "w", stdout);
        std::freopen("CONOUT$", "w", stderr);
    }
}
#endif

} // namespace

#if defined(_WIN32)
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    // Paint the window in the launcher's ground colour from the first frame (no white flash).
    SetEnvironmentVariableW(L"WEBVIEW2_DEFAULT_BACKGROUND_COLOR", L"FF0B0C10");
    const bool debug = GetEnvironmentVariableW(L"MHF_LAUNCHER_DEBUG", nullptr, 0) > 0;
    {
        // WinMain leaves the CRT's __wargv unset, so read the wide command line directly.
        int wargc = 0;
        LPWSTR *wargv = CommandLineToArgvW(GetCommandLineW(), &wargc);
        if (wargv != nullptr) {
            std::vector<std::string> args;
            for (int i = 0; i < wargc; ++i) args.push_back(platform::to_utf8(fs::path(wargv[i])));
            LocalFree(wargv);
            if (args.size() > 1 && mhf::launcher::cli::handles(args[1])) {
                attach_parent_console();
                return mhf::launcher::cli::run(args);
            }
        }
    }
#else
int main(int argc, char **argv) {
    const bool debug = std::getenv("MHF_LAUNCHER_DEBUG") != nullptr;
    if (argc > 1 && mhf::launcher::cli::handles(argv[1])) return mhf::launcher::cli::run(std::vector<std::string>(argv, argv + argc));
#endif
    g_view = webview_create(debug ? 1 : 0, nullptr);
    if (g_view == nullptr) {
#if defined(_WIN32)
        platform::show_error("MHForever",
                             "The launcher needs the Microsoft Edge WebView2 Runtime, which is part of Windows 11 and "
                             "most Windows 10 installations.\n\nInstall it from "
                             "https://developer.microsoft.com/microsoft-edge/webview2/ and start the launcher again.");
#else
        platform::show_error("MHForever", "The launcher needs WebKitGTK (libwebkit2gtk-4.1).");
#endif
        return 1;
    }
    g_service = std::make_unique<Service>(platform::executable_dir(), emit,
                                          [] { on_ui_thread([](webview_t w) { webview_terminate(w); }); });
    webview_set_title(g_view, "MHForever");
    webview_set_size(g_view, 960, 640, WEBVIEW_HINT_MIN);
    webview_set_size(g_view, 1280, 800, WEBVIEW_HINT_NONE);
    platform::style_window(native_window());

    bind("mhf_getState", on_get_state);
    bind("mhf_setSettings", on_set_settings);
    bind("mhf_setPseudonym", on_set_pseudonym);
    bind("mhf_addGame", on_add_game);
    bind("mhf_removeGame", on_remove_game);
    bind("mhf_pickExecutable", on_pick_executable);
    bind("mhf_savesFolder", on_saves_folder);
    bind("mhf_texturePack", on_texture_pack);
    bind("mhf_helixsr", on_helixsr);
    bind("mhf_cpuSensor", on_cpu_sensor);
    bind("mhf_updateInfo", on_update_info);
    bind("mhf_checkUpdate", on_check_update);
    bind("mhf_installUpdate", on_install_update);
    bind("mhf_scanSaves", on_scan_saves);
    bind("mhf_importSaves", on_import_saves);
    bind("mhf_selectGame", on_select_game);
    bind("mhf_play", on_play);
    bind("mhf_copyText", on_copy_text);
    bind("mhf_textFont", on_text_font);
    bind("mhf_fdxData", on_fdx_data);
    bind("mhf_exportIdentity", on_export_identity);
    bind("mhf_setFriends", on_set_friends);
    bind("mhf_setGameFriends", on_set_game_friends);
    bind("mhf_probeServer", on_probe_server);

    g_service->start();
    webview_set_html(g_view, std::string(reinterpret_cast<const char *>(kUiHtml), kUiHtmlSize).c_str());
    webview_run(g_view);
    g_service.reset(); // a running game keeps going after the launcher closes; nothing reaches the UI any more
    webview_t view = nullptr;
    {
        std::lock_guard lock(g_view_mutex);
        view = std::exchange(g_view, nullptr);
    }
    webview_destroy(view);
    return 0;
}
