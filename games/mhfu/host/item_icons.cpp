#include "item_icons.hpp"

#include "mh_ui_style.hpp"

#include <algorithm>

namespace mhf::mhfu {
namespace {

// MHFU authentic ItemInfo::icon_color palette (0..10).
mhf::overlay::Color item_palette_color(std::uint8_t color_id) noexcept {
    switch (color_id) {
        case 0u: return {0.95f, 0.95f, 0.93f}; // White
        case 1u: return {0.95f, 0.35f, 0.35f}; // Red
        case 2u: return {0.36f, 0.88f, 0.44f}; // Green
        case 3u: return {0.38f, 0.64f, 0.98f}; // Blue
        case 4u: return {0.96f, 0.88f, 0.32f}; // Yellow
        case 5u: return {0.78f, 0.44f, 0.96f}; // Purple
        case 6u: return {0.42f, 0.84f, 0.96f}; // Sky Blue / Cyan
        case 7u: return {0.96f, 0.58f, 0.24f}; // Orange
        case 8u: return {0.96f, 0.46f, 0.78f}; // Pink / Magenta
        case 9u: return {0.68f, 0.68f, 0.68f}; // Gray
        case 10u: return {0.82f, 0.60f, 0.36f}; // Brown / Tan
        default: return {0.95f, 0.95f, 0.93f};
    }
}

// For items whose table entry gives no colour: by kind.
mhf::overlay::Color item_icon_tint(std::uint16_t id) noexcept {
    if (id >= 1u && id <= 5u) return {0.94f, 0.80f, 0.38f};   // Books of Combos: Gold
    if (id == 7u || id == 8u) return {0.38f, 0.88f, 0.46f};   // Potion / Mega Potion: Green
    if (id == 11u || id == 12u) return {0.96f, 0.86f, 0.34f}; // Max / Ancient Potion: Gold
    if (id == 13u || id == 15u || id == 21u) return {0.38f, 0.74f, 0.96f}; // Antidote / Cool Drink: Sky Blue
    if (id == 14u || id == 16u || id == 17u || id == 20u) return {0.95f, 0.38f, 0.38f}; // Hot Drink / Demondrug: Red
    if (id >= 7u && id <= 28u) return {0.46f, 0.86f, 0.56f};  // Other consumables: Green
    if (id == 64u) return {0.96f, 0.44f, 0.78f};              // Paintball: Magenta
    if (id >= 60u && id <= 76u) return {0.96f, 0.56f, 0.26f}; // Bombs: Orange
    if (id >= 77u && id <= 84u) return {0.94f, 0.84f, 0.36f}; // Traps: Yellow
    if (id == 135u || id == 867u) return {0.58f, 0.82f, 0.96f}; // Whetstone: Steel Blue
    if (id >= 136u && id <= 165u) return {0.68f, 0.84f, 0.96f}; // Gathering Tools: Light Blue
    if (id >= 85u && id <= 134u) return {0.90f, 0.68f, 0.38f};  // Ammo / Coatings: Amber
    return kMhWhite;
}

} // namespace

ItemMeta read_item_meta(const psprecomp::GuestMemory &memory, std::optional<std::uint32_t> item_table,
                        std::uint16_t id) noexcept {
    ItemMeta meta{};
    if (id == 0u || id >= 1500u || !item_table) return meta;
    constexpr std::uint32_t kItemStride = 24u;
    const std::uint32_t entry = *item_table + static_cast<std::uint32_t>(id) * kItemStride;
    if (!memory.contains(entry, 8u)) return meta;
    meta.rarity = std::min<std::uint8_t>(memory.load8(entry + 2u), 9u);
    const std::uint8_t ico = memory.load8(entry + 5u);
    if (ico < 55u) meta.icon_id = ico;
    meta.icon_color = memory.load8(entry + 6u);
    return meta;
}

const LoadoutSprite *pick_item_icon(const LoadoutIcons &icons, std::uint16_t id,
                                    std::optional<std::uint8_t> exact_icon_id) noexcept {
    if (exact_icon_id && *exact_icon_id < icons.item_sprites.size() && icons.item_sprites[*exact_icon_id].valid()) {
        return &icons.item_sprites[*exact_icon_id];
    }
    auto use = [](const LoadoutSprite &s) -> const LoadoutSprite * { return s.valid() ? &s : nullptr; };
    if (id >= 1u && id <= 5u) return use(icons.book);
    if (id >= 7u && id <= 28u) return use(icons.potion);
    if (id == 64u) return use(icons.paintball);
    if (id >= 60u && id <= 76u) return use(icons.bomb);
    if (id >= 77u && id <= 84u) return use(icons.trap);
    if (id == 135u || id == 867u) return use(icons.whetstone);
    if (id >= 136u && id <= 165u) return use(icons.pickaxe);
    if (id >= 85u && id <= 134u) return use(icons.ammo);
    return use(icons.pouch);
}

mhf::overlay::Color item_tint(const ItemMeta &meta, std::uint16_t id) noexcept {
    if (!meta.icon_color) return item_icon_tint(id);
    return *meta.icon_color == 0u && meta.rarity >= 3u ? rarity_color(meta.rarity) : item_palette_color(*meta.icon_color);
}

bool draw_item_icon(mhf::overlay::Painter &painter, const LoadoutIcons &icons, const ItemMeta &meta, std::uint16_t id,
                    float x, float y, float size, float opacity) {
    const LoadoutSprite *sprite = pick_item_icon(icons, id, meta.icon_id);
    if (sprite) draw_tinted_icon(painter, x, y, size, *sprite, item_tint(meta, id), opacity);
    return sprite != nullptr;
}

} // namespace mhf::mhfu
