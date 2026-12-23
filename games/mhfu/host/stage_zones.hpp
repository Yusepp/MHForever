#pragma once

#include "shadow_zones.inc"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string_view>

// Both generated lists are sorted by renderer path. Resolve indices at build
// time and fail compilation if the texture pack's zone list gets out of sync.
inline constexpr auto kStageLightingZones = []() consteval {
    std::array<std::int16_t, 267> zones{};
    zones.fill(-1);
    std::size_t index = 0;
    auto assign = [&](std::string_view name, std::initializer_list<unsigned> stages) {
        if (index >= std::size(kShadowZoneNames) || name != kShadowZoneNames[index]) throw "Unknown lighting zone";
        for (auto stage : stages) {
            if (stage >= zones.size() || zones[stage] != -1) throw "Invalid or duplicate stage";
            zones[stage] = static_cast<std::int16_t>(index);
        }
        ++index;
    };
#include "stage_zones.inc"
    if (index != std::size(kShadowZoneNames)) throw "Missing lighting zone";
    return zones;
}();

inline constexpr int stage_lighting_zone(std::uint16_t stage) noexcept {
    return stage < kStageLightingZones.size() ? kStageLightingZones[stage] : -1;
}

inline constexpr bool is_pokke_stage(std::uint16_t stage) noexcept {
    const int zone = stage_lighting_zone(stage);
    return zone >= 0 && std::string_view(kShadowZoneNames[zone]).starts_with("areas/pokke/");
}

// The light in the cracks of mining spots (rgb): one colour for a whole map, its caves included.
inline constexpr std::array<float, 3> mining_glow(std::uint16_t stage) noexcept {
    const int zone = stage_lighting_zone(stage);
    const std::string_view name = zone >= 0 ? kShadowZoneNames[zone] : "";
    const auto in = [&](std::string_view map) { return name.find(map) != std::string_view::npos; };
    if (in("volcano") || in("battleground")) return {1.00f, 0.42f, 0.10f}; // molten
    if (in("snowy_mountains")) return {0.38f, 0.78f, 1.00f};               // ice
    if (in("desert")) return {1.00f, 0.74f, 0.28f};                        // amber
    if (in("jungle") || in("forest")) return {0.34f, 0.95f, 0.58f};        // emerald
    if (in("swamp")) return {0.70f, 0.44f, 1.00f};                         // amethyst
    return {0.62f, 0.84f, 1.00f};                                          // pale crystal (the tower)
}
static_assert(mining_glow(56) == mining_glow(50)); // the desert's cave and its open areas
