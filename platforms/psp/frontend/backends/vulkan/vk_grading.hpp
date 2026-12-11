#pragma once

// Biome colour grading: a small parameter table baked once into 32x32x32 colour lookup tables (LUTs), applied by
// lighting_composite.comp after tone mapping, in sRGB. One LUT per BiomeKind, stored as one 2D atlas: LUT `row`
// is the 1024x32 strip at y = row * 32, its blue slices side by side (slice b at x = b * 32, red along x, green
// along y), so the composite reads it from the bindless 2D textures with two bilinear fetches. Texels are half
// floats (RGBA16F): 8-bit texels would move an identity grade by up to 1/255.

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string_view>
#include <vector>

namespace mhf::psp::vk {

inline constexpr std::uint32_t kGradeLutSize = 32u;
inline constexpr std::uint32_t kGradeAtlasWidth = kGradeLutSize * kGradeLutSize; // 1024

struct GradeParams {
    float lift[3]{0.0f, 0.0f, 0.0f};  // added to the darks (sRGB 0..1), fading out toward white
    float gamma[3]{1.0f, 1.0f, 1.0f}; // > 1 brightens the mids
    float gain[3]{1.0f, 1.0f, 1.0f};  // multiplies the whole range
    float saturation = 1.0f;          // around Rec.709 luma
    float contrast = 1.0f;            // around sRGB 0.46 (linear mid-grey 0.18)
    float shadow_tint[3]{1.0f, 1.0f, 1.0f};    // multiplied into the darks by shadow_amount
    float shadow_amount = 0.0f;
    float highlight_tint[3]{1.0f, 1.0f, 1.0f}; // multiplied into the brights by highlight_amount
    float highlight_amount = 0.0f;
};

// One grade applied to one sRGB colour (0..1 in, 0..1 out). Default parameters return the input unchanged.
void apply_grade(const GradeParams &g, float rgb[3]) noexcept;

// Rows after the 16 BiomeKind rows: weather overlays, which the composite blends toward by their weight. Storms
// are rain at a higher weight.
inline constexpr std::uint8_t kGradeRowRain = 16u;
inline constexpr std::uint8_t kGradeRowBlizzard = 17u;
inline constexpr std::uint8_t kGradeRowSandstorm = 18u;
inline constexpr std::uint8_t kGradeRowFogSurge = 19u; // Swamp's white fog rolling in
inline constexpr std::size_t kGradeRows = 20u;

// The grade table: one entry per BiomeKind in its order, then the overlay rows above.
[[nodiscard]] const std::vector<GradeParams> &grade_table();

// Which LUT rows the composite reads, smoothed per game frame at the biome mood's rate, so an area change
// cross-fades instead of popping. Row `a` is the current biome and `b` the one fading out by `weight_b`; the
// overlay fades out before it switches to another row.
struct GradeBlend {
    static constexpr float kAlpha = 0.16f; // per game frame, as the biome mood (vk_lighting.cpp)

    bool valid = false;
    std::uint8_t row_a = 0u;
    std::uint8_t row_b = 0u;
    float weight_b = 0.0f;
    std::uint8_t overlay_row = 0u;
    float overlay_weight = 0.0f;

    // One game frame toward `biome_row` and the overlay `overlay_target` at `overlay_target_weight` (0 = none).
    void step(std::uint8_t biome_row, std::uint8_t overlay_target, float overlay_target_weight) noexcept;
};

// A 32^3 LUT as RGB floats, red fastest, then green, then blue (the .cube order).
using GradeLut = std::vector<float>;

// Bakes `table` into the RGBA16F atlas described above, kGradeAtlasWidth x (kGradeLutSize * table.size()), as the
// raw little-endian bytes of its half floats. A non-empty `overrides[row]` replaces that row's grade.
[[nodiscard]] std::vector<std::uint8_t> bake_grade_atlas(const std::vector<GradeParams> &table,
                                                         const std::vector<GradeLut> &overrides = {});

// User LUTs: an Adobe .cube 3D LUT (any size 2-65, domain 0..1, applied to the tone-mapped sRGB image) at
// <data>/grading/<row name>.cube replaces that row's grade, resampled to 32^3. Row names: the BiomeKind in
// snake_case (jungle, snowy_peak, ...) and the overlays weather_rain, weather_blizzard, weather_sandstorm,
// weather_fog_surge. <data> is the launcher's data folder (MHF_DATA_DIR, else the platform's).
[[nodiscard]] std::string_view grade_row_name(std::size_t row) noexcept;
[[nodiscard]] std::optional<GradeLut> parse_cube_lut(std::string_view text);
// One entry per grade row: the user's LUT, or empty. Logs each file it loads or rejects.
[[nodiscard]] std::vector<GradeLut> load_user_grade_luts(const std::filesystem::path &dir);
[[nodiscard]] std::filesystem::path user_grade_dir();

} // namespace mhf::psp::vk
