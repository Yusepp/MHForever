#pragma once

#include "vulkan_effects.hpp"

#include <array>
#include <cstdint>

namespace mhf::psp {

// The graphics settings that trade speed for quality, each a ladder of levels (Off, Low, ... Ultra), and the presets
// built from them. Both are views of the Vulkan effect bits (vulkan_effects.hpp), which stay what launcher.json, the
// command line and the game's controls file carry: a level is a set of bits within its ladder's family, and settings
// whose family bits match no level show as Custom. The launcher's Graphics page and the game's Graphics tab both use
// these tables. The effects that are a matter of taste stay switches (kGraphicsEffects).

struct GraphicsLevel {
    const char *name;
    std::uint32_t bits;
    const char *help;
};

struct GraphicsLadder {
    const char *key; // the launcher's control id ("gs.<key>")
    const char *label;
    std::uint32_t family;
    int count;
    std::array<GraphicsLevel, 5> levels;
};

inline constexpr std::uint32_t kShadowLow = kVkEffectSunShadows;
inline constexpr std::uint32_t kShadowMedium = kShadowLow | kVkEffectContactShadows;
inline constexpr std::uint32_t kShadowHigh = kShadowMedium | kVkEffectSoftShadows;
inline constexpr std::uint32_t kShadowUltra = kShadowHigh | kVkEffectRayTracing;
inline constexpr std::uint32_t kAmbientLow = kVkEffectSpecular;
inline constexpr std::uint32_t kAmbientMedium = kAmbientLow | kVkEffectAo;
inline constexpr std::uint32_t kAmbientHigh = kAmbientMedium | kVkEffectSsgi;
inline constexpr std::uint32_t kAmbientUltra = kAmbientHigh | kVkEffectRtGi | kVkEffectRtGiContact;
inline constexpr std::uint32_t kFogLow = kVkEffectVolumetricFog;
inline constexpr std::uint32_t kFogHigh = kFogLow | kVkEffectFroxelFog;

inline constexpr GraphicsLadder kShadowLadder{
    "gfxShadows", "Shadows", kShadowUltra, 5,
    {{{"Off", 0u, "Only the game's own shadows."},
      {"Low", kShadowLow, "Sun shadows cast by monsters, hunters and terrain. Cost: light."},
      {"Medium", kShadowMedium, "Adds contact shadows that ground feet and props. Cost: light."},
      {"High", kShadowHigh,
       "2-cascade 32-bit CSM + PCSS (21 m crisp near, 105 m far). Cost: moderate."},
      {"Ultra", kShadowUltra,
       "Hardware ray-traced sun shadows (replaces shadow maps). Cost: heavy. Needs a ray-tracing GPU."}}}};

inline constexpr GraphicsLadder kAmbientLadder{
    "gfxAmbient", "Ambient & bounce light", kAmbientUltra, 5,
    {{{"Off", 0u, "The game's baked lighting only."},
      {"Low", kAmbientLow, "Sky and ground tint the ambient light in each area. Cost: light."},
      {"Medium", kAmbientMedium, "Adds ambient occlusion in creases and corners. Cost: light."},
      {"High", kAmbientHigh, "Adds coloured bounce light from nearby lit surfaces on screen. Cost: moderate."},
      {"Ultra", kAmbientUltra,
       "Ray-traced light bounced off the world around you, down to walls, ledges and monsters right beside a surface. "
       "Cost: heavy. Needs a ray-tracing GPU and sets Shadows to Ultra."}}}};

inline constexpr GraphicsLadder kFogLadder{
    "gfxFog", "Fog & atmosphere", kFogHigh, 3,
    {{{"Off", 0u, "No added fog."},
      {"Low", kFogLow, "Height fog, Swamp ground mist and distant haze. Cost: light."},
      {"High", kFogHigh, "A 3D fog volume with drifting banks, shadowed sun shafts and firelight glow. Cost: moderate."},
      {},
      {}}}};

inline constexpr std::array<const GraphicsLadder *, 3> kGraphicsLadders{&kShadowLadder, &kAmbientLadder, &kFogLadder};

// The level the mask's family bits match exactly, or -1 (Custom).
constexpr int ladder_level(const GraphicsLadder &ladder, std::uint32_t mask) {
    for (int i = 0; i < ladder.count; ++i) {
        if ((mask & ladder.family) == ladder.levels[static_cast<std::size_t>(i)].bits) return i;
    }
    return -1;
}

// The bits that follow from the others: ray-traced GI needs the ray-traced shadows' scene (without it, it is dropped),
// and the temporal filter runs whenever an effect it steadies does (it is no setting of its own).
constexpr std::uint32_t settle_vk_mask(std::uint32_t mask) {
    if ((mask & kVkEffectRayTracing) == 0u) mask &= ~(kVkEffectRtGi | kVkEffectRtGiContact);
    if ((mask & kVkEffectRtGi) == 0u) mask &= ~kVkEffectRtGiContact;
    constexpr std::uint32_t kTemporal = kVkEffectAo | kVkEffectContactShadows | kVkEffectSsgi | kVkEffectRtGiContact;
    mask = (mask & kTemporal) != 0u ? mask | kVkEffectTemporalFilter : mask & ~kVkEffectTemporalFilter;
    return mask & kVkEffectAll;
}

// The mask with one ladder at `level`; ambient Ultra brings Shadows to Ultra, whose ray tracing it needs.
constexpr std::uint32_t with_level(const GraphicsLadder &ladder, std::uint32_t mask, int level) {
    mask = (mask & ~ladder.family) | ladder.levels[static_cast<std::size_t>(level)].bits;
    if (&ladder == &kAmbientLadder && level == 4) mask = (mask & ~kShadowLadder.family) | kShadowUltra;
    return settle_vk_mask(mask);
}

struct GraphicsPreset {
    const char *name, *help;
    bool lighting;             // enhancedLighting: Original turns the Vulkan lighting off
    std::array<int, 3> levels; // per kGraphicsLadders
};

inline constexpr std::array<GraphicsPreset, 5> kGraphicsPresets{{
    {"Original", "The PSP's own look at a modern resolution: none of the added lighting or effects.", false, {0, 0, 0}},
    {"Low", "Sun shadows, area ambient tint and light fog: for integrated and older GPUs.", true, {1, 1, 1}},
    {"Medium", "Adds contact shadows and ambient occlusion.", true, {2, 2, 1}},
    {"High", "Adds soft, far-reaching shadows, bounce light and 3D fog.", true, {3, 3, 2}},
    {"Ultra", "Adds ray-traced shadows and ray-traced global illumination. Needs a ray-tracing GPU.", true, {4, 4, 2}},
}};
inline constexpr const char *kCustomPresetHelp =
    "A custom mix. Presets set Shadows, Ambient & bounce light and Fog; the effects below are yours.";

// The preset the settings match (an index into kGraphicsPresets), or kGraphicsPresets.size(): Custom.
constexpr int graphics_preset(bool lighting, std::uint32_t mask) {
    if (!lighting) return 0;
    for (std::size_t p = 1; p < kGraphicsPresets.size(); ++p) {
        bool match = true;
        for (std::size_t i = 0; i < kGraphicsLadders.size(); ++i) {
            match = match && ladder_level(*kGraphicsLadders[i], mask) == kGraphicsPresets[p].levels[i];
        }
        if (match) return static_cast<int>(p);
    }
    return static_cast<int>(kGraphicsPresets.size());
}

// The mask with a preset's levels; the effects outside the ladders keep their bits.
constexpr std::uint32_t with_preset(std::uint32_t mask, int preset) {
    const GraphicsPreset &p = kGraphicsPresets[static_cast<std::size_t>(preset)];
    if (!p.lighting) return mask;
    for (std::size_t i = 0; i < kGraphicsLadders.size(); ++i) mask = with_level(*kGraphicsLadders[i], mask, p.levels[i]);
    return mask;
}

// The defaults are the High preset, and every preset's mask is settled.
static_assert(graphics_preset(true, kVkEffectDefault) == 3 && settle_vk_mask(kVkEffectDefault) == kVkEffectDefault);
static_assert(graphics_preset(true, with_preset(kVkEffectDefault, 1)) == 1);
static_assert(graphics_preset(true, with_preset(kVkEffectDefault, 2)) == 2);
static_assert(graphics_preset(true, with_preset(kVkEffectDefault, 4)) == 4);
static_assert(ladder_level(kAmbientLadder, with_level(kShadowLadder, kVkEffectAll, 3)) == 3); // RT GI drops to High

// The effects that are a matter of taste: a switch each, in the order the Effects section shows them.
struct GraphicsEffect {
    const char *key;
    VulkanEffectBits bit;
    const char *label, *help;
};

inline constexpr GraphicsEffect kGraphicsEffects[] = {
    {"vkDynamicLights", kVkEffectDynamicLights, "Dynamic point lights",
     "Light from fireballs, campfires, combat hits and boss auras."},
    {"vkWaterReflections", kVkEffectWaterReflections, "Water waves & reflections",
     "Animated ripples for each area, depth tint and reflections on water."},
    {"vkWeather", kVkEffectWeather, "3D weather & rain ripples",
     "3D rain, snow, sandstorms and embers, with ripples in puddles."},
    {"vkSoftParticles", kVkEffectSoftParticles, "Soft 3D particles",
     "Smoke, snow, fire and monster breath fade into the surfaces they touch."},
    {"vkCombatVfx", kVkEffectCombatVfx, "3D combat hit VFX", "Blood arcs, critical slash flares and elemental bursts."},
    {"vkBloom", kVkEffectBloom, "Emissive bloom & shimmer", "Glow on fire, lava and lightning, with rising heat haze."},
    {"vkKillcamDof", kVkEffectKillcamDof, "Killcam depth of field", "Blurs the edges of the view in the monster killcam."},
    {"vkVignette", kVkEffectVignette, "Moody vignette", "Darker edges in caves, swamps, volcanoes and sieges."},
    {"vkColorGrading", kVkEffectColorGrading, "Biome colour grading",
     "A subtle colour grade for each area, blended as you move between them."},
    {"vkTessellation", kVkEffectTessellation, "Smooth character tessellation",
     "Rounds out low-poly silhouettes on monsters, hunters and armor on the GPU."},
};

inline constexpr GraphicsEffect kGraphicsPbr{"vkPbrMaterials", kVkEffectPbrMaterials, "PBR material maps",
                                             "Uses a texture pack's normal, roughness/metallic and emissive maps."};

} // namespace mhf::psp
