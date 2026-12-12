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
