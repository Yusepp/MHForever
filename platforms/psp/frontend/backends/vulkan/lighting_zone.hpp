#pragma once

namespace mhf::psp::vk {

// Texture visibility changes with the camera. Use it only to identify an
// unmapped stage on entry, or continuously outside quests (village, house...).
struct LightingZoneSelector {
    int stage = 0;
    int candidate = -1;
    int streak = 0;
    int locked = -1;

    int select(int next_stage, int mapped, int vote, int current) noexcept {
        if (stage != next_stage) {
            *this = {};
            stage = next_stage;
        }
        if (mapped >= 0) locked = mapped;
        if (locked >= 0) return locked;
        if (vote != candidate || vote < 0) {
            candidate = vote;
            streak = 0;
        }
        if (vote < 0) return current;
        if (streak < 3) ++streak;
        if (streak < 3) return current < 0 ? vote : current;
        if (stage != 0) locked = vote;
        return vote;
    }
};

} // namespace mhf::psp::vk
