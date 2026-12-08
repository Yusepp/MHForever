#include "app.hpp"

#include <cstdio>
#include <utility>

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

void App::build(float width, float height, double seconds) {
    layout_.clear();
    ui_.begin(seconds);
    Box root;
    root.width = width;
    root.height = height;
    const int r = layout_.add(-1, std::move(root));
    if (page_) page_(ui_, layout_, r);
    layout_.run({0, 0, width, height});
    ui_.finish(layout_);
}

void App::draw(SDL_Renderer *renderer, TexturePtr &texture, int width, int height, float density, double seconds) {
    background_.draw(renderer, density, seconds);
    if (!page_) return;
    build(static_cast<float>(width), static_cast<float>(height), seconds);
    const int pw = static_cast<int>(static_cast<float>(width) * density), ph = static_cast<int>(static_cast<float>(height) * density);
    canvas_.begin(pixels_, pw, ph, density);
    ui::draw(layout_, canvas_);
    canvas_.end();
    if (!texture || texture->w != pw || texture->h != ph) {
        texture.reset(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, pw, ph));
        if (!texture) return;
        SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED);
    }
    SDL_UpdateTexture(texture.get(), nullptr, pixels_.data(), pw * 4);
    SDL_RenderTexture(renderer, texture.get(), nullptr, nullptr);
}

void App::handle(const SDL_Event &e) {
    switch (e.type) {
    case SDL_EVENT_MOUSE_MOTION: ui_.pointer_move(e.motion.x, e.motion.y); break;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        if (e.button.button == SDL_BUTTON_LEFT) ui_.pointer_down(e.button.x, e.button.y);
        break;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        if (e.button.button == SDL_BUTTON_LEFT) ui_.pointer_up(e.button.x, e.button.y);
        break;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE: ui_.pointer_leave(); break;
    case SDL_EVENT_KEY_DOWN:
        switch (e.key.key) {
        case SDLK_UP: ui_.navigate(Dir::Up); break;
        case SDLK_DOWN: ui_.navigate(Dir::Down); break;
        case SDLK_LEFT: ui_.navigate(Dir::Left); break;
        case SDLK_RIGHT: ui_.navigate(Dir::Right); break;
        case SDLK_TAB: ui_.tab((e.key.mod & SDL_KMOD_SHIFT) == 0); break;
        case SDLK_RETURN:
        case SDLK_KP_ENTER:
        case SDLK_SPACE:
            if (!e.key.repeat) ui_.activate();
            break;
        default: break;
        }
        break;
    default: break;
    }
}

int App::run() {
    const std::uint64_t start = SDL_GetTicksNS();
    bool shown = false;
    for (;;) {
        SDL_Event e;
        // The backdrop always drifts: wait at most one drift frame for input, none while a transition runs.
        const std::int32_t wait = ui_.animating() ? 0 : static_cast<std::int32_t>(kDriftFrameMs);
        if (SDL_WaitEventTimeout(&e, wait)) {
            do {
                if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return 0;
                handle(e);
            } while (SDL_PollEvent(&e));
        }
        const double seconds = static_cast<double>(SDL_GetTicksNS() - start) * 1e-9;
        int w = 0, h = 0;
        SDL_GetWindowSize(window_.get(), &w, &h);
        draw(renderer_.get(), page_texture_, w, h, SDL_GetWindowPixelDensity(window_.get()), seconds);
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
    // Textures belong to their renderer: the window's are not used here.
    Background background;
    std::swap(background, background_);
    TexturePtr texture;
    draw(renderer.get(), texture, width, height, density, seconds);
    std::swap(background, background_);
    SDL_RenderPresent(renderer.get());
    return SDL_SaveBMP(surface.get(), file.string().c_str());
}

} // namespace mhf::launcher::ui
