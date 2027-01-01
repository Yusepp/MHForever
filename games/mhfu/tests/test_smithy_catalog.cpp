#include "smithy_catalog.hpp"
#include "check.hpp"

#include <algorithm>
#include <bit>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using mhf::mhfu::ForgeStatus;
using mhf::mhfu::SmithyCatalog;

// A made-up layout: none of this is game data.
constexpr std::uint32_t kBladeWeapons = 0x09100000u, kGunWeapons = 0x09110000u, kBladeUpgrades = 0x09120000u,
                        kGunUpgrades = 0x09130000u, kForge = 0x09140000u, kClasses = 0x09150000u,
                        kGameSysPtr = 0x09160000u, kGameSys = 0x09200000u, kMultipliers = 0x09170000u,
                        kSharpGroups = 0x09180000u, kSharpRows = 0x09190000u;
constexpr mhf::mhfu::SmithySymbols kSymbols{kGameSysPtr,   kForge,     kBladeUpgrades, kGunUpgrades, kBladeWeapons,
                                            kGunWeapons,   kClasses,   kMultipliers,   kSharpGroups, kSharpRows,
                                            std::nullopt,  std::nullopt,   std::nullopt, std::nullopt, std::nullopt};
constexpr std::uint8_t kClassA = 3u, kClassB = 4u;
constexpr std::uint16_t kModelA = 10u, kModelB = 11u;
constexpr std::uint16_t kOre = 100u, kBone = 101u, kKeyScale = 102u;

void blade(psprecomp::GuestMemory &mem, std::uint16_t id, std::uint16_t model, std::uint8_t rarity) {
    const std::uint32_t at = kBladeWeapons + id * 24u;
    mem.store16(at, model);
    mem.store8(at + 2u, rarity);
    mem.store32(at + 4u, 1000u * (rarity + 1u));
    mem.store8(at + 8u, 1u);   // sharpness row
    mem.store8(at + 9u, 2u);   // sharpness level: 150 + 2 * 50
    mem.store16(at + 10u, 50u); // raw attack
    mem.store8(at + 13u, static_cast<std::uint8_t>(-10));
    mem.store8(at + 14u, 3u);
    mem.store8(at + 15u, 25u);
    mem.store8(at + 18u, 2u);
}

void upgrades(psprecomp::GuestMemory &mem, std::uint16_t id, std::vector<std::uint16_t> children,
              std::uint16_t item = 0u, std::uint16_t count = 0u) {
    const std::uint32_t at = kBladeUpgrades + id * 28u;
    mem.store16(at, item);
    mem.store16(at + 2u, count);
    for (std::uint32_t k = 0; k < children.size(); ++k) mem.store16(at + 16u + k * 2u, children[k]);
}

std::uint32_t g_forge_records = 0;
void forge(psprecomp::GuestMemory &mem, std::uint16_t id, std::uint8_t show, std::uint16_t item, std::uint16_t count,
           bool key) {
    const std::uint32_t at = kForge + g_forge_records++ * 26u;
    mem.store8(at, mhf::mhfu::kBlademasterType);
    mem.store8(at + 1u, show);
    mem.store16(at + 2u, id);
    mem.store16(at + 4u, item);
    mem.store16(at + 6u, count);
    mem.store8(at + 20u, key ? 1u : 0u);
    mem.store8(at + 26u, 0xFFu); // the end marker, moved along by the next record
}

// Two lines in class A: 1 -> 2 -> 3 with a branch 1 -> 4, and 5 (needs a key material) -> 6. Class B: 7 (G rank)
// and 8, upgraded from 3 in class A.
SmithyCatalog sample_catalog(psprecomp::GuestMemory &mem) {
    g_forge_records = 0;
    mem.store8(kClasses + kModelA, kClassA);
    mem.store8(kClasses + kModelB, kClassB);
    for (std::uint32_t c = 0; c < mhf::mhfu::kWeaponClasses; ++c) {
        mem.store32(kMultipliers + c * 4u, 100u + c * 10u);
        mem.store32(kSharpGroups + c * 4u, kSharpRows);
    }
    for (std::uint32_t t = 0; t < 7u; ++t) mem.store16(kSharpRows + 14u + t * 2u, static_cast<std::uint16_t>(60u * (t + 1u)));
    for (std::uint16_t id = 1; id <= 6; ++id) blade(mem, id, kModelA, static_cast<std::uint8_t>(id - 1u));
    blade(mem, 7, kModelB, 7u);
    blade(mem, 8, kModelB, 8u);
    upgrades(mem, 1, {2, 4});
    upgrades(mem, 2, {3}, kBone, 1u);
    upgrades(mem, 3, {8}, kBone, 5u);
    upgrades(mem, 4, {}, kOre, 9u);
    upgrades(mem, 5, {6});
    forge(mem, 1, 1u, kOre, 2u, false);
    forge(mem, 5, 0u, kKeyScale, 1u, true);
    forge(mem, 7, 2u, kOre, 1u, false);
    forge(mem, 1, 0u, kBone, 99u, true); // a second record for 1 is ignored, as the forge list does
    auto catalog = SmithyCatalog::read(mem, kSymbols);
    MHF_CHECK(catalog.has_value());
    return *catalog;
}

void test_reads_stats() {
    psprecomp::GuestMemory mem;
    const SmithyCatalog catalog = sample_catalog(mem);
    const auto &st = catalog.weapons()[2].stats;
    MHF_CHECK(st.attack == 50u * (100u + kClassA * 10u) / 100u);
    MHF_CHECK(st.affinity == -10 && st.element == 3u && st.element_value == 250u && st.slots == 2u);
    MHF_CHECK(st.sharpness_max == 250u && st.sharpness[0] == 60u && st.sharpness[6] == 420u);
}

void test_reads_lines_and_branches() {
    psprecomp::GuestMemory mem;
    const SmithyCatalog catalog = sample_catalog(mem);
    const auto &w = catalog.weapons();
    MHF_CHECK(w[2].parent == 1 && w[3].parent == 2 && w[4].parent == 1 && w[1].parent == mhf::mhfu::kNoNode);
    MHF_CHECK(w[3].upgrade[0].item == kBone && w[3].upgrade[0].count == 5u);
    MHF_CHECK(w[1].forge.exists && w[1].forge.materials[0].item == kOre && w[1].forge.keys == 0u);
    MHF_CHECK(w[5].forge.keys == 1u && w[7].forge.show == 2u && w[7].weapon_class == kClassB);
    MHF_CHECK(w[1].forge.index == 0u && w[5].forge.index == 1u && w[7].forge.index == 2u);
    MHF_CHECK(w[4].price == 4000u && w[4].rarity == 3u);

    const auto cells = catalog.tree(kClassA);
    struct Want {
        std::int16_t node;
        std::uint8_t column;
        std::uint16_t row;
    };
    const Want want[] = {{1, 0, 0}, {2, 1, 0}, {3, 2, 0}, {4, 1, 1}, {5, 0, 2}, {6, 1, 2}};
    MHF_CHECK(cells.size() == std::size(want));
    for (std::size_t i = 0; i < cells.size() && i < std::size(want); ++i) {
        MHF_CHECK(cells[i].node == want[i].node && cells[i].column == want[i].column && cells[i].row == want[i].row);
    }
    const auto other = catalog.tree(kClassB);
    MHF_CHECK(other.size() == 2u && other[1].node == 8 && other[1].column == 0u && other[1].row == 1u);
    MHF_CHECK(SmithyCatalog::node_index(mhf::mhfu::kGunnerType, 2) == 1152);
    MHF_CHECK(SmithyCatalog::node_index(mhf::mhfu::kGunnerType, 354) == mhf::mhfu::kNoNode);
}

void own(psprecomp::GuestMemory &mem, std::uint32_t slot, std::uint16_t id) {
    const std::uint32_t at = kGameSys + 0x548u + slot * 12u;
    mem.store8(at + 1u, mhf::mhfu::kBlademasterType);
    mem.store16(at + 2u, id);
}

void test_progress_and_spoilers() {
    psprecomp::GuestMemory mem;
    const SmithyCatalog catalog = sample_catalog(mem);
    mem.store32(kGameSysPtr, kGameSys);
    const auto &w = catalog.weapons();

    auto p = mhf::mhfu::read_hunter_progress(mem, kSymbols, catalog);
    MHF_CHECK(p.has_value());
    MHF_CHECK(catalog.forge_status(w[1].forge, *p) == ForgeStatus::kListed);
    MHF_CHECK(catalog.forge_status(w[5].forge, *p) == ForgeStatus::kHidden);
    MHF_CHECK(catalog.forge_status(w[7].forge, *p) == ForgeStatus::kHidden);
    MHF_CHECK(catalog.known(1, *p) && !catalog.known(2, *p) && !catalog.known(5, *p) && !catalog.known(6, *p));

    // One ore in the box and one in the pouch; the key scale obtained once; G rank; owning 2 and 6.
    mem.store16(kGameSys + 0x3428u, kOre);
    mem.store16(kGameSys + 0x342Au, 1u);
    mem.store16(kGameSys + 0x6AEA6u + 8u, kOre);
    mem.store16(kGameSys + 0x6AEA6u + 10u, 1u);
    mem.store32(kGameSys + 0x6AC54u + (kKeyScale / 32u) * 4u, 1u << (kKeyScale % 32u));
    mem.store16(kGameSys + 0x4B8u, 14u);
    own(mem, 0, 2);
    own(mem, 999, 6);
    p = mhf::mhfu::read_hunter_progress(mem, kSymbols, catalog);
    MHF_CHECK(p.has_value() && p->count(kOre) == 2u);
    MHF_CHECK(catalog.forge_status(w[1].forge, *p) == ForgeStatus::kReady);
    MHF_CHECK(catalog.forge_status(w[5].forge, *p) == ForgeStatus::kListed);
    MHF_CHECK(catalog.forge_status(w[7].forge, *p) == ForgeStatus::kReady);
    MHF_CHECK(catalog.known(2, *p) && catalog.known(3, *p)); // owned, and the upgrade after an owned weapon
    MHF_CHECK(!catalog.known(4, *p)); // the parent 1 is not owned and 4 is not forged
    MHF_CHECK(catalog.known(6, *p));
    MHF_CHECK(!SmithyCatalog::materials_in_hand(w[3].upgrade, *p));

    // MH Wilds-style reveal: discovering every upgrade material of node 4 reveals it even without owning parent 1.
    for (const auto &m : w[4].upgrade) {
        if (m.item != 0u) {
            const std::uint32_t word = kGameSys + 0x6AC54u + (m.item / 32u) * 4u;
            mem.store32(word, mem.load32(word) | (1u << (m.item % 32u)));
        }
    }
    const bool has_upgrade_mat =
        std::any_of(w[4].upgrade.begin(), w[4].upgrade.end(), [](const auto &m) { return m.item != 0u; });
    if (has_upgrade_mat) {
        p = mhf::mhfu::read_hunter_progress(mem, kSymbols, catalog);
        MHF_CHECK(p.has_value() && catalog.known(4, *p));
    }

    // Empty forge recipe must not report ForgeStatus::kReady.
    mhf::mhfu::ForgeRecipe empty_forge{};
    empty_forge.exists = true;
    empty_forge.show = 0u;
    MHF_CHECK(SmithyCatalog::forge_status(empty_forge, *p) == ForgeStatus::kHidden);

    // Keyless show==0 recipe stays listed once all its materials have been discovered, even when none are held.
    mhf::mhfu::ForgeRecipe keyless_seen{};
    keyless_seen.exists = true;
    keyless_seen.show = 0u;
    keyless_seen.keys = 0u;
    keyless_seen.materials = {{{kKeyScale, 2u}}};
    MHF_CHECK(p->count(kKeyScale) == 0u && p->ever_had(kKeyScale));
    MHF_CHECK(SmithyCatalog::forge_status(keyless_seen, *p) == ForgeStatus::kListed);
}

// Armor tables sit behind five pointers just before the weapon model classes.
constexpr std::uint32_t kArmorForge = 0x091A0000u, kArmorTables = 0x091B0000u, kArmorTableSize = 0x5000u;

void armor(psprecomp::GuestMemory &mem, mhf::mhfu::ArmorPart part, std::uint16_t id, std::uint8_t flags,
           std::uint8_t rarity) {
    const std::uint32_t at = kArmorTables + static_cast<std::uint32_t>(part) * kArmorTableSize + id * 40u;
    mem.store8(at + 4u, flags);
    mem.store8(at + 5u, rarity);
    mem.store32(at + 8u, 300u);
    mem.store8(at + 12u, 20u);
    mem.store8(at + 13u, static_cast<std::uint8_t>(-2)); // fire
    mem.store8(at + 19u, 1u);
    mem.store8(at + 30u, 9u); // skill tree 9, +3
    mem.store8(at + 31u, 3u);
}

void test_reads_armor() {
    using mhf::mhfu::ArmorPart;
    psprecomp::GuestMemory mem;
    (void)sample_catalog(mem);
    for (std::uint32_t k = 0; k < mhf::mhfu::kArmorParts; ++k) {
        mem.store32(kClasses - 20u + k * 4u, kArmorTables + k * kArmorTableSize);
    }
    constexpr std::uint8_t kAll = 15u, kMaleBlade = 5u;
    armor(mem, ArmorPart::kHead, 1, kAll, 2u);
    armor(mem, ArmorPart::kChest, 3, kMaleBlade, 4u);
    mem.store8(kArmorForge, 1u); // head 1
    mem.store8(kArmorForge + 1u, 1u);
    mem.store16(kArmorForge + 2u, 1u);
    mem.store16(kArmorForge + 4u, kOre);
    mem.store16(kArmorForge + 6u, 3u);
    mem.store8(kArmorForge + 26u, 0xFFu);
    // Skill tree 1 turns on skill 4 at +10 and 5 at +15 and +20, skill 3 at -10 and below; tree 2 ends the table.
    constexpr std::uint32_t kSkills = 0x091A8000u;
    const std::uint8_t tiers[] = {1u, 3u, 3u, 3u, 4u, 5u, 5u, 0xFFu};
    for (std::size_t k = 0; k < sizeof tiers; ++k) mem.store8(kSkills + 7u + static_cast<std::uint32_t>(k), tiers[k]);
    mhf::mhfu::SmithySymbols symbols = kSymbols;
    symbols.armor_forge_recipes = kArmorForge;
    symbols.skill_activations = kSkills;
    const auto catalog = SmithyCatalog::read(mem, symbols);
    MHF_CHECK(catalog.has_value());
    if (!catalog) return;

    const std::int16_t head = SmithyCatalog::armor_index(1u, 1u), chest = SmithyCatalog::armor_index(2u, 3u);
    MHF_CHECK(head == 421 && chest == 420 + 436 + 3);
    MHF_CHECK(SmithyCatalog::armor_index(5u, 1u) == mhf::mhfu::kNoNode);
    MHF_CHECK(SmithyCatalog::armor_index(4u, 409u) == mhf::mhfu::kNoNode);
    const auto &h = catalog->armor()[static_cast<std::size_t>(head)];
    MHF_CHECK(h.defense == 20u && h.resist[0] == -2 && h.slots == 1u && h.skills[0].tree == 9u && h.skills[0].points == 3);
    MHF_CHECK(h.forge.exists && h.forge.materials[0].item == kOre && h.forge.show == 1u);
    MHF_CHECK(catalog->skill(1u, 9) == 0u && catalog->skill(1u, 10) == 4u && catalog->skill(1u, 15) == 5u);
    MHF_CHECK(catalog->skill(1u, 25) == 5u && catalog->skill(1u, -10) == 3u && catalog->skill(1u, -30) == 3u);
    MHF_CHECK(catalog->skill(2u, 20) == 0u && catalog->skill(0u, 20) == 0u);

    // Owning the male-only chest tells the gender.
    mem.store32(kGameSysPtr, kGameSys);
    mem.store8(kGameSys + 0x548u + 1u, 2u);
    mem.store16(kGameSys + 0x548u + 2u, 3u);
    const auto p = mhf::mhfu::read_hunter_progress(mem, symbols, *catalog);
    MHF_CHECK(p.has_value() && p->owns_armor(chest) && !p->owns_armor(head) && p->gender == mhf::mhfu::kArmorMale);
}

// Made-up names: a blademaster and a gunner set sharing two heads both classes wear, and a set split by rarity.
void test_groups_armor_sets() {
    using mhf::mhfu::ArmorPart;
    using mhf::mhfu::ArmorPiece;
    using mhf::mhfu::ArmorPart;
    using mhf::mhfu::ArmorPiece;
    std::vector<ArmorPiece> pieces;
    std::vector<std::string> names;
    const auto add = [&](ArmorPart part, std::uint8_t flags, std::uint8_t rarity, const char *name) {
        ArmorPiece p;
        p.part = part;
        p.id = static_cast<std::uint16_t>(pieces.size() + 1u);
        p.flags = flags;
        p.rarity = rarity;
        pieces.push_back(p);
        names.emplace_back(name);
    };
    constexpr std::uint8_t kBlade = 7u, kGun = 11u, kBoth = 15u;
    const char *legs[] = {"Oak Greaves", "Pine Greaves", "Elm Greaves"};
    for (const char *n : legs) add(ArmorPart::kLegs, kBlade, 0u, n);
    add(ArmorPart::kLegs, kGun, 0u, "OakLeggings");
    add(ArmorPart::kHead, kBoth, 0u, "Oak Helm");
    add(ArmorPart::kHead, kBoth, 0u, "Oak Cap");
    const char *helms[] = {"Pine Helm", "Elm Helm"};
    for (const char *n : helms) add(ArmorPart::kHead, kBlade, 0u, n);
    add(ArmorPart::kChest, kBlade, 0u, "Oak Mail");
    add(ArmorPart::kChest, kGun, 0u, "Oak Vest");
    add(ArmorPart::kChest, kBlade, 3u, "Oak Mail");      // a rarer Oak set
    add(ArmorPart::kChest, 6u, 0u, "Pine Mail");          // female blademasters only
    add(ArmorPart::kChest, kBlade, 0u, "Elm Mail");
    const auto sets = mhf::mhfu::group_armor_sets(pieces, names);
    const auto index = [&](const char *name, std::uint8_t rarity = 0u) {
        for (std::size_t i = 0; i < names.size(); ++i) {
            if (names[i] == name && pieces[i].rarity == rarity) return static_cast<std::int16_t>(i);
        }
        return mhf::mhfu::kNoNode;
    };
    const auto find = [&](std::int16_t piece, std::uint8_t flags) -> const mhf::mhfu::ArmorSet * {
        for (const auto &s : sets) {
            if ((s.flags & flags) == flags && std::find(s.pieces.begin(), s.pieces.end(), piece) != s.pieces.end()) return &s;
        }
        return nullptr;
    };
    const auto *oak_blade = find(index("Oak Greaves"), mhf::mhfu::kArmorBlademaster);
    const auto *oak_gun = find(index("OakLeggings"), mhf::mhfu::kArmorGunner);
    MHF_CHECK(oak_blade != nullptr && oak_gun != nullptr);
    if (oak_blade == nullptr || oak_gun == nullptr) return;
    MHF_CHECK(oak_blade->pieces[1] == index("Oak Helm") && oak_gun->pieces[1] == index("Oak Cap"));
    MHF_CHECK(oak_blade->pieces[2] == index("Oak Mail") && oak_gun->pieces[2] == index("Oak Vest"));
    MHF_CHECK((oak_blade->flags & 3u) == 3u); // the same for both genders: one set
    const auto *rare = find(index("Oak Mail", 3u), mhf::mhfu::kArmorBlademaster);
    MHF_CHECK(rare != nullptr && rare != oak_blade && rare->rarity == 3u && rare->pieces[0] == mhf::mhfu::kNoNode);
    // Pine: a male set without the chest and a female set with it.
    const auto *pine_male = find(index("Pine Greaves"), mhf::mhfu::kArmorBlademaster | mhf::mhfu::kArmorMale);
    const auto *pine_female = find(index("Pine Mail"), mhf::mhfu::kArmorFemale);
    MHF_CHECK(pine_male != nullptr && pine_male->pieces[2] == mhf::mhfu::kNoNode);
    MHF_CHECK(pine_female != nullptr && pine_female->pieces[0] == index("Pine Greaves"));
    MHF_CHECK(find(index("Elm Mail"), mhf::mhfu::kArmorBlademaster)->pieces[1] == index("Elm Helm"));
}

void test_normalizes_armor_names() {
    MHF_CHECK(mhf::mhfu::normalize_armor_name("Garuga Vambraces") == "Yian Garuga Vambraces");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("Yian Garuga Helm") == "Yian Garuga Helm");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("RathSoulVambracesZ") == "Rathalos Soul Vambraces Z");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("Rthan Heart Braces U") == "Rathian Heart Braces U");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("RathianHrtVambracesZ") == "Rathian Heart Vambraces Z");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("RdGuildGuardTricorne") == "Red Guild Guard Tricorne");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("BlGuildGuardTricorne") == "Blue Guild Guard Tricorne");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("PupptMastrGlovesShin") == "Puppet Master Gloves Shin");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("BorealsGauntletsGoku") == "Borealis Gauntlets Goku");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("GuardSprtVmbrcesShin") == "Guardian Spirit Vmbrces Shin");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("SuprmSteadfastGuards") == "Supreme Steadfast Guards");
    MHF_CHECK(mhf::mhfu::normalize_armor_name("SuprmeExtravagantCap") == "Supreme Extravagant Cap");

    using mhf::mhfu::ArmorPart;
    using mhf::mhfu::ArmorPiece;
    std::vector<ArmorPiece> pieces;
    std::vector<std::string> names;
    const auto add = [&](ArmorPart part, const char *name) {
        ArmorPiece p;
        p.part = part;
        p.id = static_cast<std::uint16_t>(pieces.size() + 1u);
        p.flags = 15u;
        p.rarity = 2u;
        pieces.push_back(p);
        names.emplace_back(name);
    };
    add(ArmorPart::kHead, "Yian Garuga Helm");
    add(ArmorPart::kChest, "Yian Garuga Mail");
    add(ArmorPart::kArms, "Garuga Vambraces");
    add(ArmorPart::kWaist, "Garuga Tasset");
    add(ArmorPart::kLegs, "Garuga Greaves");
    const auto sets = mhf::mhfu::group_armor_sets(pieces, names);
    MHF_CHECK(sets.size() == 2u); // one blademaster + one gunner set containing all 5 pieces
    if (!sets.empty()) {
        for (const std::int16_t idx : sets[0].pieces) MHF_CHECK(idx != mhf::mhfu::kNoNode);
    }
}

void test_armor_upgrade_tables_and_box_tracking() {
    using mhf::mhfu::ArmorPart;
    psprecomp::GuestMemory mem;
    (void)sample_catalog(mem);
    for (std::uint32_t k = 0; k < mhf::mhfu::kArmorParts; ++k) {
        mem.store32(kClasses - 20u + k * 4u, kArmorTables + k * kArmorTableSize);
    }
    constexpr std::uint32_t kSphereTable = 0x091D0000u, kCostTable = 0x091D1000u;
    // Tiers 0..6: Armor Sphere .. Royal Armor Sphere
    for (std::uint32_t t = 0; t < mhf::mhfu::kArmorUpgradeTiers; ++t) {
        mem.store16(kSphereTable + t * 28u, static_cast<std::uint16_t>(500u + t));
        mem.store16(kSphereTable + t * 28u + 2u, 1u);
        const float mult = 0.2f * static_cast<float>(t + 1u);
        const float add = 100.0f * static_cast<float>(t);
        mem.store32(kCostTable + t * 8u, std::bit_cast<std::uint32_t>(mult));
        mem.store32(kCostTable + t * 8u + 4u, std::bit_cast<std::uint32_t>(add));
    }
    // Head id 1: price 1000, base def 20, level caps {2, 4, 6, 8, 10, 12, 16}
    const std::uint32_t at = kArmorTables + static_cast<std::uint32_t>(ArmorPart::kHead) * kArmorTableSize + 1u * 40u;
    mem.store8(at + 4u, 15u);
    mem.store8(at + 5u, 2u);
    mem.store32(at + 8u, 1000u);
    mem.store8(at + 12u, 20u);
    const std::uint8_t caps[7] = {2u, 4u, 6u, 8u, 10u, 12u, 16u};
    for (std::uint32_t k = 0; k < 7u; ++k) mem.store8(at + 20u + k, caps[k]);
    mem.store8(kArmorForge, 0xFFu);

    mhf::mhfu::SmithySymbols symbols = kSymbols;
    symbols.armor_forge_recipes = kArmorForge;
    symbols.armor_upgrade_spheres = kSphereTable;
    symbols.armor_upgrade_costs = kCostTable;
    const auto catalog = SmithyCatalog::read(mem, symbols);
    MHF_CHECK(catalog.has_value());
    if (!catalog) return;

    const std::int16_t head = SmithyCatalog::armor_index(1u, 1u);
    MHF_CHECK(catalog->armor_max_level(head, false) == 11u); // cap[5] - 1 (non-G)
    MHF_CHECK(catalog->armor_max_level(head, true) == 15u);  // cap[6] - 1 (G rank)
    MHF_CHECK(catalog->armor_defense(head, 0u, false) == 20u);
    MHF_CHECK(catalog->armor_defense(head, 5u, false) == 30u);

    // Lv 1 -> Lv 2 (level 0 -> 1): next_level=1 < cap[0]=2 -> tier 0, cost = 1000*0.2 + 0 = 200
    const auto up0 = catalog->armor_next_upgrade(head, 0u, false);
    MHF_CHECK(up0.has_value() && up0->next_level == 1u && up0->tier == 0u && up0->sphere.item == 500u &&
              up0->sphere.count == 1u && up0->cost == 200u && up0->cur_defense == 20u && up0->next_defense == 22u);
    // Lv 2 -> Lv 3 (level 1 -> 2): next_level=2 >= cap[0], < cap[1]=4 -> tier 1, cost = 1000*0.4 + 100 = 500
    const auto up1 = catalog->armor_next_upgrade(head, 1u, false);
    MHF_CHECK(up1.has_value() && up1->tier == 1u && up1->sphere.item == 501u && up1->cost == 500u);
    // At non-G max level (11): cannot upgrade in non-G, can upgrade in G rank using tier 6 sphere.
    MHF_CHECK(!catalog->armor_next_upgrade(head, 11u, false).has_value());
    const auto up_g = catalog->armor_next_upgrade(head, 11u, true);
    MHF_CHECK(up_g.has_value() && up_g->next_level == 12u && up_g->tier == 6u && up_g->sphere.item == 506u);
    MHF_CHECK(!catalog->armor_next_upgrade(head, 15u, true).has_value());

    // Box slot tracking: two copies in box (slot 3 maxed Lv 12, slot 7 equipped Lv 4) -> picks slot 7 (upgradable + equipped).
    mem.store32(kGameSysPtr, kGameSys);
    mem.store16(kGameSys + 0x4B8u, 5u); // non-G rank
    // Equipped head: type=1, id=1, level=3
    mem.store8(kGameSys + 0x4C0u + 12u + 1u, 1u);
    mem.store16(kGameSys + 0x4C0u + 12u + 2u, 1u);
    mem.store16(kGameSys + 0x4C0u + 12u + 4u, 3u);
    // Box slot 3: maxed (level 11)
    mem.store8(kGameSys + 0x548u + 3u * 12u + 1u, 1u);
    mem.store16(kGameSys + 0x548u + 3u * 12u + 2u, 1u);
    mem.store16(kGameSys + 0x548u + 3u * 12u + 4u, 11u);
    // Box slot 7: equipped copy (level 3)
    mem.store8(kGameSys + 0x548u + 7u * 12u + 1u, 1u);
    mem.store16(kGameSys + 0x548u + 7u * 12u + 2u, 1u);
    mem.store16(kGameSys + 0x548u + 7u * 12u + 4u, 3u);
    // Box slot 12: weapon 1
    own(mem, 12u, 1u);

    const auto p = mhf::mhfu::read_hunter_progress(mem, symbols, *catalog);
    MHF_CHECK(p.has_value());
    if (!p) return;
    MHF_CHECK(p->weapon_box_slot(1) == 12u && p->weapon_box_slot(2) == mhf::mhfu::kNoBoxSlot);
    const auto *box = p->armor_in_box(head);
    MHF_CHECK(box != nullptr && box->box_slot == 7u && box->level == 3u && box->equipped);
}

void test_missing_symbols() {
    psprecomp::GuestMemory mem;
    MHF_CHECK(!SmithyCatalog::read(mem, {}).has_value());
}

} // namespace

int main() {
    test_reads_lines_and_branches();
    test_reads_stats();
    test_progress_and_spoilers();
    test_reads_armor();
    test_armor_upgrade_tables_and_box_tracking();
    test_groups_armor_sets();
    test_normalizes_armor_names();
    test_missing_symbols();
    return mhf::test::finish("mhfu_smithy_catalog");
}
