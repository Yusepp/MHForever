// MHForever: the launcher's window (docs/07-launcher-ux.md), an SDL window drawn with our own painter. With a command
// line option of the launcher without a window (cli.hpp: --play, --install, --list...) it runs that instead.
//
// MHForever --screenshot <file.bmp> [--size WxH] [--density D] [--time SECONDS] [--screen NAME] draws one frame and
// exits (NAME: home, library, settings, or game:<display|graphics|perf|gameplay|controls|audio|copy>);
// --gallery shows every control (gallery.cpp) instead of the launcher.

#include "app.hpp"
#include "crash/crash_handler.hpp"
#include "install/data_dir.hpp"
#include "cli.hpp"
#include "gallery.hpp"
#include "platform.hpp"
#include "service_backend.hpp"
#include "shell.hpp"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

#include <SDL3/SDL_main.h> // Windows: SDL's WinMain, which passes the command line here as UTF-8

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h> // AttachConsole
#endif

extern const unsigned char kLauncherLogoPng[];
extern const std::size_t kLauncherLogoPngSize;

namespace ui = mhf::launcher::ui;

namespace {

// fonts/ next to the executable (CMake copies them there).
std::vector<std::filesystem::path> font_dirs() {
    const char *base = SDL_GetBasePath();
    return {std::filesystem::path(base != nullptr ? base : "") / "fonts"};
}

// The rail's logo (assets/branding/icon-128.png), premultiplied as the Canvas draws; also the window's icon.
void load_logo(ui::Shell &shell, SDL_Window *window) {
    int w = 0, h = 0, n = 0;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(
        stbi_load_from_memory(kLauncherLogoPng, static_cast<int>(kLauncherLogoPngSize), &w, &h, &n, 4), stbi_image_free);
    if (!rgba) return;
    if (window != nullptr) {
        const std::unique_ptr<SDL_Surface, decltype(&SDL_DestroySurface)> icon(
            SDL_CreateSurfaceFrom(w, h, SDL_PIXELFORMAT_RGBA32, rgba.get(), w * 4), SDL_DestroySurface);
        if (icon) SDL_SetWindowIcon(window, icon.get()); // SDL keeps its own copy
    }
    std::vector<std::uint32_t> pixels(static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    stbi_uc *p = rgba.get();
    for (std::size_t i = 0; i < pixels.size(); ++i, p += 4) {
        const unsigned a = p[3];
        for (int c = 0; c < 3; ++c) p[c] = static_cast<stbi_uc>((p[c] * a + 127) / 255);
        std::memcpy(&pixels[i], p, 4); // bytes R G B A: ABGR8888
    }
    shell.set_logo(std::move(pixels), w, h);
}

// The launcher: the shell over the Service.
struct Launcher {
    explicit Launcher(ui::App &app)
        : backend(app, [this](const mhf::launcher::Json &e) { shell->event(e); }),
          shell(std::make_unique<ui::Shell>(backend)) {
        load_logo(*shell, app.window());
        app.set_page([this](ui::Ui &u, ui::Layout &l, int root) { shell->build(u, l, root); });
    }
    ui::ServiceBackend backend;
    std::unique_ptr<ui::Shell> shell;
};

} // namespace

int main(int argc, char **argv) {
    mhf::crash::install("MHForever", mhf::launcher::install::user_data_dir() / "crashes"); // crash_report.hpp
    if (argc > 1 && mhf::launcher::cli::handles(argv[1])) {
#if defined(_WIN32)
        // A window program has no console of its own: borrow the one it was started from, but only for a stream
        // that was not redirected (a pipe or a file keeps its output).
        const auto unset = [](DWORD which) { return GetFileType(GetStdHandle(which)) == FILE_TYPE_UNKNOWN; };
        const bool out = unset(STD_OUTPUT_HANDLE), err = unset(STD_ERROR_HANDLE);
        if ((out || err) && AttachConsole(ATTACH_PARENT_PROCESS)) {
            if (out) std::freopen("CONOUT$", "w", stdout);
            if (err) std::freopen("CONOUT$", "w", stderr);
        }
#endif
        return mhf::launcher::cli::run(std::vector<std::string>(argv, argv + argc));
    }
    using ui::App;
    std::string shot;
    bool show_gallery = false;
    bool resolve_cloud = false;
    int width = 1280, height = 800;
    float density = 1.0f;
    double seconds = 0.0;
    std::string screen;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--screenshot" && i + 1 < argc) shot = argv[++i];
        else if (a == "--size" && i + 1 < argc && std::sscanf(argv[++i], "%dx%d", &width, &height) != 2) return 2;
        else if (a == "--density" && i + 1 < argc) density = std::strtof(argv[++i], nullptr);
        else if (a == "--time" && i + 1 < argc) seconds = std::strtod(argv[++i], nullptr);
        else if (a == "--gallery") show_gallery = true;
        else if (a == "--resolve-cloud") resolve_cloud = true;
        else if (a == "--screen" && i + 1 < argc) screen = argv[++i];
    }
    if (!shot.empty()) {
        // No window: the dummy video driver is enough for a software renderer.
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
        ui::SdlScope sdl(SDL_INIT_VIDEO);
        if (!sdl.ok()) return 1;
        App app(font_dirs());
        std::unique_ptr<Launcher> launcher;
        if (show_gallery) {
            app.set_page([state = ui::GalleryState{}](ui::Ui &u, ui::Layout &l, int root) mutable { ui::gallery(u, l, root, state); });
        } else {
            launcher = std::make_unique<Launcher>(app);
            static constexpr const char *kTabs[] = {"display", "graphics", "perf", "gameplay", "controls", "audio", "copy"};
            if (screen == "library") launcher->shell->start_at(ui::Screen::Library);
            else if (screen == "settings") launcher->shell->start_at(ui::Screen::Settings);
            for (std::size_t t = 0; t < std::size(kTabs); ++t) {
                if (screen == std::string("game:") + kTabs[t]) launcher->shell->start_at(ui::Screen::Game, static_cast<ui::GameTab>(t));
            }
        }
        return app.screenshot(shot, width, height, density, seconds) ? 0 : 1;
    }
    // The desktop's name for the window (the Wayland app id and X11 class), as packaging/linux/MHForever.desktop says.
    SDL_SetAppMetadata("MHForever", MHF_VERSION_STRING, "MHForever");
    ui::SdlScope sdl(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    if (!sdl.ok()) {
        std::fprintf(stderr, "[launcher] SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    App app(font_dirs());
    if (!app.fonts_ok()) std::fprintf(stderr, "[launcher] fonts missing next to the launcher\n");
    if (!app.open()) return 1;
    mhf::launcher::platform::style_window(
        SDL_GetPointerProperty(SDL_GetWindowProperties(app.window()), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    std::unique_ptr<Launcher> launcher;
    if (show_gallery) {
        app.set_page([state = ui::GalleryState{}](ui::Ui &u, ui::Layout &l, int root) mutable { ui::gallery(u, l, root, state); });
    } else {
        launcher = std::make_unique<Launcher>(app);
        launcher->backend.start();
        if (resolve_cloud) launcher->shell->play();
    }
    const int code = app.run();
    launcher.reset(); // the Service first: what its threads report later is dropped
    return code;
}
