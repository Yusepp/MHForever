#pragma once

#include <cstdint>
#include <optional>
#include <span>

namespace mhf::mhfu {
// climb: ivy, a net or a ledge in reach of the game's own Circle climb (not a gathering target).
enum class GatheringKind { none, gather, mining, bugs, fishing, carve, supply_box, delivery_box, climb };

// High-tier MHFU tool/bait IDs used for virtual (tool-free) gathering.
constexpr std::uint16_t kMegaPickaxeId = 0x92;
constexpr std::uint16_t kMegaBugNetId = 0x96;
constexpr std::uint16_t kMegaFishingFlyId = 0x8F;

struct GatheringItem {
    std::uint16_t id{}, count{};
};
struct GatheringInput {
    std::uint32_t node_index = 0xffff;
    std::uint16_t node_type{};
    std::span<const GatheringItem> inventory;
    bool exhausted = false, carving = false, fishing = false, infinite_tools = false;
    bool supply_box = false, delivery_box = false, has_deliverable = false;
};
struct GatheringDecision {
    GatheringKind kind = GatheringKind::none;
    std::optional<std::uint16_t> tool_slot;
    std::uint16_t virtual_tool_id = 0;
    bool uses_virtual_tool = false;
    bool available = false;
};
GatheringDecision decide_gathering(const GatheringInput &input);

// The hunter on foot and free: group 0 (on foot) standing (0), walking (1) or running (0x1f).
[[nodiscard]] constexpr bool hunter_free_on_foot(std::uint8_t group, std::uint8_t action) noexcept {
    return group == 0u && (action == 0u || action == 1u || action == 0x1fu);
}

// The Start menu's gestures, numbered 1 to 12 as the menu lists them. The menu starts one by writing its number to the
// hunter's request byte, which the movement routine turns into the gesture's action; a wheel slot does the same, but
// only while the hunter is free on foot and no request is waiting.
inline constexpr std::uint8_t kGestureCount = 12;
[[nodiscard]] constexpr bool gesture_request_allowed(std::uint8_t gesture, std::uint8_t group, std::uint8_t action,
                                                     std::uint8_t pending) noexcept {
    return gesture >= 1u && gesture <= kGestureCount && hunter_free_on_foot(group, action) && pending == 0u;
}
} // namespace mhf::mhfu
