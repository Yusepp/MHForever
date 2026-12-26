#include "vk_grading.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>
#include <string>

namespace mhf::psp::vk {

namespace {

float grade_luma(const float rgb[3]) {
    return 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
}

float smooth_ramp(float x) {
    x = std::clamp(x, 0.0f, 1.0f);
    return x * x * (3.0f - 2.0f * x);
}

// Roll off the two ends of the RGB range together. A common affine transform
// preserves hue without washing out saturated colours close to the gamut boundary.
void fit_grade_gamut(float rgb[3]) {
    const float lo = std::min({rgb[0], rgb[1], rgb[2]});
    const float hi = std::max({rgb[0], rgb[1], rgb[2]});
    if (hi <= 0.0f) return;
    const float toe = 0.03f * hi;
    if (lo < toe) {
        const float floor = toe * toe / (2.0f * toe - lo);
        const float scale = (hi - floor) / (hi - lo);
        for (int c = 0; c < 3; ++c) rgb[c] = floor + (rgb[c] - lo) * scale;
    }
    const float shoulder = std::min(0.03f, (hi - lo) * 0.15f);
    if (hi > 1.0f - shoulder) {
        const float peak = 1.0f - shoulder * shoulder / (hi - 1.0f + 2.0f * shoulder);
        for (int c = 0; c < 3; ++c) rgb[c] *= peak / hi;
    }
}

} // namespace

void apply_grade(const GradeParams &g, float rgb[3]) noexcept {
    for (int c = 0; c < 3; ++c) {
        float v = rgb[c] * g.gain[c] + g.lift[c] * (1.0f - rgb[c]);
        v = std::max(v, 0.0f);
        if (g.gamma[c] != 1.0f) v = std::pow(v, 1.0f / g.gamma[c]);
        // Low-contrast fog and cave grades deliberately raise the black point.
        if (g.contrast < 1.0f) v = (v - 0.46f) * g.contrast + 0.46f;
        rgb[c] = v;
    }
    float luma = grade_luma(rgb);
    if (g.contrast > 1.0f && luma > 0.0f) {
        // Fade contrast out toward black and white. Scale the channels together
        // so dark saturated surfaces keep their colour as well as their detail.
        const float window = smooth_ramp(luma / 0.36f) * smooth_ramp((1.0f - luma) / 0.32f);
        const float target = luma + (luma - 0.46f) * (g.contrast - 1.0f) * window;
        for (int c = 0; c < 3; ++c) rgb[c] *= target / luma;
        luma = target;
    }
    const float l = std::clamp(luma, 0.0f, 1.0f);
    const float shadow_w = g.shadow_amount * (1.0f - l) * (1.0f - l);
    const float highlight_w = g.highlight_amount * l * l * smooth_ramp((1.0f - l) / 0.12f);
    for (int c = 0; c < 3; ++c) {
        float v = luma + (rgb[c] - luma) * g.saturation;
        v *= 1.0f + (g.shadow_tint[c] - 1.0f) * shadow_w;
        v *= 1.0f + (g.highlight_tint[c] - 1.0f) * highlight_w;
        rgb[c] = v;
    }
    if (g.saturation > 1.0f || g.highlight_amount > 0.0f) fit_grade_gamut(rgb);
    for (int c = 0; c < 3; ++c) rgb[c] = std::clamp(rgb[c], 0.0f, 1.0f);
}

namespace {

// How far every grade below departs from identity: at 1 the grades measured about 1-3/255 and could not be seen;
// at 3 they began to read as a filter.
constexpr float kGradeStrength = 2.0f;

// One grade: saturation, contrast, then shadows and highlights split-toned toward a tint by an amount, each
// departure from identity scaled by kGradeStrength. Lift is for the hazy overlays.
GradeParams grade(float saturation, float contrast, std::array<float, 3> shadow, float shadow_amount,
                  std::array<float, 3> highlight, float highlight_amount, std::array<float, 3> lift = {}) {
    GradeParams g;
    g.saturation = 1.0f + (saturation - 1.0f) * kGradeStrength;
    g.contrast = 1.0f + (contrast - 1.0f) * kGradeStrength;
    std::copy(shadow.begin(), shadow.end(), g.shadow_tint);
    g.shadow_amount = shadow_amount * kGradeStrength;
    std::copy(highlight.begin(), highlight.end(), g.highlight_tint);
    g.highlight_amount = highlight_amount * kGradeStrength;
    for (int c = 0; c < 3; ++c) g.lift[c] = lift[static_cast<std::size_t>(c)] * kGradeStrength;
    return g;
}

} // namespace

const std::vector<GradeParams> &grade_table() {
    // Subtle by design: the biome moods (vk_lighting.cpp) already tint shadows, fog and scatter, so these lean the
    // same way rather than adding hue: cool shadows and warm highlights split-toned, saturation within about 20%,
    // contrast within 10% (the composite's S-curve already shapes it). Warm highlight tints barely reach night
    // scenes, so the moonlit look stays as it was.
    static const std::vector<GradeParams> kTable = [] {
        std::vector<GradeParams> t(kGradeRows);
        constexpr std::array<float, 3> kNeutral{1.0f, 1.0f, 1.0f};
        constexpr std::array<float, 3> kCool{0.95f, 0.98f, 1.05f};
        constexpr std::array<float, 3> kWarm{1.05f, 1.0f, 0.92f};
        t[1] = grade(1.00f, 1.00f, kCool, 0.40f, {1.04f, 1.00f, 0.94f}, 0.40f);              // PokkeVillage
        t[2] = grade(0.92f, 1.03f, {0.94f, 0.98f, 1.07f}, 0.55f, kNeutral, 0.0f);           // SnowyPeak
        t[3] = grade(0.95f, 1.00f, {0.94f, 1.00f, 1.06f}, 0.45f, kNeutral, 0.0f);           // IceCave
        t[4] = grade(1.03f, 1.00f, kNeutral, 0.0f, kWarm, 0.45f);                            // CozyIndoor
        t[5] = grade(0.95f, 0.98f, kCool, 0.35f, kNeutral, 0.0f);                            // DarkCave
        t[6] = grade(1.05f, 1.02f, {0.97f, 0.98f, 1.03f}, 0.35f, {1.06f, 1.00f, 0.90f}, 0.50f); // Desert
        t[7] = grade(1.02f, 1.02f, kNeutral, 0.0f, {1.05f, 1.00f, 0.90f}, 0.45f,
                     {0.004f, 0.003f, 0.001f});                                              // DesertSandstorm
        t[8] = grade(1.04f, 1.00f, {0.97f, 1.00f, 1.03f}, 0.30f, {1.03f, 1.01f, 0.95f}, 0.35f); // ForestHills
        t[9] = grade(1.03f, 1.00f, {0.95f, 1.02f, 1.00f}, 0.40f, {1.03f, 1.02f, 0.94f}, 0.35f); // GreatForest
        t[10] = grade(1.06f, 1.03f, {0.95f, 1.00f, 1.03f}, 0.35f, {1.04f, 1.01f, 0.93f}, 0.40f); // Jungle
        // Swamp's mood and fog already make it near grey: keep its saturation, a faint green murk in the darks.
        t[11] = grade(1.00f, 0.97f, {0.97f, 1.02f, 0.98f}, 0.45f, kNeutral, 0.0f);           // Swamp
        t[12] = grade(1.02f, 1.04f, kNeutral, 0.0f, {1.06f, 0.98f, 0.88f}, 0.35f);           // Volcano
        t[13] = grade(0.97f, 1.00f, kCool, 0.35f, {1.03f, 1.01f, 0.96f}, 0.35f);             // Tower
        t[14] = grade(0.88f, 1.04f, {0.96f, 0.97f, 1.03f}, 0.40f, kNeutral, 0.0f);           // FortressSiege
        t[15] = grade(1.02f, 1.00f, kNeutral, 0.0f, {1.03f, 1.00f, 0.95f}, 0.35f);           // Arena
        // Overlays: overcast and hazy, so less saturation and contrast; the haze lifts the darks toward its colour.
        t[kGradeRowRain] = grade(0.96f, 0.95f, {0.97f, 0.99f, 1.03f}, 0.35f, kNeutral, 0.0f, {0.01f, 0.01f, 0.012f});
        t[kGradeRowBlizzard] = grade(0.85f, 0.92f, kNeutral, 0.0f, kNeutral, 0.0f, {0.020f, 0.025f, 0.030f});
        t[kGradeRowSandstorm] = grade(0.98f, 1.00f, kNeutral, 0.0f, {1.05f, 1.00f, 0.90f}, 0.40f,
                                      {0.006f, 0.004f, 0.001f});
        t[kGradeRowFogSurge] = grade(0.88f, 0.92f, kNeutral, 0.0f, kNeutral, 0.0f, {0.025f, 0.025f, 0.025f});
        return t;
    }();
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
    if (!std::isfinite(f)) f = 0.0f;
    f = std::clamp(f, 0.0f, 1.0f);
    if (f < 6.103515625e-05f) return static_cast<std::uint16_t>(std::lround(f * 16777216.0f)); // subnormal
    const auto bits = std::bit_cast<std::uint32_t>(f);
    const std::uint32_t exp = ((bits >> 23u) & 0xFFu) - 112u;
    const std::uint32_t mant = bits & 0x7FFFFFu;
    std::uint32_t h = (exp << 10u) | (mant >> 13u);
    if ((mant & 0x1000u) != 0u) ++h; // a carry into the exponent is still correct
    return static_cast<std::uint16_t>(h);
}

} // namespace

std::vector<std::uint8_t> bake_grade_atlas(const std::vector<GradeParams> &table,
                                           const std::vector<GradeLut> &overrides) {
    constexpr std::uint32_t n = kGradeLutSize;
    std::vector<std::uint16_t> texels(static_cast<std::size_t>(kGradeAtlasWidth) * n * table.size() * 4u);
    for (std::size_t row = 0; row < table.size(); ++row) {
        for (std::uint32_t b = 0; b < n; ++b) {
            for (std::uint32_t gi = 0; gi < n; ++gi) {
                for (std::uint32_t r = 0; r < n; ++r) {
                    float rgb[3]{float(r) / float(n - 1u), float(gi) / float(n - 1u), float(b) / float(n - 1u)};
                    if (row < overrides.size() && !overrides[row].empty()) {
                        const float *src = &overrides[row][((std::size_t(b) * n + gi) * n + r) * 3u];
                        for (int c = 0; c < 3; ++c) rgb[c] = std::clamp(src[c], 0.0f, 1.0f);
                    } else {
                        apply_grade(table[row], rgb);
                    }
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

std::string_view grade_row_name(std::size_t row) noexcept {
    static constexpr std::string_view kNames[kGradeRows]{
        "default_outdoor", "pokke_village", "snowy_peak", "ice_cave", "cozy_indoor", "dark_cave", "desert",
        "desert_sandstorm", "forest_hills", "great_forest", "jungle", "swamp", "volcano", "tower", "fortress_siege",
        "arena", "weather_rain", "weather_blizzard", "weather_sandstorm", "weather_fog_surge"};
    return row < kGradeRows ? kNames[row] : std::string_view{};
}

std::optional<GradeLut> parse_cube_lut(std::string_view text) {
    std::istringstream in{std::string(text)};
    std::string line;
    int size = 0;
    std::vector<float> values;
    while (std::getline(in, line)) {
        const auto first = line.find_first_not_of(" \t\r");
        if (first == std::string::npos || line[first] == '#') continue;
        std::istringstream ls(line.substr(first));
        if (std::isdigit(static_cast<unsigned char>(line[first])) || line[first] == '-' || line[first] == '.') {
            float r = 0.0f, g = 0.0f, b = 0.0f;
            if (!(ls >> r >> g >> b) || !std::isfinite(r) || !std::isfinite(g) || !std::isfinite(b)) {
                return std::nullopt;
            }
            values.insert(values.end(), {r, g, b});
            continue;
        }
        std::string key;
        ls >> key;
        if (key == "LUT_3D_SIZE") {
            ls >> size;
        } else if (key == "DOMAIN_MIN" || key == "DOMAIN_MAX") {
            float a = 0.0f, b = 0.0f, c = 0.0f;
            if (!(ls >> a >> b >> c)) return std::nullopt;
            const float want = key == "DOMAIN_MIN" ? 0.0f : 1.0f;
            if (a != want || b != want || c != want) return std::nullopt; // only the 0..1 domain
        } else if (key == "LUT_1D_SIZE") {
            return std::nullopt;
        } // TITLE and unknown keywords are ignored
    }
    if (size < 2 || size > 65 || values.size() != std::size_t(size) * size * size * 3u) return std::nullopt;

    // Resample to 32^3 by trilinear interpolation.
    const auto at = [&](int r, int g, int b, int c) {
        return values[((std::size_t(b) * size + g) * size + r) * 3u + c];
    };
    constexpr std::uint32_t n = kGradeLutSize;
    GradeLut out(std::size_t(n) * n * n * 3u);
    for (std::uint32_t b = 0; b < n; ++b) {
        for (std::uint32_t g = 0; g < n; ++g) {
            for (std::uint32_t r = 0; r < n; ++r) {
                const float p[3]{float(r) * float(size - 1) / float(n - 1u), float(g) * float(size - 1) / float(n - 1u),
                                 float(b) * float(size - 1) / float(n - 1u)};
                int i0[3], i1[3];
                float f[3];
                for (int k = 0; k < 3; ++k) {
                    i0[k] = std::min(static_cast<int>(p[k]), size - 1);
                    i1[k] = std::min(i0[k] + 1, size - 1);
                    f[k] = p[k] - float(i0[k]);
                }
                for (int c = 0; c < 3; ++c) {
                    float v = 0.0f;
                    for (int corner = 0; corner < 8; ++corner) {
                        const int cr = corner & 1, cg = (corner >> 1) & 1, cb = (corner >> 2) & 1;
                        const float w = (cr ? f[0] : 1.0f - f[0]) * (cg ? f[1] : 1.0f - f[1]) *
                                        (cb ? f[2] : 1.0f - f[2]);
                        if (w != 0.0f) v += w * at(cr ? i1[0] : i0[0], cg ? i1[1] : i0[1], cb ? i1[2] : i0[2], c);
                    }
                    out[((std::size_t(b) * n + g) * n + r) * 3u + c] = v;
                }
            }
        }
    }
    return out;
}

std::vector<GradeLut> load_user_grade_luts(const std::filesystem::path &dir) {
    std::vector<GradeLut> out(kGradeRows);
    std::error_code ec;
    if (dir.empty() || !std::filesystem::is_directory(dir, ec)) return out;
    for (std::size_t row = 0; row < kGradeRows; ++row) {
        const auto path = dir / (std::string(grade_row_name(row)) + ".cube");
        if (!std::filesystem::is_regular_file(path, ec)) continue;
        std::ifstream file(path, std::ios::binary);
        std::ostringstream text;
        if (!file || !(text << file.rdbuf())) {
            std::fprintf(stderr, "[vk][grading] ignored %s: could not read it\n", path.string().c_str());
            continue;
        }
        if (auto lut = parse_cube_lut(text.str())) {
            out[row] = std::move(*lut);
            std::fprintf(stderr, "[vk][grading] using %s\n", path.string().c_str());
        } else {
            std::fprintf(stderr, "[vk][grading] ignored %s: not a 0..1 3D .cube LUT of size 2-65\n",
                         path.string().c_str());
        }
    }
    return out;
}

std::filesystem::path user_grade_dir() {
    const auto env = [](const char *name) -> std::filesystem::path {
        const char *v = std::getenv(name);
        return v != nullptr && v[0] != '\0' ? std::filesystem::path(v) : std::filesystem::path{};
    };
    // As the launcher's user_data_dir() (launcher/native/install/data_dir.cpp).
    std::filesystem::path data = env("MHF_DATA_DIR");
#if defined(_WIN32)
    if (data.empty() && !env("APPDATA").empty()) data = env("APPDATA") / "MHForever";
#else
    if (data.empty() && !env("XDG_DATA_HOME").empty()) data = env("XDG_DATA_HOME") / "MHForever";
    if (data.empty() && !env("HOME").empty()) data = env("HOME") / ".local" / "share" / "MHForever";
#endif
    return data.empty() ? data : data / "grading";
}

} // namespace mhf::psp::vk
