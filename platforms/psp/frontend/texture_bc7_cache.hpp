// BC7 Mode 6 encoder, alpha-weighted mipmap generator, and on-disk .mhfbc texture cache.
// Used by texture_images.cpp so single-level KTX2 and PNG texture-pack entries upload directly
// as full mip-chained VK_FORMAT_BC7_UNORM_BLOCK (4x less VRAM/bandwidth, zero repeat CPU work).

#pragma once

#include <cstdint>
#include <filesystem>
#include <vector>

#include "texture_images.hpp"

namespace mhf::psp::textures {

// Downsamples an RGBA8 image by 2x (clamping to >= 1x1) using an alpha-weighted 2x2 box filter
// to prevent dark halos on cutout foliage and UI sprites.
void downsample_rgba8_box(const std::uint8_t *src, std::uint32_t sw, std::uint32_t sh,
                          std::vector<std::uint8_t> &dst, std::uint32_t &dw, std::uint32_t &dh);

// Encodes one RGBA8 mip level into Khronos BC7 Mode 6 (16 bytes per 4x4 block).
void encode_bc7_mode6_level(const std::uint8_t *rgba, std::uint32_t w, std::uint32_t h,
                            std::vector<std::uint8_t> &out);

// Builds a complete BC7 mip chain (from w x h down to 1x1) in `out_image`.
// If `prebuilt_level0_bc7` is non-null and non-empty (e.g. Basis Universal native BC7 transcode),
// it is moved directly into level 0 so mip 0 keeps original transcoder quality with zero re-encoding.
bool build_bc7_mip_chain(const std::uint8_t *rgba_level0, std::uint32_t w, std::uint32_t h,
                         Image &out_image, std::vector<std::uint8_t> *prebuilt_level0_bc7 = nullptr);

// Returns the default on-disk cache directory (or empty path if unavailable).
std::filesystem::path default_bc7_cache_dir();

// Attempts to load a validated BC7 mip chain for `source_path` from the on-disk .mhfbc cache.
// Pass a non-empty `cache_dir_override` in tests to isolate from the user's cache directory.
bool try_load_bc7_cache(const std::filesystem::path &source_path, Image &out_image,
                        const std::filesystem::path &cache_dir_override = {});

// Atomically writes a BC7 mip chain for `source_path` into the on-disk .mhfbc cache.
bool save_bc7_cache(const std::filesystem::path &source_path, const Image &image,
                    const std::filesystem::path &cache_dir_override = {});

} // namespace mhf::psp::textures
