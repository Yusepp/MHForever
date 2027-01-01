#include "host/sdl_host.hpp"

#include "host/keymap_sdl.hpp"
#include "host/padmap_sdl.hpp"

#include <SDL3/SDL.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <vector>

namespace mhf::host {

namespace {

struct SdlScope {
    bool active = false;
    SdlScope() = default;
    SdlScope(const SdlScope &) = delete;
    SdlScope &operator=(const SdlScope &) = delete;
    ~SdlScope() {
        if (active) SDL_Quit();
    }
};

struct WindowDeleter { void operator()(SDL_Window *p) const noexcept { SDL_DestroyWindow(p); } };
struct RendererDeleter { void operator()(SDL_Renderer *p) const noexcept { SDL_DestroyRenderer(p); } };
struct TextureDeleter { void operator()(SDL_Texture *p) const noexcept { SDL_DestroyTexture(p); } };
struct AudioStreamDeleter { void operator()(SDL_AudioStream *p) const noexcept { SDL_DestroyAudioStream(p); } };
struct GamepadDeleter {
    void operator()(SDL_Gamepad *p) const noexcept {
        SDL_RumbleGamepad(p, 0, 0, 0);
        SDL_RumbleGamepadTriggers(p, 0, 0, 0);
        SDL_CloseGamepad(p);
    }
};
struct SdlMemDeleter { void operator()(void *p) const noexcept { SDL_free(p); } };

using WindowPtr = std::unique_ptr<SDL_Window, WindowDeleter>;
using RendererPtr = std::unique_ptr<SDL_Renderer, RendererDeleter>;
using TexturePtr = std::unique_ptr<SDL_Texture, TextureDeleter>;
using AudioStreamPtr = std::unique_ptr<SDL_AudioStream, AudioStreamDeleter>;
using GamepadPtr = std::unique_ptr<SDL_Gamepad, GamepadDeleter>;
template <typename T> using SdlMemPtr = std::unique_ptr<T, SdlMemDeleter>;

// Scales a newly created window on platforms where window coordinates are physical pixels (Windows/X11) so it opens at
// the same visual size on HiDPI displays (e.g. 4K at 150-200%) as on 1080p.
void scale_window_for_dpi(SDL_Window *window, int base_w, int base_h) {
    if (!window) return;
    const float density = std::max(1.0f, SDL_GetWindowPixelDensity(window));
    const float display = std::max(1.0f, SDL_GetWindowDisplayScale(window));
    const float cs = std::max(1.0f, display / density);
    if (cs <= 1.01f) return;
    int w = static_cast<int>(std::lround(static_cast<float>(base_w) * cs));
    int h = static_cast<int>(std::lround(static_cast<float>(base_h) * cs));
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window), &usable) && usable.w > 0 && usable.h > 0) {
        const int max_w = std::max(base_w, usable.w - 32);
        const int max_h = std::max(base_h, usable.h - 48);
        if (w > max_w || h > max_h) {
            const float fit = std::min(static_cast<float>(max_w) / static_cast<float>(w),
                                       static_cast<float>(max_h) / static_cast<float>(h));
            w = std::max(base_w, static_cast<int>(std::lround(static_cast<float>(w) * fit)));
            h = std::max(base_h, static_cast<int>(std::lround(static_cast<float>(h) * fit)));
        }
    }
    SDL_SetWindowSize(window, w, h);
    SDL_SetWindowPosition(window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
}

} // namespace

struct SdlHost::Impl {
    // Declaration order controls reverse destruction: gamepads -> audio -> texture -> renderer -> window -> SDL_Quit.
    SdlScope sdl;
    WindowPtr window;
    RendererPtr renderer;
    TexturePtr texture;
    AudioStreamPtr audio;
    std::vector<GamepadPtr> gamepads;
    HostOptions options;
    int audio_rate{44100};
    std::vector<KeyEvent> keys;
    std::vector<MouseEvent> mouse;
    bool mouse_events = false;
    bool text_input{};
    KeyScancodes bindings = resolve_keymap(KeyBindings{});
    PadMapping pad = resolve_padmap(PadBindings{});
    SDL_Scancode menu_key = SDL_SCANCODE_ESCAPE;
    std::vector<PadSource> menu_pad_sources;
    bool capture = false;
    std::vector<CapturedInput> captured;
    bool trigger_down[2] = {false, false}; // left, right: a trigger counts as pressed once, past this much of its travel
    bool relative_mouse = false;
    double mouse_x = 0.0, mouse_y = 0.0; // the held mouse's motion, added up (set_relative_mouse)
};

SdlHost::SdlHost() : impl_(std::make_unique<Impl>()) { set_menu_bindings("Escape", "start+back"); }
SdlHost::~SdlHost() = default;

bool SdlHost::create_renderer(unsigned long long flags) {
    const auto &options = impl_->options;
    if (!impl_->window) {
        SDL_Window *w = nullptr;
        SDL_Renderer *r = nullptr;
        if (!SDL_CreateWindowAndRenderer(options.title, options.width * options.scale, options.height * options.scale,
                                         static_cast<SDL_WindowFlags>(flags), &w, &r)) {
            std::fprintf(stderr, "[host] cannot create the window: %s\n", SDL_GetError());
            return false;
        }
        impl_->window.reset(w);
        impl_->renderer.reset(r);
    } else if (!impl_->renderer) {
        impl_->renderer.reset(SDL_CreateRenderer(impl_->window.get(), nullptr));
        if (!impl_->renderer) {
            std::fprintf(stderr, "[host] cannot create a renderer: %s\n", SDL_GetError());
            return false;
        }
    }
    SDL_SetRenderLogicalPresentation(impl_->renderer.get(), options.width, options.height,
                                     SDL_LOGICAL_PRESENTATION_LETTERBOX);
    SDL_SetRenderVSync(impl_->renderer.get(), 0); // pacing comes from the emulated vblank
    impl_->texture.reset(SDL_CreateTexture(impl_->renderer.get(), SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING,
                                           options.width, options.height));
    if (!impl_->texture) {
        std::fprintf(stderr, "[host] cannot create a texture: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetTextureScaleMode(impl_->texture.get(), SDL_SCALEMODE_NEAREST);
    return true;
}

bool SdlHost::open(const HostOptions &options) {
    impl_->options = options;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMEPAD)) {
        std::fprintf(stderr, "[host] SDL_Init failed: %s\n", SDL_GetError());
        return false;
    }
    impl_->sdl.active = true;
    // Debugging: MHF_WINDOW_HIDDEN=1 keeps the window hidden (unattended runs that dump what it shows).
    const bool hidden = options.hidden || std::getenv("MHF_WINDOW_HIDDEN") != nullptr;
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN;
    bool custom_size = false;
    int width = options.width * options.scale, height = options.height * options.scale;
    if (options.graphics_api == GraphicsApi::Vulkan) {
        flags |= SDL_WINDOW_VULKAN;
        // Debugging: MHF_WINDOW_SIZE=<width>x<height> opens the window at that size (a wide window, say, to see the
        // widescreen setting without a wide screen).
        if (const char *size = std::getenv("MHF_WINDOW_SIZE")) {
            int w = 0, h = 0;
            if (std::sscanf(size, "%dx%d", &w, &h) == 2 && w >= 160 && h >= 90 && w <= 16384 && h <= 16384) {
                width = w;
                height = h;
                custom_size = true;
            }
        }
        impl_->window.reset(SDL_CreateWindow(options.title, width, height, flags));
        if (!impl_->window) {
            std::fprintf(stderr, "[host] cannot create the window: %s\n", SDL_GetError());
            return false;
        }
    } else if (!create_renderer(flags)) {
        return false;
    }
    if (!custom_size) scale_window_for_dpi(impl_->window.get(), width, height);
    if (!hidden) SDL_ShowWindow(impl_->window.get());

    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) std::fprintf(stderr, "[host] no audio: %s\n", SDL_GetError());
    SDL_AudioSpec spec{SDL_AUDIO_S16, 2, options.audio_rate};
    impl_->audio_rate = options.audio_rate;
    impl_->audio.reset(SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, nullptr, nullptr));
    if (impl_->audio) {
        SDL_ResumeAudioStreamDevice(impl_->audio.get());
    } else {
        std::fprintf(stderr, "[host] no audio output: %s\n", SDL_GetError());
    }
    int count = 0;
    if (SdlMemPtr<SDL_JoystickID> ids(SDL_GetGamepads(&count)); ids) {
        for (int i = 0; i < count; ++i) {
            if (GamepadPtr g(SDL_OpenGamepad(ids.get()[i])); g) impl_->gamepads.push_back(std::move(g));
        }
    }
    return true;
}

std::vector<MouseEvent> SdlHost::take_mouse_events() {
    std::vector<MouseEvent> out;
    out.swap(impl_->mouse);
    return out;
}

void SdlHost::set_keymap(const KeyBindings &bindings) {
    std::vector<std::string> unknown;
    impl_->bindings = resolve_keymap(bindings, &unknown);
    for (const std::string &code : unknown) {
        std::fprintf(stderr, "[host] unknown key \"%s\": using the default for that button\n", code.c_str());
    }
}

void SdlHost::set_padmap(const PadBindings &bindings) {
    std::vector<std::string> unknown;
    impl_->pad = resolve_padmap(bindings, &unknown);
    for (const std::string &name : unknown) {
        std::fprintf(stderr, "[host] unknown controller input \"%s\": using the default for that button\n", name.c_str());
    }
}

void SdlHost::set_menu_bindings(std::string_view key_code, std::string_view pad_combo) {
    if (key_code.empty()) {
        impl_->menu_key = SDL_SCANCODE_UNKNOWN;
    } else {
        KeyBindings single;
        single.start = std::string(key_code);
        impl_->menu_key = resolve_keymap(single).start;
    }
    impl_->menu_pad_sources.clear();
    if (pad_combo.empty()) return;
    std::size_t start = 0;
    while (start <= pad_combo.size()) {
        const std::size_t plus = pad_combo.find('+', start);
        const std::string_view part =
            pad_combo.substr(start, plus == std::string_view::npos ? std::string_view::npos : plus - start);
        if (!part.empty()) {
            PadBindings single;
            single.start = std::string(part);
            const PadMapping resolved = resolve_padmap(single);
            if (resolved.buttons[6].count > 0) {
                impl_->menu_pad_sources.push_back(resolved.buttons[6].list[0]);
            }
        }
        if (plus == std::string_view::npos) break;
        start = plus + 1;
    }
}

std::string SdlHost::clipboard_text() const {
    SdlMemPtr<char> text(SDL_GetClipboardText()); // never null; "" when there is no text
    return text ? std::string(text.get()) : std::string{};
}

void SdlHost::set_clipboard_text(const std::string &text) { SDL_SetClipboardText(text.c_str()); }

void SdlHost::set_capture(bool on) {
    impl_->capture = on;
    impl_->captured.clear();
}

std::vector<CapturedInput> SdlHost::take_captured() {
    std::vector<CapturedInput> out;
    out.swap(impl_->captured);
    return out;
}

void SdlHost::show_cursor(bool show) {
    if (show) SDL_ShowCursor();
    else SDL_HideCursor();
}

void SdlHost::set_relative_mouse(bool on) {
    if (impl_->relative_mouse == on || !impl_->window) return;
    impl_->relative_mouse = on;
    SDL_SetWindowRelativeMouseMode(impl_->window.get(), on);
}

void SdlHost::mouse_motion(double &x, double &y) const {
    x = impl_->mouse_x;
    y = impl_->mouse_y;
}

void SdlHost::set_mouse_events(bool on) {
    impl_->mouse_events = on;
    impl_->mouse.clear();
}

bool SdlHost::poll() {
    SDL_Event e;
    bool keep_running = true;
    const auto push_mouse = [this](MouseEvent::Kind kind, float x, float y, int wheel, float amount, SDL_MouseID which,
                                   Uint64 timestamp) {
        if (!impl_->mouse_events || !impl_->window) return;
        int w = 0, h = 0;
        SDL_GetWindowSize(impl_->window.get(), &w, &h);
        if (w <= 0 || h <= 0) return;
        if (impl_->mouse.size() > 256) impl_->mouse.erase(impl_->mouse.begin());
        impl_->mouse.push_back({kind, x / static_cast<float>(w), y / static_cast<float>(h), wheel, amount,
                                which == SDL_TOUCH_MOUSEID, static_cast<double>(timestamp) * 1e-9});
    };
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
        case SDL_EVENT_QUIT: keep_running = false; break;
        case SDL_EVENT_KEY_DOWN:
            if (impl_->capture && !e.key.repeat) {
                const std::string code = code_for_scancode(e.key.scancode);
                if (!code.empty()) impl_->captured.push_back({false, code});
            }
            if (e.key.key == SDLK_F11 || (e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT) != 0)) {
                toggle_fullscreen();
                break;
            }
            switch (e.key.key) {
            case SDLK_RETURN:
            case SDLK_KP_ENTER: impl_->keys.push_back({KeyEvent::Kind::Enter, {}}); break;
            case SDLK_ESCAPE:
                if (!e.key.repeat) impl_->keys.push_back({KeyEvent::Kind::Escape, {}});
                break;
            case SDLK_BACKSPACE: impl_->keys.push_back({KeyEvent::Kind::Backspace, {}}); break;
            case SDLK_LEFT: impl_->keys.push_back({KeyEvent::Kind::Left, {}}); break;
            case SDLK_RIGHT: impl_->keys.push_back({KeyEvent::Kind::Right, {}}); break;
            case SDLK_UP: impl_->keys.push_back({KeyEvent::Kind::Up, {}}); break;
            case SDLK_DOWN: impl_->keys.push_back({KeyEvent::Kind::Down, {}}); break;
            case SDLK_Q:
            case SDLK_PAGEUP: impl_->keys.push_back({KeyEvent::Kind::PrevTab, {}}); break;
            case SDLK_E:
            case SDLK_PAGEDOWN: impl_->keys.push_back({KeyEvent::Kind::NextTab, {}}); break;
            case SDLK_TAB:
                impl_->keys.push_back({(e.key.mod & SDL_KMOD_SHIFT) != 0 ? KeyEvent::Kind::PrevTab : KeyEvent::Kind::NextTab, {}});
                break;
            default: break;
            }
            if (impl_->keys.size() > 256) impl_->keys.erase(impl_->keys.begin());
            break;
        case SDL_EVENT_MOUSE_MOTION:
            if (impl_->relative_mouse) {
                impl_->mouse_x += e.motion.xrel;
                impl_->mouse_y += e.motion.yrel;
            }
            push_mouse(MouseEvent::Kind::Move, e.motion.x, e.motion.y, 0, 0.0f, e.motion.which, e.motion.timestamp);
            break;
        case SDL_EVENT_MOUSE_BUTTON_DOWN:
        case SDL_EVENT_MOUSE_BUTTON_UP:
            if (e.type == SDL_EVENT_MOUSE_BUTTON_DOWN && impl_->capture) { // a mouse button binds like a key
                const std::string code = code_for_mouse_button(e.button.button);
                if (!code.empty()) impl_->captured.push_back({false, code});
            }
            if (e.button.button == SDL_BUTTON_LEFT) {
                push_mouse(e.type == SDL_EVENT_MOUSE_BUTTON_DOWN ? MouseEvent::Kind::Down : MouseEvent::Kind::Up, e.button.x,
                           e.button.y, 0, 0.0f, e.button.which, e.button.timestamp);
            }
            break;
        case SDL_EVENT_MOUSE_WHEEL:
            if (e.wheel.y != 0.0f) {
                const float amount = e.wheel.y; // already as the system's scrolling direction would have it
                push_mouse(MouseEvent::Kind::Wheel, e.wheel.mouse_x, e.wheel.mouse_y, amount > 0.0f ? 1 : -1, amount, e.wheel.which,
                           e.wheel.timestamp);
            }
            break;
        case SDL_EVENT_TEXT_INPUT:
            if (impl_->text_input && e.text.text != nullptr) impl_->keys.push_back({KeyEvent::Kind::Text, e.text.text});
            break;
        case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
            if (impl_->capture) {
                const std::string name = name_for_button(static_cast<SDL_GamepadButton>(e.gbutton.button));
                if (!name.empty() && name != "guide") impl_->captured.push_back({true, name});
            }
            break;
        case SDL_EVENT_GAMEPAD_AXIS_MOTION:
            if (e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER || e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) {
                const bool right = e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER;
                const bool down = e.gaxis.value > 16000;
                if (down && !impl_->trigger_down[right ? 1 : 0] && impl_->capture) {
                    impl_->captured.push_back({true, right ? "right_trigger" : "left_trigger"});
                }
                impl_->trigger_down[right ? 1 : 0] = down;
            }
            break;
        case SDL_EVENT_GAMEPAD_ADDED: {
            const bool already_open = std::any_of(impl_->gamepads.begin(), impl_->gamepads.end(), [&](const GamepadPtr &g) {
                return SDL_GetGamepadID(g.get()) == e.gdevice.which;
            });
            if (!already_open) {
                if (GamepadPtr g(SDL_OpenGamepad(e.gdevice.which)); g) impl_->gamepads.push_back(std::move(g));
            }
            break;
        }
        case SDL_EVENT_GAMEPAD_REMOVED:
            for (auto it = impl_->gamepads.begin(); it != impl_->gamepads.end(); ++it) {
                if (SDL_GetGamepadID(it->get()) == e.gdevice.which) {
                    impl_->gamepads.erase(it);
                    break;
                }
            }
            break;
        default: break;
        }
    }
    return keep_running;
}

void SdlHost::present(const std::uint32_t *pixels, int width, int height, int stride) {
    if (!impl_->renderer && (!impl_->window || !create_renderer(0))) return;
    SDL_Rect area{0, 0, std::min(width, impl_->options.width), std::min(height, impl_->options.height)};
    SDL_UpdateTexture(impl_->texture.get(), &area, pixels, stride * 4);
    SDL_SetRenderDrawColor(impl_->renderer.get(), 0, 0, 0, 255);
    SDL_RenderClear(impl_->renderer.get());
    SDL_RenderTexture(impl_->renderer.get(), impl_->texture.get(), nullptr, nullptr);
    SDL_RenderPresent(impl_->renderer.get());
}

std::vector<KeyEvent> SdlHost::take_key_events() {
    std::vector<KeyEvent> out;
    out.swap(impl_->keys);
    return out;
}

void SdlHost::set_text_input(bool on) {
    if (!impl_->window || on == impl_->text_input) return;
    impl_->text_input = on;
    if (on) SDL_StartTextInput(impl_->window.get());
    else SDL_StopTextInput(impl_->window.get());
}

void *SdlHost::window_handle() const { return impl_->window.get(); }

void SdlHost::toggle_fullscreen() {
    if (!impl_->window) return;
    const bool full = (SDL_GetWindowFlags(impl_->window.get()) & SDL_WINDOW_FULLSCREEN) != 0;
    // Some Wayland compositors (Gamescope) keep the window's size in fullscreen: ask for the display's size.
    if (!full) {
        if (const SDL_DisplayMode *mode = SDL_GetDesktopDisplayMode(SDL_GetDisplayForWindow(impl_->window.get())))
            SDL_SetWindowSize(impl_->window.get(), mode->w, mode->h);
    }
    SDL_SetWindowFullscreen(impl_->window.get(), !full);
}

void SdlHost::raise() {
    if (impl_->window) SDL_RaiseWindow(impl_->window.get());
}

SdlHost::WindowRect SdlHost::window_rect() const {
    WindowRect r;
    if (!impl_->window) return r;
    SDL_GetWindowPosition(impl_->window.get(), &r.x, &r.y);
    SDL_GetWindowSize(impl_->window.get(), &r.width, &r.height);
    r.fullscreen = (SDL_GetWindowFlags(impl_->window.get()) & SDL_WINDOW_FULLSCREEN) != 0;
    return r;
}

void SdlHost::window_pixel_size(int &width, int &height) const {
    width = height = 0;
    if (impl_->window) SDL_GetWindowSizeInPixels(impl_->window.get(), &width, &height);
}

GamepadState SdlHost::input(bool keyboard) const {
    GamepadState s;
    static const bool kNoKeys[SDL_SCANCODE_COUNT] = {};
    // While text is being typed, letters are text, not buttons.
    const bool *down = impl_->text_input || !keyboard ? kNoKeys : SDL_GetKeyboardState(nullptr);
    const KeyScancodes &k = impl_->bindings; // the player's bindings (docs/07-launcher-ux.md section 5)
    // A mouse button bound to a pad button counts while the mouse is over the window (or held by it).
    const SDL_MouseButtonFlags mouse = keyboard && !impl_->text_input && impl_->window && SDL_GetMouseFocus() == impl_->window.get()
                                           ? SDL_GetMouseState(nullptr, nullptr)
                                           : 0;
    const auto held = [&](SDL_Scancode code) {
        if (const int button = mouse_button_of(code)) return (mouse & SDL_BUTTON_MASK(button)) != 0;
        return down[code];
    };
    s.south = held(k.south);
    s.east = held(k.east);
    s.west = held(k.west);
    s.north = held(k.north);
    s.left_shoulder = held(k.left_shoulder);
    s.right_shoulder = held(k.right_shoulder);
    s.start = held(k.start);
    s.select = held(k.select);
    s.up = held(k.up);
    s.down = held(k.down);
    s.left = held(k.left);
    s.right = held(k.right);
    s.left_x = (held(k.stick_right) ? 1.0f : 0.0f) - (held(k.stick_left) ? 1.0f : 0.0f);
    s.left_y = (held(k.stick_down) ? 1.0f : 0.0f) - (held(k.stick_up) ? 1.0f : 0.0f);
    if (keyboard && held(impl_->menu_key)) {
        s.menu_hotkey = true;
    }
    for (const auto &gp : impl_->gamepads) {
        SDL_Gamepad *g = gp.get();
        const PadMapping &p = impl_->pad; // the player's bindings, in the order of kPadActions
        s.south |= pad_pressed(g, p.buttons[0]);
        s.east |= pad_pressed(g, p.buttons[1]);
        s.west |= pad_pressed(g, p.buttons[2]);
        s.north |= pad_pressed(g, p.buttons[3]);
        s.left_shoulder |= pad_pressed(g, p.buttons[4]);
        s.right_shoulder |= pad_pressed(g, p.buttons[5]);
        s.start |= pad_pressed(g, p.buttons[6]);
        s.select |= pad_pressed(g, p.buttons[7]);
        s.guide |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_GUIDE);
        if (!impl_->menu_pad_sources.empty()) {
            bool all_held = true;
            for (const PadSource &src : impl_->menu_pad_sources) {
                const bool down = src.trigger ? SDL_GetGamepadAxis(g, src.axis) > 16000
                                              : SDL_GetGamepadButton(g, src.button);
                if (!down) {
                    all_held = false;
                    break;
                }
            }
            s.menu_hotkey |= all_held;
        }
        s.mark |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_LEFT_STICK) &&
                  SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
        s.right_stick_click |= SDL_GetGamepadButton(g, SDL_GAMEPAD_BUTTON_RIGHT_STICK);
        s.up |= pad_pressed(g, p.buttons[8]);
        s.down |= pad_pressed(g, p.buttons[9]);
        s.left |= pad_pressed(g, p.buttons[10]);
        s.right |= pad_pressed(g, p.buttons[11]);
        auto axis = [g](SDL_GamepadAxis a) { return static_cast<float>(SDL_GetGamepadAxis(g, a)) / 32767.0f; };
        if (p.stick_x != SDL_GAMEPAD_AXIS_INVALID) {
            const float lx = axis(p.stick_x), ly = axis(p.stick_y);
            if (std::fabs(lx) > std::fabs(s.left_x)) s.left_x = lx;
            if (std::fabs(ly) > std::fabs(s.left_y)) s.left_y = ly;
        }
        const float rx = axis(SDL_GAMEPAD_AXIS_RIGHTX), ry = axis(SDL_GAMEPAD_AXIS_RIGHTY);
        if (std::fabs(rx) > std::fabs(s.right_x)) s.right_x = rx;
        if (std::fabs(ry) > std::fabs(s.right_y)) s.right_y = ry;
    }
    return s;
}

void SdlHost::rumble(std::uint16_t low_freq, std::uint16_t high_freq,
                     std::uint16_t left_trigger, std::uint16_t right_trigger, std::uint32_t duration_ms) const {
    if (!impl_) return;
    for (const auto &gp : impl_->gamepads) {
        SDL_Gamepad *g = gp.get();
        if (!g) continue;
        SDL_RumbleGamepad(g, low_freq, high_freq, duration_ms);
        SDL_RumbleGamepadTriggers(g, left_trigger, right_trigger, duration_ms);
    }
}

void SdlHost::queue_audio(const std::int16_t *stereo, std::size_t frames) {
    if (!impl_->audio) return;
    // Keep at most ~200 ms queued; beyond that the emulation is ahead of the device and old audio would only add lag.
    if (queued_audio_frames() > static_cast<std::size_t>(impl_->audio_rate / 5)) return;
    SDL_PutAudioStreamData(impl_->audio.get(), stereo, static_cast<int>(frames * 4));
}

std::size_t SdlHost::queued_audio_frames() const {
    if (!impl_->audio) return 0;
    const int bytes = SDL_GetAudioStreamQueued(impl_->audio.get());
    return bytes > 0 ? static_cast<std::size_t>(bytes) / 4u : 0u;
}

} // namespace mhf::host
