#include "mhf/psp/frame_dump.hpp"

#include "kernel.hpp"
#include "png.hpp"

#include "mhf/psp/host.hpp"

#define STB_IMAGE_WRITE_STATIC // static: the frontend has its own copy (texture_images.cpp)
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <cstdio>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

namespace mhf::psp {

namespace {

std::uint32_t expand(std::uint32_t v, unsigned bits) {
    return bits == 5 ? (v << 3u) | (v >> 2u) : bits == 6 ? (v << 2u) | (v >> 4u) : v | (v << 4u);
}

} // namespace

bool write_png(const std::filesystem::path &path, int width, int height, int channels, const void *pixels) {
    std::ofstream out(path, std::ios::binary); // a wide path on Windows, unlike stbi_write_png's fopen
    const auto sink = [](void *context, void *data, int size) { static_cast<std::ofstream *>(context)->write(static_cast<const char *>(data), size); };
    return out && stbi_write_png_to_func(sink, &out, width, height, channels, pixels, width * channels) != 0 && out;
}

bool dump_display(Runtime &rt, const std::filesystem::path &path) {
    const auto &d = display_state(rt);
    if (d.framebuffer == 0) {
        return false;
    }
    constexpr unsigned kWidth = 480, kHeight = 272;
    std::vector<std::uint8_t> rgb(kWidth * kHeight * 3);
    auto &mem = rt.memory();
    for (unsigned y = 0; y < kHeight; ++y) {
        for (unsigned x = 0; x < kWidth; ++x) {
            const std::uint32_t i = y * d.stride + x;
            std::uint32_t r, g, b;
            if (d.pixel_format == 3) {
                const std::uint32_t p = mem.load32(d.framebuffer + i * 4u);
                r = p & 0xFFu; g = (p >> 8u) & 0xFFu; b = (p >> 16u) & 0xFFu;
            } else {
                const std::uint32_t p = mem.load16(d.framebuffer + i * 2u);
                if (d.pixel_format == 0) { r = expand(p & 31u, 5); g = expand((p >> 5u) & 63u, 6); b = expand((p >> 11u) & 31u, 5); }
                else if (d.pixel_format == 1) { r = expand(p & 31u, 5); g = expand((p >> 5u) & 31u, 5); b = expand((p >> 10u) & 31u, 5); }
                else { r = expand(p & 15u, 4); g = expand((p >> 4u) & 15u, 4); b = expand((p >> 8u) & 15u, 4); }
            }
            const std::size_t o = (y * kWidth + x) * 3u;
            rgb[o] = static_cast<std::uint8_t>(r);
            rgb[o + 1] = static_cast<std::uint8_t>(g);
            rgb[o + 2] = static_cast<std::uint8_t>(b);
        }
    }
    return write_png(path, kWidth, kHeight, 3, rgb.data());
}

} // namespace mhf::psp
