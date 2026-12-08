// The native launcher (docs/superpowers/plans/2026-12-08-native-launcher.md): an SDL window drawn with our own painter,
// replacing the web view. While it is being built it is MHForever-native, next to the web launcher.
//
// MHForever-native --screenshot <file.bmp> [--size WxH] [--density D] [--time SECONDS] draws one frame and exits.

#include "app.hpp"

#include <cstdio>
#include <cstdlib>
#include <string>

int main(int argc, char **argv) {
    using mhf::launcher::ui::App;
    std::string shot;
    int width = 1280, height = 800;
    float density = 1.0f;
    double seconds = 0.0;
    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        if (a == "--screenshot" && i + 1 < argc) shot = argv[++i];
        else if (a == "--size" && i + 1 < argc && std::sscanf(argv[++i], "%dx%d", &width, &height) != 2) return 2;
        else if (a == "--density" && i + 1 < argc) density = std::strtof(argv[++i], nullptr);
        else if (a == "--time" && i + 1 < argc) seconds = std::strtod(argv[++i], nullptr);
    }
    if (!shot.empty()) {
        // No window: the dummy video driver is enough for a software renderer.
        SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy");
        mhf::launcher::ui::SdlScope sdl(SDL_INIT_VIDEO);
        if (!sdl.ok()) return 1;
        App app;
        return app.screenshot(shot, width, height, density, seconds) ? 0 : 1;
    }
    mhf::launcher::ui::SdlScope sdl(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    if (!sdl.ok()) {
        std::fprintf(stderr, "[launcher] SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    App app;
    if (!app.open()) return 1;
    return app.run();
}
