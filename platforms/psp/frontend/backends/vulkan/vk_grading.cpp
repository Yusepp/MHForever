#include "vk_grading.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>

namespace mhf::psp::vk {

void apply_grade(const GradeParams &g, float rgb[3]) noexcept {
    for (int c = 0; c < 3; ++c) {
        float v = rgb[c] * g.gain[c] + g.lift[c] * (1.0f - rgb[c]);
        v = std::max(v, 0.0f);
        if (g.gamma[c] != 1.0f) v = std::pow(v, 1.0f / g.gamma[c]);
        if (g.contrast != 1.0f) v = (v - 0.46f) * g.contrast + 0.46f;
        rgb[c] = v;
    }
    const float luma = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
    const float l = std::clamp(luma, 0.0f, 1.0f);
    const float shadow_w = g.shadow_amount * (1.0f - l) * (1.0f - l);
    const float highlight_w = g.highlight_amount * l * l;
    for (int c = 0; c < 3; ++c) {
        float v = luma + (rgb[c] - luma) * g.saturation;
        v *= 1.0f + (g.shadow_tint[c] - 1.0f) * shadow_w;
        v *= 1.0f + (g.highlight_tint[c] - 1.0f) * highlight_w;
        rgb[c] = std::clamp(v, 0.0f, 1.0f);
    }
}

const std::vector<GradeParams> &grade_table() {
    // Every row at identity for now, so grading on gives today's image. Tuned per biome with the user.
    static const std::vector<GradeParams> kTable(kGradeRows);
    return kTable;
}

void GradeBlend::step(std::uint8_t biome_row, std::uint8_t overlay_target, float overlay_target_weight) noexcept {
    constexpr float kDone = 1.0f / 1024.0f;
    overlay_target_weight = std::clamp(overlay_target_weight, 0.0f, 1.0f);
    if (!valid) {
        *this = GradeBlend{true, biome_row, biome_row, 0.0f, overlay_target, overlay_target_weight};
        return;
    }
    if (biome_row != row_a) {
        if (biome_row == row_b) {
            weight_b = 1.0f - weight_b; // back to the area being left: reverse the fade, no jump
        } else {
            weight_b = 1.0f; // a third area mid-fade drops the oldest one
        }
        row_b = row_a;
        row_a = biome_row;
    }
    weight_b *= 1.0f - kAlpha;
    if (weight_b < kDone) weight_b = 0.0f;

    if (overlay_target != overlay_row && overlay_target_weight > 0.0f) {
        if (overlay_weight < kDone) {
            overlay_row = overlay_target;
        } else {
            overlay_target_weight = 0.0f; // fade the old overlay out first
        }
    }
    overlay_weight += (overlay_target_weight - overlay_weight) * kAlpha;
    if (overlay_weight < kDone && overlay_target_weight == 0.0f) overlay_weight = 0.0f;
}

namespace {

// IEEE half float for a value in 0..1, rounded to nearest.
std::uint16_t to_half(float f) noexcept {
    if (f < 6.103515625e-05f) return static_cast<std::uint16_t>(std::lround(f * 16777216.0f)); // subnormal
    const auto bits = std::bit_cast<std::uint32_t>(f);
    const std::uint32_t exp = ((bits >> 23u) & 0xFFu) - 112u;
    const std::uint32_t mant = bits & 0x7FFFFFu;
    std::uint32_t h = (exp << 10u) | (mant >> 13u);
    if ((mant & 0x1000u) != 0u) ++h; // a carry into the exponent is still correct
    return static_cast<std::uint16_t>(h);
}

} // namespace

std::vector<std::uint8_t> bake_grade_atlas(const std::vector<GradeParams> &table) {
    constexpr std::uint32_t n = kGradeLutSize;
    std::vector<std::uint16_t> texels(static_cast<std::size_t>(kGradeAtlasWidth) * n * table.size() * 4u);
    for (std::size_t row = 0; row < table.size(); ++row) {
        for (std::uint32_t b = 0; b < n; ++b) {
            for (std::uint32_t gi = 0; gi < n; ++gi) {
                for (std::uint32_t r = 0; r < n; ++r) {
                    float rgb[3]{float(r) / float(n - 1u), float(gi) / float(n - 1u), float(b) / float(n - 1u)};
                    apply_grade(table[row], rgb);
                    const std::size_t x = static_cast<std::size_t>(b) * n + r;
                    const std::size_t y = row * n + gi;
                    std::uint16_t *px = &texels[(y * kGradeAtlasWidth + x) * 4u];
                    for (int c = 0; c < 3; ++c) px[c] = to_half(rgb[c]);
                    px[3] = to_half(1.0f);
                }
            }
        }
    }
    std::vector<std::uint8_t> out(texels.size() * sizeof(std::uint16_t));
    std::memcpy(out.data(), texels.data(), out.size());
    return out;
}

} // namespace mhf::psp::vk
