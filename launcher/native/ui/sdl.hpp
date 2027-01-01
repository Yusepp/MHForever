#pragma once

// SDL handles with one owner each: std::unique_ptr with SDL's own destroy functions.

#include <SDL3/SDL.h>

#include <memory>

namespace mhf::launcher::ui {

struct WindowDeleter {
    void operator()(SDL_Window *w) const noexcept { SDL_DestroyWindow(w); }
};
struct RendererDeleter {
    void operator()(SDL_Renderer *r) const noexcept { SDL_DestroyRenderer(r); }
};
struct TextureDeleter {
    void operator()(SDL_Texture *t) const noexcept { SDL_DestroyTexture(t); }
};
struct SurfaceDeleter {
    void operator()(SDL_Surface *s) const noexcept { SDL_DestroySurface(s); }
};

struct GamepadDeleter {
    void operator()(SDL_Gamepad *g) const noexcept { SDL_CloseGamepad(g); }
};

using GamepadPtr = std::unique_ptr<SDL_Gamepad, GamepadDeleter>;
using WindowPtr = std::unique_ptr<SDL_Window, WindowDeleter>;
using RendererPtr = std::unique_ptr<SDL_Renderer, RendererDeleter>;
using TexturePtr = std::unique_ptr<SDL_Texture, TextureDeleter>;
using SurfacePtr = std::unique_ptr<SDL_Surface, SurfaceDeleter>;

// SDL_PropertiesID owned for one scope.
class PropertiesScope {
public:
    PropertiesScope() noexcept : id_(SDL_CreateProperties()) {}
    ~PropertiesScope() noexcept {
        if (id_ != 0) SDL_DestroyProperties(id_);
    }
    PropertiesScope(const PropertiesScope &) = delete;
    PropertiesScope &operator=(const PropertiesScope &) = delete;
    [[nodiscard]] SDL_PropertiesID get() const noexcept { return id_; }

private:
    SDL_PropertiesID id_ = 0;
};

// SDL_Init and SDL_Quit for one scope.
class SdlScope {
public:
    explicit SdlScope(SDL_InitFlags flags) : ok_(SDL_Init(flags)) {}
    ~SdlScope() { SDL_Quit(); }
    SdlScope(const SdlScope &) = delete;
    SdlScope &operator=(const SdlScope &) = delete;
    [[nodiscard]] bool ok() const noexcept { return ok_; }

private:
    bool ok_;
};

} // namespace mhf::launcher::ui
