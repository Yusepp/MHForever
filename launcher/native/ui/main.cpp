// The native launcher (docs/superpowers/plans/2026-12-08-native-launcher.md): an SDL window drawn with our own painter,
// replacing the web view. While it is being built it is MHForever-native, next to the web launcher.
//
// MHForever-native --screenshot <file.bmp> [--size WxH] [--density D] [--time SECONDS] draws one frame and exits;
// --gallery shows every control (gallery.cpp) instead of the launcher.

#include "app.hpp"
#include "gallery.hpp"
#include "service_backend.hpp"
#include "shell.hpp"

#define STB_IMAGE_STATIC
#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "stb_image.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

extern const unsigned char kLauncherLogoPng[];
extern const std::size_t kLauncherLogoPngSize;

namespace ui = mhf::launcher::ui;

namespace {

// fonts/ next to the executable (CMake copies them there).
std::vector<std::filesystem::path> font_dirs() {
    const char *base = SDL_GetBasePath();
    return {std::filesystem::path(base != nullptr ? base : "") / "fonts"};
}

// The rail's logo (assets/branding/icon-128.png), premultiplied as the Canvas draws.
void load_logo(ui::Shell &shell) {
    int w = 0, h = 0, n = 0;
    std::unique_ptr<stbi_uc, decltype(&stbi_image_free)> rgba(
        stbi_load_from_memory(kLauncherLogoPng, static_cast<int>(kLauncherLogoPngSize), &w, &h, &n, 4), stbi_image_free);
    if (!rgba) return;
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
        load_logo(*shell);
        app.set_page([this](ui::Ui &u, ui::Layout &l, int root) { shell->build(u, l, root); });
    }
    ui::ServiceBackend backend;
    std::unique_ptr<ui::Shell> shell;
};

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
        std::unique_ptr<Launcher> launcher;
        if (show_gallery) {
            app.set_page([state = ui::GalleryState{}](ui::Ui &u, ui::Layout &l, int root) mutable { ui::gallery(u, l, root, state); });
        } else {
            launcher = std::make_unique<Launcher>(app);
        }
        return app.screenshot(shot, width, height, density, seconds) ? 0 : 1;
    }
    ui::SdlScope sdl(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD);
    if (!sdl.ok()) {
        std::fprintf(stderr, "[launcher] SDL_Init: %s\n", SDL_GetError());
        return 1;
    }
    App app(font_dirs());
    if (!app.fonts_ok()) std::fprintf(stderr, "[launcher] fonts missing next to the launcher\n");
    if (!app.open()) return 1;
    std::unique_ptr<Launcher> launcher;
    if (show_gallery) {
        app.set_page([state = ui::GalleryState{}](ui::Ui &u, ui::Layout &l, int root) mutable { ui::gallery(u, l, root, state); });
    } else {
        launcher = std::make_unique<Launcher>(app);
        launcher->backend.start();
    }
    const int code = app.run();
    launcher.reset(); // the Service first: what its threads report later is dropped
    return code;
}
