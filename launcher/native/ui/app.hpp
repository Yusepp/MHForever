#pragma once

// The native launcher's window: one SDL window and renderer, drawn only when something changed or moves. The backdrop
// is drawn by the renderer; the page over it by the Canvas, into one streaming texture.

#include "access.hpp"
#include "background.hpp"
#include "canvas.hpp"
#include "layout.hpp"
#include "sdl.hpp"
#include "ui.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <vector>

namespace mhf::launcher::ui {

class App {
public:
    // Builds the page's boxes into the layout's root (already added, the size of the window) each frame.
    using Page = std::function<void(Ui &, Layout &, int root)>;

    explicit App(std::vector<std::filesystem::path> font_dirs);
    [[nodiscard]] bool fonts_ok() const { return canvas_.fonts_ok(); }
    void set_page(Page page) { page_ = std::move(page); }
    // Runs `work` on the window's thread before the next frame; from any thread (service events, dialogs).
    void post(std::function<void()> work);
    // Ends run() after this frame.
    void quit() { quit_ = true; }
    [[nodiscard]] SDL_Window *window() const { return window_.get(); }
    [[nodiscard]] Ui &ui() { return ui_; }

    // Opens the window; false (with SDL's error printed) when it cannot.
    bool open();
    // Runs until the window is closed; returns the exit code.
    int run();
    // Draws one frame `seconds` into the animations at `width` x `height` logical pixels and `density`, with SDL's
    // software renderer (the same drawing as the window), and saves it as a BMP. For comparing with the web launcher.
    bool screenshot(const std::filesystem::path &file, int width, int height, float density, double seconds);

private:
    // Lays the page out at `width` x `height` CSS px.
    void build(float width, float height, double seconds);
    // The backdrop, and the page over it at `pixel_w` x `pixel_h` device pixels and `scale` device pixels per CSS px:
    // built and drawn again when `page` (else the last one, at the same size).
    void draw(SDL_Renderer *renderer, TexturePtr &texture, int pixel_w, int pixel_h, float scale, double seconds,
              bool page = true);
    // Returns true when the event may change what the page shows.
    bool handle(const SDL_Event &e);
    void key(const SDL_KeyboardEvent &k);
    // Display scale (device pixels per CSS px) and window-coordinate scale (window coords per CSS px: 1 on Wayland/macOS,
    // DPI scale on Windows/X11 where window coordinates are physical pixels).
    [[nodiscard]] float ui_scale() const;
    [[nodiscard]] float coord_scale() const;
    void apply_min_size();
    // Reads the pads' directions, A and B (gamepad.ts's loop), at `now_ms`.
    void poll_pads(double now_ms, bool &acted);

    struct Pad {
        GamepadPtr pad;
        std::array<Repeat, 6> buttons{}; // up, down, left, right, A, B
    };

    WindowPtr window_;
    RendererPtr renderer_;
    Background background_;
    Canvas canvas_;
    Ui ui_;
    Layout layout_;
    Page page_;
    std::vector<std::uint32_t> pixels_;
    TexturePtr page_texture_;
    std::vector<Pad> pads_;
    bool text_input_ = false;
    bool swallow_up_ = false; // the mouse button a recorded binding took (capture in app.cpp)
    bool quit_ = false;
    std::uint64_t start_ns_ = 0; // run()'s start: the clock of the frames and the input
    std::mutex posted_mutex_;
    std::vector<std::function<void()>> posted_;
    std::unique_ptr<Accessibility> access_; // last: gone before the Ui and the window it reads
};

} // namespace mhf::launcher::ui
