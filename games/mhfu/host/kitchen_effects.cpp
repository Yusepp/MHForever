#include "kitchen_effects.hpp"
#include "mh_ui_style.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdio>
#include <string>

namespace mhf::mhfu {
namespace {

using mhf::overlay::Color;
using mhf::overlay::Painter;

constexpr std::size_t kGroupCount = static_cast<std::size_t>(FoodGroup::Count);

struct MealRule {
    std::uint8_t chefs;
    FoodGroup a;
    FoodGroup b;
    MealEffects fx;
};

// Helper to construct MealEffects concisely.
consteval MealEffects make_fx(std::int8_t hp = 0, std::int8_t stm = 0, std::int8_t atk = 0, std::int8_t def = 0,
                              std::int8_t fir = 0, std::int8_t wtr = 0, std::int8_t thn = 0, std::int8_t ice = 0,
                              std::int8_t drg = 0) noexcept {
    return MealEffects{hp, stm, atk, def, fir, wtr, thn, ice, drg};
}

// Verified MHFU Felyne Kitchen combination table across 1..5 active chefs (order-independent).
// Pairs not listed for a given chef tier produce no stat change.
constexpr std::array<MealRule, 85> kMealRules = {{
    // 1 Chef
    {1, FoodGroup::Meat,   FoodGroup::Meat,   make_fx(/*hp=*/10)},
    {1, FoodGroup::Meat,   FoodGroup::Bran,   make_fx(/*hp=*/10)},
    {1, FoodGroup::Meat,   FoodGroup::Veggie, make_fx(0, /*stm=*/25)},
    {1, FoodGroup::Meat,   FoodGroup::Drink,  make_fx(0, 0, /*atk=*/3)},
    {1, FoodGroup::Bran,   FoodGroup::Bran,   make_fx(0, /*stm=*/25)},
    {1, FoodGroup::Bran,   FoodGroup::Fish,   make_fx(/*hp=*/10)},
    {1, FoodGroup::Bran,   FoodGroup::Fruit,  make_fx(0, 0, 0, 0, 0, 0, 0, /*ice=*/3)},
    {1, FoodGroup::Fish,   FoodGroup::Fish,   make_fx(0, 0, /*atk=*/3)},
    {1, FoodGroup::Fish,   FoodGroup::Veggie, make_fx(0, /*stm=*/25)},
    {1, FoodGroup::Fish,   FoodGroup::Drink,  make_fx(0, 0, 0, /*def=*/10)},
    {1, FoodGroup::Fruit,  FoodGroup::Veggie, make_fx(/*hp=*/20)},
    {1, FoodGroup::Fruit,  FoodGroup::Milk,   make_fx(0, /*stm=*/25)},
    {1, FoodGroup::Veggie, FoodGroup::Veggie, make_fx(0, 0, 0, /*def=*/10)},

    // 2 Chefs
    {2, FoodGroup::Meat,   FoodGroup::Meat,   make_fx(/*hp=*/20)},
    {2, FoodGroup::Meat,   FoodGroup::Bran,   make_fx(0, 0, 0, /*def=*/15)},
    {2, FoodGroup::Meat,   FoodGroup::Fruit,  make_fx(0, 0, 0, 0, /*fir=*/3)},
    {2, FoodGroup::Meat,   FoodGroup::Drink,  make_fx(/*hp=*/10)},
    {2, FoodGroup::Bran,   FoodGroup::Bran,   make_fx(0, /*stm=*/25)},
    {2, FoodGroup::Bran,   FoodGroup::Fish,   make_fx(/*hp=*/20)},
    {2, FoodGroup::Bran,   FoodGroup::Veggie, make_fx(0, 0, /*atk=*/3)},
    {2, FoodGroup::Bran,   FoodGroup::Drink,  make_fx(/*hp=*/10, 0, 0, 0, 0, 0, /*thn=*/3)},
    {2, FoodGroup::Fish,   FoodGroup::Fish,   make_fx(0, 0, /*atk=*/3)},
    {2, FoodGroup::Fish,   FoodGroup::Drink,  make_fx(0, /*stm=*/25)},
    {2, FoodGroup::Fruit,  FoodGroup::Veggie, make_fx(/*hp=*/10, 0, 0, /*def=*/10)},
    {2, FoodGroup::Fruit,  FoodGroup::Milk,   make_fx(0, 0, 0, 0, 0, /*wtr=*/3)},
    {2, FoodGroup::Veggie, FoodGroup::Veggie, make_fx(0, 0, 0, /*def=*/10)},
    {2, FoodGroup::Veggie, FoodGroup::Drink,  make_fx(0, /*stm=*/25)},
    {2, FoodGroup::Milk,   FoodGroup::Milk,   make_fx(0, /*stm=*/25, /*atk=*/3)},
    {2, FoodGroup::Milk,   FoodGroup::Drink,  make_fx(0, 0, 0, 0, 0, 0, 0, /*ice=*/3)},

    // 3 Chefs
    {3, FoodGroup::Meat,   FoodGroup::Meat,   make_fx(/*hp=*/20)},
    {3, FoodGroup::Meat,   FoodGroup::Fish,   make_fx(0, 0, 0, 0, 0, 0, /*thn=*/3)},
    {3, FoodGroup::Meat,   FoodGroup::Fruit,  make_fx(0, 0, /*atk=*/5)},
    {3, FoodGroup::Meat,   FoodGroup::Veggie, make_fx(/*hp=*/10, 0, /*atk=*/3)},
    {3, FoodGroup::Bran,   FoodGroup::Bran,   make_fx(0, /*stm=*/25)},
    {3, FoodGroup::Bran,   FoodGroup::Veggie, make_fx(0, /*stm=*/50)},
    {3, FoodGroup::Bran,   FoodGroup::Milk,   make_fx(0, /*stm=*/25, 0, /*def=*/10)},
    {3, FoodGroup::Bran,   FoodGroup::Drink,  make_fx(0, 0, 0, /*def=*/15, 0, /*wtr=*/3)},
    {3, FoodGroup::Fish,   FoodGroup::Fish,   make_fx(0, 0, /*atk=*/3)},
    {3, FoodGroup::Fish,   FoodGroup::Fruit,  make_fx(0, /*stm=*/25, 0, 0, /*fir=*/3)},
    {3, FoodGroup::Fish,   FoodGroup::Milk,   make_fx(/*hp=*/30)},
    {3, FoodGroup::Fruit,  FoodGroup::Drink,  make_fx(0, 0, /*atk=*/3)},
    {3, FoodGroup::Veggie, FoodGroup::Veggie, make_fx(0, 0, 0, /*def=*/10)},
    {3, FoodGroup::Veggie, FoodGroup::Milk,   make_fx(/*hp=*/10, 0, 0, /*def=*/15)},
    {3, FoodGroup::Milk,   FoodGroup::Milk,   make_fx(/*hp=*/20, 0, 0, 0, 0, 0, 0, /*ice=*/3)},

    // 4 Chefs
    {4, FoodGroup::Meat,   FoodGroup::Meat,   make_fx(/*hp=*/30)},
    {4, FoodGroup::Meat,   FoodGroup::Bran,   make_fx(0, /*stm=*/-50)},
    {4, FoodGroup::Meat,   FoodGroup::Fish,   make_fx(0, /*stm=*/25, 0, 0, 0, /*wtr=*/5)},
    {4, FoodGroup::Meat,   FoodGroup::Fruit,  make_fx(0, 0, /*atk=*/3, 0, /*fir=*/5)},
    {4, FoodGroup::Meat,   FoodGroup::Milk,   make_fx(/*hp=*/40)},
    {4, FoodGroup::Meat,   FoodGroup::Drink,  make_fx(0, 0, 0, /*def=*/10, 0, 0, 0, /*ice=*/5)},
    {4, FoodGroup::Bran,   FoodGroup::Bran,   make_fx(0, /*stm=*/50)},
    {4, FoodGroup::Bran,   FoodGroup::Veggie, make_fx(0, /*stm=*/25, /*atk=*/3)},
    {4, FoodGroup::Bran,   FoodGroup::Milk,   make_fx(/*hp=*/30, 0, /*atk=*/3)},
    {4, FoodGroup::Fish,   FoodGroup::Fish,   make_fx(0, 0, /*atk=*/5)},
    {4, FoodGroup::Fish,   FoodGroup::Fruit,  make_fx(0, 0, 0, /*def=*/20)},
    {4, FoodGroup::Fish,   FoodGroup::Veggie, make_fx(/*hp=*/20, 0, 0, 0, 0, 0, 0, 0, /*drg=*/3)},
    {4, FoodGroup::Fish,   FoodGroup::Milk,   make_fx(0, 0, 0, /*def=*/10, 0, 0, /*thn=*/5)},
    {4, FoodGroup::Fruit,  FoodGroup::Fruit,  make_fx(/*hp=*/10, 0, /*atk=*/5)},
    {4, FoodGroup::Fruit,  FoodGroup::Veggie, make_fx(0, /*stm=*/50)},
    {4, FoodGroup::Fruit,  FoodGroup::Drink,  make_fx(/*hp=*/20, 0, 0, /*def=*/15)},
    {4, FoodGroup::Veggie, FoodGroup::Veggie, make_fx(0, 0, 0, /*def=*/15)},
    {4, FoodGroup::Veggie, FoodGroup::Drink,  make_fx(/*hp=*/40)},
    {4, FoodGroup::Milk,   FoodGroup::Drink,  make_fx(/*hp=*/20, /*stm=*/25)},

    // 5 Chefs
    {5, FoodGroup::Meat,   FoodGroup::Meat,   make_fx(/*hp=*/30)},
    {5, FoodGroup::Meat,   FoodGroup::Fish,   make_fx(/*hp=*/20, /*stm=*/50)},
    {5, FoodGroup::Meat,   FoodGroup::Fruit,  make_fx(/*hp=*/-40, /*stm=*/-25)},
    {5, FoodGroup::Meat,   FoodGroup::Veggie, make_fx(/*hp=*/40, 0, /*atk=*/5)},
    {5, FoodGroup::Meat,   FoodGroup::Milk,   make_fx(0, /*stm=*/25, 0, /*def=*/15)},
    {5, FoodGroup::Meat,   FoodGroup::Drink,  make_fx(0, 0, /*atk=*/3, 0, /*fir=*/5)},
    {5, FoodGroup::Bran,   FoodGroup::Bran,   make_fx(0, /*stm=*/50)},
    {5, FoodGroup::Bran,   FoodGroup::Fish,   make_fx(/*hp=*/40, 0, 0, /*def=*/20)},
    {5, FoodGroup::Bran,   FoodGroup::Fruit,  make_fx(/*hp=*/30, /*stm=*/25)},
    {5, FoodGroup::Bran,   FoodGroup::Veggie, make_fx(0, /*stm=*/25, /*atk=*/3)},
    {5, FoodGroup::Bran,   FoodGroup::Milk,   make_fx(/*hp=*/-50)},
    {5, FoodGroup::Bran,   FoodGroup::Drink,  make_fx(/*hp=*/20, 0, 0, 0, 0, /*wtr=*/5)},
    {5, FoodGroup::Fish,   FoodGroup::Fish,   make_fx(0, 0, /*atk=*/5)},
    {5, FoodGroup::Fish,   FoodGroup::Fruit,  make_fx(0, /*stm=*/50, 0, /*def=*/10)},
    {5, FoodGroup::Fish,   FoodGroup::Veggie, make_fx(0, 0, 0, /*def=*/10, 0, 0, 0, /*ice=*/5)},
    {5, FoodGroup::Fruit,  FoodGroup::Milk,   make_fx(/*hp=*/50, 0, 0, 0, 0, 0, 0, 0, /*drg=*/5)},
    {5, FoodGroup::Fruit,  FoodGroup::Drink,  make_fx(0, 0, /*atk=*/3, 0, 0, 0, /*thn=*/5)},
    {5, FoodGroup::Veggie, FoodGroup::Veggie, make_fx(0, 0, 0, /*def=*/15)},
    {5, FoodGroup::Veggie, FoodGroup::Milk,   make_fx(0, /*stm=*/25, 0, /*def=*/20)},
    {5, FoodGroup::Veggie, FoodGroup::Drink,  make_fx(0, /*stm=*/-50)},
    {5, FoodGroup::Milk,   FoodGroup::Drink,  make_fx(/*hp=*/50, /*stm=*/50)},
}};

// Draws a crisp rotated diamond pip matching MH Wilds' status effect icons.
void draw_diamond(Painter &painter, float cx, float cy, float half, Color fill) {
    const int steps = std::max(3, static_cast<int>(std::round(half * 2.0f)));
    const float dy = (half * 2.0f) / static_cast<float>(steps * 2);
    for (int i = -steps; i <= steps; ++i) {
        const float t = static_cast<float>(std::abs(i)) / static_cast<float>(steps);
        const float w = std::max(0.8f, half * 2.0f * (1.0f - t));
        painter.rect(cx - w * 0.5f, cy + static_cast<float>(i) * dy, w, dy + 0.35f, fill, 0.96f);
    }
}

void draw_stat_row(Painter &painter, float x, float y, float w, float h, float fs, const std::string &label,
                   const std::string &value, Color icon_col, bool highlight, bool penalty) {
    if (highlight) {
        const Color row_bg = penalty ? kMhErrBg : Color{0.180f, 0.340f, 0.130f};
        painter.rect(x, y, w, h, row_bg, 0.62f);
        painter.rect(x, y, 1.4f, h, penalty ? kMhErrText : kMhArrowGreen, 0.85f);
    }
    const float cy = y + h * 0.5f;
    const float baseline = y + (h + fs * 0.72f) * 0.5f;
    draw_diamond(painter, x + h * 0.44f, cy, h * 0.24f, icon_col);
    painter.text(x + h * 0.92f, baseline, label, fs, penalty ? kMhErrText : kMhWhite);
    const float vw = painter.measure(value, fs);
    const Color val_col = penalty ? kMhErrText : (highlight ? kMhOkText : kMhWhite);
    painter.text(x + w - vw - h * 0.34f, baseline, value, fs, val_col);
}

std::string signed_str(std::int8_t v, const char *suffix = "") {
    char buf[32];
    if (v >= 0) {
        std::snprintf(buf, sizeof(buf), "+ %d%s", static_cast<int>(v), suffix);
    } else {
        std::snprintf(buf, sizeof(buf), "- %d%s", static_cast<int>(-v), suffix);
    }
    return buf;
}

} // namespace

// Per-tier (1..5 chefs) ingredient ID -> FoodGroup tables (16 ingredients per tier, ordered
// Meat, Veggie, Fish, Bran, Fruit, Milk, Drink).
// Tier 3 verified live on ULJM05500-FUC: 0=Juicy Rib Roast (Meat), 2=Great Mutton (Meat),
// 7=Curved Shrimp (Fish), 8=Spiky Blowfish (Fish), 11=Tasty Rice (Bran), 12=Frozen Apples (Fruit).
constexpr std::array<std::array<FoodGroup, 16>, 5> kTierIngredientGroups = {{
    // 1 Chef: Meat(3) Veggie(3) Fish(3) Bran(3) Fruit(1) Milk(2) Drink(1)
    {FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Veggie, FoodGroup::Veggie, FoodGroup::Veggie,
     FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Bran, FoodGroup::Bran, FoodGroup::Bran,
     FoodGroup::Fruit, FoodGroup::Milk, FoodGroup::Milk, FoodGroup::Drink},
    // 2 Chefs: Meat(3) Veggie(4) Fish(2) Bran(2) Fruit(2) Milk(2) Drink(1)
    {FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Veggie, FoodGroup::Veggie, FoodGroup::Veggie,
     FoodGroup::Veggie, FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Bran, FoodGroup::Bran, FoodGroup::Fruit,
     FoodGroup::Fruit, FoodGroup::Milk, FoodGroup::Milk, FoodGroup::Drink},
    // 3 Chefs: Meat(3) Veggie(3) Fish(3) Bran(3) Fruit(1) Milk(2) Drink(1)
    {FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Veggie, FoodGroup::Veggie, FoodGroup::Veggie,
     FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Bran, FoodGroup::Bran, FoodGroup::Bran,
     FoodGroup::Fruit, FoodGroup::Milk, FoodGroup::Milk, FoodGroup::Drink},
    // 4 Chefs: Meat(3) Veggie(2) Fish(3) Bran(3) Fruit(2) Milk(2) Drink(1)
    {FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Veggie, FoodGroup::Veggie, FoodGroup::Fish,
     FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Bran, FoodGroup::Bran, FoodGroup::Bran, FoodGroup::Fruit,
     FoodGroup::Fruit, FoodGroup::Milk, FoodGroup::Milk, FoodGroup::Drink},
    // 5 Chefs: Meat(4) Veggie(3) Fish(3) Bran(3) Fruit(1) Milk(1) Drink(1)
    {FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Meat, FoodGroup::Veggie, FoodGroup::Veggie,
     FoodGroup::Veggie, FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Fish, FoodGroup::Bran, FoodGroup::Bran,
     FoodGroup::Bran, FoodGroup::Fruit, FoodGroup::Milk, FoodGroup::Drink},
}};

FoodGroup food_group_for_ingredient(std::uint8_t chef_count, std::uint32_t ingredient_id) noexcept {
    const std::size_t tier = static_cast<std::size_t>(std::clamp<std::uint8_t>(chef_count, 1u, 5u) - 1u);
    if (ingredient_id >= 16u) return FoodGroup::Meat;
    return kTierIngredientGroups[tier][ingredient_id];
}

std::string felyne_skill_name(std::uint8_t skill_id) {
    if (skill_id == 0u) return {};
    switch (skill_id) {
    // Live-verified on ULJM05500-FUC (GameSys + 0x69703 + slot * 0x70, 3 skills per chef):
    case 0x03u: return "Felyne Negotiations";
    case 0x04u: return "Felyne Culinary Arts";
    case 0x0Du: return "Felyne Frugality";
    case 0x0Eu: return "Felyne Charisma";
    case 0x15u: return "Felyne Heroics";
    case 0x1Au: return "Felyne Courage";
    case 0x1Eu: return "Felyne Ballooner";
    case 0x25u: return "Felyne Kickboxer";
    case 0x27u: return "Felyne Vine Climber";
    default: {
        char buf[24];
        std::snprintf(buf, sizeof(buf), "Felyne Skill #%02X", static_cast<unsigned>(skill_id));
        return buf;
    }
    }
}

std::string_view food_group_name(FoodGroup group) noexcept {
    switch (group) {
    case FoodGroup::Meat:   return "Meat";
    case FoodGroup::Bran:   return "Bran";
    case FoodGroup::Fish:   return "Fish";
    case FoodGroup::Fruit:  return "Fruit";
    case FoodGroup::Veggie: return "Veggie";
    case FoodGroup::Milk:   return "Milk";
    case FoodGroup::Drink:  return "Drink";
    case FoodGroup::Count:  break;
    }
    return "Unknown";
}

bool MealEffects::has_effect() const noexcept {
    return hp != 0 || stamina != 0 || attack != 0 || defense != 0 || fire_res != 0 || water_res != 0 ||
           thunder_res != 0 || ice_res != 0 || dragon_res != 0;
}

bool MealEffects::has_penalty() const noexcept {
    return hp < 0 || stamina < 0 || attack < 0 || defense < 0 || fire_res < 0 || water_res < 0 || thunder_res < 0 ||
           ice_res < 0 || dragon_res < 0;
}

MealEffects calc_meal_effects(std::uint8_t chef_count, FoodGroup a, FoodGroup b) noexcept {
    const std::uint8_t chefs = std::clamp<std::uint8_t>(chef_count, 1u, 5u);
    if (static_cast<std::size_t>(a) >= kGroupCount || static_cast<std::size_t>(b) >= kGroupCount) {
        return {};
    }
    for (const auto &rule : kMealRules) {
        if (rule.chefs == chefs && ((rule.a == a && rule.b == b) || (rule.a == b && rule.b == a))) {
            return rule.fx;
        }
    }
    return {};
}

void KitchenOverlayState::mark_open(std::uint64_t now_us, std::uint8_t chefs, FoodGroup a, FoodGroup b,
                                    bool has_second) noexcept {
    if (!active) {
        opened_at_us = now_us;
    }
    active = true;
    has_ing2 = has_second;
    chef_count = std::clamp<std::uint8_t>(chefs, 1u, 5u);
    ing1 = a;
    ing2 = b;
    last_seen_us = now_us;
}

void KitchenOverlayState::clear() noexcept {
    active = false;
    has_ing2 = true;
    skills_loaded = false;
    skills.clear();
    opened_at_us = 0u;
    last_seen_us = 0u;
}

bool KitchenOverlayState::visible(std::uint64_t now_us, std::uint64_t show_delay_us,
                                  std::uint64_t timeout_us) const noexcept {
    if (!active) return false;
    if (now_us < last_seen_us || (now_us - last_seen_us) > timeout_us) return false;
    if (now_us < opened_at_us || (now_us - opened_at_us) < show_delay_us) return false;
    return true;
}

void draw_meal_effects_panel(Painter &painter, const KitchenOverlayState &state, float screen_w, float screen_h) {
    if (!state.active || screen_w < 160.0f || screen_h < 120.0f) return;

    // Scales cleanly whether caller uses PSP logical coordinates (480x272) or pixel dimensions (e.g. 1280x720).
    // Placed on the open left side aligned with native "Meal A" and "Today's Meals" boxes so nothing overlaps.
    const float s = std::clamp(screen_h / 272.0f, 0.75f, 6.0f);
    const float pw = 132.0f * s;
    const float px = 8.0f * s;
    const float py = 38.0f * s;
    const float pad = 6.0f * s;
    const float inner_w = pw - pad * 2.0f;

    const float fs_title = 9.0f * s;
    const float fs_sec = 6.5f * s;
    const float fs_row = 7.0f * s;
    const float row_h = 11.5f * s;
    const float header_h = 16.0f * s;

    const MealEffects fx = state.has_ing2 ? calc_meal_effects(state.chef_count, state.ing1, state.ing2) : MealEffects{};

    // Count visible status rows to size the card tightly around its content.
    std::size_t stat_rows = 0u;
    if (fx.hp != 0) ++stat_rows;
    if (fx.stamina != 0) ++stat_rows;
    if (fx.attack != 0) ++stat_rows;
    if (fx.defense != 0) ++stat_rows;
    if (fx.fire_res != 0) ++stat_rows;
    if (fx.water_res != 0) ++stat_rows;
    if (fx.thunder_res != 0) ++stat_rows;
    if (fx.ice_res != 0) ++stat_rows;
    if (fx.dragon_res != 0) ++stat_rows;
    if (stat_rows == 0u) stat_rows = 1u;

    const std::size_t skill_rows = state.skills.empty() ? 1u : std::min<std::size_t>(state.skills.size(), 9u);
    const float skill_step = (skill_rows > 4u) ? (row_h - 2.2f * s) : (row_h - 1.0f * s);
    const float ph = header_h + 6.0f * s + 22.0f * s + 13.0f * s + static_cast<float>(stat_rows) * (row_h + 1.0f * s) +
                     14.0f * s + static_cast<float>(skill_rows) * skill_step + 8.0f * s;

    draw_mh_window(painter, px, py, pw, ph, 0.90f);
    draw_mh_ribbon(painter, px + 1.5f * s, py + 1.5f * s, pw - 3.0f * s, header_h);
    painter.text(px + pad, py + 1.5f * s + (header_h + fs_title * 0.72f) * 0.5f, "Meal Effects", fs_title,
                 kMhHeaderYellow, 1.0f, true);

    float y = py + header_h + 6.0f * s;

    // Kitchen level / chef count + selected food category pair.
    char chefs_buf[32];
    std::snprintf(chefs_buf, sizeof(chefs_buf), "%u Chef%s", state.chef_count, state.chef_count == 1u ? "" : "s");
    painter.text(px + pad, y + fs_sec, "Kitchen Level", fs_sec, kMhBrassLight);
    const float cw = painter.measure(chefs_buf, fs_row);
    painter.text(px + pw - pad - cw, y + fs_sec, chefs_buf, fs_row, kMhWhite);
    y += 10.0f * s;

    std::string pair = state.has_ing2
                           ? (std::string(food_group_name(state.ing1)) + " + " + std::string(food_group_name(state.ing2)))
                           : (std::string(food_group_name(state.ing1)) + " + ...");
    painter.text(px + pad, y + fs_row, pair, fs_row, kMhWhite);
    // Five chef star pips on the right.
    for (int i = 0; i < 5; ++i) {
        const float pip_x = px + pw - pad - static_cast<float>(5 - i) * 5.2f * s + 2.0f * s;
        const bool lit = i < static_cast<int>(state.chef_count);
        draw_diamond(painter, pip_x, y + fs_row * 0.62f, 1.9f * s, lit ? kMhHeaderYellow : Color{0.28f, 0.25f, 0.20f});
    }
    y += 11.5f * s;

    // Subtle brass divider rule.
    painter.rect(px + pad, y, inner_w, 0.6f * s, kMhBrassDark, 0.72f);
    y += 3.5f * s;

    // Status Effects section (matching MH Wilds reference layout).
    painter.text(px + pad, y + fs_sec, "Status Effects", fs_sec, kMhBrassLight);
    y += 9.5f * s;

    const Color kColHp{0.340f, 0.880f, 0.340f};
    const Color kColStm{0.940f, 0.780f, 0.240f};
    const Color kColAtk{0.950f, 0.480f, 0.280f};
    const Color kColDef{0.680f, 0.820f, 0.420f};
    const Color kColFir{0.950f, 0.340f, 0.200f};
    const Color kColWtr{0.320f, 0.680f, 0.960f};
    const Color kColThn{0.960f, 0.880f, 0.240f};
    const Color kColIce{0.580f, 0.880f, 0.960f};
    const Color kColDrg{0.720f, 0.440f, 0.920f};

    bool any_drawn = false;
    auto emit_row = [&](const std::string &label, const std::string &val, Color col, bool highlight, bool penalty) {
        draw_stat_row(painter, px + pad, y, inner_w, row_h, fs_row, label, val, col, highlight, penalty);
        y += row_h + 1.0f * s;
        any_drawn = true;
    };

    if (fx.hp != 0) emit_row("Health", signed_str(fx.hp), kColHp, true, fx.hp < 0);
    if (fx.stamina != 0) emit_row("Stamina", signed_str(fx.stamina), kColStm, true, fx.stamina < 0);
    if (fx.attack != 0) {
        const char *tag = (fx.attack >= 5 || fx.attack <= -5) ? " (L)" : " (S)";
        emit_row("Attack", signed_str(fx.attack, tag), kColAtk, false, fx.attack < 0);
    }
    if (fx.defense != 0) emit_row("Defense", signed_str(fx.defense), kColDef, false, fx.defense < 0);
    if (fx.fire_res != 0) emit_row("Fire Res", signed_str(fx.fire_res), kColFir, false, fx.fire_res < 0);
    if (fx.water_res != 0) emit_row("Water Res", signed_str(fx.water_res), kColWtr, false, fx.water_res < 0);
    if (fx.thunder_res != 0) emit_row("Thunder Res", signed_str(fx.thunder_res), kColThn, false, fx.thunder_res < 0);
    if (fx.ice_res != 0) emit_row("Ice Res", signed_str(fx.ice_res), kColIce, false, fx.ice_res < 0);
    if (fx.dragon_res != 0) emit_row("Dragon Res", signed_str(fx.dragon_res), kColDrg, false, fx.dragon_res < 0);
    if (!any_drawn) {
        painter.text(px + pad + 3.0f * s, y + (row_h + fs_row * 0.72f) * 0.5f,
                     state.has_ing2 ? "No Stat Change" : "Select Meal B", fs_row, kMhDimText);
        y += row_h + 1.0f * s;
    }

    y += 2.5f * s;
    painter.rect(px + pad, y, inner_w, 0.6f * s, kMhBrassDark, 0.72f);
    y += 3.5f * s;

    // Food Skills section (matching MH Wilds bottom section).
    painter.text(px + pad, y + fs_sec, "Food Skills", fs_sec, kMhBrassLight);
    y += 9.5f * s;

    if (state.skills.empty()) {
        painter.text(px + pad + 3.0f * s, y + fs_sec, "Chef skills trigger on cook", fs_sec, kMhDimText);
    } else {
        const std::size_t n = std::min<std::size_t>(state.skills.size(), 9u);
        const float fs_skill = (n > 4u) ? (fs_row - 0.6f * s) : fs_row;
        for (std::size_t i = 0u; i < n; ++i) {
            draw_diamond(painter, px + pad + 4.0f * s, y + fs_skill * 0.62f, 1.7f * s, kMhBrassLight);
            const std::string line = fit_text(painter, state.skills[i], fs_skill, inner_w - 12.0f * s);
            painter.text(px + pad + 10.0f * s, y + fs_skill, line, fs_skill, kMhWhite);
            y += skill_step;
        }
    }
}

} // namespace mhf::mhfu
