#pragma once

#include <filesystem>

namespace mhf::psp {

// Writes 8-bit pixels (`channels` per pixel, rows packed) as a PNG file (frame_dump.cpp). Developer output only.
bool write_png(const std::filesystem::path &path, int width, int height, int channels, const void *pixels);

} // namespace mhf::psp
