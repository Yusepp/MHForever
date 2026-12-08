#pragma once

// The native launcher's window: one SDL window and renderer, drawn only when something changed or moves.

#include "background.hpp"
#include "sdl.hpp"

#include <cstdint>
#include <filesystem>

namespace mhf::launcher::ui {

class App {
public:
    // Opens the window; false (with SDL's error printed) when it cannot.
    bool open();
    // Runs until the window is closed; returns the exit code.
    int run();
    // Draws one frame `seconds` into the animations at `width` x `height` logical pixels and `density`, with SDL's
    // software renderer (the same drawing as the window), and saves it as a BMP. For comparing with the web launcher.
    bool screenshot(const std::filesystem::path &file, int width, int height, float density, double seconds);

private:
    void draw(SDL_Renderer *renderer, float density, double seconds);

    WindowPtr window_;
    RendererPtr renderer_;
    Background background_;
};

} // namespace mhf::launcher::ui
