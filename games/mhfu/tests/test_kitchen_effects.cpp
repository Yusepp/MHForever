#include "kitchen_effects.hpp"
#include "check.hpp"

#include <cstdint>

namespace {

using mhf::mhfu::FoodGroup;
using mhf::mhfu::KitchenOverlayState;
using mhf::mhfu::calc_meal_effects;

void test_symmetry_all_tiers() {
    for (std::uint8_t chefs = 1u; chefs <= 5u; ++chefs) {
        for (std::size_t i = 0u; i < static_cast<std::size_t>(FoodGroup::Count); ++i) {
            for (std::size_t j = 0u; j < static_cast<std::size_t>(FoodGroup::Count); ++j) {
                const auto a = static_cast<FoodGroup>(i);
                const auto b = static_cast<FoodGroup>(j);
                MHF_CHECK(calc_meal_effects(chefs, a, b) == calc_meal_effects(chefs, b, a));
            }
        }
    }
}

void test_signature_combos() {
    // 1 Chef
    {
        const auto fx = calc_meal_effects(1u, FoodGroup::Meat, FoodGroup::Meat);
        MHF_CHECK(fx.hp == 10 && fx.stamina == 0 && fx.attack == 0 && fx.defense == 0);
    }
    // 2 Chefs
    {
        const auto fx = calc_meal_effects(2u, FoodGroup::Meat, FoodGroup::Bran);
        MHF_CHECK(fx.defense == 15 && fx.hp == 0);
    }
    // 3 Chefs
    {
        const auto fx = calc_meal_effects(3u, FoodGroup::Meat, FoodGroup::Fruit);
        MHF_CHECK(fx.attack == 5 && fx.hp == 0);
    }
    // 4 Chefs
    {
        const auto fx = calc_meal_effects(4u, FoodGroup::Meat, FoodGroup::Milk);
        MHF_CHECK(fx.hp == 40 && !fx.has_penalty());
        const auto bad = calc_meal_effects(4u, FoodGroup::Meat, FoodGroup::Bran);
        MHF_CHECK(bad.stamina == -50 && bad.has_penalty());
    }
    // 5 Chefs
    {
        const auto max_hp_stm = calc_meal_effects(5u, FoodGroup::Milk, FoodGroup::Drink);
        MHF_CHECK(max_hp_stm.hp == 50 && max_hp_stm.stamina == 50);

        const auto meat_veg = calc_meal_effects(5u, FoodGroup::Meat, FoodGroup::Veggie);
        MHF_CHECK(meat_veg.hp == 40 && meat_veg.attack == 5);

        const auto bran_drink = calc_meal_effects(5u, FoodGroup::Bran, FoodGroup::Drink);
        MHF_CHECK(bran_drink.hp == 20 && bran_drink.water_res == 5);

        const auto bad_combo = calc_meal_effects(5u, FoodGroup::Meat, FoodGroup::Fruit);
        MHF_CHECK(bad_combo.hp == -40 && bad_combo.stamina == -25 && bad_combo.has_penalty());

        const auto none = calc_meal_effects(5u, FoodGroup::Fruit, FoodGroup::Fruit);
        MHF_CHECK(!none.has_effect());
    }
}

void test_chef_clamping_and_visibility() {
    MHF_CHECK(calc_meal_effects(0u, FoodGroup::Meat, FoodGroup::Meat) ==
              calc_meal_effects(1u, FoodGroup::Meat, FoodGroup::Meat));
    MHF_CHECK(calc_meal_effects(99u, FoodGroup::Milk, FoodGroup::Drink) ==
              calc_meal_effects(5u, FoodGroup::Milk, FoodGroup::Drink));

    KitchenOverlayState st{};
    MHF_CHECK(!st.visible(1000u));
    st.mark_open(1000u, 7u, FoodGroup::Meat, FoodGroup::Veggie);
    MHF_CHECK(st.chef_count == 5u);
    // Hidden during the 1 s materialize delay while Meal A / Meal B menus open.
    MHF_CHECK(!st.visible(1000u));
    MHF_CHECK(!st.visible(999999u));
    st.mark_open(1001000u, 3u, FoodGroup::Bran, FoodGroup::Fruit);
    MHF_CHECK(st.chef_count == 3u);
    MHF_CHECK(st.visible(1001000u));
    MHF_CHECK(st.visible(1250000u));
    MHF_CHECK(!st.visible(1251001u));
    st.clear();
    MHF_CHECK(!st.visible(2000000u));
}

void test_ingredient_mapping() {
    using mhf::mhfu::food_group_for_ingredient;
    // Verified live on ULJM05500-FUC with 3 chefs (screenshot 2026-12-25 20:22:31).
    MHF_CHECK(food_group_for_ingredient(3u, 0u) == FoodGroup::Meat);   // Juicy Rib Roast
    MHF_CHECK(food_group_for_ingredient(3u, 2u) == FoodGroup::Meat);   // Great Mutton
    MHF_CHECK(food_group_for_ingredient(3u, 7u) == FoodGroup::Fish);   // Curved Shrimp
    MHF_CHECK(food_group_for_ingredient(3u, 8u) == FoodGroup::Fish);   // Spiky Blowfish
    MHF_CHECK(food_group_for_ingredient(3u, 11u) == FoodGroup::Bran);  // Tasty Rice
    MHF_CHECK(food_group_for_ingredient(3u, 12u) == FoodGroup::Fruit); // Frozen Apples
    // Curved Shrimp + Tasty Rice at 3 chefs produces no stat change ("it tastes normal").
    MHF_CHECK(!calc_meal_effects(3u, food_group_for_ingredient(3u, 7u),
                                 food_group_for_ingredient(3u, 11u))
                   .has_effect());
    // Out-of-range guards.
    MHF_CHECK(food_group_for_ingredient(0u, 15u) == FoodGroup::Drink);
    MHF_CHECK(food_group_for_ingredient(9u, 15u) == FoodGroup::Drink);
    MHF_CHECK(food_group_for_ingredient(3u, 99u) == FoodGroup::Meat);
}

void test_felyne_skill_names() {
    using mhf::mhfu::felyne_skill_name;
    MHF_CHECK(felyne_skill_name(0u).empty());
    // Live-verified on ULJM05500-FUC (Graham, Hyoushi, Khan).
    MHF_CHECK(felyne_skill_name(0x1Au) == "Felyne Courage");
    MHF_CHECK(felyne_skill_name(0x04u) == "Felyne Culinary Arts");
    MHF_CHECK(felyne_skill_name(0x03u) == "Felyne Negotiations");
    MHF_CHECK(felyne_skill_name(0x15u) == "Felyne Heroics");
    MHF_CHECK(felyne_skill_name(0x0Du) == "Felyne Frugality");
    MHF_CHECK(felyne_skill_name(0x27u) == "Felyne Vine Climber");
    MHF_CHECK(felyne_skill_name(0x1Eu) == "Felyne Ballooner");
    MHF_CHECK(felyne_skill_name(0x25u) == "Felyne Kickboxer");
    MHF_CHECK(felyne_skill_name(0x0Eu) == "Felyne Charisma");
    MHF_CHECK(!felyne_skill_name(0x3Fu).empty());
}

} // namespace

int main() {
    test_symmetry_all_tiers();
    test_signature_combos();
    test_chef_clamping_and_visibility();
    test_ingredient_mapping();
    test_felyne_skill_names();
    return 0;
}
