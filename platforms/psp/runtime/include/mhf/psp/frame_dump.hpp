#pragma once

// Developer aid: saves the displayed PSP framebuffer as PNG files. Output stays on the developer's machine; game
// screenshots are never committed (see CONTRIBUTING.md).

#include "mhf/psp/runtime.hpp"

#include <cstdint>
#include <filesystem>

namespace mhf::psp {

// Writes the framebuffer currently shown by sceDisplay (480x272) to `path`. Returns false when no framebuffer is set.
bool dump_display(Runtime &rt, const std::filesystem::path &path);

} // namespace mhf::psp
