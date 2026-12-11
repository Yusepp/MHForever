#include "vk_grading.hpp"

#include <algorithm>
#include <cmath>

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
    // Step 1: every biome at identity, so grading on gives today's image. Tuned per biome with the user.
    static const std::vector<GradeParams> kTable(16);
    return kTable;
}

std::vector<std::uint8_t> bake_grade_atlas(const std::vector<GradeParams> &table) {
    constexpr std::uint32_t n = kGradeLutSize;
    std::vector<std::uint8_t> out(static_cast<std::size_t>(kGradeAtlasWidth) * n * table.size() * 4u);
    for (std::size_t row = 0; row < table.size(); ++row) {
        for (std::uint32_t b = 0; b < n; ++b) {
            for (std::uint32_t gi = 0; gi < n; ++gi) {
                for (std::uint32_t r = 0; r < n; ++r) {
                    float rgb[3]{float(r) / float(n - 1u), float(gi) / float(n - 1u), float(b) / float(n - 1u)};
                    apply_grade(table[row], rgb);
                    const std::size_t x = static_cast<std::size_t>(b) * n + r;
                    const std::size_t y = row * n + gi;
                    std::uint8_t *px = &out[(y * kGradeAtlasWidth + x) * 4u];
                    for (int c = 0; c < 3; ++c) px[c] = static_cast<std::uint8_t>(std::lround(rgb[c] * 255.0f));
                    px[3] = 255u;
                }
            }
        }
    }
    return out;
}

} // namespace mhf::psp::vk
