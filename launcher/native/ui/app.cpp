#include "app.hpp"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string>
#include <utility>

namespace mhf::launcher::ui {
namespace {

constexpr int kWidth = 1280, kHeight = 800, kMinWidth = 960, kMinHeight = 640; // as the web launcher's window
// While only the backdrop drifts it moves a few pixels a second: this many frames a second are smooth enough.
constexpr std::uint32_t kDriftFrameMs = 33;

// A key's UI Events code (KeyboardEvent.code): its position, not the character on it, as the game takes its bindings.
// '' for keys a binding cannot use.
std::string key_code(SDL_Scancode sc) {
    if (sc >= SDL_SCANCODE_A && sc <= SDL_SCANCODE_Z) return std::string("Key") + static_cast<char>('A' + (sc - SDL_SCANCODE_A));
    if (sc >= SDL_SCANCODE_1 && sc <= SDL_SCANCODE_9) return std::string("Digit") + static_cast<char>('1' + (sc - SDL_SCANCODE_1));
    if (sc == SDL_SCANCODE_0) return "Digit0";
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return "F" + std::to_string(1 + (sc - SDL_SCANCODE_F1));
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) return "Numpad" + std::to_string(1 + (sc - SDL_SCANCODE_KP_1));
    switch (sc) {
    case SDL_SCANCODE_KP_0: return "Numpad0";
    case SDL_SCANCODE_RETURN: return "Enter";
    case SDL_SCANCODE_ESCAPE: return "Escape";
    case SDL_SCANCODE_BACKSPACE: return "Backspace";
    case SDL_SCANCODE_TAB: return "Tab";
    case SDL_SCANCODE_SPACE: return "Space";
    case SDL_SCANCODE_MINUS: return "Minus";
    case SDL_SCANCODE_EQUALS: return "Equal";
    case SDL_SCANCODE_LEFTBRACKET: return "BracketLeft";
    case SDL_SCANCODE_RIGHTBRACKET: return "BracketRight";
    case SDL_SCANCODE_BACKSLASH: return "Backslash";
    case SDL_SCANCODE_NONUSBACKSLASH: return "IntlBackslash";
    case SDL_SCANCODE_SEMICOLON: return "Semicolon";
    case SDL_SCANCODE_APOSTROPHE: return "Quote";
    case SDL_SCANCODE_GRAVE: return "Backquote";
    case SDL_SCANCODE_COMMA: return "Comma";
    case SDL_SCANCODE_PERIOD: return "Period";
    case SDL_SCANCODE_SLASH: return "Slash";
    case SDL_SCANCODE_CAPSLOCK: return "CapsLock";
    case SDL_SCANCODE_INSERT: return "Insert";
    case SDL_SCANCODE_HOME: return "Home";
    case SDL_SCANCODE_PAGEUP: return "PageUp";
    case SDL_SCANCODE_DELETE: return "Delete";
    case SDL_SCANCODE_END: return "End";
    case SDL_SCANCODE_PAGEDOWN: return "PageDown";
    case SDL_SCANCODE_RIGHT: return "ArrowRight";
    case SDL_SCANCODE_LEFT: return "ArrowLeft";
    case SDL_SCANCODE_DOWN: return "ArrowDown";
    case SDL_SCANCODE_UP: return "ArrowUp";
    case SDL_SCANCODE_KP_DIVIDE: return "NumpadDivide";
    case SDL_SCANCODE_KP_MULTIPLY: return "NumpadMultiply";
    case SDL_SCANCODE_KP_MINUS: return "NumpadSubtract";
    case SDL_SCANCODE_KP_PLUS: return "NumpadAdd";
    case SDL_SCANCODE_KP_ENTER: return "NumpadEnter";
    case SDL_SCANCODE_KP_PERIOD: return "NumpadDecimal";
    case SDL_SCANCODE_LCTRL: return "ControlLeft";
    case SDL_SCANCODE_LSHIFT: return "ShiftLeft";
    case SDL_SCANCODE_LALT: return "AltLeft";
    case SDL_SCANCODE_RCTRL: return "ControlRight";
    case SDL_SCANCODE_RSHIFT: return "ShiftRight";
    case SDL_SCANCODE_RALT: return "AltRight";
    default: return {};
    }
}

// A pad button's name in the bindings (pad.ts's standardButtons); '' for the Guide button, which is the system's.
const char *pad_source(Uint8 button) {
    switch (button) {
    case SDL_GAMEPAD_BUTTON_SOUTH: return "south";
    case SDL_GAMEPAD_BUTTON_EAST: return "east";
    case SDL_GAMEPAD_BUTTON_WEST: return "west";
    case SDL_GAMEPAD_BUTTON_NORTH: return "north";
    case SDL_GAMEPAD_BUTTON_LEFT_SHOULDER: return "left_shoulder";
    case SDL_GAMEPAD_BUTTON_RIGHT_SHOULDER: return "right_shoulder";
    case SDL_GAMEPAD_BUTTON_BACK: return "back";
    case SDL_GAMEPAD_BUTTON_START: return "start";
    case SDL_GAMEPAD_BUTTON_LEFT_STICK: return "left_stick";
    case SDL_GAMEPAD_BUTTON_RIGHT_STICK: return "right_stick";
    case SDL_GAMEPAD_BUTTON_DPAD_UP: return "dpad_up";
    case SDL_GAMEPAD_BUTTON_DPAD_DOWN: return "dpad_down";
    case SDL_GAMEPAD_BUTTON_DPAD_LEFT: return "dpad_left";
    case SDL_GAMEPAD_BUTTON_DPAD_RIGHT: return "dpad_right";
    default: return "";
    }
}

// Recording a binding: true when `e` went to the recording instead of the launcher. `swallow_up` carries a mouse
// button taken by the recording to its release, so the release clicks nothing either.
bool capture(Ui &ui, const SDL_Event &e, bool &swallow_up) {
    if (e.type == SDL_EVENT_MOUSE_BUTTON_UP && swallow_up) {
        swallow_up = false;
        return true;
    }
    if (!ui.capturing()) return false;
    switch (e.type) {
    case SDL_EVENT_KEY_DOWN:
        if (!e.key.repeat) {
            const std::string code = key_code(e.key.scancode);
            if (!code.empty()) ui.captured(Ui::Input::Key, code);
        }
        return true;
    case SDL_EVENT_KEY_UP:
    case SDL_EVENT_TEXT_INPUT: return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        // Mouse1 left, Mouse2 right, Mouse3 middle, Mouse4 and Mouse5 the side buttons (the game's names).
        static constexpr const char *kNames[] = {"", "Mouse1", "Mouse3", "Mouse2", "Mouse4", "Mouse5"};
        swallow_up = e.button.button >= 1 && e.button.button <= 5 && ui.captured(Ui::Input::Mouse, kNames[e.button.button]);
        return swallow_up;
    }
    case SDL_EVENT_GAMEPAD_BUTTON_DOWN:
        if (const char *name = pad_source(e.gbutton.button); *name != '\0') return ui.captured(Ui::Input::Pad, name);
        return true;
    case SDL_EVENT_GAMEPAD_AXIS_MOTION:
        // A trigger counts once it is half way down (the Gamepad API's `pressed`).
        if (e.gaxis.value > 16384 && e.gaxis.axis == SDL_GAMEPAD_AXIS_LEFT_TRIGGER) ui.captured(Ui::Input::Pad, "left_trigger");
        if (e.gaxis.value > 16384 && e.gaxis.axis == SDL_GAMEPAD_AXIS_RIGHT_TRIGGER) ui.captured(Ui::Input::Pad, "right_trigger");
        return false;
    default: return false;
    }
}

} // namespace

App::App(std::vector<std::filesystem::path> font_dirs) : canvas_(std::move(font_dirs)), ui_(canvas_) {
    ui_.clipboard_get = [] {
        struct SdlMemDeleter {
            void operator()(char *p) const noexcept { SDL_free(p); }
        };
        std::unique_ptr<char, SdlMemDeleter> c(SDL_GetClipboardText());
        return c ? std::string(c.get()) : std::string{};
    };
    ui_.clipboard_set = [](const std::string &text) { SDL_SetClipboardText(text.c_str()); };
}

float App::ui_scale() const {
    if (!window_) return 1.0f;
    const float display = SDL_GetWindowDisplayScale(window_.get());
    const float density = SDL_GetWindowPixelDensity(window_.get());
    return std::max({1.0f, display, density});
}

float App::coord_scale() const {
    if (!window_) return 1.0f;
    const float density = std::max(1.0f, SDL_GetWindowPixelDensity(window_.get()));
    return std::max(1.0f, ui_scale() / density);
}

void App::apply_min_size() {
    if (!window_) return;
    const float cs = coord_scale();
    int min_w = static_cast<int>(std::lround(static_cast<float>(kMinWidth) * cs));
    int min_h = static_cast<int>(std::lround(static_cast<float>(kMinHeight) * cs));
    SDL_Rect usable{};
    if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window_.get()), &usable) && usable.w > 0 && usable.h > 0) {
        min_w = std::min(min_w, std::max(320, usable.w));
        min_h = std::min(min_h, std::max(240, usable.h));
    }
    SDL_SetWindowMinimumSize(window_.get(), min_w, min_h);
}

bool App::open() {
    window_.reset(SDL_CreateWindow("MHForever", kWidth, kHeight,
                                   SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY | SDL_WINDOW_HIDDEN));
    if (!window_) {
        std::fprintf(stderr, "[launcher] SDL_CreateWindow: %s\n", SDL_GetError());
        return false;
    }
    // On Windows/X11, window coordinates are physical pixels while display_scale carries OS DPI scaling (1.5x, 2x at 4K).
    if (const float cs = coord_scale(); cs > 1.01f) {
        int w = static_cast<int>(std::lround(static_cast<float>(kWidth) * cs));
        int h = static_cast<int>(std::lround(static_cast<float>(kHeight) * cs));
        SDL_Rect usable{};
        if (SDL_GetDisplayUsableBounds(SDL_GetDisplayForWindow(window_.get()), &usable) && usable.w > 0 && usable.h > 0) {
            w = std::min(w, std::max(kMinWidth, usable.w - 32));
            h = std::min(h, std::max(kMinHeight, usable.h - 48));
        }
        SDL_SetWindowSize(window_.get(), w, h);
        SDL_SetWindowPosition(window_.get(), SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    apply_min_size();
    renderer_.reset(SDL_CreateRenderer(window_.get(), nullptr));
    if (!renderer_) {
        std::fprintf(stderr, "[launcher] SDL_CreateRenderer: %s\n", SDL_GetError());
        return false;
    }
    SDL_SetRenderVSync(renderer_.get(), 1);
    access_ = std::make_unique<Accessibility>(window_.get(), "MHForever", ui_, [this](std::function<void()> work) { post(std::move(work)); });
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

void App::draw(SDL_Renderer *renderer, TexturePtr &texture, int pixel_w, int pixel_h, float scale, double seconds,
               bool page) {
    background_.draw(renderer, scale, seconds);
    if (!page_ || pixel_w <= 0 || pixel_h <= 0) return;
    const float safe_scale = std::max(1.0f, scale);
    if (!page && texture && texture->w == pixel_w && texture->h == pixel_h) {
        SDL_RenderTexture(renderer, texture.get(), nullptr, nullptr);
        return;
    }
    build(static_cast<float>(pixel_w) / safe_scale, static_cast<float>(pixel_h) / safe_scale, seconds);
    canvas_.begin(pixels_, pixel_w, pixel_h, safe_scale);
    ui::draw(layout_, canvas_);
    canvas_.end();
    if (!texture || texture->w != pixel_w || texture->h != pixel_h) {
        texture.reset(SDL_CreateTexture(renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STREAMING, pixel_w, pixel_h));
        if (!texture) return;
        SDL_SetTextureBlendMode(texture.get(), SDL_BLENDMODE_BLEND_PREMULTIPLIED);
        SDL_SetTextureScaleMode(texture.get(), SDL_SCALEMODE_NEAREST); // 1:1 device pixels: never bilinear-blur text
    }
    SDL_UpdateTexture(texture.get(), nullptr, pixels_.data(), pixel_w * 4);
    SDL_RenderTexture(renderer, texture.get(), nullptr, nullptr);
}

void App::key(const SDL_KeyboardEvent &k) {
    const bool shift = (k.mod & SDL_KMOD_SHIFT) != 0, ctrl = (k.mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) != 0;
    if (k.key == SDLK_ESCAPE) return ui_.back();
    if (k.key == SDLK_TAB) return ui_.tab(!shift);
    if (ui_.editing()) {
        // The keyboard edits the field; the pad still navigates.
        switch (k.key) {
        case SDLK_LEFT: return ui_.edit_key(EditKey::Left, shift);
        case SDLK_RIGHT: return ui_.edit_key(EditKey::Right, shift);
        case SDLK_HOME: return ui_.edit_key(EditKey::Home, shift);
        case SDLK_END: return ui_.edit_key(EditKey::End, shift);
        case SDLK_BACKSPACE: return ui_.edit_key(EditKey::Backspace, shift);
        case SDLK_DELETE: return ui_.edit_key(EditKey::Delete, shift);
        case SDLK_RETURN:
        case SDLK_KP_ENTER: return ui_.edit_key(EditKey::Enter, shift);
        case SDLK_A:
            if (ctrl) ui_.edit_key(EditKey::SelectAll, false);
            return;
        case SDLK_C:
            if (ctrl) ui_.edit_key(EditKey::Copy, false);
            return;
        case SDLK_X:
            if (ctrl) ui_.edit_key(EditKey::Cut, false);
            return;
        case SDLK_V:
            if (ctrl) ui_.edit_key(EditKey::Paste, false);
            return;
        default: return;
        }
    }
    switch (k.key) {
    case SDLK_UP: return ui_.navigate(Dir::Up);
    case SDLK_DOWN: return ui_.navigate(Dir::Down);
    case SDLK_LEFT: return ui_.navigate(Dir::Left);
    case SDLK_RIGHT: return ui_.navigate(Dir::Right);
    case SDLK_RETURN:
    case SDLK_KP_ENTER:
    case SDLK_SPACE:
        if (!k.repeat) ui_.activate();
        return;
    default: return;
    }
}

bool App::handle(const SDL_Event &e) {
    if (capture(ui_, e, swallow_up_)) return true;
    const float cs = coord_scale();
    switch (e.type) {
    case SDL_EVENT_MOUSE_MOTION:
        ui_.input_at(static_cast<double>(e.motion.timestamp - std::min(e.motion.timestamp, start_ns_)) * 1e-9);
        return ui_.pointer_move(e.motion.x / cs, e.motion.y / cs, e.motion.which == SDL_TOUCH_MOUSEID);
    case SDL_EVENT_MOUSE_WHEEL:
        // Chromium's step: 100 px a notch (SDL's y is positive away from the player: up). A flipped wheel (natural
        // scrolling) stays flipped, as in the browser and the game's menu.
        ui_.wheel(-e.wheel.y * 100.0f);
        return true;
    case SDL_EVENT_MOUSE_BUTTON_DOWN:
        ui_.input_at(static_cast<double>(e.button.timestamp - std::min(e.button.timestamp, start_ns_)) * 1e-9);
        if (e.button.button == SDL_BUTTON_LEFT) {
            ui_.pointer_down(e.button.x / cs, e.button.y / cs, e.button.which == SDL_TOUCH_MOUSEID);
            return true;
        }
        return false;
    case SDL_EVENT_MOUSE_BUTTON_UP:
        ui_.input_at(static_cast<double>(e.button.timestamp - std::min(e.button.timestamp, start_ns_)) * 1e-9);
        if (e.button.button == SDL_BUTTON_LEFT) {
            ui_.pointer_up(e.button.x / cs, e.button.y / cs, e.button.which == SDL_TOUCH_MOUSEID);
            return true;
        }
        return false;
    case SDL_EVENT_WINDOW_MOUSE_LEAVE:
        ui_.pointer_leave();
        return true;
    case SDL_EVENT_WINDOW_FOCUS_GAINED:
    case SDL_EVENT_WINDOW_FOCUS_LOST:
        if (access_) access_->window_focus(e.type == SDL_EVENT_WINDOW_FOCUS_GAINED);
        return false;
    case SDL_EVENT_WINDOW_MOVED:
        if (access_) access_->window_moved();
        return false;
    case SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED:
        apply_min_size();
        if (access_) access_->window_moved();
        return true;
    case SDL_EVENT_WINDOW_RESIZED:
    case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED:
    case SDL_EVENT_WINDOW_SHOWN:
    case SDL_EVENT_WINDOW_MAXIMIZED:
    case SDL_EVENT_WINDOW_RESTORED:
        if (access_) access_->window_moved();
        return true;
    case SDL_EVENT_KEY_DOWN: key(e.key); return true;
    case SDL_EVENT_TEXT_INPUT: ui_.type(e.text.text); return true;
    case SDL_EVENT_GAMEPAD_ADDED:
        if (GamepadPtr pad(SDL_OpenGamepad(e.gdevice.which)); pad) pads_.push_back({std::move(pad), {}});
        ui_.pads = static_cast<int>(pads_.size());
        return true;
    case SDL_EVENT_GAMEPAD_REMOVED:
        std::erase_if(pads_, [&](const Pad &p) { return SDL_GetGamepadID(p.pad.get()) == e.gdevice.which; });
        ui_.pads = static_cast<int>(pads_.size());
        return true;
    default: return false;
    }
}

void App::poll_pads(double now_ms, bool &acted) {
    constexpr auto kStick = static_cast<std::int16_t>(0.55 * 32767); // gamepad.ts: past 0.55 of the way
    for (Pad &p : pads_) {
        SDL_Gamepad *g = p.pad.get();
        const auto button = [g](SDL_GamepadButton b) { return SDL_GetGamepadButton(g, b); };
        const std::int16_t x = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTX), y = SDL_GetGamepadAxis(g, SDL_GAMEPAD_AXIS_LEFTY);
        const std::array<bool, 6> held{button(SDL_GAMEPAD_BUTTON_DPAD_UP) || y < -kStick,
                                       button(SDL_GAMEPAD_BUTTON_DPAD_DOWN) || y > kStick,
                                       button(SDL_GAMEPAD_BUTTON_DPAD_LEFT) || x < -kStick,
                                       button(SDL_GAMEPAD_BUTTON_DPAD_RIGHT) || x > kStick,
                                       button(SDL_GAMEPAD_BUTTON_SOUTH), button(SDL_GAMEPAD_BUTTON_EAST)};
        constexpr std::array<Dir, 4> kDirs{Dir::Up, Dir::Down, Dir::Left, Dir::Right};
        for (std::size_t i = 0; i < held.size(); ++i) {
            // While navigation is paused nothing is held (the key being recorded may be on the pad).
            const bool pressed = held[i] && !ui_.paused();
            if (!p.buttons[i].update(pressed, now_ms, i < 4)) continue;
            acted = true;
            if (i < 4) ui_.navigate(kDirs[i], true);
            else if (i == 4) ui_.activate(true);
            else ui_.back();
        }
    }
}

void App::post(std::function<void()> work) {
    {
        const std::lock_guard lock(posted_mutex_);
        posted_.push_back(std::move(work));
    }
    SDL_Event wake{};
    wake.type = SDL_EVENT_USER; // wakes SDL_WaitEventTimeout
    SDL_PushEvent(&wake);
}

int App::run() {
    const std::uint64_t start = start_ns_ = SDL_GetTicksNS();
    bool shown = false;
    double page_due = 0; // when an idle page is built again (what it shows may follow the clock)
    for (;;) {
        SDL_Event e;
        // The backdrop always drifts: wait at most one drift frame for input, none while a transition runs.
        const std::int32_t wait = ui_.animating() ? 0 : static_cast<std::int32_t>(kDriftFrameMs);
        // The page is built and drawn again (on the CPU) only after input, posted work, a transition, or at page_due;
        // in between, only the backdrop moves under the page drawn last.
        bool page = ui_.animating();
        if (SDL_WaitEventTimeout(&e, wait)) {
            do {
                if (e.type == SDL_EVENT_QUIT || e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return 0;
                page = handle(e) || page;
            } while (SDL_PollEvent(&e));
        }
        std::vector<std::function<void()>> work;
        {
            const std::lock_guard lock(posted_mutex_);
            work.swap(posted_);
        }
        for (auto &w : work) w();
        if (quit_) return 0;
        const double seconds = static_cast<double>(SDL_GetTicksNS() - start) * 1e-9;
        poll_pads(seconds * 1000.0, page);
        page = page || !work.empty() || seconds >= page_due;
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(window_.get(), &pw, &ph);
        const float scale = ui_scale();
        draw(renderer_.get(), page_texture_, pw, ph, scale, seconds, page);
        SDL_RenderPresent(renderer_.get());
        if (page) {
            page_due = seconds + 1.0; // clocks on the page (a countdown, "seen 2 minutes ago") tick in seconds
            if (ui_.redraw_time() > 0) page_due = std::min(page_due, ui_.redraw_time());
            if (access_) access_->update(scale);
        }
        // The text input method (and the on-screen keyboard) only while a field has the focus.
        if (ui_.editing() != text_input_) {
            text_input_ = ui_.editing();
            if (text_input_) SDL_StartTextInput(window_.get());
            else SDL_StopTextInput(window_.get());
        }
        if (!shown) {
            SDL_ShowWindow(window_.get()); // after the first frame: no white flash
            shown = true;
        }
    }
}

bool App::screenshot(const std::filesystem::path &file, int width, int height, float density, double seconds) {
    const int pw = static_cast<int>(std::lround(static_cast<float>(width) * density));
    const int ph = static_cast<int>(std::lround(static_cast<float>(height) * density));
    SurfacePtr surface(SDL_CreateSurface(pw, ph, SDL_PIXELFORMAT_XRGB8888));
    if (!surface) return false;
    RendererPtr renderer(SDL_CreateSoftwareRenderer(surface.get()));
    if (!renderer) return false;
    // Textures belong to their renderer: the window's are not used here.
    Background background;
    std::swap(background, background_);
    TexturePtr texture;
    draw(renderer.get(), texture, pw, ph, density, seconds);
    std::swap(background, background_);
    SDL_RenderPresent(renderer.get());
    return SDL_SaveBMP(surface.get(), file.string().c_str());
}

} // namespace mhf::launcher::ui
