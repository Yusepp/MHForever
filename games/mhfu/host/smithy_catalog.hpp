#pragma once

// The smithy's weapon trees, read from the game's own forge and upgrade tables (the symbols below), and what the
// hunter has: owned weapons, item counts, acquired items and G rank. Pure data and logic: no drawing, no input.

#include "psprecomp/guest_memory.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mhf::mhfu {

// The skills one tree turns on at -20, -15, -10, +10, +15 and +20 points (0 none).
using SkillTiers = std::array<std::uint8_t, 6>;

struct SmithySymbols {
    std::optional<std::uint32_t> game_sys;             // GameSys*
    std::optional<std::uint32_t> weapon_forge_recipes; // 26-byte forge records, ends at type 0xFF
    std::optional<std::uint32_t> blademaster_upgrades; // 28 bytes per blademaster weapon id
    std::optional<std::uint32_t> gunner_upgrades;      // 28 bytes per gunner weapon id
    std::optional<std::uint32_t> blademaster_weapons;  // 24 bytes per blademaster weapon id
    std::optional<std::uint32_t> gunner_weapons;       // 28 bytes per gunner weapon id
    std::optional<std::uint32_t> weapon_model_classes; // u8 per weapon model id
    std::optional<std::uint32_t> attack_multipliers;   // u32 per weapon class
    std::optional<std::uint32_t> sharpness_class_rows; // a pointer per weapon class to its eight sharpness rows
    std::optional<std::uint32_t> sharpness_rows;       // 40 rows of seven u16 cumulative tier ends
    std::optional<std::uint32_t> armor_forge_recipes;  // the same records for armor; optional (no armor sets)
    std::optional<std::uint32_t> skill_activations;    // 7 bytes per skill tree; optional (points only)
    std::optional<std::uint32_t> item_table;           // 24 bytes per item id; optional (icons only)
    std::optional<std::uint32_t> armor_upgrade_spheres; // 7 x 28-byte sphere records; derived from model classes if unset
    std::optional<std::uint32_t> armor_upgrade_costs;   // 7 x 8-byte {mult, add} floats; derived from sharpness rows if unset

    [[nodiscard]] constexpr bool complete() const noexcept {
        return game_sys && weapon_forge_recipes && blademaster_upgrades && gunner_upgrades && blademaster_weapons &&
               gunner_weapons && weapon_model_classes && attack_multipliers && sharpness_class_rows && sharpness_rows;
    }
};

inline constexpr std::uint8_t kBlademasterType = 5u, kGunnerType = 6u;
inline constexpr std::uint16_t kBlademasterWeapons = 1150u, kGunnerWeapons = 354u;
inline constexpr std::uint8_t kWeaponClasses = 11u;
inline constexpr std::uint16_t kItemIds = 1261u; // the acquired-items bitfield covers ids below this

// Armor parts in the game's order (forge and box type codes 0-4); each has its own table of 40-byte records.
enum class ArmorPart : std::uint8_t { kLegs, kHead, kChest, kArms, kWaist };
inline constexpr std::size_t kArmorParts = 5u;
inline constexpr std::array<std::uint16_t, kArmorParts> kArmorPieces{420u, 436u, 420u, 411u, 409u};
// ArmorPiece::flags
inline constexpr std::uint8_t kArmorMale = 1u, kArmorFemale = 2u, kArmorBlademaster = 4u, kArmorGunner = 8u;

struct Material {
    std::uint16_t item{0};
    std::uint16_t count{0};
};
using Materials = std::array<Material, 4>;

inline constexpr std::int16_t kNoNode = -1;
inline constexpr std::uint16_t kNoBoxSlot = 0xFFFFu;
inline constexpr std::uint8_t kForgeShowGRank = 2u; // ForgeRecipe::show
inline constexpr std::size_t kArmorUpgradeTiers = 7u;

struct ArmorUpgradeCost {
    float mult{0.0f};
    float add{0.0f};
};

struct ArmorUpgradeInfo {
    std::uint8_t next_level{0}; // 0-based level after upgrading (display as next_level + 1)
    std::uint8_t max_level{0};  // 0-based max level (display as max_level + 1)
    std::uint8_t tier{0};       // 0..6 sphere tier
    Material sphere{};
    std::uint32_t cost{0};
    std::uint16_t cur_defense{0};
    std::uint16_t next_defense{0};
};

// A forge record (weapons, armor): what the create list needs to show the equipment and make it.
struct ForgeRecipe {
    bool exists{false};
    std::uint8_t show{0};   // 0 needs the key materials, 1 always shown, 2 G rank
    std::uint8_t keys{0};   // bit k: material k is a key material
    std::uint16_t index{0}; // the record's index in its table
    Materials materials{};
};

// What the game's Info page shows, as displayed. Gunner weapons fill in the attack only.
struct WeaponStats {
    std::uint16_t attack{0};
    std::int8_t affinity{0};     // percent
    std::uint8_t defense{0};
    std::uint8_t slots{0};
    std::uint8_t element{0};     // 1 fire, 2 water, 3 thunder, 4 dragon, 5 ice
    std::uint16_t element_value{0};
    std::uint8_t status{0};      // 1 poison, 2 paralysis, 3 sleep
    std::uint16_t status_value{0};
    std::array<std::uint16_t, 7> sharpness{}; // cumulative tier ends, red first; all 0 when unknown
    std::uint16_t sharpness_max{0};           // without Sharpness+1, which adds 50 up to 450
};

struct WeaponNode {
    std::uint8_t type{0}; // kBlademasterType or kGunnerType
    std::uint16_t id{0};
    std::uint8_t weapon_class{0xFF};
    std::uint8_t rarity{0}; // 0-based, as stored
    std::uint32_t price{0};
    WeaponStats stats;
    std::int16_t parent{kNoNode};
    std::vector<std::int16_t> children;
    Materials upgrade{}; // cost to upgrade into this weapon from its parent
    ForgeRecipe forge;
};

struct SkillPoints {
    std::uint8_t tree{0}; // 0 = none; the name is master text group 0, entry 806 + tree
    std::int8_t points{0};
};

struct ArmorPiece {
    ArmorPart part{ArmorPart::kLegs};
    std::uint16_t id{0};
    std::uint8_t flags{0};  // kArmorMale | kArmorFemale | kArmorBlademaster | kArmorGunner
    std::uint8_t rarity{0}; // 0-based, as stored
    std::uint32_t price{0};
    std::uint8_t defense{0};
    std::array<std::int8_t, 5> resist{}; // fire, water, thunder, ice, dragon
    std::uint8_t slots{0};
    std::array<std::uint8_t, kArmorUpgradeTiers> level_caps{}; // armor[20..26]: sphere-tier level thresholds
    std::array<SkillPoints, 5> skills{};
    ForgeRecipe forge;
};

// The pieces of one set, by part (kNoNode when the set has none). The game has no sets: group_armor_sets() makes them.
struct ArmorSet {
    std::array<std::int16_t, kArmorParts> pieces{kNoNode, kNoNode, kNoNode, kNoNode, kNoNode};
    std::uint8_t flags{0};  // one class bit, and the genders it is for
    std::uint8_t rarity{0};
};

struct OwnedArmor {
    std::uint16_t box_slot{kNoBoxSlot};
    std::uint16_t level{0}; // 0-based box level (0 = Lv 1)
    bool equipped{false};
};

// What the hunter has, read once per visit.
struct HunterProgress {
    std::vector<std::uint32_t> held;     // per item id: pouch + box
    std::vector<std::uint32_t> acquired; // bitfield per item id: obtained at least once
    std::vector<bool> owned;             // per node index: in the equipment box or equipped
    std::vector<bool> owned_armor;       // per armor index, the same way
    std::vector<std::uint16_t> owned_weapon_slot; // per node index: equipment box slot (0..999) or kNoBoxSlot
    std::vector<OwnedArmor> owned_armor_info;     // per armor index: best box copy for upgrading
    std::uint8_t gender{kArmorMale | kArmorFemale}; // owned one-gender pieces tell; the tree reads the game's own
    std::uint8_t weapon_type{kBlademasterType};       // of the equipped weapon
    bool g_rank{false};
    bool box_full{false}; // all 1000 equipment box slots occupied

    [[nodiscard]] std::uint32_t count(std::uint16_t item) const noexcept {
        return item < held.size() ? held[item] : 0u;
    }
    [[nodiscard]] bool ever_had(std::uint16_t item) const noexcept {
        return item / 32u < acquired.size() && ((acquired[item / 32u] >> (item % 32u)) & 1u) != 0u;
    }
    [[nodiscard]] bool owns(std::size_t node) const noexcept { return node < owned.size() && owned[node]; }
    [[nodiscard]] std::uint16_t weapon_box_slot(std::int16_t node) const noexcept {
        return node >= 0 && static_cast<std::size_t>(node) < owned_weapon_slot.size()
                   ? owned_weapon_slot[static_cast<std::size_t>(node)]
                   : kNoBoxSlot;
    }
    [[nodiscard]] bool owns_armor(std::int16_t piece) const noexcept {
        return piece >= 0 && static_cast<std::size_t>(piece) < owned_armor.size() &&
               owned_armor[static_cast<std::size_t>(piece)];
    }
    [[nodiscard]] const OwnedArmor *armor_in_box(std::int16_t piece) const noexcept {
        if (piece < 0 || static_cast<std::size_t>(piece) >= owned_armor_info.size()) return nullptr;
        const OwnedArmor &info = owned_armor_info[static_cast<std::size_t>(piece)];
        return info.box_slot != kNoBoxSlot ? &info : nullptr;
    }
};

// The game's forge list status for a weapon (the forge list check in the executable): hidden, listed, or every
// material in hand.
enum class ForgeStatus : std::uint8_t { kHidden, kListed, kReady };

// One line of a class tree: the node, its column (upgrade depth) and its row.
struct TreeCell {
    std::int16_t node{kNoNode};
    std::uint8_t column{0};
    std::uint16_t row{0};
};

class SmithyCatalog {
public:
    // Reads every weapon once; the tables are fixed game data, so one catalog lasts the session.
    [[nodiscard]] static std::optional<SmithyCatalog> read(const psprecomp::GuestMemory &memory,
                                                           const SmithySymbols &symbols);

    [[nodiscard]] const std::vector<WeaponNode> &weapons() const noexcept { return weapons_; }
    [[nodiscard]] static std::int16_t node_index(std::uint8_t type, std::uint16_t id) noexcept;
    [[nodiscard]] const std::vector<ArmorPiece> &armor() const noexcept { return armor_; }
    // Box type code (0-4) and id to an armor index, or kNoNode.
    [[nodiscard]] static std::int16_t armor_index(std::uint8_t part, std::uint16_t id) noexcept;

    // Lines of one weapon class: roots in table order (a weapon upgraded from another class is a root too), the
    // first upgrade on the same row, others below.
    [[nodiscard]] std::vector<TreeCell> tree(std::uint8_t weapon_class) const;

    [[nodiscard]] static ForgeStatus forge_status(const ForgeRecipe &recipe, const HunterProgress &progress) noexcept;
    [[nodiscard]] static bool materials_in_hand(const Materials &materials, const HunterProgress &progress) noexcept;
    // Spoiler rule: shown when owned, after an owned weapon, before an owned weapon, or listed by the forge.
    [[nodiscard]] bool known(std::int16_t node, const HunterProgress &progress) const noexcept;

    // The skill a tree's points turn on (an index into the skill names), or 0 when none does.
    [[nodiscard]] std::uint8_t skill(std::uint8_t tree, int points) const noexcept;
    [[nodiscard]] std::size_t skill_trees() const noexcept { return skills_.size(); }

    // Armor upgrade rules (matches the game's own functions: max level, defense at level, next sphere & zenny cost).
    [[nodiscard]] std::uint8_t armor_max_level(std::int16_t piece, bool g_rank) const noexcept;
    [[nodiscard]] std::uint16_t armor_defense(std::int16_t piece, std::uint16_t level, bool g_rank) const noexcept;
    [[nodiscard]] std::optional<ArmorUpgradeInfo> armor_next_upgrade(std::int16_t piece, std::uint16_t cur_level,
                                                                     bool g_rank) const noexcept;

    // Tests build catalogs by hand.

    explicit SmithyCatalog(std::vector<WeaponNode> weapons, std::vector<ArmorPiece> armor = {},
                           std::vector<SkillTiers> skills = {},
                           std::array<Material, kArmorUpgradeTiers> armor_spheres = {},
                           std::array<ArmorUpgradeCost, kArmorUpgradeTiers> armor_costs = {}) noexcept
        : weapons_(std::move(weapons)), armor_(std::move(armor)), skills_(std::move(skills)),
          armor_upgrade_spheres_(armor_spheres), armor_upgrade_costs_(armor_costs) {}

private:
    std::vector<WeaponNode> weapons_;  // blademaster ids first, then gunner ids
    std::vector<ArmorPiece> armor_; // empty, or every part's table in ArmorPart order
    std::vector<SkillTiers> skills_; // by tree id; empty when the table is unknown
    std::array<Material, kArmorUpgradeTiers> armor_upgrade_spheres_{};
    std::array<ArmorUpgradeCost, kArmorUpgradeTiers> armor_upgrade_costs_{};
};

// Sets from the pieces' names (`names[i]` for armor[i]): pieces whose names match once each part's own words are
// dropped ("Bone Helm", "Bone Mail" -> "Bone"), of one rarity, make a set per class and gender. A piece both classes
// wear goes to both sets; where a part has two such pieces (Helm, Cap) the blademaster set takes the first. In table
// order of their first piece.
// Normalizes truncated or inconsistent armor set words (e.g. "Garuga" -> "Yian Garuga", "Rthian" -> "Rathian",
// "Puppt Mastr" -> "Puppet Master") so split sets group together and share a consistent label.
[[nodiscard]] std::string normalize_armor_name(const std::string &name);

[[nodiscard]] std::vector<ArmorSet> group_armor_sets(const std::vector<ArmorPiece> &armor,
                                                     const std::vector<std::string> &names);

[[nodiscard]] std::optional<HunterProgress> read_hunter_progress(const psprecomp::GuestMemory &memory,
                                                                 const SmithySymbols &symbols,
                                                                 const SmithyCatalog &catalog);

} // namespace mhf::mhfu
