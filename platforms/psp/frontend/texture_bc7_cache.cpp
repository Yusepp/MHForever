// BC7 Mode 6 encoder, alpha-weighted mipmap generator, and on-disk .mhfbc cache (texture_bc7_cache.hpp).

#include "texture_bc7_cache.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <limits>
#include <string>
#include <thread>

#include "texture_pack.hpp"

#define XXH_INLINE_ALL
#include "xxhash.h"

namespace mhf::psp::textures {
namespace fs = std::filesystem;

namespace {

constexpr std::uint32_t kMaxSide = 8192u;
constexpr std::uint32_t kMaxMipLevels = 14u; // 8192 -> 1 is 14 levels
constexpr char kCacheMagic[8] = {'M', 'H', 'F', 'B', 'C', '0', '1', '\0'};
constexpr std::uint64_t kPathHashSeed = 0x4D484642433031ULL;

// Khronos BC7 4-bit interpolation weights (Data Format Spec §22.1).
constexpr std::array<int, 16> kBc7Weights4 = {0, 4, 9, 13, 17, 21, 26, 30, 34, 38, 43, 47, 51, 55, 60, 64};

struct CacheHeader {
    char magic[8];
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t mip_count;
    std::uint32_t reserved;
    std::uint64_t source_size;
    std::int64_t source_mtime_ns;
    std::uint64_t payload_bytes;
};
static_assert(sizeof(CacheHeader) == 48u);

std::uint32_t expected_mip_count(std::uint32_t w, std::uint32_t h) {
    std::uint32_t levels = 1u;
    std::uint32_t s = std::max(w, h);
    while (s > 1u) {
        s >>= 1u;
        ++levels;
    }
    return levels;
}

std::size_t bc7_level_bytes(std::uint32_t w, std::uint32_t h) {
    const std::size_t bx = (std::size_t(w) + 3u) / 4u;
    const std::size_t by = (std::size_t(h) + 3u) / 4u;
    return bx * by * 16u;
}

// Quantizes a float endpoint component [0..255] to the nearest 8-bit value whose LSB equals `p`.
int quantize_ep7_with_p(float v, int p) {
    const float shifted = (std::clamp(v, 0.0f, 255.0f) - static_cast<float>(p)) * 0.5f;
    const int c7 = std::clamp(static_cast<int>(std::lround(shifted)), 0, 127);
    return (c7 << 1) | p;
}

// Packs a single BC7 Mode 6 block into 16 little-endian bytes.
void pack_bc7_mode6_block(std::uint8_t *dst, const int ep0[4], const int ep1[4], int p0, int p1,
                          const std::uint8_t idx[16]) {
    std::uint64_t lo = 0x40ULL; // bits 0..6: Mode 6 (0b1000000)
    int bit = 7;
    for (int c = 0; c < 4; ++c) {
        lo |= static_cast<std::uint64_t>((ep0[c] >> 1) & 0x7F) << bit;
        bit += 7;
        lo |= static_cast<std::uint64_t>((ep1[c] >> 1) & 0x7F) << bit;
        bit += 7;
    }
    // bit == 63
    lo |= static_cast<std::uint64_t>(p0 & 1) << 63;

    std::uint64_t hi = static_cast<std::uint64_t>(p1 & 1); // bit 64
    hi |= static_cast<std::uint64_t>(idx[0] & 0x7u) << 1;  // bits 65..67 (3-bit anchor)
    for (int i = 1; i < 16; ++i) {
        hi |= static_cast<std::uint64_t>(idx[i] & 0xFu) << (4 + (i - 1) * 4);
    }
    std::memcpy(dst, &lo, 8u);
    std::memcpy(dst + 8u, &hi, 8u);
}

// Evaluates exact squared RGBA error and optimal 4-bit indices for quantized integer endpoints.
std::uint64_t evaluate_mode6_candidate(const std::uint8_t px[16][4], const int ep0[4], const int ep1[4],
                                       std::uint8_t out_idx[16]) {
    int pal[16][4];
    for (int k = 0; k < 16; ++k) {
        const int w = kBc7Weights4[static_cast<std::size_t>(k)];
        const int iw = 64 - w;
        for (int c = 0; c < 4; ++c) {
            pal[k][c] = (iw * ep0[c] + w * ep1[c] + 32) >> 6;
        }
    }

    const int d0 = ep1[0] - ep0[0];
    const int d1 = ep1[1] - ep0[1];
    const int d2 = ep1[2] - ep0[2];
    const int d3 = ep1[3] - ep0[3];
    const int denom = d0 * d0 + d1 * d1 + d2 * d2 + d3 * d3;
    const float inv_denom = denom > 0 ? (15.0f / static_cast<float>(denom)) : 0.0f;

    std::uint64_t total_err = 0;
    for (int i = 0; i < 16; ++i) {
        int guess = 0;
        if (denom > 0) {
            const int dot = (int(px[i][0]) - ep0[0]) * d0 + (int(px[i][1]) - ep0[1]) * d1 +
                            (int(px[i][2]) - ep0[2]) * d2 + (int(px[i][3]) - ep0[3]) * d3;
            guess = std::clamp(static_cast<int>(std::lround(static_cast<float>(dot) * inv_denom)), 0, 15);
        }
        int best_k = guess;
        int best_e = std::numeric_limits<int>::max();
        const int k_lo = std::max(0, guess - 1);
        const int k_hi = std::min(15, guess + 1);
        for (int k = k_lo; k <= k_hi; ++k) {
            const int e0 = int(px[i][0]) - pal[k][0];
            const int e1 = int(px[i][1]) - pal[k][1];
            const int e2 = int(px[i][2]) - pal[k][2];
            const int e3 = int(px[i][3]) - pal[k][3];
            const int err = e0 * e0 + e1 * e1 + e2 * e2 + e3 * e3;
            if (err < best_e) {
                best_e = err;
                best_k = k;
            }
        }
        out_idx[i] = static_cast<std::uint8_t>(best_k);
        total_err += static_cast<std::uint64_t>(best_e);
    }
    return total_err;
}

void encode_bc7_mode6_block(const std::uint8_t px[16][4], std::uint8_t *dst) {
    // 1. Compute mean and bounding box.
    float avg[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float min_c[4] = {255.0f, 255.0f, 255.0f, 255.0f};
    float max_c[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    for (int i = 0; i < 16; ++i) {
        for (int c = 0; c < 4; ++c) {
            const float v = static_cast<float>(px[i][c]);
            avg[c] += v;
            min_c[c] = std::min(min_c[c], v);
            max_c[c] = std::max(max_c[c], v);
        }
    }
    for (int c = 0; c < 4; ++c) avg[c] *= (1.0f / 16.0f);

    float e0[4], e1[4];
    // Pick the farthest pixel from avg as the initial PCA axis so anti-correlated blocks
    // (e.g. red vs green or black-opaque vs white-transparent) never start orthogonal to their covariance.
    float dir[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    float best_d2 = 0.0f;
    for (int i = 0; i < 16; ++i) {
        const float dx[4] = {px[i][0] - avg[0], px[i][1] - avg[1], px[i][2] - avg[2], px[i][3] - avg[3]};
        const float d2 = dx[0] * dx[0] + dx[1] * dx[1] + dx[2] * dx[2] + dx[3] * dx[3];
        if (d2 > best_d2) {
            best_d2 = d2;
            for (int c = 0; c < 4; ++c) dir[c] = dx[c];
        }
    }

    if (best_d2 < 1e-4f) {
        // Constant block: both endpoints equal the constant pixel.
        for (int c = 0; c < 4; ++c) {
            e0[c] = avg[c];
            e1[c] = avg[c];
        }
    } else {
        // 2. Principal axis via 3 power iterations on 4x4 covariance matrix.
        float cov[4][4] = {};
        for (int i = 0; i < 16; ++i) {
            const float d[4] = {px[i][0] - avg[0], px[i][1] - avg[1], px[i][2] - avg[2], px[i][3] - avg[3]};
            for (int r = 0; r < 4; ++r) {
                for (int c = r; c < 4; ++c) cov[r][c] += d[r] * d[c];
            }
        }
        for (int r = 0; r < 4; ++r) {
            for (int c = 0; c < r; ++c) cov[r][c] = cov[c][r];
        }

        for (int iter = 0; iter < 3; ++iter) {
            float next[4] = {0.0f, 0.0f, 0.0f, 0.0f};
            for (int r = 0; r < 4; ++r) {
                next[r] = cov[r][0] * dir[0] + cov[r][1] * dir[1] + cov[r][2] * dir[2] + cov[r][3] * dir[3];
            }
            const float len2 = next[0] * next[0] + next[1] * next[1] + next[2] * next[2] + next[3] * next[3];
            if (len2 < 1e-6f) break;
            const float inv = 1.0f / std::sqrt(len2);
            for (int c = 0; c < 4; ++c) dir[c] = next[c] * inv;
        }

        float t_min = std::numeric_limits<float>::max();
        float t_max = std::numeric_limits<float>::lowest();
        for (int i = 0; i < 16; ++i) {
            const float t = (px[i][0] - avg[0]) * dir[0] + (px[i][1] - avg[1]) * dir[1] +
                            (px[i][2] - avg[2]) * dir[2] + (px[i][3] - avg[3]) * dir[3];
            t_min = std::min(t_min, t);
            t_max = std::max(t_max, t);
        }
        for (int c = 0; c < 4; ++c) {
            e0[c] = std::clamp(avg[c] + t_min * dir[c], 0.0f, 255.0f);
            e1[c] = std::clamp(avg[c] + t_max * dir[c], 0.0f, 255.0f);
        }

        // 3. Two iterations of least-squares endpoint refinement.
        for (int iter = 0; iter < 2; ++iter) {
            const float d[4] = {e1[0] - e0[0], e1[1] - e0[1], e1[2] - e0[2], e1[3] - e0[3]};
            const float len2 = d[0] * d[0] + d[1] * d[1] + d[2] * d[2] + d[3] * d[3];
            if (len2 < 1e-4f) break;
            const float inv = 15.0f / len2;

            float a = 0.0f, b = 0.0f, cc = 0.0f;
            float rhs0[4] = {}, rhs1[4] = {};
            for (int i = 0; i < 16; ++i) {
                const float dot = (px[i][0] - e0[0]) * d[0] + (px[i][1] - e0[1]) * d[1] +
                                  (px[i][2] - e0[2]) * d[2] + (px[i][3] - e0[3]) * d[3];
                const int k = std::clamp(static_cast<int>(std::lround(dot * inv)), 0, 15);
                const float t = static_cast<float>(kBc7Weights4[static_cast<std::size_t>(k)]) * (1.0f / 64.0f);
                const float it = 1.0f - t;
                a += it * it;
                b += it * t;
                cc += t * t;
                for (int ch = 0; ch < 4; ++ch) {
                    const float v = static_cast<float>(px[i][ch]);
                    rhs0[ch] += it * v;
                    rhs1[ch] += t * v;
                }
            }
            const float det = a * cc - b * b;
            if (det < 1e-5f) break;
            const float inv_det = 1.0f / det;
            for (int ch = 0; ch < 4; ++ch) {
                e0[ch] = std::clamp((cc * rhs0[ch] - b * rhs1[ch]) * inv_det, 0.0f, 255.0f);
                e1[ch] = std::clamp((a * rhs1[ch] - b * rhs0[ch]) * inv_det, 0.0f, 255.0f);
            }
        }
    }

    // 4. Exhaustive search over the 4 (P0, P1) combinations for exact minimum integer error.
    std::uint64_t best_err = std::numeric_limits<std::uint64_t>::max();
    int best_ep0[4] = {}, best_ep1[4] = {};
    int best_p0 = 0, best_p1 = 0;
    std::uint8_t best_idx[16] = {};

    for (int p0 = 0; p0 <= 1; ++p0) {
        int q0[4];
        for (int c = 0; c < 4; ++c) q0[c] = quantize_ep7_with_p(e0[c], p0);
        for (int p1 = 0; p1 <= 1; ++p1) {
            int q1[4];
            for (int c = 0; c < 4; ++c) q1[c] = quantize_ep7_with_p(e1[c], p1);
            std::uint8_t cand_idx[16];
            const std::uint64_t err = evaluate_mode6_candidate(px, q0, q1, cand_idx);
            if (err < best_err) {
                best_err = err;
                std::memcpy(best_ep0, q0, sizeof q0);
                std::memcpy(best_ep1, q1, sizeof q1);
                best_p0 = p0;
                best_p1 = p1;
                std::memcpy(best_idx, cand_idx, sizeof cand_idx);
            }
        }
    }

    // 5. Enforce Mode 6 anchor constraint: index[0] must have MSB == 0 (0..7).
    if (best_idx[0] >= 8u) {
        for (int c = 0; c < 4; ++c) std::swap(best_ep0[c], best_ep1[c]);
        std::swap(best_p0, best_p1);
        for (int i = 0; i < 16; ++i) best_idx[i] = static_cast<std::uint8_t>(15u - best_idx[i]);
    }

    pack_bc7_mode6_block(dst, best_ep0, best_ep1, best_p0, best_p1, best_idx);
}

bool stat_source(const fs::path &source_path, std::uint64_t &out_size, std::int64_t &out_mtime_ns) {
    std::error_code ec;
    const auto sz = fs::file_size(source_path, ec);
    if (ec) return false;
    const auto mtime = fs::last_write_time(source_path, ec);
    if (ec) return false;
    out_size = static_cast<std::uint64_t>(sz);
    out_mtime_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(mtime.time_since_epoch()).count();
    return true;
}

fs::path cache_file_path(const fs::path &source_path, const fs::path &cache_dir_override) {
    const fs::path dir = cache_dir_override.empty() ? default_bc7_cache_dir() : cache_dir_override;
    if (dir.empty()) return {};
    std::error_code ec;
    const fs::path canon = fs::weakly_canonical(source_path, ec);
    const std::string key = utf8(ec ? source_path : canon);
    const std::uint64_t h = XXH64(key.data(), key.size(), kPathHashSeed);
    static constexpr char kHex[] = "0123456789abcdef";
    char name[16 + 7];
    for (int i = 0; i < 16; ++i) name[15 - i] = kHex[(h >> (i * 4)) & 0xFu];
    std::memcpy(name + 16, ".mhfbc", 7u);
    return dir / name;
}

} // namespace

void downsample_rgba8_box(const std::uint8_t *src, std::uint32_t sw, std::uint32_t sh,
                          std::vector<std::uint8_t> &dst, std::uint32_t &dw, std::uint32_t &dh) {
    dw = std::max(1u, sw >> 1u);
    dh = std::max(1u, sh >> 1u);
    dst.resize(std::size_t(dw) * dh * 4u);

    for (std::uint32_t y = 0; y < dh; ++y) {
        const std::uint32_t sy0 = std::min(y * 2u, sh - 1u);
        const std::uint32_t sy1 = std::min(y * 2u + 1u, sh - 1u);
        const std::uint8_t *row0 = src + std::size_t(sy0) * sw * 4u;
        const std::uint8_t *row1 = src + std::size_t(sy1) * sw * 4u;
        std::uint8_t *out_row = dst.data() + std::size_t(y) * dw * 4u;

        for (std::uint32_t x = 0; x < dw; ++x) {
            const std::uint32_t sx0 = std::min(x * 2u, sw - 1u);
            const std::uint32_t sx1 = std::min(x * 2u + 1u, sw - 1u);
            const std::uint8_t *p0 = row0 + std::size_t(sx0) * 4u;
            const std::uint8_t *p1 = row0 + std::size_t(sx1) * 4u;
            const std::uint8_t *p2 = row1 + std::size_t(sx0) * 4u;
            const std::uint8_t *p3 = row1 + std::size_t(sx1) * 4u;

            const std::uint32_t a0 = p0[3], a1 = p1[3], a2 = p2[3], a3 = p3[3];
            const std::uint32_t sum_a = a0 + a1 + a2 + a3;
            std::uint8_t *o = out_row + std::size_t(x) * 4u;
            o[3] = static_cast<std::uint8_t>((sum_a + 2u) >> 2u);
            if (sum_a > 0u) {
                const std::uint32_t half = sum_a >> 1u;
                o[0] = static_cast<std::uint8_t>((p0[0] * a0 + p1[0] * a1 + p2[0] * a2 + p3[0] * a3 + half) / sum_a);
                o[1] = static_cast<std::uint8_t>((p0[1] * a0 + p1[1] * a1 + p2[1] * a2 + p3[1] * a3 + half) / sum_a);
                o[2] = static_cast<std::uint8_t>((p0[2] * a0 + p1[2] * a1 + p2[2] * a2 + p3[2] * a3 + half) / sum_a);
            } else {
                o[0] = static_cast<std::uint8_t>((p0[0] + p1[0] + p2[0] + p3[0] + 2u) >> 2u);
                o[1] = static_cast<std::uint8_t>((p0[1] + p1[1] + p2[1] + p3[1] + 2u) >> 2u);
                o[2] = static_cast<std::uint8_t>((p0[2] + p1[2] + p2[2] + p3[2] + 2u) >> 2u);
            }
        }
    }
}

void encode_bc7_mode6_level(const std::uint8_t *rgba, std::uint32_t w, std::uint32_t h,
                            std::vector<std::uint8_t> &out) {
    const std::uint32_t bx = (w + 3u) / 4u;
    const std::uint32_t by = (h + 3u) / 4u;
    out.resize(std::size_t(bx) * by * 16u);

    std::uint8_t block_px[16][4];
    for (std::uint32_t ty = 0; ty < by; ++ty) {
        const std::uint32_t py0 = ty * 4u;
        for (std::uint32_t tx = 0; tx < bx; ++tx) {
            const std::uint32_t px0 = tx * 4u;
            for (std::uint32_t dy = 0; dy < 4u; ++dy) {
                const std::uint32_t sy = std::min(py0 + dy, h - 1u);
                const std::uint8_t *row = rgba + std::size_t(sy) * w * 4u;
                for (std::uint32_t dx = 0; dx < 4u; ++dx) {
                    const std::uint32_t sx = std::min(px0 + dx, w - 1u);
                    std::memcpy(block_px[dy * 4u + dx], row + std::size_t(sx) * 4u, 4u);
                }
            }
            encode_bc7_mode6_block(block_px, out.data() + (std::size_t(ty) * bx + tx) * 16u);
        }
    }
}

bool build_bc7_mip_chain(const std::uint8_t *rgba_level0, std::uint32_t w, std::uint32_t h,
                         Image &out_image, std::vector<std::uint8_t> *prebuilt_level0_bc7) {
    if (!rgba_level0 || w == 0u || h == 0u || w > kMaxSide || h > kMaxSide) return false;
    const std::uint32_t mips = expected_mip_count(w, h);
    out_image.width = w;
    out_image.height = h;
    out_image.format = Image::Format::Bc7;
    out_image.levels.clear();
    out_image.levels.reserve(mips);
    out_image.made_mips = mips > 1u;

    if (prebuilt_level0_bc7 && prebuilt_level0_bc7->size() == bc7_level_bytes(w, h)) {
        out_image.levels.push_back(std::move(*prebuilt_level0_bc7));
    } else {
        std::vector<std::uint8_t> bc7;
        encode_bc7_mode6_level(rgba_level0, w, h, bc7);
        out_image.levels.push_back(std::move(bc7));
    }

    if (mips == 1u) return true;

    std::vector<std::uint8_t> cur_rgba;
    std::vector<std::uint8_t> next_rgba;
    const std::uint8_t *src_ptr = rgba_level0;
    std::uint32_t cw = w, ch = h;

    for (std::uint32_t level = 1u; level < mips; ++level) {
        std::uint32_t nw = 0u, nh = 0u;
        downsample_rgba8_box(src_ptr, cw, ch, next_rgba, nw, nh);
        std::vector<std::uint8_t> bc7;
        encode_bc7_mode6_level(next_rgba.data(), nw, nh, bc7);
        out_image.levels.push_back(std::move(bc7));
        cur_rgba.swap(next_rgba);
        src_ptr = cur_rgba.data();
        cw = nw;
        ch = nh;
    }
    return true;
}

fs::path default_bc7_cache_dir() {
    if (const char *override_env = std::getenv("MHF_TEX_CACHE_DIR"); override_env && override_env[0] != '\0') {
        return fs::path(override_env);
    }
#ifdef _WIN32
    if (const char *local_app = std::getenv("LOCALAPPDATA"); local_app && local_app[0] != '\0') {
        return fs::path(local_app) / "MHForever" / "texcache";
    }
    if (const char *tmp = std::getenv("TEMP"); tmp && tmp[0] != '\0') {
        return fs::path(tmp) / "MHForever" / "texcache";
    }
    return {};
#else
    if (const char *xdg = std::getenv("XDG_CACHE_HOME"); xdg && xdg[0] != '\0') {
        return fs::path(xdg) / "MHForever" / "texcache";
    }
    if (const char *home = std::getenv("HOME"); home && home[0] != '\0') {
        return fs::path(home) / ".cache" / "MHForever" / "texcache";
    }
    return {};
#endif
}

bool try_load_bc7_cache(const fs::path &source_path, Image &out_image, const fs::path &cache_dir_override) {
    const fs::path cpath = cache_file_path(source_path, cache_dir_override);
    if (cpath.empty()) return false;

    std::uint64_t src_size = 0;
    std::int64_t src_mtime_ns = 0;
    if (!stat_source(source_path, src_size, src_mtime_ns)) return false;

    std::ifstream in(cpath, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const std::streamsize file_sz = in.tellg();
    if (file_sz < static_cast<std::streamsize>(sizeof(CacheHeader))) return false;
    in.seekg(0);

    CacheHeader hdr{};
    if (!in.read(reinterpret_cast<char *>(&hdr), sizeof(hdr))) return false;
    if (std::memcmp(hdr.magic, kCacheMagic, sizeof(kCacheMagic)) != 0 || hdr.reserved != 0u) return false;
    if (hdr.width == 0u || hdr.height == 0u || hdr.width > kMaxSide || hdr.height > kMaxSide) return false;
    if (hdr.source_size != src_size || hdr.source_mtime_ns != src_mtime_ns) return false;

    const std::uint32_t max_mips = std::min(kMaxMipLevels, expected_mip_count(hdr.width, hdr.height));
    if (hdr.mip_count == 0u || hdr.mip_count > max_mips) return false;

    std::uint64_t expected_payload = 0;
    for (std::uint32_t i = 0; i < hdr.mip_count; ++i) {
        const std::uint32_t lw = std::max(1u, hdr.width >> i);
        const std::uint32_t lh = std::max(1u, hdr.height >> i);
        expected_payload += bc7_level_bytes(lw, lh);
    }
    if (hdr.payload_bytes != expected_payload) return false;
    if (static_cast<std::uint64_t>(file_sz) != sizeof(CacheHeader) + expected_payload) return false;

    Image loaded;
    loaded.width = hdr.width;
    loaded.height = hdr.height;
    loaded.format = Image::Format::Bc7;
    loaded.levels.resize(hdr.mip_count);
    loaded.made_mips = hdr.mip_count > 1u; // the cache only keeps chains made by build_bc7_mip_chain
    for (std::uint32_t i = 0; i < hdr.mip_count; ++i) {
        const std::uint32_t lw = std::max(1u, hdr.width >> i);
        const std::uint32_t lh = std::max(1u, hdr.height >> i);
        const std::size_t n = bc7_level_bytes(lw, lh);
        loaded.levels[i].resize(n);
        if (!in.read(reinterpret_cast<char *>(loaded.levels[i].data()), static_cast<std::streamsize>(n))) {
            return false;
        }
    }

    out_image = std::move(loaded);
    return true;
}

bool save_bc7_cache(const fs::path &source_path, const Image &image, const fs::path &cache_dir_override) {
    if (image.format != Image::Format::Bc7 || image.levels.empty()) return false;
    if (image.width == 0u || image.height == 0u || image.width > kMaxSide || image.height > kMaxSide) return false;
    if (image.levels.size() > std::min<std::uint32_t>(kMaxMipLevels, expected_mip_count(image.width, image.height))) {
        return false;
    }

    const fs::path cpath = cache_file_path(source_path, cache_dir_override);
    if (cpath.empty()) return false;

    std::uint64_t src_size = 0;
    std::int64_t src_mtime_ns = 0;
    if (!stat_source(source_path, src_size, src_mtime_ns)) return false;

    std::uint64_t payload_bytes = 0;
    for (std::size_t i = 0; i < image.levels.size(); ++i) {
        const std::uint32_t lw = std::max(1u, image.width >> i);
        const std::uint32_t lh = std::max(1u, image.height >> i);
        if (image.levels[i].size() != bc7_level_bytes(lw, lh)) return false;
        payload_bytes += image.levels[i].size();
    }

    std::error_code ec;
    fs::create_directories(cpath.parent_path(), ec);
    if (ec) return false;

    static std::atomic<std::uint64_t> tmp_seq{0};
    const std::uint64_t seq = tmp_seq.fetch_add(1u, std::memory_order_relaxed);
    const std::size_t tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
    const fs::path tmp_path = cpath.parent_path() /
                              (cpath.filename().string() + "." + std::to_string(tid) + "." + std::to_string(seq) + ".tmp");

    CacheHeader hdr{};
    std::memcpy(hdr.magic, kCacheMagic, sizeof(kCacheMagic));
    hdr.width = image.width;
    hdr.height = image.height;
    hdr.mip_count = static_cast<std::uint32_t>(image.levels.size());
    hdr.reserved = 0u;
    hdr.source_size = src_size;
    hdr.source_mtime_ns = src_mtime_ns;
    hdr.payload_bytes = payload_bytes;

    {
        std::ofstream out(tmp_path, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(reinterpret_cast<const char *>(&hdr), sizeof(hdr));
        for (const auto &lvl : image.levels) {
            out.write(reinterpret_cast<const char *>(lvl.data()), static_cast<std::streamsize>(lvl.size()));
        }
        out.close();
        if (!out.good()) {
            fs::remove(tmp_path, ec);
            return false;
        }
    }

    fs::rename(tmp_path, cpath, ec);
    if (ec) {
        fs::remove(tmp_path, ec);
        return false;
    }
    return true;
}

} // namespace mhf::psp::textures
