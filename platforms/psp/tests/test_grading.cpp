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

    MHF_CHECK(grade_table().size() == kGradeRows);

    // Sample the baked atlas along the grey axis, including interpolation between
    // all eight corners. Contrast must not flatten near-black detail or reverse highlights.
    const auto graded = bake_grade_atlas(grade_table());
    for (std::size_t row = 0; row < kGradeRows; ++row) {
        const auto texel = [&](int r, int g, int b, int c) {
            const std::size_t pixel = (row * kGradeLutSize + g) * kGradeAtlasWidth + b * kGradeLutSize + r;
            std::uint16_t h;
            std::memcpy(&h, &graded[(pixel * 4 + c) * sizeof(h)], sizeof(h));
            return from_half(h);
        };
        for (float strength : {0.07f, 0.14f, 0.30f}) {
            float previous = -1.0f;
            for (int code = 0; code <= 255; ++code) {
                const float v = float(code) / 255.0f;
                const float u = std::lerp(v, v * v * (3.0f - 2.0f * v), strength) * 31.0f;
                const int base = std::min(int(u), 30);
                const float f = u - float(base);
                float y = 0.0f;
                for (int i = 0; i < 8; ++i) {
                    const int r = base + (i & 1), g = base + ((i >> 1) & 1), b = base + (i >> 2);
                    const float w = (i & 1 ? f : 1 - f) * (i & 2 ? f : 1 - f) * (i & 4 ? f : 1 - f);
                    y += w * (0.2126f * texel(r, g, b, 0) + 0.7152f * texel(r, g, b, 1) +
                              0.0722f * texel(r, g, b, 2));
                }
                MHF_CHECK(y > previous);
                if (code == 0 && grade_table()[row].contrast >= 1.0f && grade_table()[row].lift[0] == 0.0f)
                    MHF_CHECK(y == 0.0f);
                if (code == 16) MHF_CHECK(y > 10.0f / 255.0f);
                previous = y;
            }
        }
        // Vivid colours just inside the gamut must keep their channel detail.
        for (int r : {1, 30}) for (int g : {1, 30}) for (int b : {1, 30}) {
            for (int c = 0; c < 3; ++c) {
                const float channel = texel(r, g, b, c);
                MHF_CHECK(channel > 0.0f && channel < 1.0f);
            }
        }
    }

    // Sandstorm haze should preserve dark silhouettes in the desert.
    float black[3]{};
    apply_grade(grade_table()[kGradeRowSandstorm], black);
    for (float channel : black) MHF_CHECK(channel >= 0.0f && channel < 0.02f);

    // A .cube LUT: size 2 identity with a red boost, resampled to 32^3 and baked into its row.
    const char *cube = "TITLE \"test\"\n# comment\nLUT_3D_SIZE 2\nDOMAIN_MIN 0 0 0\nDOMAIN_MAX 1 1 1\n"
                       "0 0 0\n1 0 0\n0 1 0\n1 1 0\n0 0 1\n1 0 1\n0 1 1\n1 1 1\n";
    const auto lut = parse_cube_lut(cube);
    MHF_CHECK(lut.has_value() && lut->size() == std::size_t(32) * 32 * 32 * 3);
    if (lut) {
        // Texel (r=10, g=20, b=30) holds its own coordinates.
        const float *t = &(*lut)[((30u * 32u + 20u) * 32u + 10u) * 3u];
        MHF_CHECK(std::abs(t[0] - 10.0f / 31.0f) < 1e-5f && std::abs(t[1] - 20.0f / 31.0f) < 1e-5f &&
                  std::abs(t[2] - 30.0f / 31.0f) < 1e-5f);
        std::vector<GradeLut> overrides(2);
        overrides[1] = *lut;
        overrides[1][((30u * 32u + 20u) * 32u + 10u) * 3u] = 0.5f; // mark one texel
        const auto baked = bake_grade_atlas(std::vector<GradeParams>(2), overrides);
        std::uint16_t h = 0;
        std::memcpy(&h, &baked[((std::size_t(32 + 20) * kGradeAtlasWidth) + 30u * 32u + 10u) * 8u], 2);
        MHF_CHECK(std::abs(from_half(h) - 0.5f) < 1e-3f);
    }
    MHF_CHECK(!parse_cube_lut("LUT_3D_SIZE 2\n0 0 0\n").has_value());          // too few entries
    MHF_CHECK(!parse_cube_lut("LUT_1D_SIZE 2\n0 0 0\n1 1 1\n").has_value());  // 1D LUTs are not supported
    MHF_CHECK(grade_row_name(10) == "jungle" && grade_row_name(kGradeRowFogSurge) == "weather_fog_surge");

    // The first frame takes the target as it is.
    GradeBlend blend;
    blend.step(3u, kGradeRowRain, 0.8f);
    MHF_CHECK(blend.row_a == 3u && blend.weight_b == 0.0f && blend.overlay_row == kGradeRowRain &&
              blend.overlay_weight == 0.8f);

    // An area change fades the old one out at the mood's rate and settles.
    blend.step(5u, kGradeRowRain, 0.8f);
    MHF_CHECK(blend.row_a == 5u && blend.row_b == 3u && std::abs(blend.weight_b - 0.84f) < 1e-6f);
    for (int i = 0; i < 60; ++i) blend.step(5u, kGradeRowRain, 0.8f);
    MHF_CHECK(blend.weight_b == 0.0f);

    // Turning back mid-fade continues from the same mix: the shown weight of area 3 does not jump.
    blend.step(3u, kGradeRowRain, 0.8f);
    blend.step(3u, kGradeRowRain, 0.8f);
    const float shown3 = 1.0f - blend.weight_b; // row_a = 3
    blend.step(5u, kGradeRowRain, 0.8f);
    MHF_CHECK(blend.row_a == 5u && blend.row_b == 3u && std::abs(blend.weight_b - shown3 * 0.84f) < 1e-5f);

    // A new overlay waits for the old one to fade out, then fades in.
    blend.step(5u, kGradeRowFogSurge, 1.0f);
    MHF_CHECK(blend.overlay_row == kGradeRowRain && blend.overlay_weight < 0.8f);
    int frames = 0;
    while (blend.overlay_row != kGradeRowFogSurge && frames < 200) {
        blend.step(5u, kGradeRowFogSurge, 1.0f);
        ++frames;
    }
    MHF_CHECK(frames < 200);
    for (int i = 0; i < 80; ++i) blend.step(5u, kGradeRowFogSurge, 1.0f);
    MHF_CHECK(blend.overlay_weight > 0.99f);
    return mhf::test::finish("grading");
}
