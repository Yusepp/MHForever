#include "lighting_zone.hpp"
#include "check.hpp"

int main() {
    mhf::psp::vk::LightingZoneSelector selector;
    int zone = -1;
    auto frame = [&](int stage, int mapped, int vote) {
        zone = selector.select(stage, mapped, vote, zone);
        return zone;
    };
    // Desert 7: long pans can give Area 4 a majority for seconds at a time.
    MHF_CHECK(frame(142, 13, -1) == 13);
    for (int i = 0; i < 180; ++i) MHF_CHECK(frame(142, 13, i < 120 ? 10 : 13) == 13);
    MHF_CHECK(frame(144, 12, 13) == 12);

    // Unmapped stage: disregard stale draws and interrupted votes on entry.
    MHF_CHECK(frame(51, -1, 12) == 12);
    MHF_CHECK(frame(51, -1, 36) == 12);
    MHF_CHECK(frame(51, -1, -1) == 12);
    for (int i = 0; i < 2; ++i) MHF_CHECK(frame(51, -1, 36) == 12);
    MHF_CHECK(frame(51, -1, 36) == 36);
    for (int i = 0; i < 90; ++i) MHF_CHECK(frame(51, -1, 37) == 36);
    for (int i = 0; i < 3; ++i) frame(52, -1, 37);
    MHF_CHECK(zone == 37);

    // Outside a quest the village and its interiors still follow texture changes.
    for (int i = 0; i < 3; ++i) frame(0, -1, 148);
    MHF_CHECK(zone == 148);
    for (int i = 0; i < 3; ++i) frame(0, -1, 146);
    MHF_CHECK(zone == 146);
}
