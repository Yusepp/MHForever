// The native launcher (docs/superpowers/plans/2026-12-08-native-launcher.md): an SDL window drawn with our own painter,
// replacing the web view. While it is being built it is MHForever-native, next to the web launcher.
//
// MHForever-native --screenshot <file.bmp> [--size WxH] [--density D] [--time SECONDS] draws one frame and exits;
// --gallery shows every control (gallery.cpp) instead of the launcher.

#include "app.hpp"
#include "gallery.hpp"

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <vector>

namespace ui = mhf::launcher::ui;

namespace {

// fonts/ next to the executable (CMake copies them there).
std::vector<std::filesystem::path> font_dirs() {
    const char *base = SDL_GetBasePath();
    return {std::filesystem::path(base != nullptr ? base : "") / "fonts"};
}

// What the window shows (the launcher's pages come in the next phase).
void set_page(ui::App &app, bool show_gallery) {
    if (!show_gallery) return;
    app.set_page([state = ui::GalleryState{}](ui::Ui &u, ui::Layout &l, int root) mutable { ui::gallery(u, l, root, state); });
}

} // namespace

int main(int argc, char **argv) {
    using ui::App;
    std::string shot;
    bool show_gallery = false;
    int width = 1280, height = 800;
    float density = 1.0f;
    double seconds = 0.0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--screenshot" && i + 1 < argc) shot = argv[++i];
        else if (a == "--size" && i + 1 < argc && std::sscanf(argv[++i], "%dx%d", &width, &height) != 2) return 2;
        else if (a == "--density" && i + 1 < argc) density = std::strtof(argv[++i], nullptr);
        else if (a == "--time" && i + 1 < argc) seconds = std::strtod(argv[++i], nullptr);
        else if (a == "--gallery") show_gallery = true;
    }
    if (!shot.empty()) {
        // No window: the dummy video driver is enough for a software renderer.
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
        ui::SdlScope sdl(SDL_INIT_VIDEO);
        if (!sdl.ok()) return 1;
        App app(font_dirs());
        set_page(app, show_gallery);
        return app.screenshot(shot, width, height, density, seconds) ? 0 : 1;
    }
    ui::SdlScope sdl(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    if (!sdl.ok()) {
        std::fprintf(stderr, "[launcher] SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    App app(font_dirs());
    if (!app.fonts_ok()) std::fprintf(stderr, "[launcher] fonts missing next to the launcher\n");
    set_page(app, show_gallery);
    if (!app.open()) return 1;
    return app.run();
}
