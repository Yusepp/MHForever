#include "vk_grading.hpp"

#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>

namespace {

float from_half(std::uint16_t h) {
    const int exp = (h >> 10) & 0x1F;
    const float mant = float(h & 0x3FF);
    return exp == 0 ? std::ldexp(mant, -24) : std::ldexp(1.0f + mant / 1024.0f, exp - 15);
}

} // namespace

int main() {
    using namespace mhf::psp::vk;

    // The default grade leaves every colour as it is.
    for (float v : {0.0f, 0.1f, 0.46f, 0.73f, 1.0f}) {
        float rgb[3]{v, 1.0f - v, v * 0.5f};
        apply_grade(GradeParams{}, rgb);
        MHF_CHECK(std::abs(rgb[0] - v) < 1e-6f && std::abs(rgb[1] - (1.0f - v)) < 1e-6f &&
                  std::abs(rgb[2] - v * 0.5f) < 1e-6f);
    }

    // An identity table bakes to an identity LUT: each texel holds its own coordinates, within 0.25/255.
    const std::vector<GradeParams> table(2);
    const std::vector<std::uint8_t> bytes = bake_grade_atlas(table);
    const std::size_t texels = std::size_t(kGradeAtlasWidth) * kGradeLutSize * 2u;
    MHF_CHECK(bytes.size() == texels * 4u * sizeof(std::uint16_t));
    std::vector<std::uint16_t> atlas(texels * 4u);
    std::memcpy(atlas.data(), bytes.data(), bytes.size());
    float worst = 0.0f;
    for (std::uint32_t y = 0; y < kGradeLutSize * 2u; ++y) {
        for (std::uint32_t x = 0; x < kGradeAtlasWidth; ++x) {
            const std::uint16_t *px = &atlas[(std::size_t(y) * kGradeAtlasWidth + x) * 4u];
            const float want[4]{float(x % kGradeLutSize) / 31.0f, float(y % kGradeLutSize) / 31.0f,
                                float(x / kGradeLutSize) / 31.0f, 1.0f};
            for (int c = 0; c < 4; ++c) worst = std::max(worst, std::abs(from_half(px[c]) - want[c]));
        }
    }
    MHF_CHECK(worst < 0.25f / 255.0f);

    // A grade changes the result: more saturation pushes a colour away from its grey.
    GradeParams vivid;
    vivid.saturation = 1.5f;
    float rgb[3]{0.6f, 0.4f, 0.3f};
    apply_grade(vivid, rgb);
    MHF_CHECK(rgb[0] > 0.6f && rgb[2] < 0.3f);

    MHF_CHECK(grade_table().size() == 16u);
    return mhf::test::finish("grading");
}
