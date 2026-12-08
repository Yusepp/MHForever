#pragma once

// Screen readers (NVDA, Narrator, Orca) through AccessKit: after each frame the controls of the scope that has the
// navigation (Ui::nodes) and the focus become an AccessKit tree, sent only when it changed. What a reader asks for
// (focus, press, step a slider, set a field's text) comes back on AccessKit's thread and runs on the window's.
// Built without AccessKit (MHF_ACCESSKIT undefined) it does nothing.

#include "sdl.hpp"
#include "ui.hpp"

#include <functional>
#include <memory>
#include <string>

namespace mhf::launcher::ui {

class Accessibility {
public:
    // `post` runs work on the window's thread (App::post).
    using Post = std::function<void(std::function<void()>)>;
    Accessibility(SDL_Window *window, std::string title, Ui &ui, Post post);
    ~Accessibility();
    Accessibility(const Accessibility &) = delete;
    Accessibility &operator=(const Accessibility &) = delete;

    // After a frame at `density` device pixels per CSS px.
    void update(float density);
    // Window events: the focus (Linux) and where the window is (Linux reports bounds itself; Windows tracks both).
    void window_focus(bool focused);
    void window_moved();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mhf::launcher::ui
