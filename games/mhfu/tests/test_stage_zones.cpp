#include "stage_zones.hpp"
#include "check.hpp"

int main() {
    std::array<bool, std::size(kShadowZoneNames)> seen{};
    for (std::uint16_t stage = 0; stage < 267; ++stage) {
        const int zone = stage_lighting_zone(stage);
        const bool empty = stage == 0 || stage == 86 || stage == 87 || (stage >= 131 && stage <= 137) ||
                           (stage >= 170 && stage <= 175) || (stage >= 180 && stage <= 183);
        MHF_CHECK((zone < 0) == empty);
        if (!empty) seen.at(zone) = true;
    }
    for (bool mapped : seen) MHF_CHECK(mapped);
    MHF_CHECK(stage_lighting_zone(267) == -1 && stage_lighting_zone(65535) == -1);
    auto name = [](std::uint16_t stage) { return std::string_view(kShadowZoneNames[stage_lighting_zone(stage)]); };
    MHF_CHECK(name(142) == "areas/hunting/desert/area7" && name(48) == name(142));
    MHF_CHECK(name(141) == "areas/hunting/desert/area2" && name(47) == name(141));
    MHF_CHECK(name(145) == "areas/hunting/desert/area5" && name(51) == name(145));
    MHF_CHECK(name(158) == "areas/hunting/swamp/area5");
    MHF_CHECK(name(117) == "areas/hunting/jungle/area8");
    MHF_CHECK(name(255) == "areas/hunting/great_forest/area8" && name(265) == name(255));
    MHF_CHECK(name(66) == "areas/pokke/house" && name(139) == "areas/pokke/village");
    MHF_CHECK(!is_pokke_stage(255) && is_pokke_stage(139) && is_pokke_stage(66) && is_pokke_stage(46));
}
