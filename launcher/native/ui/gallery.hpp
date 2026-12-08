#pragma once

// Every control on one page (a development aid): launcher_ui_gallery saves it as a PNG, MHForever-native --gallery
// opens it in the window.

#include "layout.hpp"
#include "ui.hpp"

#include <string>

namespace mhf::launcher::ui {

struct GalleryState {
    bool vsync = true;
    int mode = 1;
    float volume = 70;
    std::string name = "Hunter";
};

void gallery(Ui &ui, Layout &layout, int parent, GalleryState &state);

} // namespace mhf::launcher::ui
