#pragma once

// Biome colour grading: a small parameter table baked once into 32x32x32 colour lookup tables (LUTs), applied by
// lighting_composite.comp after tone mapping, in sRGB. One LUT per BiomeKind, stored as one 2D atlas: LUT `row`
// is the 1024x32 strip at y = row * 32, its blue slices side by side (slice b at x = b * 32, red along x, green
// along y), so the composite reads it from the bindless 2D textures with two bilinear fetches. Texels are half
// floats (RGBA16F): 8-bit texels would move an identity grade by up to 1/255.

#include <cstdint>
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

// The grade table: one entry per BiomeKind, in its order.
[[nodiscard]] const std::vector<GradeParams> &grade_table();

// Bakes `table` into the RGBA16F atlas described above, kGradeAtlasWidth x (kGradeLutSize * table.size()), as the
// raw little-endian bytes of its half floats.
[[nodiscard]] std::vector<std::uint8_t> bake_grade_atlas(const std::vector<GradeParams> &table);

} // namespace mhf::psp::vk
