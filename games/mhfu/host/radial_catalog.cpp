#include "radial_catalog.hpp"

namespace mhf::mhfu {

namespace {
constexpr std::uint32_t kItemStride = 24u, kRecipeStride = 10u;
} // namespace

ItemUse item_use(const psprecomp::GuestMemory &memory, std::uint32_t item_table, std::uint16_t id) noexcept {
    const std::uint32_t entry = item_table + static_cast<std::uint32_t>(id) * kItemStride;
    if (id == 0u || id >= kRadialItemIdLimit || !memory.contains(entry, 4u)) return ItemUse::none;
    const std::uint8_t group = memory.load8(entry), use = memory.load8(entry + 1u);
    if (group == 0u && use == 1u) return ItemUse::usable;
    if (group == 2u && use == 2u) return ItemUse::ammo;
    if (group == 3u) return ItemUse::coating;
    return ItemUse::none;
}

std::uint8_t item_stack_limit(const psprecomp::GuestMemory &memory, std::uint32_t item_table, std::uint16_t id) noexcept {
    const std::uint32_t entry = item_table + static_cast<std::uint32_t>(id) * kItemStride;
    if (id == 0u || id >= kRadialItemIdLimit || !memory.contains(entry, 4u)) return 0u;
    return memory.load8(entry + 3u);
}

bool item_quest_only(const psprecomp::GuestMemory &memory, std::uint32_t item_table, std::uint16_t id) noexcept {
    const std::uint32_t entry = item_table + static_cast<std::uint32_t>(id) * kItemStride;
    if (id == 0u || id >= kRadialItemIdLimit || !memory.contains(entry, 5u)) return false;
    return (memory.load8(entry + 4u) & 0x04u) != 0u;
}

bool radial_takes_item(RadialKind kind, ItemUse use) noexcept {
    switch (kind) {
    case RadialKind::item: return use == ItemUse::usable;
    case RadialKind::ammo: return use == ItemUse::ammo || use == ItemUse::coating;
    default: return false;
    }
}

std::vector<CombineRecipe> read_combine_recipes(const psprecomp::GuestMemory &memory, std::uint32_t index,
                                                std::uint32_t recipes) {
    std::vector<CombineRecipe> out(kCombineRecipeCount);
    std::vector<bool> found(kCombineRecipeCount, false);
    if (!memory.contains(index, 2u * kRadialItemIdLimit) || !memory.contains(recipes, kRecipeStride * kCombineRecipeCount))
        return {};
    for (std::uint16_t a = 1; a < kRadialItemIdLimit; ++a) {
        const std::uint32_t count = memory.load8(index + 2u * a), first = memory.load8(index + 2u * a + 1u);
        if (count == 0u || first + count > kCombineRecipeCount) continue;
        for (std::uint32_t i = first; i < first + count; ++i) {
            const std::uint32_t r = recipes + i * kRecipeStride;
            const std::uint16_t b = memory.load16(r), result = memory.load16(r + 2u);
            if (b <= a || b >= kRadialItemIdLimit || result == 0u || result >= kRadialItemIdLimit) continue;
            out[i] = {a, b, result};
            found[i] = true;
        }
    }
    std::vector<CombineRecipe> kept;
    kept.reserve(kCombineRecipeCount);
    for (std::size_t i = 0; i < kCombineRecipeCount; ++i) kept.push_back(found[i] ? out[i] : CombineRecipe{});
    return kept;
}

} // namespace mhf::mhfu
