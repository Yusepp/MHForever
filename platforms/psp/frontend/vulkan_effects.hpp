#pragma once

#include <cstdint>

namespace mhf::psp {

enum VulkanEffectBits : std::uint32_t {
    kVkEffectAo             = 1u << 0,
    kVkEffectContactShadows = 1u << 1,
    kVkEffectVolumetricFog  = 1u << 2,
    kVkEffectBloom          = 1u << 3,
    kVkEffectSsgi           = 1u << 4,
    kVkEffectSpecular       = 1u << 5,
    kVkEffectSoftParticles  = 1u << 6,
    kVkEffectFxaa           = 1u << 7,
    kVkEffectVignette       = 1u << 8,
    kVkEffectKillcamDof     = 1u << 9,
    kVkEffectSunShadows     = 1u << 10,
    kVkEffectDynamicLights  = 1u << 11,
    kVkEffectPbrMaterials   = 1u << 12,
    kVkEffectFroxelFog      = 1u << 13,
    kVkEffectRayTracing     = 1u << 14,
    kVkEffectWaterReflections = 1u << 15,
    kVkEffectWeather        = 1u << 16,
    kVkEffectCombatVfx      = 1u << 17,
    kVkEffectTemporalFilter = 1u << 18, // AO/contact/SSGI history accumulation (not TAA)
    kVkEffectComputeMask    = kVkEffectAo | kVkEffectContactShadows | kVkEffectVolumetricFog |
                              kVkEffectBloom | kVkEffectSsgi | kVkEffectSpecular |
                              kVkEffectFxaa | kVkEffectVignette | kVkEffectSunShadows |
                              kVkEffectDynamicLights | kVkEffectFroxelFog | kVkEffectRayTracing |
                              kVkEffectWaterReflections | kVkEffectWeather | kVkEffectCombatVfx |
                              kVkEffectTemporalFilter,
    kVkEffectDefault        = 0x3BFFFu, // all ON except opt-in Ultra Ray Tracing and the temporal filter (until its look check)
    kVkEffectAll            = 0x7FFFFu,
};

// These keys travel from launcher.json to --vulkan-effects-mask and back through the game's controls file.
struct VulkanEffectSetting {
    const char *key;
    VulkanEffectBits bit;
};

inline constexpr VulkanEffectSetting kVulkanEffectSettings[] = {
    {"vkAo", kVkEffectAo},
    {"vkContactShadows", kVkEffectContactShadows},
    {"vkVolumetricFog", kVkEffectVolumetricFog},
    {"vkBloom", kVkEffectBloom},
    {"vkSsgi", kVkEffectSsgi},
    {"vkSpecular", kVkEffectSpecular},
    {"vkSoftParticles", kVkEffectSoftParticles},
    {"vkFxaa", kVkEffectFxaa},
    {"vkVignette", kVkEffectVignette},
    {"vkKillcamDof", kVkEffectKillcamDof},
    {"vkSunShadows", kVkEffectSunShadows},
    {"vkDynamicLights", kVkEffectDynamicLights},
    {"vkPbrMaterials", kVkEffectPbrMaterials},
    {"vkFroxelFog", kVkEffectFroxelFog},
    {"vkRayTracing", kVkEffectRayTracing},
    {"vkWaterReflections", kVkEffectWaterReflections},
    {"vkWeather", kVkEffectWeather},
    {"vkCombatVfx", kVkEffectCombatVfx},
    {"vkTemporalFilter", kVkEffectTemporalFilter},
};

} // namespace mhf::psp
