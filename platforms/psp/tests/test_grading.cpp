#include "vk_grading.hpp"

#include "check.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>

int main() {
    using namespace mhf::psp::vk;

    // The default grade leaves every colour as it is.
    for (float v : {0.0f, 0.1f, 0.46f, 0.73f, 1.0f}) {
        float rgb[3]{v, 1.0f - v, v * 0.5f};
        apply_grade(GradeParams{}, rgb);
        MHF_CHECK(std::abs(rgb[0] - v) < 1e-6f && std::abs(rgb[1] - (1.0f - v)) < 1e-6f &&
                  std::abs(rgb[2] - v * 0.5f) < 1e-6f);
    }

    // An identity table bakes to an identity LUT: each texel holds its own coordinates, within 1/255.
    const std::vector<GradeParams> table(2);
    const std::vector<std::uint8_t> atlas = bake_grade_atlas(table);
    MHF_CHECK(atlas.size() == std::size_t(kGradeAtlasWidth) * kGradeLutSize * 2u * 4u);
    int worst = 0;
    for (std::uint32_t y = 0; y < kGradeLutSize * 2u; ++y) {
        for (std::uint32_t x = 0; x < kGradeAtlasWidth; ++x) {
            const std::uint8_t *px = &atlas[(std::size_t(y) * kGradeAtlasWidth + x) * 4u];
            const int want[3]{int(std::lround((x % kGradeLutSize) * 255.0 / 31.0)),
                              int(std::lround((y % kGradeLutSize) * 255.0 / 31.0)),
                              int(std::lround((x / kGradeLutSize) * 255.0 / 31.0))};
            for (int c = 0; c < 3; ++c) worst = std::max(worst, std::abs(int(px[c]) - want[c]));
        }
    }
    MHF_CHECK(worst <= 1);

    // A grade changes the result: more saturation pushes a colour away from its grey.
    GradeParams vivid;
    vivid.saturation = 1.5f;
    float rgb[3]{0.6f, 0.4f, 0.3f};
    apply_grade(vivid, rgb);
    MHF_CHECK(rgb[0] > 0.6f && rgb[2] < 0.3f);

    MHF_CHECK(grade_table().size() == 16u);
    return mhf::test::finish("grading");
}
