#pragma once

// What the radial menu's sets can hold, read from the game's own tables: which items can be used from the pouch, which
// are ammo or coatings, and the combination recipes (games/mhfu/regions/*/symbols.toml, mh_item_table and
// mh_combine_*). Each set holds one kind (radial_kind_of_set).

#include "psprecomp/guest_memory.hpp"
#include "radial_sets.hpp"

#include <cstdint>
#include <vector>

namespace mhf::mhfu {

// How an item is used, from bytes 0 and 1 of its 24-byte item table entry (checked over every item in all four
// executables): 0/1 a usable pouch item (potions, bombs, traps, tools), 2/2 bowgun ammo, 3 a bow coating; anything
// else (materials, books, account items) is not used from the pouch.
enum class ItemUse : std::uint8_t { none, usable, ammo, coating };

inline constexpr std::uint16_t kRadialItemIdLimit = 1261; // the game's own limit on pouch item ids

[[nodiscard]] ItemUse item_use(const psprecomp::GuestMemory &memory, std::uint32_t item_table, std::uint16_t id) noexcept;
// The most of an item the pouch holds in one slot (byte 3 of its entry); 0 when unknown.
[[nodiscard]] std::uint8_t item_stack_limit(const psprecomp::GuestMemory &memory, std::uint32_t item_table,
                                            std::uint16_t id) noexcept;
// Whether the item exists only in quests and is taken away at the end (bit 4 of byte 4 of its entry): the supply
// items, throwing knives, the Anti-Dragon Bomb. It is never in the box, so a set offers it without the hunter holding it.
[[nodiscard]] bool item_quest_only(const psprecomp::GuestMemory &memory, std::uint32_t item_table, std::uint16_t id) noexcept;
// Whether a set of that kind takes the item.
[[nodiscard]] bool radial_takes_item(RadialKind kind, ItemUse use) noexcept;

// A combination: items a and b (a the lower id) make `result`.
struct CombineRecipe {
    std::uint16_t a = 0, b = 0, result = 0;
};
inline constexpr std::size_t kCombineRecipeCount = 172;

// The recipes in the game's order (a RadialSlot of kind combine holds an index into it). Recipes are found through the
// per-item index; an entry past the table or out of order is left out. Empty when the tables are not in memory.
[[nodiscard]] std::vector<CombineRecipe> read_combine_recipes(const psprecomp::GuestMemory &memory, std::uint32_t index,
                                                              std::uint32_t recipes);

// The kind each set holds: 1 items, 2 combinations, 3 ammo and coatings, 4 gestures and signals.
[[nodiscard]] constexpr RadialKind radial_kind_of_set(std::size_t set) noexcept {
    constexpr RadialKind kinds[kRadialSets] = {RadialKind::item, RadialKind::combine, RadialKind::ammo, RadialKind::gesture};
    return set < kRadialSets ? kinds[set] : RadialKind::empty;
}

} // namespace mhf::mhfu
