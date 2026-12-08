#include "app.hpp"

#include <cstdio>

namespace mhf::launcher::ui {
namespace {

constexpr int kWidth = 1280, kHeight = 800, kMinWidth = 960, kMinHeight = 640; // as the web launcher's window
// While only the backdrop drifts it moves a few pixels a second: this many frames a second are smooth enough.
constexpr std::uint32_t kDriftFrameMs = 33;

} // namespace

bool App::open() {
    window_.reset(SDL_CreateWindow("MHForever", kWidth, kHeight,
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN));
    if (!window_) {
        std::fprintf(stderr, "[launcher] SDL_CreateWindow: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetWindowMinimumSize(window_.get(), kMinWidth, kMinHeight);
    renderer_.reset(SDL_CreateRenderer(window_.get(), nullptr));
    if (!renderer_) {
        std::fprintf(stderr, "[launcher] SDL_CreateRenderer: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetRenderVSync(renderer_.get(), 1);
    return true;
}

void App::draw(SDL_Renderer *renderer, float density, double seconds) {
    background_.draw(renderer, density, seconds);
}

int App::run() {
    const std::uint64_t start = SDL_GetTicksNS();
    bool shown = false;
    for (;;) {
        SDL_Event e;
        // The backdrop always drifts: wait at most one drift frame for input.
        if (SDL_WaitEventTimeout(&e, static_cast<std::int32_t>(kDriftFrameMs))) {
            do {
                if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return 0;
            } while (SDL_PollEvent(&e));
        }
        const double seconds = static_cast<double>(SDL_GetTicksNS() - start) * 1e-9;
        draw(renderer_.get(), SDL_GetWindowPixelDensity(window_.get()), seconds);
        SDL_RenderPresent(renderer_.get());
        if (!shown) {
            SDL_ShowWindow(window_.get()); // after the first frame: no white flash
            shown = true;
        }
    }
}

bool App::screenshot(const std::filesystem::path &file, int width, int height, float density, double seconds) {
    const int pw = static_cast<int>(static_cast<float>(width) * density), ph = static_cast<int>(static_cast<float>(height) * density);
    SurfacePtr surface(SDL_CreateSurface(pw, ph, SDL_PIXELFORMAT_XRGB8888));
    if (!surface) return false;
    RendererPtr renderer(SDL_CreateSoftwareRenderer(surface.get()));
    if (!renderer) return false;
    Background background; // textures belong to their renderer
    background.draw(renderer.get(), density, seconds);
    SDL_RenderPresent(renderer.get());
    return SDL_SaveBMP(surface.get(), file.string().c_str());
}

} // namespace mhf::launcher::ui
