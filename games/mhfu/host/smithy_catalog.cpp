#include "smithy_catalog.hpp"

#include <algorithm>
#include <cctype>
#include <functional>
#include <map>

namespace mhf::mhfu {
namespace {

constexpr std::uint32_t kBlademasterStride = 24u, kGunnerStride = 28u, kUpgradeStride = 28u, kForgeStride = 26u;
constexpr std::uint32_t kWeaponModels = 553u;
// Blademaster weapon record fields; a gunner record has its attack at +8.
constexpr std::uint32_t kBladeSharpRow = 8u, kBladeSharpLevel = 9u, kBladeAttack = 10u, kBladeDefense = 12u,
                        kBladeAffinity = 13u, kBladeElement = 14u, kBladeStatus = 16u, kBladeSlots = 18u,
                        kGunAttack = 8u;
constexpr std::uint32_t kSharpRowsPerClass = 8u, kSharpRows = 40u, kSharpRowSize = 14u;
constexpr std::uint16_t kSharpBase = 150u, kSharpStep = 50u, kSharpCap = 450u;
constexpr std::uint32_t kUpgradeChildren = 16u; // 5 x u16 weapon ids, 0 = none
constexpr std::size_t kMaxChildren = 5u;
constexpr std::uint32_t kMaxForgeRecords = 4096u;
constexpr std::uint8_t kForgeEnd = 0xFFu;
// Armor: five table pointers (ArmorPart order) sit just before the weapon model classes; 40-byte records.
constexpr std::uint32_t kArmorTablesBefore = 20u, kArmorStride = 40u;
constexpr std::uint32_t kArmorFlags = 4u, kArmorRarity = 5u, kArmorPrice = 8u, kArmorDefense = 12u,
                        kArmorResist = 13u, kArmorSlots = 19u, kArmorSkills = 30u;

// GameSys offsets (the save's layout; the same in the four releases).
constexpr std::uint32_t kEquipped = 0x4C0u;      // 6 x 12-byte pieces, the weapon first
constexpr std::uint32_t kEquipBox = 0x548u;      // 1000 x 12-byte pieces: +1 type, +2 id
constexpr std::uint32_t kItemBox = 0x3428u;      // 1000 x {id u16, count u16}
constexpr std::uint32_t kPouch = 0x6AEA6u;       // 24 x {id u16, count u16}
constexpr std::uint32_t kAcquired = 0x6AC54u;    // u32 bitfield per item id
constexpr std::uint32_t kProgress = 0x4B8u;      // u16 hunter progress; G rank from 14
constexpr std::uint16_t kGRankProgress = 14u;
constexpr std::uint32_t kEquippedPieces = 6u;
constexpr std::uint32_t kPieceSize = 12u, kEquipBoxSlots = 1000u, kItemBoxSlots = 1000u, kPouchSlots = 24u;
constexpr std::uint32_t kAcquiredWords = (kItemIds + 31u) / 32u;

Materials read_materials(const psprecomp::GuestMemory &memory, std::uint32_t at) noexcept {
    Materials out{};
    for (std::size_t k = 0; k < out.size(); ++k) {
        out[k] = {memory.load16(at + static_cast<std::uint32_t>(k) * 4u),
                  memory.load16(at + static_cast<std::uint32_t>(k) * 4u + 2u)};
    }
    return out;
}

// The attack as the game shows it (raw * the class multiplier / 100), and the blademaster stats.
void read_stats(const psprecomp::GuestMemory &memory, const SmithySymbols &s, std::uint32_t at, bool blademaster,
                WeaponNode &node) noexcept {
    if (node.weapon_class >= kWeaponClasses) return;
    WeaponStats &st = node.stats;
    const std::uint32_t multiplier = memory.load32(*s.attack_multipliers + node.weapon_class * 4u);
    st.attack = static_cast<std::uint16_t>(memory.load16(at + (blademaster ? kBladeAttack : kGunAttack)) * multiplier / 100u);
    if (!blademaster) return;
    st.affinity = static_cast<std::int8_t>(memory.load8(at + kBladeAffinity));
    st.defense = memory.load8(at + kBladeDefense);
    st.slots = memory.load8(at + kBladeSlots);
    st.element = memory.load8(at + kBladeElement);
    st.element_value = static_cast<std::uint16_t>(memory.load8(at + kBladeElement + 1u) * 10u);
    st.status = memory.load8(at + kBladeStatus);
    st.status_value = static_cast<std::uint16_t>(memory.load8(at + kBladeStatus + 1u) * 10u);
    // The game's own rule: maximum 150 + 50 per level (Sharpness+1 adds 50 more, up to 450).
    st.sharpness_max = static_cast<std::uint16_t>(
        std::min<std::uint32_t>(kSharpBase + kSharpStep * memory.load8(at + kBladeSharpLevel), kSharpCap));
    const std::uint32_t row = memory.load8(at + kBladeSharpRow);
    const std::uint32_t group = memory.load32(*s.sharpness_class_rows + node.weapon_class * 4u);
    if (row >= kSharpRowsPerClass || group < *s.sharpness_rows ||
        group - *s.sharpness_rows > (kSharpRows - kSharpRowsPerClass) * kSharpRowSize) return;
    for (std::uint32_t tier = 0; tier < st.sharpness.size(); ++tier) {
        st.sharpness[tier] = memory.load16(group + row * kSharpRowSize + tier * 2u);
    }
}

void read_weapons(const psprecomp::GuestMemory &memory, const SmithySymbols &s, std::uint8_t type,
                  std::uint16_t count, std::vector<WeaponNode> &out) {
    const bool blademaster = type == kBlademasterType;
    const std::uint32_t table = blademaster ? *s.blademaster_weapons : *s.gunner_weapons;
    const std::uint32_t stride = blademaster ? kBlademasterStride : kGunnerStride;
    for (std::uint16_t id = 0; id < count; ++id) {
        const std::uint32_t at = table + id * stride;
        WeaponNode node;
        node.type = type;
        node.id = id;
        const std::uint16_t model = memory.load16(at);
        if (model < kWeaponModels) node.weapon_class = memory.load8(*s.weapon_model_classes + model);
        node.rarity = memory.load8(at + 2u);
        node.price = memory.load32(at + 4u);
        read_stats(memory, s, at, blademaster, node);
        out.push_back(std::move(node));
    }
}

void link_upgrades(const psprecomp::GuestMemory &memory, std::uint32_t table, std::uint8_t type, std::uint16_t count,
                   std::vector<WeaponNode> &nodes) {
    for (std::uint16_t id = 0; id < count; ++id) {
        const std::uint32_t at = table + id * kUpgradeStride;
        const std::int16_t from = SmithyCatalog::node_index(type, id);
        nodes[static_cast<std::size_t>(from)].upgrade = read_materials(memory, at);
        for (std::size_t k = 0; k < kMaxChildren; ++k) {
            const std::uint16_t child_id = memory.load16(at + kUpgradeChildren + static_cast<std::uint32_t>(k) * 2u);
            const std::int16_t child = child_id == 0u ? kNoNode : SmithyCatalog::node_index(type, child_id);
            if (child == kNoNode || child == from) continue;
            auto &to = nodes[static_cast<std::size_t>(child)];
            if (to.parent == kNoNode) to.parent = from;
            nodes[static_cast<std::size_t>(from)].children.push_back(child);
        }
    }
}

// A 26-byte forge record: +0 type, +1 show, +2 id, +4 four materials, +20 key flags.
ForgeRecipe read_forge_record(const psprecomp::GuestMemory &memory, std::uint32_t at, std::uint32_t index) {
    ForgeRecipe r;
    r.exists = true;
    r.index = static_cast<std::uint16_t>(index);
    r.show = memory.load8(at + 1u);
    r.materials = read_materials(memory, at + 4u);
    for (std::uint32_t k = 0; k < 4u; ++k) {
        if (memory.load8(at + 20u + k) != 0u) r.keys |= static_cast<std::uint8_t>(1u << k);
    }
    return r;
}

// Fills each item's recipe from a forge table; find(type, id) gives the item's recipe or nullptr.
template <typename Find> void read_forge(const psprecomp::GuestMemory &memory, std::uint32_t table, Find find) {
    for (std::uint32_t i = 0; i < kMaxForgeRecords; ++i) {
        const std::uint32_t at = table + i * kForgeStride;
        if (!memory.contains(at, kForgeStride) || memory.load8(at) == kForgeEnd) return;
        ForgeRecipe *forge = find(memory.load8(at), memory.load16(at + 2u));
        if (forge != nullptr && !forge->exists) *forge = read_forge_record(memory, at, i); // the first record wins, as in the list
    }
}

// Every armor record, in ArmorPart order; empty when a table is out of reach.
std::vector<ArmorPiece> read_armor(const psprecomp::GuestMemory &memory, std::uint32_t model_classes) {
    std::vector<ArmorPiece> armor;
    if (model_classes < kArmorTablesBefore || !memory.contains(model_classes - kArmorTablesBefore, 20u)) return armor;
    for (std::size_t part = 0; part < kArmorParts; ++part) {
        const std::uint32_t table = memory.load32(model_classes - kArmorTablesBefore + static_cast<std::uint32_t>(part) * 4u);
        if (!memory.contains(table, kArmorPieces[part] * kArmorStride)) return {};
        for (std::uint16_t id = 0; id < kArmorPieces[part]; ++id) {
            const std::uint32_t at = table + id * kArmorStride;
            ArmorPiece p;
            p.part = static_cast<ArmorPart>(part);
            p.id = id;
            p.flags = memory.load8(at + kArmorFlags);
            p.rarity = memory.load8(at + kArmorRarity);
            p.price = memory.load32(at + kArmorPrice);
            p.defense = memory.load8(at + kArmorDefense);
            for (std::uint32_t k = 0; k < p.resist.size(); ++k) {
                p.resist[k] = static_cast<std::int8_t>(memory.load8(at + kArmorResist + k));
            }
            p.slots = memory.load8(at + kArmorSlots);
            for (std::uint32_t k = 0; k < p.skills.size(); ++k) {
                p.skills[k] = {memory.load8(at + kArmorSkills + k * 2u),
                               static_cast<std::int8_t>(memory.load8(at + kArmorSkills + k * 2u + 1u))};
            }
            armor.push_back(p);
        }
    }
    return armor;
}

void add_slots(const psprecomp::GuestMemory &memory, std::uint32_t at, std::uint32_t slots,
               std::vector<std::uint32_t> &held) {
    for (std::uint32_t i = 0; i < slots; ++i) {
        const std::uint16_t item = memory.load16(at + i * 4u);
        if (item < held.size()) held[item] += memory.load16(at + i * 4u + 2u);
    }
}

// A 12-byte equipment piece (+1 type, +2 id): a weapon node or an armor piece. Owned one-gender armor tells the
// hunter's gender, as the forge only lists the hunter's own.
void mark_owned(const psprecomp::GuestMemory &memory, std::uint32_t piece, const SmithyCatalog &catalog,
                HunterProgress &p) {
    const std::uint8_t type = memory.load8(piece + 1u);
    const std::uint16_t id = memory.load16(piece + 2u);
    if (const std::int16_t node = SmithyCatalog::node_index(type, id); node != kNoNode) {
        p.owned[static_cast<std::size_t>(node)] = true;
        return;
    }
    const std::int16_t index = SmithyCatalog::armor_index(type, id);
    if (id == 0u || index == kNoNode || static_cast<std::size_t>(index) >= p.owned_armor.size()) return;
    p.owned_armor[static_cast<std::size_t>(index)] = true;
    const std::uint8_t gender = catalog.armor()[static_cast<std::size_t>(index)].flags & (kArmorMale | kArmorFemale);
    if (gender == kArmorMale || gender == kArmorFemale) p.gender = gender;
}

} // namespace

std::int16_t SmithyCatalog::node_index(std::uint8_t type, std::uint16_t id) noexcept {
    if (type == kBlademasterType && id < kBlademasterWeapons) return static_cast<std::int16_t>(id);
    if (type == kGunnerType && id < kGunnerWeapons) return static_cast<std::int16_t>(kBlademasterWeapons + id);
    return kNoNode;
}

std::optional<SmithyCatalog> SmithyCatalog::read(const psprecomp::GuestMemory &memory, const SmithySymbols &s) {
    if (!s.complete() || !memory.contains(*s.blademaster_weapons, kBlademasterWeapons * kBlademasterStride) ||
        !memory.contains(*s.gunner_weapons, kGunnerWeapons * kGunnerStride) ||
        !memory.contains(*s.blademaster_upgrades, kBlademasterWeapons * kUpgradeStride) ||
        !memory.contains(*s.gunner_upgrades, kGunnerWeapons * kUpgradeStride) ||
        !memory.contains(*s.weapon_model_classes, kWeaponModels) ||
        !memory.contains(*s.attack_multipliers, kWeaponClasses * 4u) ||
        !memory.contains(*s.sharpness_class_rows, kWeaponClasses * 4u) ||
        !memory.contains(*s.sharpness_rows, kSharpRows * kSharpRowSize)) {
        return std::nullopt;
    }
    std::vector<WeaponNode> nodes;
    nodes.reserve(kBlademasterWeapons + kGunnerWeapons);
    read_weapons(memory, s, kBlademasterType, kBlademasterWeapons, nodes);
    read_weapons(memory, s, kGunnerType, kGunnerWeapons, nodes);
    link_upgrades(memory, *s.blademaster_upgrades, kBlademasterType, kBlademasterWeapons, nodes);
    link_upgrades(memory, *s.gunner_upgrades, kGunnerType, kGunnerWeapons, nodes);
    read_forge(memory, *s.weapon_forge_recipes, [&](std::uint8_t type, std::uint16_t id) -> ForgeRecipe * {
        const std::int16_t i = node_index(type, id);
        return i == kNoNode ? nullptr : &nodes[static_cast<std::size_t>(i)].forge;
    });
    std::vector<ArmorPiece> armor;
    if (s.armor_forge_recipes) armor = read_armor(memory, *s.weapon_model_classes);
    if (!armor.empty()) {
        read_forge(memory, *s.armor_forge_recipes, [&](std::uint8_t type, std::uint16_t id) -> ForgeRecipe * {
            const std::int16_t i = armor_index(type, id);
            return i == kNoNode ? nullptr : &armor[static_cast<std::size_t>(i)].forge;
        });
    }
    std::vector<SkillTiers> skills;
    if (s.skill_activations) {
        // Tree 0 is no skill; the table ends at a tree id of 0xFF.
        constexpr std::uint32_t kRecord = 7u, kMaxTrees = 256u;
        for (std::uint32_t t = 0; t < kMaxTrees && memory.contains(*s.skill_activations + t * kRecord, kRecord); ++t) {
            const std::uint32_t at = *s.skill_activations + t * kRecord;
            if (t > 0u && memory.load8(at) == 0xFFu) break;
            SkillTiers tiers{};
            for (std::size_t k = 0; k < tiers.size() && t > 0u; ++k) tiers[k] = memory.load8(at + 1u + k);
            skills.push_back(tiers);
        }
    }
    return SmithyCatalog(std::move(nodes), std::move(armor), std::move(skills));
}

std::uint8_t SmithyCatalog::skill(std::uint8_t tree, int points) const noexcept {
    if (tree >= skills_.size()) return 0u;
    const SkillTiers &t = skills_[tree];
    if (points >= 20) return t[5];
    if (points >= 15) return t[4];
    if (points >= 10) return t[3];
    if (points <= -20) return t[0];
    if (points <= -15) return t[1];
    if (points <= -10) return t[2];
    return 0u;
}

std::int16_t SmithyCatalog::armor_index(std::uint8_t part, std::uint16_t id) noexcept {
    if (part >= kArmorParts || id >= kArmorPieces[part]) return kNoNode;
    std::uint16_t before = 0;
    for (std::size_t k = 0; k < part; ++k) before = static_cast<std::uint16_t>(before + kArmorPieces[k]);
    return static_cast<std::int16_t>(before + id);
}

std::vector<TreeCell> SmithyCatalog::tree(std::uint8_t weapon_class) const {
    std::vector<TreeCell> cells;
    std::vector<bool> placed(weapons_.size(), false);
    std::uint16_t next_row = 0;
    const std::function<void(std::int16_t, std::uint8_t, std::uint16_t)> place = [&](std::int16_t index,
                                                                                    std::uint8_t column,
                                                                                    std::uint16_t row) {
        placed[static_cast<std::size_t>(index)] = true;
        cells.push_back({index, column, row});
        bool first = true;
        for (const std::int16_t child : weapons_[static_cast<std::size_t>(index)].children) {
            const WeaponNode &next = weapons_[static_cast<std::size_t>(child)];
            if (placed[static_cast<std::size_t>(child)] || next.weapon_class != weapon_class) continue;
            place(child, static_cast<std::uint8_t>(column + 1u), first ? row : next_row++);
            first = false;
        }
    };
    for (std::size_t i = 0; i < weapons_.size(); ++i) {
        const WeaponNode &node = weapons_[i];
        // Newer classes branch off older ones (a long sword from a great sword): such a weapon starts its own line.
        const bool root = node.parent == kNoNode ||
                          weapons_[static_cast<std::size_t>(node.parent)].weapon_class != weapon_class;
        const bool in_tree = node.forge.exists || !node.children.empty() || node.parent != kNoNode;
        if (node.id == 0u || node.weapon_class != weapon_class || !root || !in_tree || placed[i]) continue;
        place(static_cast<std::int16_t>(i), 0u, next_row++);
    }
    return cells;
}

bool SmithyCatalog::materials_in_hand(const Materials &materials, const HunterProgress &progress) noexcept {
    for (const Material &m : materials) {
        if (m.item != 0u && progress.count(m.item) < m.count) return false;
    }
    return true;
}

ForgeStatus SmithyCatalog::forge_status(const ForgeRecipe &recipe, const HunterProgress &progress) noexcept {
    if (!recipe.exists || (recipe.show == kForgeShowGRank && !progress.g_rank)) return ForgeStatus::kHidden;
    const bool has_mat =
        std::any_of(recipe.materials.begin(), recipe.materials.end(), [](const Material &m) { return m.item != 0u; });
    if (has_mat && materials_in_hand(recipe.materials, progress)) return ForgeStatus::kReady;
    bool keys = false;
    bool all_seen = has_mat;
    for (std::size_t k = 0; k < recipe.materials.size(); ++k) {
        const Material &m = recipe.materials[k];
        if (m.item == 0u) continue;
        if (!progress.ever_had(m.item)) all_seen = false;
        if (((recipe.keys >> k) & 1u) == 0u) continue;
        keys = true;
        if (!progress.ever_had(m.item)) return ForgeStatus::kHidden;
    }
    return keys || recipe.show != 0u || all_seen ? ForgeStatus::kListed : ForgeStatus::kHidden;
}

bool SmithyCatalog::known(std::int16_t index, const HunterProgress &progress) const noexcept {
    if (index == kNoNode) return false;
    const WeaponNode &node = weapons_[static_cast<std::size_t>(index)];
    if (progress.owns(static_cast<std::size_t>(index))) return true;
    if (node.parent != kNoNode && progress.owns(static_cast<std::size_t>(node.parent))) return true;
    if (forge_status(node.forge, progress) != ForgeStatus::kHidden) return true;
    // MH Wilds-style reveal: an upgrade whose parent is already owned or listed at the forge and whose upgrade
    // materials have all been discovered (gated by G rank for Rare 8+). Avoids floating mid-tree reveals.
    if (node.parent != kNoNode && (node.rarity < 7u || progress.g_rank)) {
        const WeaponNode &parent = weapons_[static_cast<std::size_t>(node.parent)];
        const bool parent_reached = progress.owns(static_cast<std::size_t>(node.parent)) ||
                                    forge_status(parent.forge, progress) != ForgeStatus::kHidden;
        if (parent_reached) {
            bool has_mat = false;
            bool all_seen = true;
            for (const Material &m : node.upgrade) {
                if (m.item == 0u) continue;
                has_mat = true;
                if (!progress.ever_had(m.item)) {
                    all_seen = false;
                    break;
                }
            }
            if (has_mat && all_seen) return true;
        }
    }
    // Before an owned weapon: walk down the upgrades (the tables have no cycles; the depth cap guards against one).
    std::vector<std::int16_t> stack(node.children);
    for (std::size_t steps = 0; !stack.empty() && steps < weapons_.size(); ++steps) {
        const std::int16_t next = stack.back();
        stack.pop_back();
        if (progress.owns(static_cast<std::size_t>(next))) return true;
        const auto &more = weapons_[static_cast<std::size_t>(next)].children;
        stack.insert(stack.end(), more.begin(), more.end());
    }
    return false;
}

std::optional<HunterProgress> read_hunter_progress(const psprecomp::GuestMemory &memory, const SmithySymbols &s,
                                                   const SmithyCatalog &catalog) {
    if (!s.game_sys || !memory.contains(*s.game_sys, 4u)) return std::nullopt;
    const std::uint32_t gs = memory.load32(*s.game_sys);
    if (gs == 0u || !memory.contains(gs + kEquipped, kEquippedPieces * kPieceSize) ||
        !memory.contains(gs + kEquipBox, kEquipBoxSlots * kPieceSize) ||
        !memory.contains(gs + kItemBox, kItemBoxSlots * 4u) || !memory.contains(gs + kPouch, kPouchSlots * 4u) ||
        !memory.contains(gs + kAcquired, kAcquiredWords * 4u) || !memory.contains(gs + kProgress, 2u)) {
        return std::nullopt;
    }
    HunterProgress p;
    p.held.assign(kItemIds, 0u);
    add_slots(memory, gs + kItemBox, kItemBoxSlots, p.held);
    add_slots(memory, gs + kPouch, kPouchSlots, p.held);
    p.acquired.resize(kAcquiredWords);
    for (std::uint32_t w = 0; w < kAcquiredWords; ++w) p.acquired[w] = memory.load32(gs + kAcquired + w * 4u);
    p.owned.assign(catalog.weapons().size(), false);
    p.owned_armor.assign(catalog.armor().size(), false);
    for (std::uint32_t i = 0; i < kEquippedPieces; ++i) mark_owned(memory, gs + kEquipped + i * kPieceSize, catalog, p);
    bool has_empty_slot = false;
    for (std::uint32_t i = 0; i < kEquipBoxSlots; ++i) {
        const std::uint32_t piece = gs + kEquipBox + i * kPieceSize;
        if (memory.load8(piece + 1u) == 0u && memory.load16(piece + 2u) == 0u) has_empty_slot = true;
        mark_owned(memory, piece, catalog, p);
    }
    p.box_full = !has_empty_slot;
    p.g_rank = memory.load16(gs + kProgress) >= kGRankProgress;
    if (memory.load8(gs + kEquipped + 1u) == kGunnerType) p.weapon_type = kGunnerType;
    return p;
}

namespace {

// A name's words: split at spaces and where a word runs into the next ("RathalosSoul" -> "Rathalos", "Soul").
std::vector<std::string> name_words(const std::string &name) {
    std::vector<std::string> words;
    std::string word;
    for (std::size_t i = 0; i < name.size(); ++i) {
        const char c = name[i];
        const bool joined = i > 0u && std::islower(static_cast<unsigned char>(name[i - 1u])) != 0 &&
                            std::isupper(static_cast<unsigned char>(c)) != 0;
        if (c == ' ' || joined) {
            if (!word.empty()) words.push_back(std::move(word));
            word.clear();
        }
        if (c != ' ') word.push_back(c);
    }
    if (!word.empty()) words.push_back(std::move(word));
    return words;
}

// Expands Capcom's 20-char PSP truncations and inconsistent prefixes so split armor sets share one stem.
std::vector<std::string> normalize_armor_words(std::vector<std::string> words) {
    static constexpr std::pair<const char *, const char *> kAliases[] = {
        {"Boreals", "Borealis"}, {"Hrt", "Heart"},    {"Mastr", "Master"},  {"Puppt", "Puppet"},
        {"Rd", "Red"},           {"Bl", "Blue"},      {"Blu", "Blue"},      {"Rthan", "Rathian"},
        {"Rthian", "Rathian"},   {"Spr", "Spirit"},   {"Sprt", "Spirit"},   {"Suprem", "Supreme"},
        {"Suprm", "Supreme"},    {"Suprme", "Supreme"},
    };
    for (std::string &w : words) {
        for (const auto &[from, to] : kAliases) {
            if (w == from) {
                w = to;
                break;
            }
        }
    }
    for (std::size_t i = 0; i + 1u < words.size(); ++i) {
        if (words[i] == "Guard" && words[i + 1u] == "Spirit") {
            words[i] = "Guardian";
        } else if (words[i] == "Rath" && words[i + 1u] == "Heart") {
            words[i] = "Rathian";
        } else if (words[i] == "Rath" && words[i + 1u] == "Soul") {
            words[i] = "Rathalos";
        }
    }
    std::vector<std::string> out;
    out.reserve(words.size() + 1u);
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (words[i] == "Garuga" && (out.empty() || out.back() != "Yian")) out.emplace_back("Yian");
        out.push_back(std::move(words[i]));
    }
    return out;
}

} // namespace

std::string normalize_armor_name(const std::string &name) {
    const std::vector<std::string> words = normalize_armor_words(name_words(name));
    std::string out;
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (i > 0u) out.push_back(' ');
        out += words[i];
    }
    return out;
}

std::vector<ArmorSet> group_armor_sets(const std::vector<ArmorPiece> &armor, const std::vector<std::string> &names) {
    // A part's own words ("Helm", "Greaves"): seen in one part only, or nine times in ten when seen three times or more.
    std::vector<std::vector<std::string>> words(armor.size());
    std::map<std::string, std::array<int, kArmorParts>> seen;
    for (std::size_t i = 0; i < armor.size() && i < names.size(); ++i) {
        if (armor[i].id == 0u) continue;
        words[i] = normalize_armor_words(name_words(names[i]));
        for (const std::string &w : words[i]) ++seen[w][static_cast<std::size_t>(armor[i].part)];
    }
    const auto part_word = [&](const std::string &w) {
        const auto &counts = seen[w];
        int total = 0, most = 0;
        for (const int n : counts) {
            total += n;
            most = std::max(most, n);
        }
        return most == total || (total >= 3 && most * 10 >= total * 9);
    };
    // Groups: the rest of the name and the rarity. A piece without a name stays alone.
    std::map<std::string, std::size_t> group_of;
    std::vector<std::vector<std::int16_t>> groups;
    for (std::size_t i = 0; i < words.size(); ++i) {
        if (armor[i].id == 0u) continue;
        std::string stem;
        for (const std::string &w : words[i]) {
            if (!part_word(w)) stem += w + " ";
        }
        if (stem.empty()) stem = words[i].empty() ? "#" + std::to_string(i) : names[i]; // nothing left: on its own
        const std::string key = std::to_string(armor[i].rarity) + ":" + stem;
        const auto [it, added] = group_of.emplace(key, groups.size());
        if (added) groups.emplace_back();
        groups[it->second].push_back(static_cast<std::int16_t>(i));
    }
    std::vector<ArmorSet> sets;
    for (const auto &group : groups) {
        for (const std::uint8_t cls : {kArmorBlademaster, kArmorGunner}) {
            const std::uint8_t other = cls == kArmorBlademaster ? kArmorGunner : kArmorBlademaster;
            const std::size_t first_of_class = sets.size();
            for (const std::uint8_t gender : {kArmorMale, kArmorFemale}) {
                ArmorSet set;
                set.flags = static_cast<std::uint8_t>(cls | gender);
                bool any = false;
                for (std::size_t part = 0; part < kArmorParts; ++part) {
                    // The class's own piece over one both wear; then the first for blademasters, the last for gunners.
                    std::int16_t pick = kNoNode;
                    bool pick_own = false;
                    for (const std::int16_t i : group) {
                        const ArmorPiece &p = armor[static_cast<std::size_t>(i)];
                        if (static_cast<std::size_t>(p.part) != part || (p.flags & cls) == 0u || (p.flags & gender) == 0u) continue;
                        const bool own = (p.flags & other) == 0u;
                        if (pick == kNoNode || (own && !pick_own) || (own == pick_own && cls == kArmorGunner)) {
                            pick = i;
                            pick_own = own;
                        }
                    }
                    if (pick == kNoNode) continue;
                    set.pieces[part] = pick;
                    set.rarity = std::max(set.rarity, armor[static_cast<std::size_t>(pick)].rarity);
                    any = true;
                }
                if (!any) continue;
                // The same pieces for both genders: one set.
                if (sets.size() > first_of_class && sets.back().pieces == set.pieces) {
                    sets.back().flags |= gender;
                } else {
                    sets.push_back(set);
                }
            }
        }
    }
    return sets;
}

} // namespace mhf::mhfu
