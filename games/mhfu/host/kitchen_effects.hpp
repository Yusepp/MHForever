#pragma once

#include "overlay/painter.hpp"

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace mhf::mhfu {

// MHFU Felyne Kitchen ingredient categories (7 types, order matches the game's food groupings).
enum class FoodGroup : std::uint8_t {
    Meat = 0,
    Bran = 1,
    Fish = 2,
    Fruit = 3,
    Veggie = 4,
    Milk = 5,
    Drink = 6,
    Count = 7,
};

[[nodiscard]] std::string_view food_group_name(FoodGroup group) noexcept;

// Maps a live MHFU Felyne Kitchen ingredient slot ID (0..15) for a given chef tier (1..5) to its FoodGroup.
// Returns FoodGroup::Meat for out-of-range IDs.
[[nodiscard]] FoodGroup food_group_for_ingredient(std::uint8_t chef_count, std::uint32_t ingredient_id) noexcept;

// Maps a live MHFU Felyne Chef skill ID to its English display name (empty string for 0 / none).
[[nodiscard]] std::string felyne_skill_name(std::uint8_t skill_id);

// Stat bonuses or penalties produced by combining two food categories at a given chef count (1..5).
struct MealEffects {
    std::int8_t hp = 0;          // -50..+50
    std::int8_t stamina = 0;     // -50..+50
    std::int8_t attack = 0;      // 0 = none, 3 = Atk Up (S), 5 = Atk Up (L)
    std::int8_t defense = 0;     // 0, 10, 15, 20
    std::int8_t fire_res = 0;
    std::int8_t water_res = 0;
    std::int8_t thunder_res = 0;
    std::int8_t ice_res = 0;
    std::int8_t dragon_res = 0;

    [[nodiscard]] bool has_effect() const noexcept;
    [[nodiscard]] bool has_penalty() const noexcept;
    [[nodiscard]] bool operator==(const MealEffects &) const = default;
};

// Symmetric lookup across all 5 Felyne Chef tiers (clamped to 1..5).
[[nodiscard]] MealEffects calc_meal_effects(std::uint8_t chef_count, FoodGroup a, FoodGroup b) noexcept;

// Live state for the MH Wilds-inspired left-side "Meal Effects" overlay panel.
struct KitchenOverlayState {
    bool active = false;
    bool has_ing2 = true;
    bool skills_loaded = false;
    std::uint8_t chef_count = 5u;
    FoodGroup ing1 = FoodGroup::Meat;
    FoodGroup ing2 = FoodGroup::Veggie;
    std::vector<std::string> skills{};
    std::uint64_t opened_at_us = 0u;
    std::uint64_t last_seen_us = 0u;

    void mark_open(std::uint64_t now_us, std::uint8_t chefs, FoodGroup a, FoodGroup b,
                   bool has_second = true) noexcept;
    void clear() noexcept;
    [[nodiscard]] bool visible(std::uint64_t now_us, std::uint64_t show_delay_us = 1000000u,
                               std::uint64_t timeout_us = 250000u) const noexcept;
};

// Draws the right-side "Meal Effects" card matching the MH Wilds layout in native MHFU styling.
void draw_meal_effects_panel(mhf::overlay::Painter &painter, const KitchenOverlayState &state, float screen_w,
                             float screen_h);

} // namespace mhf::mhfu
