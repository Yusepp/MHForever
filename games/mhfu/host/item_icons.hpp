#pragma once

// Item icons as the game's menus draw them: the sprite and colour from the item's entry in the game's item table.

#include "gathering_game_art.hpp"
#include "overlay/painter.hpp"
#include "psprecomp/guest_memory.hpp"

#include <cstdint>
#include <optional>

namespace mhf::mhfu {

// From the item table (24 bytes per item id): +2 rarity, +5 icon, +6 icon colour.
struct ItemMeta {
    std::optional<std::uint8_t> icon_id;
    std::optional<std::uint8_t> icon_color;
    std::uint8_t rarity{0u};
};

[[nodiscard]] ItemMeta read_item_meta(const psprecomp::GuestMemory &memory, std::optional<std::uint32_t> item_table,
                                      std::uint16_t id) noexcept;
// The item's sprite (its own icon, else one for its kind), or null when the art isn't loaded.
[[nodiscard]] const LoadoutSprite *pick_item_icon(const LoadoutIcons &icons, std::uint16_t id,
                                                  std::optional<std::uint8_t> exact_icon_id) noexcept;
[[nodiscard]] mhf::overlay::Color item_tint(const ItemMeta &meta, std::uint16_t id) noexcept;
// Draws the item's icon at (x, y), `size` square; false when there is none.
bool draw_item_icon(mhf::overlay::Painter &painter, const LoadoutIcons &icons, const ItemMeta &meta, std::uint16_t id,
                    float x, float y, float size, float opacity = 1.0f);

} // namespace mhf::mhfu
