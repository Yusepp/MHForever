#pragma once

// The radial menu's sets, as the modern games have them: 4 sets of 8 slots, each holding something to do in a quest.
// The loadout panel edits them (its Radial tab) and the in-quest radial menu uses them. Saved next to the loadouts.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace mhf::mhfu {

enum class RadialKind : std::uint8_t {
    empty,
    item,    // an item id, used from the pouch
    combine, // a combination recipe
    ammo,    // an ammo or coating to load
    gesture, // a gesture or signal
};

struct RadialSlot {
    RadialKind kind = RadialKind::empty;
    std::uint16_t id = 0;

    [[nodiscard]] bool empty() const noexcept { return kind == RadialKind::empty; }
    bool operator==(const RadialSlot &) const = default;
};

inline constexpr std::size_t kRadialSets = 4u;
inline constexpr std::size_t kRadialSlots = 8u;
using RadialSet = std::array<RadialSlot, kRadialSlots>;
using RadialSets = std::array<RadialSet, kRadialSets>;

[[nodiscard]] std::size_t filled_slots(const RadialSet &set) noexcept;

// One line per filled slot, "set slot kind id" ("0 3 item 13"). Loading starts from empty sets; a missing file leaves
// them so, and a damaged line (hand-edited, cut short) is skipped.
[[nodiscard]] RadialSets load_radial_sets(const std::string &path);
void save_radial_sets(const std::string &path, const RadialSets &sets);

// The slot a stick points at, slot 0 at the top and the rest clockwise; none inside the deadzone (0..1). The stick's
// x is right-positive and its y down-positive, as ControllerState gives them.
[[nodiscard]] std::optional<std::size_t> radial_slot_at(float x, float y, float deadzone) noexcept;

} // namespace mhf::mhfu
