#include "smithy_catalog.hpp"

#include <algorithm>
#include <functional>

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

// GameSys offsets (the save's layout; the same in the four releases).
constexpr std::uint32_t kEquipped = 0x4C0u;      // 6 x 12-byte pieces, the weapon first
constexpr std::uint32_t kEquipBox = 0x548u;      // 1000 x 12-byte pieces: +1 type, +2 id
constexpr std::uint32_t kItemBox = 0x3428u;      // 1000 x {id u16, count u16}
constexpr std::uint32_t kPouch = 0x6AEA6u;       // 24 x {id u16, count u16}
constexpr std::uint32_t kAcquired = 0x6AC54u;    // u32 bitfield per item id
constexpr std::uint32_t kProgress = 0x4B8u;      // u16 hunter progress; G rank from 14
constexpr std::uint16_t kGRankProgress = 14u;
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

void read_forge(const psprecomp::GuestMemory &memory, std::uint32_t table, std::vector<WeaponNode> &nodes) {
    for (std::uint32_t i = 0; i < kMaxForgeRecords; ++i) {
        const std::uint32_t at = table + i * kForgeStride;
        if (!memory.contains(at, kForgeStride) || memory.load8(at) == kForgeEnd) return;
        const std::int16_t index = SmithyCatalog::node_index(memory.load8(at), memory.load16(at + 2u));
        if (index == kNoNode) continue;
        ForgeRecipe &forge = nodes[static_cast<std::size_t>(index)].forge;
        if (!forge.exists) forge = read_forge_record(memory, at, i); // the first record is the one the list uses
    }
}

void add_slots(const psprecomp::GuestMemory &memory, std::uint32_t at, std::uint32_t slots,
               std::vector<std::uint32_t> &held) {
    for (std::uint32_t i = 0; i < slots; ++i) {
        const std::uint16_t item = memory.load16(at + i * 4u);
        if (item < held.size()) held[item] += memory.load16(at + i * 4u + 2u);
    }
}

void mark_owned(const psprecomp::GuestMemory &memory, std::uint32_t piece, std::vector<bool> &owned) {
    const std::int16_t node = SmithyCatalog::node_index(memory.load8(piece + 1u), memory.load16(piece + 2u));
    if (node != kNoNode) owned[static_cast<std::size_t>(node)] = true;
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
    read_forge(memory, *s.weapon_forge_recipes, nodes);
    return SmithyCatalog(std::move(nodes));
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
    if (materials_in_hand(recipe.materials, progress)) return ForgeStatus::kReady;
    bool keys = false;
    for (std::size_t k = 0; k < recipe.materials.size(); ++k) {
        const Material &m = recipe.materials[k];
        if (m.item == 0u || ((recipe.keys >> k) & 1u) == 0u) continue;
        keys = true;
        if (!progress.ever_had(m.item)) return ForgeStatus::kHidden;
    }
    return keys || recipe.show != 0u ? ForgeStatus::kListed : ForgeStatus::kHidden;
}

bool SmithyCatalog::known(std::int16_t index, const HunterProgress &progress) const noexcept {
    if (index == kNoNode) return false;
    const WeaponNode &node = weapons_[static_cast<std::size_t>(index)];
    if (progress.owns(static_cast<std::size_t>(index))) return true;
    if (node.parent != kNoNode && progress.owns(static_cast<std::size_t>(node.parent))) return true;
    if (forge_status(node.forge, progress) != ForgeStatus::kHidden) return true;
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
    if (gs == 0u || !memory.contains(gs + kEquipped, kPieceSize) ||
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
    mark_owned(memory, gs + kEquipped, p.owned);
    for (std::uint32_t i = 0; i < kEquipBoxSlots; ++i) mark_owned(memory, gs + kEquipBox + i * kPieceSize, p.owned);
    p.g_rank = memory.load16(gs + kProgress) >= kGRankProgress;
    return p;
}

} // namespace mhf::mhfu
