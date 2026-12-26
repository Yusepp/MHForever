#include "item_loadouts.hpp"
#include "gathering_logic.hpp"
#include "item_icons.hpp"
#include "master_text.hpp"

#include "mh_ui_style.hpp"
#include "quest_player.hpp"
#include "radial_wheel_art.hpp"

#include <algorithm>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <numbers>
#include <sstream>

namespace mhf::mhfu {
namespace {

// Verified identical across EU (ULES01213), US (ULUS10391), JP (ULJM05500) and FUComplete.
constexpr std::uint32_t kGameSysQuestPhase = 0x2Eu;
constexpr std::uint32_t kGameSysSaveBase = 0x4A0u;
constexpr std::uint32_t kGameSysEquippedBase = kGameSysSaveBase + 0x20u;    // 6 x 12 bytes (Weapon, Legs, Head, Chest, Arms, Waist)
constexpr std::uint32_t kGameSysEquipBoxBase = kGameSysSaveBase + 0xA8u;    // 1000 x 12 bytes
constexpr std::uint32_t kGameSysEquipIdxBase = kGameSysSaveBase + 16416u;   // u16[6] indices into Equipment Box (Weapon, Legs, Head, Chest, Arms, Waist)
constexpr std::uint32_t kGameSysBoxBase = 0x3428u;                          // 1000 x 4 bytes
constexpr std::uint32_t kGameSysPouchBase = 0x6AEA6u;                       // 24 x 4 bytes
constexpr std::uint32_t kSlotSize = 4u;
constexpr std::uint32_t kEquipPieceSize = 12u;
constexpr std::uint16_t kBoxStackLimit = 99u;
constexpr std::uint16_t kEquipIndexNone = 0xFFFFu;
constexpr std::uint8_t kQuestPhaseActive = 2u;
constexpr std::uint8_t kQuestPhasePostClear = 3u;
constexpr int kTabs = 4; // Items, Armor, Radial, Wishlist
constexpr std::uint64_t kBoxHeartbeatUs = 80'000u;   // disappears promptly (~2-3 frames) when closing the box
constexpr std::uint64_t kPanelHeartbeatUs = 500'000u; // with the loadout panel open over it
constexpr std::uint64_t kSelectHoldOpenUs = 350'000u; // hold SELECT 0.35s to open Loadouts; tap SELECT to Sort
constexpr std::uint64_t kSortPulseUs = 50'000u;       // brief SELECT pulse forwarded to MHFU for native Sort

// The radial menu's sets, each holding one kind (radial_kind_of_set).
constexpr const char *kRadialSetNames[kRadialSets] = {"Items", "Combinations", "Ammo & Coatings", "Gestures"};
constexpr std::size_t kMaxLoadoutNameLen = 16u;

constexpr std::array<std::array<const char *, 3>, 3> kOskPages{{
    {"ABCDEFGHIJ", "KLMNOPQRST", "UVWXYZ-_/+"},
    {"abcdefghij", "klmnopqrst", "uvwxyz-_/+"},
    {"0123456789", "!@#$%&()[]", ".,:;'-_/+?"},
}};
constexpr std::array<const char *, 3> kOskPageNames{{"ABC", "abc", "123"}};
constexpr std::array<const char *, 4> kOskActions{{"Space", "Del", "Clear", "OK"}};

std::string sanitize_loadout_name(std::string raw) {
    std::string out;
    out.reserve(std::min(raw.size(), kMaxLoadoutNameLen));
    for (char ch : raw) {
        const auto c = static_cast<unsigned char>(ch);
        if (c >= 0x20u && c <= 0x7Eu) {
            out.push_back(ch);
            if (out.size() >= kMaxLoadoutNameLen) break;
        }
    }
    while (!out.empty() && out.front() == ' ') out.erase(out.begin());
    while (!out.empty() && out.back() == ' ') out.pop_back();
    return out;
}

ItemSlot read_slot(const psprecomp::GuestMemory &memory, std::uint32_t base, std::size_t idx) noexcept {
    const std::uint32_t addr = base + static_cast<std::uint32_t>(idx) * kSlotSize;
    return {memory.load16(addr), memory.load16(addr + 2u)};
}

void write_slot(psprecomp::GuestMemory &memory, std::uint32_t base, std::size_t idx, ItemSlot s) noexcept {
    const std::uint32_t addr = base + static_cast<std::uint32_t>(idx) * kSlotSize;
    memory.store16(addr, s.count > 0u ? s.id : 0u);
    memory.store16(addr + 2u, s.id > 0u ? s.count : 0u);
}

EquipPiece read_piece(const psprecomp::GuestMemory &memory, std::uint32_t addr) noexcept {
    EquipPiece p{};
    for (std::uint32_t i = 0; i < kEquipPieceSize; ++i) p[i] = memory.load8(addr + i);
    return p;
}

void write_piece(psprecomp::GuestMemory &memory, std::uint32_t addr, const EquipPiece &p) noexcept {
    for (std::uint32_t i = 0; i < kEquipPieceSize; ++i) memory.store8(addr + i, p[i]);
}

bool piece_non_empty(const EquipPiece &p) noexcept {
    // MHFU 12-byte equipment record: byte 0 = level/flags, byte 1 = equip type (1..7), bytes 2..3 = u16 id.
    return p[1] != 0u || p[2] != 0u || p[3] != 0u;
}

std::uint32_t valid_game_sys(const psprecomp::GuestMemory &memory, ItemLoadoutsSymbols symbols) noexcept {
    if (!symbols.complete() || !readable_word_address(memory, *symbols.game_sys)) return 0u;
    const std::uint32_t gs = memory.load32(*symbols.game_sys);
    if (gs == 0u || !memory.contains(gs + kGameSysQuestPhase, 1u) ||
        !memory.contains(gs + kGameSysEquippedBase, static_cast<std::uint32_t>(kEquipSlots) * kEquipPieceSize) ||
        !memory.contains(gs + kGameSysEquipBoxBase, static_cast<std::uint32_t>(kEquipBoxSlots) * kEquipPieceSize) ||
        !memory.contains(gs + kGameSysEquipIdxBase, static_cast<std::uint32_t>(kEquipSlots) * 2u) ||
        !memory.contains(gs + kGameSysPouchBase, static_cast<std::uint32_t>(kItemPouchSlots) * kSlotSize) ||
        !memory.contains(gs + kGameSysBoxBase, static_cast<std::uint32_t>(kItemBoxSlots) * kSlotSize)) {
        return 0u;
    }
    return gs;
}

std::size_t count_non_empty_items(const ItemLoadoutPreset &p) noexcept {
    std::size_t n = 0;
    for (const auto &s : p.slots) {
        if (s.id != 0u && s.count > 0u) ++n;
    }
    return n;
}

std::size_t count_non_empty_armor(const ArmorLoadoutPreset &p) noexcept {
    std::size_t n = 0;
    for (const auto &piece : p.pieces) {
        if (piece_non_empty(piece)) ++n;
    }
    return n;
}

struct EquipMeta {
    std::optional<std::uint8_t> weapon_class;
    std::uint8_t rarity{0u};
};

EquipMeta resolve_equip_meta(const psprecomp::GuestMemory &memory, const ItemLoadoutsSymbols &symbols,
                             std::size_t raw_slot, const EquipPiece &piece) noexcept {
    EquipMeta meta{};
    if (!piece_non_empty(piece)) return meta;
    const std::uint16_t piece_id = static_cast<std::uint16_t>(piece[2]) | (static_cast<std::uint16_t>(piece[3]) << 8u);
    constexpr std::uint32_t kBlademasterCount = 1150u;
    constexpr std::uint32_t kBlademasterStride = 24u;
    constexpr std::uint32_t kGunnerCount = 354u;
    constexpr std::uint32_t kGunnerStride = 28u;
    constexpr std::uint32_t kWeaponModels = 553u;
    constexpr std::uint32_t kArmorStride = 40u;

    if (raw_slot == 0u) {
        if (!symbols.weapon_model_classes) return meta;
        std::uint32_t entry = 0u;
        if (piece[1] == 5u && symbols.blademaster_weapons && piece_id < kBlademasterCount) {
            entry = *symbols.blademaster_weapons + static_cast<std::uint32_t>(piece_id) * kBlademasterStride;
        } else if (piece[1] == 6u && symbols.gunner_weapons && piece_id < kGunnerCount) {
            entry = *symbols.gunner_weapons + static_cast<std::uint32_t>(piece_id) * kGunnerStride;
        }
        if (entry != 0u && memory.contains(entry, 4u)) {
            const std::uint16_t model = memory.load16(entry);
            meta.rarity = std::min<std::uint8_t>(memory.load8(entry + 2u), 9u);
            if (model < kWeaponModels && memory.contains(*symbols.weapon_model_classes + model, 1u)) {
                const std::uint8_t cls = memory.load8(*symbols.weapon_model_classes + model);
                if (cls < 11u) meta.weapon_class = cls;
            }
        }
        return meta;
    }

    // Armor tables (Legs=0, Head=1, Chest=2, Arms=3, Waist=4) are pointed to by u32[5] immediately before mh_weapon_model_classes.
    if (raw_slot >= 1u && raw_slot <= 5u && symbols.weapon_model_classes && *symbols.weapon_model_classes >= 20u) {
        const std::uint32_t ptr_addr = *symbols.weapon_model_classes - 20u + static_cast<std::uint32_t>(raw_slot - 1u) * 4u;
        if (readable_word_address(memory, ptr_addr)) {
            const std::uint32_t table = memory.load32(ptr_addr);
            const std::uint32_t entry = table + static_cast<std::uint32_t>(piece_id) * kArmorStride;
            if (table != 0u && piece_id < 512u && memory.contains(entry + 5u, 1u)) {
                meta.rarity = std::min<std::uint8_t>(memory.load8(entry + 5u), 9u);
            }
        }
    }
    return meta;
}

const LoadoutSprite *pick_equip_icon(const LoadoutIcons &icons, std::size_t raw_slot, const EquipPiece &piece,
                                     std::optional<std::uint8_t> weapon_class) noexcept {
    auto use = [](const LoadoutSprite &s) -> const LoadoutSprite * { return s.valid() ? &s : nullptr; };
    switch (raw_slot) {
        case 0u:
            if (weapon_class && *weapon_class < icons.weapon_classes.size() && icons.weapon_classes[*weapon_class].valid()) {
                return &icons.weapon_classes[*weapon_class];
            }
            return use(piece[1] == 5u ? icons.weapon_blade : icons.weapon_gun);
        case 1u: return use(icons.legs);
        case 2u: return use(icons.head);
        case 3u: return use(icons.chest_armor);
        case 4u: return use(icons.arms);
        case 5u: return use(icons.waist);
        default: return nullptr;
    }
}

constexpr std::uint8_t kEquipTypeBlademaster = 5u;


std::string resolve_item_name(const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                              const std::vector<std::uint8_t> &fallback, std::uint16_t id) {
    if (auto live = read_text_entry(memory, text_res, kGroupItems, id)) return *live;
    if (auto disk = read_text_entry_from_bytes(fallback, kGroupItems, id)) return *disk;
    return "Item #" + std::to_string(id);
}

// The Start menu's name for a gesture (1 to 12): entries 1267 on in the master text's first group, in every release.
std::string resolve_gesture_name(const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                                 const std::vector<std::uint8_t> &fallback, std::uint16_t gesture) {
    constexpr std::uint32_t kGroupMenu = 0u, kFirstGesture = 1267u;
    if (gesture >= 1u && gesture <= kGestureCount) {
        const std::uint32_t entry = kFirstGesture + gesture - 1u;
        if (auto live = read_text_entry(memory, text_res, kGroupMenu, entry)) return *live;
        if (auto disk = read_text_entry_from_bytes(fallback, kGroupMenu, entry)) return *disk;
    }
    return "Gesture " + std::to_string(gesture);
}

std::string resolve_equip_name(const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                               const std::vector<std::uint8_t> &fallback, std::size_t raw_slot,
                               const EquipPiece &piece) {
    const std::uint16_t piece_id = static_cast<std::uint16_t>(piece[2]) | (static_cast<std::uint16_t>(piece[3]) << 8u);
    std::uint32_t group = kGroupBlademaster;
    switch (raw_slot) {
        case 0u: group = (piece[1] == kEquipTypeBlademaster) ? kGroupBlademaster : kGroupGunner; break;
        case 1u: group = kGroupLegs; break;
        case 2u: group = kGroupHead; break;
        case 3u: group = kGroupChest; break;
        case 4u: group = kGroupArms; break;
        case 5u: group = kGroupWaist; break;
        default: break;
    }
    if (auto live = read_text_entry(memory, text_res, group, piece_id)) return *live;
    if (auto disk = read_text_entry_from_bytes(fallback, group, piece_id)) return *disk;
    return (raw_slot == 0u ? "Weapon #" : "Armor #") + std::to_string(piece_id);
}

std::size_t count_decorations(const EquipPiece &p) noexcept {
    std::size_t n = 0;
    for (std::size_t off = 6u; off + 1u < kEquipPieceSize; off += 2u) {
        const std::uint16_t deco = static_cast<std::uint16_t>(p[off]) | (static_cast<std::uint16_t>(p[off + 1u]) << 8u);
        if (deco != 0u) ++n;
    }
    return n;
}

bool same_piece_identity(const EquipPiece &a, const EquipPiece &b) noexcept {
    // Bytes 1..3 identify equipment type and item ID; byte 0 is upgrade level/attachments, bytes 6..11 decorations.
    return a[1] == b[1] && a[2] == b[2] && a[3] == b[3];
}

bool piece_in_equip_box(const psprecomp::GuestMemory &memory, std::uint32_t gs, const EquipPiece &piece,
                        std::uint16_t hint_idx) noexcept {
    if (!piece_non_empty(piece) || gs == 0u) return false;
    if (hint_idx < kEquipBoxSlots) {
        const EquipPiece at_idx = read_piece(memory, gs + kGameSysEquipBoxBase + static_cast<std::uint32_t>(hint_idx) * kEquipPieceSize);
        if (at_idx == piece || same_piece_identity(at_idx, piece)) return true;
    }
    for (std::uint16_t b = 0; b < kEquipBoxSlots; ++b) {
        const EquipPiece cand = read_piece(memory, gs + kGameSysEquipBoxBase + static_cast<std::uint32_t>(b) * kEquipPieceSize);
        if (cand == piece || same_piece_identity(cand, piece)) return true;
    }
    return false;
}

} // namespace

ItemLoadouts::ItemLoadouts(ItemLoadoutsSymbols symbols, std::string storage_path) noexcept
    : symbols_(symbols), storage_path_(std::move(storage_path)) {}

std::string ItemLoadouts::armor_storage_path() const {
    if (storage_path_.empty()) return {};
    return storage_path_ + ".armor";
}

std::string ItemLoadouts::radial_storage_path() const {
    return storage_path_.empty() ? std::string{} : storage_path_ + ".radial";
}

void ItemLoadouts::set_radial_slot(std::size_t set, std::size_t slot, RadialSlot value) {
    if (set >= kRadialSets || slot >= kRadialSlots) return;
    radial_sets_[set][slot] = value;
    if (!storage_path_.empty()) save_radial_sets(radial_storage_path(), radial_sets_);
}

void ItemLoadouts::set_storage_path(std::string path) {
    storage_path_ = std::move(path);
    load_from_disk();
}

void ItemLoadouts::set_text_archive(std::vector<std::uint8_t> archive) {
    text_archive_ = std::move(archive);
}

void ItemLoadouts::set_icons(LoadoutIcons icons) {
    icons_ = std::move(icons);
}

namespace {

// 24 hex digits, as save_to_disk() writes a piece; false for anything else.
bool parse_piece(std::string_view hex, EquipPiece &piece) {
    if (hex.size() != piece.size() * 2u) return false;
    for (std::size_t b = 0; b < piece.size(); ++b) {
        const char *first = hex.data() + b * 2u;
        if (std::from_chars(first, first + 2, piece[b], 16).ptr != first + 2) return false;
    }
    return true;
}

} // namespace

void ItemLoadouts::load_from_disk() {
    presets_.fill({});
    armor_presets_.fill({});
    radial_sets_ = {};
    if (storage_path_.empty()) return;
    radial_sets_ = load_radial_sets(radial_storage_path());
    // Each set holds one kind; anything else (from before sets had kinds) is left out.
    for (std::size_t s = 0; s < kRadialSets; ++s)
        for (RadialSlot &slot : radial_sets_[s])
            if (slot.kind != radial_kind_of_set(s)) slot = {};

    if (std::ifstream in(storage_path_); in) {
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream iss(line);
            if (line.rfind("name ", 0) == 0) {
                std::string tag;
                std::size_t idx = 0;
                if (iss >> tag >> idx && idx < kItemLoadoutCount) {
                    std::string custom;
                    std::getline(iss >> std::ws, custom);
                    presets_[idx].name = sanitize_loadout_name(std::move(custom));
                }
                continue;
            }
            std::size_t idx = 0;
            if (!(iss >> idx) || idx >= kItemLoadoutCount) continue;
            ItemLoadoutPreset p;
            p.saved = true;
            p.name = presets_[idx].name;
            for (std::size_t s = 0; s < kItemPouchSlots; ++s) {
                std::uint16_t id = 0, count = 0;
                char colon = 0;
                if (iss >> id >> colon >> count) p.slots[s] = {id, count};
            }
            presets_[idx] = std::move(p);
        }
    }

    if (std::ifstream in(armor_storage_path()); in) {
        std::string line;
        while (std::getline(in, line)) {
            if (line.empty() || line[0] == '#') continue;
            std::istringstream iss(line);
            if (line.rfind("name ", 0) == 0) {
                std::string tag;
                std::size_t idx = 0;
                if (iss >> tag >> idx && idx < kItemLoadoutCount) {
                    std::string custom;
                    std::getline(iss >> std::ws, custom);
                    armor_presets_[idx].name = sanitize_loadout_name(std::move(custom));
                }
                continue;
            }
            std::size_t idx = 0;
            if (!(iss >> idx) || idx >= kItemLoadoutCount) continue;
            ArmorLoadoutPreset a;
            a.name = armor_presets_[idx].name;
            std::size_t parsed = 0u;
            for (std::size_t s = 0; s < kEquipSlots; ++s) {
                std::uint16_t box_idx = kEquipIndexNone;
                std::string hex;
                EquipPiece piece{};
                if (!(iss >> box_idx >> hex) || !parse_piece(hex, piece)) break; // a damaged slot ends the set
                a.box_indices[s] = box_idx;
                a.pieces[s] = piece;
                ++parsed;
            }
            if (parsed == 0u) continue;
            a.saved = true;
            armor_presets_[idx] = std::move(a);
        }
    }
}

bool write_file_atomic(const std::string &path, const std::string &content) {
    if (path.empty()) return false;
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return false;
        out << content;
        out.close();
        if (!out.good()) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return false;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) {
        std::filesystem::remove(tmp, ec);
        return false;
    }
    return true;
}

void ItemLoadouts::save_to_disk() const {
    (void)save_items_to_disk();
    (void)save_armor_to_disk();
    save_radial_to_disk();
}

bool ItemLoadouts::save_items_to_disk() const {
    if (storage_path_.empty()) return true;
    std::ostringstream out;
    out << "# MHForever item pouch loadouts (slot_index id:count ...)\n";
    for (std::size_t i = 0; i < kItemLoadoutCount; ++i) {
        if (!presets_[i].name.empty()) out << "name " << i << ' ' << presets_[i].name << '\n';
        if (!presets_[i].saved) continue;
        out << i;
        for (const ItemSlot &s : presets_[i].slots) out << ' ' << s.id << ':' << s.count;
        out << '\n';
    }
    return write_file_atomic(storage_path_, out.str());
}

bool ItemLoadouts::save_armor_to_disk() const {
    if (storage_path_.empty()) return true;
    std::ostringstream out;
    out << "# MHForever armor loadouts (slot_index box_idx hex12 ...)\n";
    for (std::size_t i = 0; i < kItemLoadoutCount; ++i) {
        if (!armor_presets_[i].name.empty()) out << "name " << i << ' ' << armor_presets_[i].name << '\n';
        if (!armor_presets_[i].saved) continue;
        out << i;
        for (std::size_t s = 0; s < kEquipSlots; ++s) {
            out << ' ' << armor_presets_[i].box_indices[s] << ' ';
            for (std::uint8_t byte : armor_presets_[i].pieces[s]) {
                out << std::hex << std::setw(2) << std::setfill('0') << static_cast<unsigned>(byte);
            }
            out << std::dec;
        }
        out << '\n';
    }
    return write_file_atomic(armor_storage_path(), out.str());
}

void ItemLoadouts::save_radial_to_disk() const {
    if (storage_path_.empty()) return;
    save_radial_sets(radial_storage_path(), radial_sets_);
}

bool ItemLoadouts::can_use_loadouts(const psprecomp::GuestMemory &memory) const noexcept {
    const std::uint32_t gs = valid_game_sys(memory, symbols_);
    if (gs == 0u) return false;
    const std::uint8_t phase = memory.load8(gs + kGameSysQuestPhase);
    return phase != kQuestPhaseActive && phase != kQuestPhasePostClear;
}

bool ItemLoadouts::has_preset(std::size_t index) const noexcept {
    return index < kItemLoadoutCount && presets_[index].saved;
}

const ItemLoadoutPreset &ItemLoadouts::preset(std::size_t index) const noexcept {
    return presets_[std::min(index, kItemLoadoutCount - 1u)];
}

LoadoutResult ItemLoadouts::save_preset(const psprecomp::GuestMemory &memory, std::size_t index) {
    if (index >= kItemLoadoutCount) return {false, "Invalid loadout slot."};
    if (!can_use_loadouts(memory)) return {false, "Only available in Village or Hall."};
    const std::uint32_t gs = valid_game_sys(memory, symbols_);
    ItemLoadoutPreset p;
    p.saved = true;
    p.name = presets_[index].name;
    for (std::size_t s = 0; s < kItemPouchSlots; ++s) {
        p.slots[s] = read_slot(memory, gs + kGameSysPouchBase, s);
    }
    presets_[index] = std::move(p);
    if (!save_items_to_disk()) return {false, "Failed to write item loadouts."};
    const std::string label = presets_[index].name.empty() ? ("Item Set " + std::to_string(index + 1)) : presets_[index].name;
    return {true, "Saved " + label};
}

LoadoutResult ItemLoadouts::rename_preset(std::size_t index, std::string name) {
    if (index >= kItemLoadoutCount) return {false, "Invalid loadout slot."};
    presets_[index].name = sanitize_loadout_name(std::move(name));
    if (!save_items_to_disk()) return {false, "Failed to write item loadouts."};
    return {true, presets_[index].name.empty() ? ("Reset Item Set " + std::to_string(index + 1) + " name")
                                               : ("Renamed to " + presets_[index].name)};
}

LoadoutResult ItemLoadouts::clear_preset(std::size_t index) {
    if (index >= kItemLoadoutCount) return {false, "Invalid loadout slot."};
    if (!presets_[index].saved && presets_[index].name.empty()) return {false, "Item Set is already empty."};
    presets_[index] = {};
    if (!save_items_to_disk()) return {false, "Failed to write item loadouts."};
    return {true, "Cleared Item Set " + std::to_string(index + 1)};
}

LoadoutResult ItemLoadouts::apply_preset(psprecomp::GuestMemory &memory, std::size_t index) const {
    if (index >= kItemLoadoutCount || !presets_[index].saved) return {false, "Item Set is empty."};
    if (!can_use_loadouts(memory)) return {false, "Only available in Village or Hall."};
    const std::uint32_t gs = valid_game_sys(memory, symbols_);
    const std::uint32_t pouch_base = gs + kGameSysPouchBase;
    const std::uint32_t box_base = gs + kGameSysBoxBase;

    const std::string label =
        presets_[index].name.empty() ? ("Item Set " + std::to_string(index + 1)) : presets_[index].name;
    bool deposit_failed = false;
    for (std::size_t p = 0; p < kItemPouchSlots; ++p) {
        ItemSlot cur = read_slot(memory, pouch_base, p);
        if (cur.id == 0u) continue;
        if (cur.count == 0u) {
            write_slot(memory, pouch_base, p, {0u, 0u});
            continue;
        }
        std::uint16_t rem = cur.count;

        for (std::size_t b = 0; b < kItemBoxSlots && rem > 0u; ++b) {
            ItemSlot box = read_slot(memory, box_base, b);
            if (box.id == cur.id && box.count < kBoxStackLimit) {
                const std::uint16_t add = static_cast<std::uint16_t>(std::min<std::uint32_t>(rem, kBoxStackLimit - box.count));
                box.count = static_cast<std::uint16_t>(box.count + add);
                rem = static_cast<std::uint16_t>(rem - add);
                write_slot(memory, box_base, b, box);
            }
        }
        for (std::size_t b = 0; b < kItemBoxSlots && rem > 0u; ++b) {
            ItemSlot box = read_slot(memory, box_base, b);
            if (box.id == 0u || box.count == 0u) {
                const std::uint16_t add = static_cast<std::uint16_t>(std::min<std::uint32_t>(rem, kBoxStackLimit));
                write_slot(memory, box_base, b, {cur.id, add});
                rem = static_cast<std::uint16_t>(rem - add);
            }
        }
        if (rem > 0u) deposit_failed = true;
        write_slot(memory, pouch_base, p, rem > 0u ? ItemSlot{cur.id, rem} : ItemSlot{0u, 0u});
    }

    std::size_t missing = 0;
    bool loaded_any = false;
    const auto &target = presets_[index].slots;
    for (std::size_t p = 0; p < kItemPouchSlots; ++p) {
        const ItemSlot want = target[p];
        if (want.id == 0u || want.count == 0u) continue;

        // If deposit couldn't empty this item from the pouch, top up that existing stack instead of duplicating it.
        std::optional<std::size_t> existing;
        std::uint16_t have_in_pouch = 0u;
        for (std::size_t q = 0; q < kItemPouchSlots; ++q) {
            const ItemSlot s = read_slot(memory, pouch_base, q);
            if (s.id == want.id && s.count > 0u) {
                existing = q;
                have_in_pouch = s.count;
                break;
            }
        }
        if (existing) {
            loaded_any = true;
            if (have_in_pouch >= want.count) continue;
            std::uint16_t need = static_cast<std::uint16_t>(want.count - have_in_pouch);
            std::uint16_t got = 0u;
            for (std::size_t b = 0; b < kItemBoxSlots && got < need; ++b) {
                ItemSlot box = read_slot(memory, box_base, b);
                if (box.id == want.id && box.count > 0u) {
                    const std::uint16_t take = static_cast<std::uint16_t>(std::min<std::uint32_t>(need - got, box.count));
                    box.count = static_cast<std::uint16_t>(box.count - take);
                    got = static_cast<std::uint16_t>(got + take);
                    write_slot(memory, box_base, b, box.count > 0u ? box : ItemSlot{0u, 0u});
                }
            }
            if (got > 0u) write_slot(memory, pouch_base, *existing, {want.id, static_cast<std::uint16_t>(have_in_pouch + got)});
            if (got < need) ++missing;
            continue;
        }

        std::optional<std::size_t> dest;
        if (const ItemSlot cur_p = read_slot(memory, pouch_base, p); cur_p.id == 0u || cur_p.count == 0u) {
            dest = p;
        } else {
            for (std::size_t alt = 0; alt < kItemPouchSlots; ++alt) {
                if (const ItemSlot cur_a = read_slot(memory, pouch_base, alt); cur_a.id == 0u || cur_a.count == 0u) {
                    dest = alt;
                    break;
                }
            }
        }
        if (!dest) {
            ++missing;
            continue;
        }
        std::uint16_t got = 0u;
        for (std::size_t b = 0; b < kItemBoxSlots && got < want.count; ++b) {
            ItemSlot box = read_slot(memory, box_base, b);
            if (box.id == want.id && box.count > 0u) {
                const std::uint16_t take = static_cast<std::uint16_t>(std::min<std::uint32_t>(want.count - got, box.count));
                box.count = static_cast<std::uint16_t>(box.count - take);
                got = static_cast<std::uint16_t>(got + take);
                write_slot(memory, box_base, b, box.count > 0u ? box : ItemSlot{0u, 0u});
            }
        }
        if (got > 0u) {
            write_slot(memory, pouch_base, *dest, {want.id, got});
            loaded_any = true;
        }
        if (got < want.count) ++missing;
    }

    if (deposit_failed && !loaded_any) return {false, "Item Box is full."};
    if (missing > 0u) {
        return {true, "Loaded " + label + " (" + std::to_string(missing) + (deposit_failed ? " short, box full)" : " short)")};
    }
    return {true, "Loaded " + label};
}

LoadoutResult ItemLoadouts::save_armor_preset(const psprecomp::GuestMemory &memory, std::size_t index) {
    if (index >= kItemLoadoutCount) return {false, "Invalid armor set slot."};
    if (!can_use_loadouts(memory)) return {false, "Only available in Village or Hall."};
    const std::uint32_t gs = valid_game_sys(memory, symbols_);
    ArmorLoadoutPreset a;
    a.saved = true;
    a.name = armor_presets_[index].name;
    for (std::size_t s = 0; s < kEquipSlots; ++s) {
        a.pieces[s] = read_piece(memory, gs + kGameSysEquippedBase + static_cast<std::uint32_t>(s) * kEquipPieceSize);
        a.box_indices[s] = memory.load16(gs + kGameSysEquipIdxBase + static_cast<std::uint32_t>(s) * 2u);
    }
    armor_presets_[index] = std::move(a);
    if (!save_armor_to_disk()) return {false, "Failed to write armor loadouts."};
    const std::string label = armor_presets_[index].name.empty() ? ("Armor Set " + std::to_string(index + 1)) : armor_presets_[index].name;
    return {true, "Saved " + label};
}

LoadoutResult ItemLoadouts::rename_armor_preset(std::size_t index, std::string name) {
    if (index >= kItemLoadoutCount) return {false, "Invalid armor set slot."};
    armor_presets_[index].name = sanitize_loadout_name(std::move(name));
    if (!save_armor_to_disk()) return {false, "Failed to write armor loadouts."};
    return {true, armor_presets_[index].name.empty() ? ("Reset Armor Set " + std::to_string(index + 1) + " name")
                                                     : ("Renamed to " + armor_presets_[index].name)};
}

LoadoutResult ItemLoadouts::clear_armor_preset(std::size_t index) {
    if (index >= kItemLoadoutCount) return {false, "Invalid armor set slot."};
    if (!armor_presets_[index].saved && armor_presets_[index].name.empty()) return {false, "Armor Set is already empty."};
    armor_presets_[index] = {};
    if (!save_armor_to_disk()) return {false, "Failed to write armor loadouts."};
    return {true, "Cleared Armor Set " + std::to_string(index + 1)};
}

LoadoutResult ItemLoadouts::apply_armor_preset(psprecomp::GuestMemory &memory, std::size_t index) const {
    if (index >= kItemLoadoutCount || !armor_presets_[index].saved) return {false, "Armor Set is empty."};
    if (!can_use_loadouts(memory)) return {false, "Only available in Village or Hall."};
    const std::uint32_t gs = valid_game_sys(memory, symbols_);
    const auto &target = armor_presets_[index];
    const std::string label = target.name.empty() ? ("Armor Set " + std::to_string(index + 1)) : target.name;

    const auto locate_piece = [&](std::size_t s) -> std::optional<std::uint16_t> {
        // 1. Exact 12-byte match (remembered index, then full box scan).
        if (target.box_indices[s] < kEquipBoxSlots) {
            const EquipPiece at_idx = read_piece(memory, gs + kGameSysEquipBoxBase +
                                                             static_cast<std::uint32_t>(target.box_indices[s]) * kEquipPieceSize);
            if (at_idx == target.pieces[s]) return target.box_indices[s];
        }
        for (std::uint16_t b = 0; b < kEquipBoxSlots; ++b) {
            const EquipPiece cand = read_piece(memory, gs + kGameSysEquipBoxBase + static_cast<std::uint32_t>(b) * kEquipPieceSize);
            if (cand == target.pieces[s]) return b;
        }
        // 2. Fallback: match equipment (type, id) so upgraded armor / swapped decorations still equip.
        if (target.box_indices[s] < kEquipBoxSlots) {
            const EquipPiece at_idx = read_piece(memory, gs + kGameSysEquipBoxBase +
                                                             static_cast<std::uint32_t>(target.box_indices[s]) * kEquipPieceSize);
            if (same_piece_identity(at_idx, target.pieces[s])) return target.box_indices[s];
        }
        for (std::uint16_t b = 0; b < kEquipBoxSlots; ++b) {
            const EquipPiece cand = read_piece(memory, gs + kGameSysEquipBoxBase + static_cast<std::uint32_t>(b) * kEquipPieceSize);
            if (same_piece_identity(cand, target.pieces[s])) return b;
        }
        return std::nullopt;
    };

    // Guard against illegal Blademaster/Gunner hybrid loadouts if the saved weapon is missing.
    std::array<std::optional<std::uint16_t>, kEquipSlots> found{};
    for (std::size_t s = 0; s < kEquipSlots; ++s) {
        if (piece_non_empty(target.pieces[s])) found[s] = locate_piece(s);
    }
    if (piece_non_empty(target.pieces[0]) && !found[0]) {
        const EquipPiece cur_wpn = read_piece(memory, gs + kGameSysEquippedBase);
        if (piece_non_empty(cur_wpn) && cur_wpn[1] != target.pieces[0][1]) {
            return {false, "Weapon missing (Blademaster/Gunner mismatch)."};
        }
    }

    std::size_t missing = 0;
    std::size_t equipped = 0;
    for (std::size_t s = 0; s < kEquipSlots; ++s) {
        const std::uint32_t eq_addr = gs + kGameSysEquippedBase + static_cast<std::uint32_t>(s) * kEquipPieceSize;
        const std::uint32_t idx_addr = gs + kGameSysEquipIdxBase + static_cast<std::uint32_t>(s) * 2u;

        if (!piece_non_empty(target.pieces[s])) {
            // Unequip armor slot (never unequip weapon slot 0).
            if (s != 0u) {
                write_piece(memory, eq_addr, EquipPiece{});
                memory.store16(idx_addr, kEquipIndexNone);
            }
            continue;
        }
        if (!found[s]) {
            ++missing;
            continue;
        }
        const EquipPiece box_piece = read_piece(memory, gs + kGameSysEquipBoxBase + static_cast<std::uint32_t>(*found[s]) * kEquipPieceSize);
        write_piece(memory, eq_addr, box_piece);
        memory.store16(idx_addr, *found[s]);
        ++equipped;
    }

    if (equipped == 0u && missing > 0u) return {false, "Missing all pieces for " + label};
    equip_refresh_pending_.store(true, std::memory_order_release);
    if (missing > 0u) return {true, "Equipped " + label + " (" + std::to_string(missing) + " missing)"};
    return {true, "Equipped " + label};
}

void ItemLoadouts::mark_box_open(std::uint64_t now_us) noexcept {
    box_seen_us_.store(now_us, std::memory_order_release);
}

bool ItemLoadouts::box_open(std::uint64_t now_us) const noexcept {
    const std::uint64_t seen = box_seen_us_.load(std::memory_order_acquire);
    return seen != 0u && now_us >= seen && (now_us - seen) <= kBoxHeartbeatUs;
}

bool ItemLoadouts::box_shown(std::uint64_t now_us) const noexcept {
    const std::uint64_t seen = box_seen_us_.load(std::memory_order_acquire);
    return box_open(now_us) || (panel_open_ && seen != 0u && now_us >= seen && now_us - seen <= kPanelHeartbeatUs);
}

std::uint32_t ItemLoadouts::game_button_clear_mask() const noexcept {
    if (!box_active_ || panel_open_ || sort_pulse_active_) return 0u;
    return mhf::psp::buttons::kSelect;
}

std::uint32_t ItemLoadouts::game_button_force_mask() const noexcept {
    if (!box_active_ || panel_open_ || !sort_pulse_active_) return 0u;
    return mhf::psp::buttons::kSelect;
}

float ItemLoadouts::select_hold_progress(std::uint64_t now_us) const noexcept {
    if (!select_holding_ || now_us < select_hold_start_us_) return 0.0f;
    return std::clamp(static_cast<float>(now_us - select_hold_start_us_) / static_cast<float>(kSelectHoldOpenUs), 0.0f, 1.0f);
}

void ItemLoadouts::poll_box_ui(psprecomp::GuestMemory &memory, std::uint32_t buttons, std::uint64_t now_us, bool enabled,
                               LoadoutStick stick) {
    if (buttons != prev_buttons_) ++ui_version_;
    const std::uint32_t pressed = buttons & ~prev_buttons_;
    prev_buttons_ = buttons;

    using namespace mhf::psp::buttons;
    if (release_guard_ && (buttons & (kCross | kSelect | kStart | kCircle | kTriangle)) == 0u) {
        release_guard_ = false;
    }

    // A missed heartbeat while the panel is up is a slow frame (the first draw of a tab builds its art), not the box
    // closing: the panel holds the game's input, so only the game itself could close it.
    if (!enabled || !box_shown(now_us) || !can_use_loadouts(memory)) {
        box_active_ = false;
        panel_open_ = false;
        renaming_ = false;
        release_guard_ = false;
        select_holding_ = false;
        sort_pulse_active_ = false;
        sort_pulse_until_us_ = 0u;
        radial_mode_ = RadialMode::sets;
        picker_.clear();
        pending_action_ = PendingAction::None;
        return;
    }
    box_active_ = true;

    if (!panel_open_) {
        renaming_ = false;
        if ((buttons & kSelect) != 0u) {
            if (!select_holding_ && !release_guard_) {
                select_holding_ = true;
                select_hold_start_us_ = now_us;
            } else if (select_holding_ && now_us >= select_hold_start_us_ &&
                       (now_us - select_hold_start_us_) >= kSelectHoldOpenUs) {
                select_holding_ = false;
                sort_pulse_active_ = false;
                sort_pulse_until_us_ = 0u;
                panel_open_ = true;
                release_guard_ = false;
                if (tab_ == Tab::Wishlist) refresh_wishlist(memory);
            }
        } else if (select_holding_) {
            // Released before the hold threshold: forward a clean SELECT tap so MHFU sorts normally.
            select_holding_ = false;
            sort_pulse_until_us_ = now_us + kSortPulseUs;
        }
        sort_pulse_active_ = !panel_open_ && now_us < sort_pulse_until_us_;
        return;
    }
    select_holding_ = false;
    sort_pulse_active_ = false;
    sort_pulse_until_us_ = 0u;

    if (renaming_) {
        if ((pressed & kLTrigger) != 0u) {
            osk_page_ = (osk_page_ + 2) % 3;
        } else if ((pressed & kRTrigger) != 0u) {
            osk_page_ = (osk_page_ + 1) % 3;
        } else if ((pressed & kUp) != 0u) {
            const int prev_row = osk_row_;
            osk_row_ = (osk_row_ + 3) % 4;
            if (osk_row_ == 3) osk_col_ = std::min(osk_col_ * 4 / 10, 3);
            else if (prev_row == 3) osk_col_ = std::min(osk_col_ * 10 / 4, 9);
        } else if ((pressed & kDown) != 0u) {
            const int prev_row = osk_row_;
            osk_row_ = (osk_row_ + 1) % 4;
            if (osk_row_ == 3) osk_col_ = std::min(osk_col_ * 4 / 10, 3);
            else if (prev_row == 3) osk_col_ = std::min(osk_col_ * 10 / 4, 9);
        } else if ((pressed & kLeft) != 0u) {
            const int cols = osk_row_ == 3 ? 4 : 10;
            osk_col_ = (osk_col_ + cols - 1) % cols;
        } else if ((pressed & kRight) != 0u) {
            const int cols = osk_row_ == 3 ? 4 : 10;
            osk_col_ = (osk_col_ + 1) % cols;
        } else if ((pressed & kSquare) != 0u) {
            if (!rename_buf_.empty()) rename_buf_.pop_back();
        } else if ((pressed & kStart) != 0u) {
            commit_rename(now_us);
        } else if ((pressed & (kCross | kSelect)) != 0u) {
            renaming_ = false;
        } else if ((pressed & kCircle) != 0u) {
            if (osk_row_ < 3) {
                if (rename_buf_.size() < kMaxLoadoutNameLen) {
                    rename_buf_.push_back(kOskPages[static_cast<std::size_t>(osk_page_)][static_cast<std::size_t>(osk_row_)][osk_col_]);
                }
            } else {
                if (osk_col_ == 0 && rename_buf_.size() < kMaxLoadoutNameLen) rename_buf_.push_back(' ');
                else if (osk_col_ == 1 && !rename_buf_.empty()) rename_buf_.pop_back();
                else if (osk_col_ == 2) rename_buf_.clear();
                else if (osk_col_ == 3) commit_rename(now_us);
            }
        }
        return;
    }

    // The Radial tab's ring and picker take every button; on its set list, L/R and Cross still work as on the others.
    if (tab_ == Tab::Radial && radial_mode_ != RadialMode::sets) {
        poll_radial_tab(memory, pressed, stick);
        return;
    }
    if (pending_action_ != PendingAction::None && now_us >= pending_until_us_) {
        pending_action_ = PendingAction::None;
    }
    if ((pressed & (kLTrigger | kRTrigger | kLeft | kRight)) != 0u) {
        const int step = (pressed & (kLTrigger | kLeft)) != 0u ? kTabs - 1 : 1; // back one, or on one
        tab_ = static_cast<Tab>((static_cast<int>(tab_) + step) % kTabs);
        radial_mode_ = RadialMode::sets;
        pending_action_ = PendingAction::None;
        if (tab_ == Tab::Wishlist) refresh_wishlist(memory);
    } else if ((pressed & (kCross | kStart)) != 0u) {
        panel_open_ = false;
        pending_action_ = PendingAction::None;
        release_guard_ = true;
    } else if (tab_ == Tab::Wishlist) {
        poll_wishlist_tab(pressed, memory);
    } else if (tab_ == Tab::Radial) {
        poll_radial_tab(memory, pressed);
    } else if ((pressed & kUp) != 0u) {
        selected_ = (selected_ + kItemLoadoutCount - 1u) % kItemLoadoutCount;
        pending_action_ = PendingAction::None;
    } else if ((pressed & kDown) != 0u) {
        selected_ = (selected_ + 1u) % kItemLoadoutCount;
        pending_action_ = PendingAction::None;
    } else if ((pressed & kCircle) != 0u) {
        pending_action_ = PendingAction::None;
        set_toast(tab_ == Tab::Items ? apply_preset(memory, selected_) : apply_armor_preset(memory, selected_), now_us);
    } else if ((pressed & kTriangle) != 0u) {
        const bool already_saved = tab_ == Tab::Items ? presets_[selected_].saved : armor_presets_[selected_].saved;
        if (already_saved && pending_action_ != PendingAction::Overwrite) {
            pending_action_ = PendingAction::Overwrite;
            pending_until_us_ = now_us + 3'000'000u;
            set_toast({true, "Press Triangle again to overwrite"}, now_us);
        } else {
            pending_action_ = PendingAction::None;
            set_toast(tab_ == Tab::Items ? save_preset(memory, selected_) : save_armor_preset(memory, selected_), now_us);
        }
    } else if ((pressed & kSquare) != 0u) {
        pending_action_ = PendingAction::None;
        renaming_ = true;
        rename_buf_ = tab_ == Tab::Items ? presets_[selected_].name : armor_presets_[selected_].name;
        osk_row_ = 0;
        osk_col_ = 0;
        osk_page_ = 0;
    } else if ((pressed & kSelect) != 0u) {
        const bool non_empty = tab_ == Tab::Items
                                   ? (presets_[selected_].saved || !presets_[selected_].name.empty())
                                   : (armor_presets_[selected_].saved || !armor_presets_[selected_].name.empty());
        if (non_empty && pending_action_ != PendingAction::Clear) {
            pending_action_ = PendingAction::Clear;
            pending_until_us_ = now_us + 3'000'000u;
            set_toast({true, "Press SELECT again to clear"}, now_us);
        } else {
            pending_action_ = PendingAction::None;
            set_toast(tab_ == Tab::Items ? clear_preset(selected_) : clear_armor_preset(selected_), now_us);
        }
    }
}

void ItemLoadouts::fill_picker(const psprecomp::GuestMemory &memory) {
    // What this set's kind can hold: the usable items (or ammo and coatings) the hunter has, pouch first, each once, then
    // the quest-only ones; every combination, those the hunter holds both parts of first; or the twelve gestures.
    const RadialKind kind = radial_kind_of_set(radial_set_);
    std::vector<std::uint16_t> held;
    std::array<bool, kRadialItemIdLimit> held_set{};
    if (const std::uint32_t gs = valid_game_sys(memory, symbols_); gs != 0u) {
        const auto add = [&](std::uint32_t base, std::size_t count) {
            for (std::size_t i = 0; i < count; ++i) {
                const ItemSlot s = read_slot(memory, base, i);
                if (s.id != 0u && s.count > 0u) {
                    if (s.id < kRadialItemIdLimit) {
                        if (!held_set[s.id]) {
                            held_set[s.id] = true;
                            held.push_back(s.id);
                        }
                    } else if (std::ranges::find(held, s.id) == held.end()) {
                        held.push_back(s.id);
                    }
                }
            }
        };
        add(gs + kGameSysPouchBase, kItemPouchSlots);
        add(gs + kGameSysBoxBase, kItemBoxSlots);
    }
    const auto holds = [&](std::uint16_t id) {
        return id < kRadialItemIdLimit ? held_set[id] : (std::ranges::find(held, id) != held.end());
    };
    picker_.clear();
    if (kind == RadialKind::combine && live_.recipes) {
        const auto &recipes = live_.recipes();
        for (const bool first : {true, false}) {
            for (std::size_t i = 0; i < recipes.size(); ++i) {
                if (recipes[i].result == 0u) continue;
                const bool both = holds(recipes[i].a) && holds(recipes[i].b);
                if (both != first) continue;
                picker_.push_back({static_cast<std::uint16_t>(i), both});
            }
        }
    } else if (kind == RadialKind::gesture) {
        for (std::uint16_t g = 1; g <= kGestureCount; ++g) picker_.push_back({g, true});
    } else if (symbols_.item_table) {
        const std::uint32_t table = *symbols_.item_table;
        for (const std::uint16_t id : held)
            if (radial_takes_item(kind, item_use(memory, table, id))) picker_.push_back({id, true});
        // Then what only quests hand out (First-Aid Med, Mini Whetstone, ...), which the box never holds.
        for (std::uint16_t id = 1; id < kRadialItemIdLimit; ++id)
            if (!holds(id) && item_quest_only(memory, table, id) && radial_takes_item(kind, item_use(memory, table, id)))
                picker_.push_back({id, true});
    }
}

void ItemLoadouts::poll_radial_tab(const psprecomp::GuestMemory &memory, std::uint32_t pressed, LoadoutStick stick) {
    using namespace mhf::psp::buttons;
    switch (radial_mode_) {
    case RadialMode::sets:
        if ((pressed & kUp) != 0u) radial_set_ = (radial_set_ + kRadialSets - 1u) % kRadialSets;
        else if ((pressed & kDown) != 0u) radial_set_ = (radial_set_ + 1u) % kRadialSets;
        else if ((pressed & kCircle) != 0u) radial_mode_ = RadialMode::ring;
        break;
    case RadialMode::ring:
        // A stick points at a slot, as on the wheel in quests (the taps the right stick makes on the d-pad are not
        // steps). On the d-pad, Left/Right step around the ring, Up and Down jump to the top and bottom slots.
        if (const auto pointed = radial_slot_at(stick.x, stick.y, RadialWheel::kPointAt); pointed && *pointed != radial_slot_) {
            radial_slot_ = *pointed;
            ++ui_version_;
        }
        pressed &= ~stick.dpad_from_stick;
        if ((pressed & kLeft) != 0u) radial_slot_ = (radial_slot_ + kRadialSlots - 1u) % kRadialSlots;
        else if ((pressed & kRight) != 0u) radial_slot_ = (radial_slot_ + 1u) % kRadialSlots;
        else if ((pressed & kUp) != 0u) radial_slot_ = 0u;
        else if ((pressed & kDown) != 0u) radial_slot_ = kRadialSlots / 2u;
        else if ((pressed & kSelect) != 0u) set_radial_slot(radial_set_, radial_slot_, {});
        else if ((pressed & (kCross | kStart)) != 0u) radial_mode_ = RadialMode::sets;
        else if ((pressed & kCircle) != 0u) {
            fill_picker(memory);
            const RadialSlot &current = radial_sets_[radial_set_][radial_slot_];
            const auto at = std::ranges::find(picker_, current.id, &PickerEntry::id);
            picker_pos_ = !current.empty() && at != picker_.end() ? static_cast<std::size_t>(at - picker_.begin())
                                                                      : 0u;
            if (!picker_.empty()) radial_mode_ = RadialMode::picker;
        }
        break;
    case RadialMode::picker: {
        const std::size_t n = picker_.size();
        if (n == 0u || (pressed & (kCross | kStart)) != 0u) {
            radial_mode_ = RadialMode::ring;
        } else if ((pressed & kUp) != 0u) {
            picker_pos_ = (picker_pos_ + n - 1u) % n;
        } else if ((pressed & kDown) != 0u) {
            picker_pos_ = (picker_pos_ + 1u) % n;
        } else if ((pressed & (kLeft | kLTrigger)) != 0u) {
            picker_pos_ = picker_pos_ >= 8u ? picker_pos_ - 8u : 0u; // a page up
        } else if ((pressed & (kRight | kRTrigger)) != 0u) {
            picker_pos_ = std::min(picker_pos_ + 8u, n - 1u);
        } else if ((pressed & kCircle) != 0u) {
            set_radial_slot(radial_set_, radial_slot_, {radial_kind_of_set(radial_set_), picker_[picker_pos_].id});
            radial_mode_ = RadialMode::ring;
        }
        break;
    }
    }
}

std::uint64_t ItemLoadouts::box_ui_key(std::uint64_t now_us) const noexcept {
    const bool toast = !toast_.empty() && now_us < toast_until_us_;
    const auto hold = static_cast<std::uint64_t>(select_hold_progress(now_us) * 24.0f); // 0..24
    const std::uint64_t blink = renaming_ ? 1u + (now_us / 400'000u) % 2u : 0u;
    return (ui_version_ << 12u) | (std::uint64_t{panel_open_} << 0u) | (std::uint64_t{toast} << 1u) |
           (std::uint64_t{box_active_} << 2u) | (blink << 3u) | (hold << 5u);
}

void ItemLoadouts::set_toast(const LoadoutResult &res, std::uint64_t now_us) {
    ++ui_version_;
    toast_ = res.message;
    toast_ok_ = res.ok;
    toast_until_us_ = now_us + 2'200'000u;
}

void ItemLoadouts::commit_rename(std::uint64_t now_us) {
    const auto res = tab_ == Tab::Items ? rename_preset(selected_, rename_buf_) : rename_armor_preset(selected_, rename_buf_);
    set_toast(res, now_us);
    renaming_ = false;
}

void ItemLoadouts::handle_text_input(std::string_view text) {
    if (!renaming_) return;
    ++ui_version_;
    for (char ch : text) {
        const auto c = static_cast<unsigned char>(ch);
        if (c >= 0x20u && c <= 0x7Eu && rename_buf_.size() < kMaxLoadoutNameLen) {
            rename_buf_.push_back(ch);
        }
    }
}

void ItemLoadouts::handle_text_backspace() {
    ++ui_version_;
    if (renaming_ && !rename_buf_.empty()) rename_buf_.pop_back();
}

void ItemLoadouts::handle_text_confirm(std::uint64_t now_us) {
    if (!renaming_) return;
    commit_rename(now_us);
}

void ItemLoadouts::handle_text_cancel() {
    ++ui_version_;
    renaming_ = false;
}

bool ItemLoadouts::render_box_ui(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                 std::uint64_t now_us) const {
    if (!box_shown(now_us)) return false;

    if (!panel_open_) {
        // Cohesive continuation of the Item Box's left-side green hint strip directly beneath
        // "(L) Rotate" and "[START] Menu OFF" (soft translucent green fading right, no harsh box).
        const float hold = select_hold_progress(now_us);
        const float rx = 0.0f;
        const float ry = 171.0f;
        const float rw = 162.0f;
        const float rh = 15.5f;

        constexpr int kBands = 18;
        const float bw = rw / static_cast<float>(kBands);
        for (int i = 0; i < kBands; ++i) {
            const float t = static_cast<float>(i) / static_cast<float>(kBands - 1);
            const float fade = t <= 0.58f ? 1.0f : std::max(0.0f, 1.0f - (t - 0.58f) / 0.42f);
            painter.rect(rx + static_cast<float>(i) * bw, ry, bw + 0.35f, rh, kMhRibbonBg, 0.72f * fade);
        }
        if (hold > 0.001f) {
            const float fw = std::clamp(hold, 0.0f, 1.0f) * (rw - 16.0f);
            painter.rect(rx, ry, fw, rh, kMhSelectGreen, 0.78f);
        }

        // Align the SELECT cap and label with MHFU's "(L) Rotate" and "[START] Menu OFF" column.
        draw_ps_button(painter, rx + 10.5f, ry + 2.8f, 22.0f, 9.5f, "SELECT", kMhWhite, false);
        const std::string lbl = hold > 0.01f ? "Opening..." : "Hold  Loadouts";
        painter.text(rx + 36.5f, ry + 11.4f, lbl, 8.6f, kMhFrameInk, 0.85f, false, 0.6f);
        painter.text(rx + 35.8f, ry + 10.7f, lbl, 8.6f, hold > 0.01f ? kMhHeaderYellow : kMhWhite, 0.98f, false, 0.6f);
        return true;
    }

    const bool on_items = tab_ == Tab::Items;
    const bool on_radial = tab_ == Tab::Radial;
    const bool on_wish = tab_ == Tab::Wishlist;
    const std::uint32_t gs = valid_game_sys(memory, symbols_);
    const std::uint32_t text_res = find_master_text_resource(memory, symbols_.resource_manager);

    // Two-window native MHFU layout (matching Equipment Box & Smithy screens).
    const float win_y = 14.0f;
    const float win_h = 234.0f;
    const float lx = 10.0f, lw = 152.0f;
    const float rx = 168.0f, rw = 302.0f;

    draw_mh_window(painter, lx, win_y, lw, win_h, 0.82f);
    draw_mh_window(painter, rx, win_y, rw, win_h, 0.82f);

    // --- Left Window: Set Category Header & 5 Loadout Slots ---
    const float l_in_x = lx + 8.0f;
    const float l_in_w = lw - 16.0f;
    painter.text(l_in_x, win_y + 16.5f,
                 on_items ? "[Item Sets]" : on_radial ? "[Radial Sets]" : on_wish ? "[Wishlist]" : "[Armor Sets]", 8.6f,
                 kMhHeaderYellow, 0.98f, false);
    // Page/Tab indicator matching MHFU's green << 1 / 3 >> style
    const std::string tab_num = std::to_string(static_cast<int>(tab_) + 1) + "/" + std::to_string(kTabs);
    const float tn_w = painter.font_ok() ? painter.measure(tab_num, 7.4f, false) : 16.0f;
    const float tab_cx = lx + lw - 24.0f;
    painter.text(tab_cx - tn_w * 0.5f - 11.0f, win_y + 16.2f, "<<", 7.4f, kMhArrowGreen, 0.96f, true);
    painter.text(tab_cx - tn_w * 0.5f, win_y + 16.2f, tab_num, 7.4f, kMhWhite, 0.96f, false);
    painter.text(tab_cx + tn_w * 0.5f + 3.0f, win_y + 16.2f, ">>", 7.4f, kMhArrowGreen, 0.96f, true);

    // Sage-green MHFU section divider
    painter.rect(l_in_x, win_y + 22.0f, l_in_w, 1.3f, kMhRuleGreen, 0.92f);

    // Compact tab indicator pills
    const float sub_y = win_y + 27.0f;
    const float sub_w = (l_in_w - 4.0f * static_cast<float>(kTabs - 1)) / static_cast<float>(kTabs);
    auto draw_mode_tab = [&](float tx, const std::string &title, bool active) {
        painter.rect(tx, sub_y, sub_w, 13.5f, kMhCellBg, active ? 0.90f : 0.55f);
        if (active) {
            painter.rect(tx, sub_y, sub_w, 1.0f, kMhWhite, 0.92f);
            painter.rect(tx, sub_y + 12.5f, sub_w, 1.0f, kMhWhite, 0.92f);
            painter.rect(tx, sub_y, 1.0f, 13.5f, kMhWhite, 0.92f);
            painter.rect(tx + sub_w - 1.0f, sub_y, 1.0f, 13.5f, kMhWhite, 0.92f);
        } else {
            painter.rect(tx, sub_y + 12.5f, sub_w, 0.7f, kMhBrassDark, 0.65f);
        }
        const float tw = painter.font_ok() ? painter.measure(title, 7.0f, active) : 34.0f;
        painter.text(tx + (sub_w - tw) * 0.5f, sub_y + 9.4f, title, 7.0f,
                     active ? kMhHeaderYellow : kMhDimText, 0.98f, active);
    };
    draw_mode_tab(l_in_x, "Items", on_items);
    draw_mode_tab(l_in_x + sub_w + 4.0f, "Armor", tab_ == Tab::Armor);
    draw_mode_tab(l_in_x + (sub_w + 4.0f) * 2.0f, "Radial", on_radial);
    draw_mode_tab(l_in_x + (sub_w + 4.0f) * 3.0f, "Wish", on_wish);

    const LoadoutSprite *list_icon = on_items || on_radial
        ? (icons_.pouch.valid() ? &icons_.pouch : nullptr)
        : (icons_.chest_armor.valid() ? &icons_.chest_armor : nullptr);

    for (std::size_t i = 0; on_radial && i < kRadialSets; ++i) {
        const float ry = win_y + 47.0f + static_cast<float>(i) * 24.5f;
        const bool sel = i == radial_set_;
        if (sel) {
            draw_mh_select_bar(painter, l_in_x - 2.0f, ry, l_in_w + 4.0f, 20.0f);
            painter.text(l_in_x + 1.0f, ry + 13.2f, ">>", 7.2f, kMhArrowGreen, 0.98f, true);
        } else {
            painter.rect(l_in_x, ry, l_in_w, 20.0f, kMhCellBg, 0.50f);
        }
        float text_x = l_in_x + 14.0f;
        if (list_icon) {
            painter.image(l_in_x + 12.5f, ry + 4.0f, 12.0f, list_icon->pixels->data(), list_icon->size, sel ? 1.0f : 0.85f);
            text_x = l_in_x + 27.0f;
        }
        const std::size_t filled = filled_slots(radial_sets_[i]);
        const std::string detail = filled == 0u ? "---" : std::to_string(filled) + "/8";
        const float dw = painter.font_ok() ? painter.measure(detail, 7.4f, false) : 20.0f;
        const std::string title = fit_text(painter, kRadialSetNames[i], 8.0f, l_in_x + l_in_w - 8.0f - dw - text_x);
        painter.text(text_x, ry + 13.2f, title, 8.0f, kMhWhite, sel ? 1.0f : 0.88f, sel);
        painter.text(l_in_x + l_in_w - 4.0f - dw, ry + 13.0f, detail, 7.4f,
                     sel ? kMhHeaderYellow : (filled != 0u ? kMhWhite : kMhDimText), 0.95f, false);
    }

    for (std::size_t i = 0; !on_radial && !on_wish && i < kItemLoadoutCount; ++i) {
        const float ry = win_y + 47.0f + static_cast<float>(i) * 24.5f;
        const bool sel = i == selected_;
        if (sel) {
            draw_mh_select_bar(painter, l_in_x - 2.0f, ry, l_in_w + 4.0f, 20.0f);
            painter.text(l_in_x + 1.0f, ry + 13.2f, ">>", 7.2f, kMhArrowGreen, 0.98f, true);
        } else {
            painter.rect(l_in_x, ry, l_in_w, 20.0f, kMhCellBg, 0.50f);
        }

        float text_x = l_in_x + 14.0f;
        if (list_icon) {
            painter.image(l_in_x + 12.5f, ry + 4.0f, 12.0f, list_icon->pixels->data(), list_icon->size, sel ? 1.0f : 0.85f);
            text_x = l_in_x + 27.0f;
        }
        const std::string &custom = on_items ? presets_[i].name : armor_presets_[i].name;
        const std::string fallback = (on_items ? "Item Set " : "Armor Set ") + std::to_string(i + 1);
        const std::string name = fit_text(painter, custom.empty() ? fallback : custom, 8.0f, l_in_w - (text_x - l_in_x) - 28.0f);
        painter.text(text_x, ry + 13.2f, name, 8.0f, kMhWhite, sel ? 1.0f : 0.88f, sel);

        const bool saved = on_items ? presets_[i].saved : armor_presets_[i].saved;
        const std::string detail = !saved ? "---"
                                          : (on_items ? std::to_string(count_non_empty_items(presets_[i])) + "/24"
                                                      : std::to_string(count_non_empty_armor(armor_presets_[i])) + "/6");
        const float dw = painter.font_ok() ? painter.measure(detail, 7.4f, false) : 20.0f;
        painter.text(l_in_x + l_in_w - 4.0f - dw, ry + 13.0f, detail, 7.4f,
                     sel ? kMhHeaderYellow : (saved ? kMhWhite : kMhDimText), 0.95f, false);
    }

    // Bottom info / toast box inside Left Window
    painter.rect(l_in_x, win_y + win_h - 52.0f, l_in_w, 1.1f, kMhRuleGreen, 0.78f);
    if (!toast_.empty() && now_us < toast_until_us_) {
        painter.rect(l_in_x, win_y + win_h - 46.0f, l_in_w, 18.0f, toast_ok_ ? kMhRibbonBg : kMhErrBg, 0.92f);
        painter.text(l_in_x + 4.0f, win_y + win_h - 34.0f, fit_text(painter, toast_, 7.0f, l_in_w - 8.0f), 7.0f,
                     toast_ok_ ? kMhOkText : kMhErrText, 0.98f, true);
    } else {
        painter.text(l_in_x + 2.0f, win_y + win_h - 38.0f, "Tap SELECT outside", 6.8f, kMhDimText, 0.92f, false);
        painter.text(l_in_x + 2.0f, win_y + win_h - 28.0f, "to Sort box normally.", 6.8f, kMhDimText, 0.92f, false);
        painter.text(l_in_x + 2.0f, win_y + win_h - 14.0f, "Box Controls Locked", 6.8f, kMhHeaderYellow, 0.85f, false);
    }

    // --- Right Window: Native MHFU Rename Keyboard, Pouch Grid, or Equipment Inspector ---
    const float r_in_x = rx + 8.0f;
    const float r_in_w = rw - 16.0f;

    if (on_radial) {
        render_radial_tab(painter, memory, text_res, r_in_x, win_y, r_in_w, win_h);
    } else if (on_wish) {
        render_wishlist_tab(painter, memory, text_res, l_in_x, l_in_w, r_in_x, r_in_w, win_y, win_h);
    } else if (renaming_) {
        const std::string target_lbl = (on_items ? "Item Set " : "Armor Set ") + std::to_string(selected_ + 1);
        painter.text(r_in_x, win_y + 16.5f, "[Rename " + target_lbl + "]", 8.6f, kMhHeaderYellow, 0.98f, false);
        const std::string pg = kOskPageNames[static_cast<std::size_t>(osk_page_)];
        const float pg_w = painter.font_ok() ? painter.measure(pg, 7.4f, false) : 18.0f;
        const float pg_cx = rx + rw - 30.0f;
        painter.text(pg_cx - pg_w * 0.5f - 11.0f, win_y + 16.2f, "<<", 7.4f, kMhArrowGreen, 0.96f, true);
        painter.text(pg_cx - pg_w * 0.5f, win_y + 16.2f, pg, 7.4f, kMhWhite, 0.96f, false);
        painter.text(pg_cx + pg_w * 0.5f + 3.0f, win_y + 16.2f, ">>", 7.4f, kMhArrowGreen, 0.96f, true);
        painter.rect(r_in_x, win_y + 22.0f, r_in_w, 1.3f, kMhRuleGreen, 0.92f);

        // Text input box with blinking caret
        const float in_y = win_y + 30.0f;
        const float in_h = 24.0f;
        painter.rect(r_in_x, in_y, r_in_w, in_h, kMhCellBg, 0.94f);
        painter.rect(r_in_x, in_y, r_in_w, 1.0f, kMhBrassLight, 0.92f);
        painter.rect(r_in_x, in_y + in_h - 1.0f, r_in_w, 1.0f, kMhBrassLight, 0.92f);
        painter.rect(r_in_x, in_y, 1.0f, in_h, kMhBrassLight, 0.92f);
        painter.rect(r_in_x + r_in_w - 1.0f, in_y, 1.0f, in_h, kMhBrassLight, 0.92f);
        const bool blink = ((now_us / 400'000u) % 2u) == 0u;
        const std::string shown = rename_buf_ + (blink && rename_buf_.size() < kMaxLoadoutNameLen ? "_" : "");
        painter.text(r_in_x + 8.0f, in_y + 15.8f, shown.empty() ? "Type name or use pad..." : shown, 9.2f,
                     rename_buf_.empty() ? kMhDimText : kMhWhite, 0.98f, false);
        const std::string len_s = std::to_string(rename_buf_.size()) + "/" + std::to_string(kMaxLoadoutNameLen);
        const float lw_s = painter.font_ok() ? painter.measure(len_s, 7.0f, false) : 22.0f;
        painter.text(r_in_x + r_in_w - 6.0f - lw_s, in_y + 15.2f, len_s, 7.0f, kMhHeaderYellow, 0.92f, false);

        // 3 x 10 character grid
        const float grid_y = win_y + 64.0f;
        const float gap = 3.0f;
        const float kw = (r_in_w - gap * 9.0f) / 10.0f;
        const float kh = 28.0f;
        for (int r = 0; r < 3; ++r) {
            for (int c = 0; c < 10; ++c) {
                const float kx = r_in_x + static_cast<float>(c) * (kw + gap);
                const float ky = grid_y + static_cast<float>(r) * (kh + gap);
                const bool sel = (osk_row_ == r && osk_col_ == c);
                painter.rect(kx, ky, kw, kh, sel ? kMhSelectGreen : kMhCellBg, sel ? 0.92f : 0.86f);
                const mhf::overlay::Color bd = sel ? kMhWhite : kMhBrassDark;
                painter.rect(kx, ky, kw, 0.85f, bd, 0.92f);
                painter.rect(kx, ky + kh - 0.85f, kw, 0.85f, bd, 0.92f);
                painter.rect(kx, ky, 0.85f, kh, bd, 0.92f);
                painter.rect(kx + kw - 0.85f, ky, 0.85f, kh, bd, 0.92f);
                const std::string ch(1u, kOskPages[static_cast<std::size_t>(osk_page_)][static_cast<std::size_t>(r)][c]);
                const float cw = painter.font_ok() ? painter.measure(ch, 9.5f, sel) : 6.0f;
                painter.text(kx + (kw - cw) * 0.5f, ky + 18.2f, ch, 9.5f, kMhWhite, 0.98f, sel);
            }
        }

        // Action row: Space, Del, Clear, OK
        const float act_y = grid_y + 3.0f * (kh + gap) + 6.0f;
        const float aw = (r_in_w - gap * 3.0f) / 4.0f;
        const float ah = 24.0f;
        for (int c = 0; c < 4; ++c) {
            const float ax = r_in_x + static_cast<float>(c) * (aw + gap);
            const bool sel = (osk_row_ == 3 && osk_col_ == c);
            painter.rect(ax, act_y, aw, ah, sel ? kMhSelectGreen : kMhCellBg, sel ? 0.94f : 0.88f);
            const mhf::overlay::Color bd = sel ? kMhWhite : (c == 3 ? kMhRuleGreen : kMhBrassDark);
            painter.rect(ax, act_y, aw, 0.9f, bd, 0.95f);
            painter.rect(ax, act_y + ah - 0.9f, aw, 0.9f, bd, 0.95f);
            painter.rect(ax, act_y, 0.9f, ah, bd, 0.95f);
            painter.rect(ax + aw - 0.9f, act_y, 0.9f, ah, bd, 0.95f);
            const std::string lbl = kOskActions[static_cast<std::size_t>(c)];
            const float tw = painter.font_ok() ? painter.measure(lbl, 8.0f, sel) : 24.0f;
            painter.text(ax + (aw - tw) * 0.5f, act_y + 15.2f, lbl, 8.0f,
                         c == 3 ? kMhHeaderYellow : kMhWhite, 0.98f, sel || c == 3);
        }
        painter.text(r_in_x + 2.0f, win_y + win_h - 14.0f, "Physical keyboard typing is also supported.", 6.8f, kMhDimText, 0.92f, false);
    } else if (on_items) {
        const bool saved = presets_[selected_].saved;
        std::array<ItemSlot, kItemPouchSlots> view_slots{};
        if (saved) {
            view_slots = presets_[selected_].slots;
        } else if (gs != 0u) {
            for (std::size_t s = 0; s < kItemPouchSlots; ++s) {
                view_slots[s] = read_slot(memory, gs + kGameSysPouchBase, s);
            }
        }
        std::size_t used = 0;
        for (const auto &s : view_slots) {
            if (s.id != 0u && s.count > 0u) ++used;
        }
        const std::string set_title = presets_[selected_].name.empty()
            ? ("Item Set " + std::to_string(selected_ + 1)) : presets_[selected_].name;
        const std::string hdr = saved ? ("[" + set_title + "]")
                                      : "[Current Pouch — Press △ to Save]";
        painter.text(r_in_x, win_y + 16.5f, hdr, 8.6f, kMhHeaderYellow, 0.98f, false);
        const std::string cnt = std::to_string(used) + " / 24";
        const float cw = painter.font_ok() ? painter.measure(cnt, 7.6f, false) : 24.0f;
        painter.text(r_in_x + r_in_w - cw, win_y + 16.5f, cnt, 7.6f, kMhWhite, 0.95f, false);
        painter.rect(r_in_x, win_y + 22.0f, r_in_w, 1.3f, kMhRuleGreen, 0.92f);

        // 3 x 8 (24-slot) black-framed MHFU item pouch grid with real native MHFU item icons
        constexpr std::size_t kCols = 3u;
        constexpr std::size_t kRows = 8u;
        const float gap_x = 3.5f;
        const float gap_y = 2.5f;
        const float cell_w = (r_in_w - gap_x * static_cast<float>(kCols - 1u)) / static_cast<float>(kCols);
        const float cell_h = 22.0f;
        const float grid_y = win_y + 28.0f;

        for (std::size_t idx = 0; idx < kItemPouchSlots; ++idx) {
            const std::size_t col = idx / kRows;
            const std::size_t row = idx % kRows;
            const float cx = r_in_x + static_cast<float>(col) * (cell_w + gap_x);
            const float cy = grid_y + static_cast<float>(row) * (cell_h + gap_y);
            const ItemSlot s = view_slots[idx];
            const bool occupied = s.id != 0u && s.count > 0u;

            painter.rect(cx, cy, cell_w, cell_h, kMhCellBg, occupied ? 0.88f : 0.52f);
            painter.rect(cx, cy, cell_w, 0.7f, kMhBrassDark, occupied ? 0.75f : 0.35f);
            painter.rect(cx, cy + cell_h - 0.7f, cell_w, 0.7f, kMhBrassDark, occupied ? 0.75f : 0.35f);
            painter.rect(cx, cy, 0.7f, cell_h, kMhBrassDark, occupied ? 0.75f : 0.35f);
            painter.rect(cx + cell_w - 0.7f, cy, 0.7f, cell_h, kMhBrassDark, occupied ? 0.75f : 0.35f);
            if (!occupied) continue;

            const ItemMeta imeta = read_item_meta(memory, symbols_.item_table, s.id);
            const mhf::overlay::Color rare_col = rarity_color(imeta.rarity);
            const mhf::overlay::Color icon_col = item_tint(imeta, s.id);

            float name_x = cx + 4.0f;
            if (const LoadoutSprite *ico = pick_item_icon(icons_, s.id, imeta.icon_id)) {
                draw_tinted_icon(painter, cx + 2.5f, cy + 4.0f, 14.0f, *ico, icon_col, 0.98f);
                name_x = cx + 18.0f;
            } else {
                painter.rect(cx + 2.5f, cy + 4.0f, 2.5f, cell_h - 8.0f, icon_col, 0.96f);
                name_x = cx + 7.5f;
            }

            const std::string qty = "x" + std::to_string(s.count);
            const float qw = painter.font_ok() ? painter.measure(qty, 6.4f, false) : 13.0f;
            const float max_name_w = (cx + cell_w - 3.5f - qw - 2.5f) - name_x;
            const std::string name = fit_text(painter, resolve_item_name(memory, text_res, text_archive_, s.id), 6.5f, max_name_w);
            painter.text(name_x, cy + 13.5f, name, 6.5f, rare_col, 0.98f, false);
            painter.text(cx + cell_w - 3.0f - qw, cy + 13.5f, qty, 6.4f, kMhHeaderYellow, 0.98f, false);
        }
    } else {
        const bool saved = armor_presets_[selected_].saved;
        ArmorLoadoutPreset view_armor{};
        if (saved) {
            view_armor = armor_presets_[selected_];
        } else if (gs != 0u) {
            for (std::size_t s = 0; s < kEquipSlots; ++s) {
                view_armor.pieces[s] = read_piece(memory, gs + kGameSysEquippedBase + static_cast<std::uint32_t>(s) * kEquipPieceSize);
                view_armor.box_indices[s] = memory.load16(gs + kGameSysEquipIdxBase + static_cast<std::uint32_t>(s) * 2u);
            }
        }
        const std::string set_title = armor_presets_[selected_].name.empty()
            ? ("Armor Set " + std::to_string(selected_ + 1)) : armor_presets_[selected_].name;
        const std::string hdr = saved ? ("[" + set_title + "]")
                                      : "[Current Equipment — Press △ to Save]";
        painter.text(r_in_x, win_y + 16.5f, hdr, 8.6f, kMhHeaderYellow, 0.98f, false);
        painter.rect(r_in_x, win_y + 22.0f, r_in_w, 1.3f, kMhRuleGreen, 0.92f);

        struct SlotView {
            std::size_t raw_slot;
            const char *tag;
        };
        constexpr std::array<SlotView, kEquipSlots> kOrder{{
            {0u, "Weapon"},
            {2u, "Head"},
            {3u, "Chest"},
            {4u, "Arms"},
            {5u, "Waist"},
            {1u, "Legs"},
        }};

        const float list_y = win_y + 29.0f;
        const float row_h = 28.0f;
        const float row_stride = 32.0f;
        for (std::size_t r = 0; r < kEquipSlots; ++r) {
            const auto &sv = kOrder[r];
            const float cy = list_y + static_cast<float>(r) * row_stride;
            const EquipPiece &piece = view_armor.pieces[sv.raw_slot];
            const bool occ = piece_non_empty(piece);

            painter.rect(r_in_x, cy, r_in_w, row_h, kMhCellBg, occ ? 0.88f : 0.52f);
            painter.rect(r_in_x, cy, r_in_w, 0.75f, kMhBrassDark, occ ? 0.80f : 0.35f);
            painter.rect(r_in_x, cy + row_h - 0.75f, r_in_w, 0.75f, kMhBrassDark, occ ? 0.80f : 0.35f);
            painter.rect(r_in_x, cy, 0.75f, row_h, kMhBrassDark, occ ? 0.80f : 0.35f);
            painter.rect(r_in_x + r_in_w - 0.75f, cy, 0.75f, row_h, kMhBrassDark, occ ? 0.80f : 0.35f);

            // Live ownership status
            bool equipped_now = false;
            if (occ && gs != 0u) {
                const EquipPiece cur = read_piece(memory, gs + kGameSysEquippedBase +
                                                              static_cast<std::uint32_t>(sv.raw_slot) * kEquipPieceSize);
                equipped_now = (cur == piece || same_piece_identity(cur, piece));
            }
            const bool in_box = occ && (equipped_now || piece_in_equip_box(memory, gs, piece, view_armor.box_indices[sv.raw_slot]));

            const EquipMeta meta = resolve_equip_meta(memory, symbols_, sv.raw_slot, piece);
            const mhf::overlay::Color rare_col = occ ? rarity_color(meta.rarity) : kMhDimText;

            // Square equipment icon box (blue highlight + yellow 'E' badge when equipped, matching Equipment Box screenshot!)
            const float box_s = 22.0f;
            const float bx = r_in_x + 3.0f;
            const float by = cy + 3.0f;
            painter.rect(bx, by, box_s, box_s, equipped_now ? kMhEquippedBlue : kMhFrameInk, 0.94f);
            if (const LoadoutSprite *ico = pick_equip_icon(icons_, sv.raw_slot, piece, meta.weapon_class)) {
                draw_tinted_icon(painter, bx + 2.0f, by + 2.0f, 18.0f, *ico, rare_col, occ ? 1.0f : 0.35f);
            } else {
                painter.text(bx + 3.0f, by + 14.0f, sv.tag, 5.5f, rare_col, 0.92f, true);
            }
            if (equipped_now) {
                painter.rect(bx + box_s - 7.5f, by + box_s - 8.5f, 7.5f, 8.5f, kMhFrameInk, 0.88f);
                painter.text(bx + box_s - 6.0f, by + box_s - 1.5f, "E", 6.8f, kMhHeaderYellow, 1.0f, true);
            }

            if (!occ) {
                painter.text(r_in_x + 31.0f, cy + 16.5f, std::string(sv.tag) + " : ---", 7.6f, kMhDimText, 0.80f, false);
                continue;
            }

            std::string desc = resolve_equip_name(memory, text_res, text_archive_, sv.raw_slot, piece);
            if (sv.raw_slot != 0u && piece[0] > 0u) desc += " Lv." + std::to_string(static_cast<unsigned>(piece[0]) + 1u);
            const std::size_t decos = count_decorations(piece);
            if (decos > 0u) desc += " [" + std::to_string(decos) + " deco]";

            const std::string status = equipped_now ? "Equipped" : (in_box ? "In Box" : "Missing");
            const float st_w = painter.font_ok() ? painter.measure(status, 6.8f, false) + 8.0f : 38.0f;
            const std::string fitted = fit_text(painter, std::move(desc), 7.8f, r_in_w - 31.0f - st_w - 8.0f);
            painter.text(r_in_x + 31.0f, cy + 12.2f, fitted, 7.8f, rare_col, 0.98f, false);
            const std::string sub = std::string(sv.tag) + "  Rare " + std::to_string(static_cast<unsigned>(meta.rarity) + 1u);
            painter.text(r_in_x + 31.0f, cy + 22.8f, sub, 6.4f, rare_col, 0.92f, false);

            const mhf::overlay::Color st_fg = equipped_now ? kMhHeaderYellow : (in_box ? kMhOkText : kMhErrText);
            const float st_tw = painter.font_ok() ? painter.measure(status, 6.8f, false) : 26.0f;
            painter.text(r_in_x + r_in_w - 6.0f - st_tw, cy + 16.8f, status, 6.8f, st_fg, 0.98f, false);
        }
    }

    // Native MHFU Dark Forest-Green Footer Controls Ribbon
    const float fy = 252.5f;
    const float fh = 15.0f;
    draw_mh_ribbon(painter, lx, fy, (rx + rw) - lx, fh);
    float fx = lx + 8.0f;
    auto add_hint = [&](const std::string &btn, float bw, mhf::overlay::Color fg, bool round_badge, const std::string &act) {
        draw_ps_button(painter, fx, fy + 2.3f, bw, 10.4f, btn, fg, round_badge);
        fx += bw + 3.5f;
        fx += painter.text(fx, fy + 10.2f, act, 7.2f, kMhWhite, 0.96f, false) + 9.5f;
    };
    if (renaming_) {
        add_hint("O", 11.0f, kBtnCircle, true, "Insert");
        add_hint("□", 11.0f, kBtnSquare, true, "Backspace");
        add_hint("L1/R1", 23.0f, kMhWhite, false, "Case");
        add_hint("START", 24.0f, kMhWhite, false, "Confirm");
        add_hint("X", 11.0f, kBtnCross, true, "Cancel");
    } else if (on_radial && radial_mode_ == RadialMode::picker) {
        add_hint("O", 11.0f, kBtnCircle, true, "Choose");
        add_hint("L1/R1", 23.0f, kMhWhite, false, "Page");
        add_hint("X", 11.0f, kBtnCross, true, "Back");
    } else if (on_radial && radial_mode_ == RadialMode::ring) {
        add_hint("O", 11.0f, kBtnCircle, true, "Set slot");
        add_hint("SELECT", 26.0f, kMhWhite, false, "Clear");
        add_hint("X", 11.0f, kBtnCross, true, "Back");
    } else if (on_wish) {
        add_hint("SELECT", 26.0f, kMhWhite, false, "Remove");
        add_hint("L1/R1", 23.0f, kMhWhite, false, "Tab");
        add_hint("X", 11.0f, kBtnCross, true, "Close");
    } else if (on_radial) {
        add_hint("O", 11.0f, kBtnCircle, true, "Edit");
        add_hint("L1/R1", 23.0f, kMhWhite, false, "Tab");
        add_hint("X", 11.0f, kBtnCross, true, "Close");
    } else {
        add_hint("O", 11.0f, kBtnCircle, true, on_items ? "Load" : "Equip");
        add_hint("△", 11.0f, kBtnTriangle, true, "Save");
        add_hint("□", 11.0f, kBtnSquare, true, "Rename");
        add_hint("SELECT", 26.0f, kMhWhite, false, "Clear");
        add_hint("L1/R1", 23.0f, kMhWhite, false, "Tab");
        add_hint("X", 11.0f, kBtnCross, true, "Close");
    }
    return true;
}

void ItemLoadouts::refresh_wishlist(const psprecomp::GuestMemory &memory) {
    wish_view_ = wish_live_.view ? wish_live_.view(memory) : WishView{};
    wish_pos_ = std::min(wish_pos_, wish_view_.entries.empty() ? 0u : wish_view_.entries.size() - 1u);
}

void ItemLoadouts::poll_wishlist_tab(std::uint32_t pressed, const psprecomp::GuestMemory &memory) {
    using namespace mhf::psp::buttons;
    const std::size_t n = wish_view_.entries.size();
    if (n == 0u) return;
    if ((pressed & kUp) != 0u) {
        wish_pos_ = (wish_pos_ + n - 1u) % n;
    } else if ((pressed & kDown) != 0u) {
        wish_pos_ = (wish_pos_ + 1u) % n;
    } else if ((pressed & kSelect) != 0u && wish_live_.remove) {
        wish_live_.remove(wish_view_.entries[wish_pos_].wish);
        refresh_wishlist(memory);
    }
}

void ItemLoadouts::render_wishlist_tab(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                       std::uint32_t text_res, float l_x, float l_w, float r_x, float r_w, float win_y,
                                       float win_h) const {
    const auto &entries = wish_view_.entries;
    // Left: the wishes, a green dot on those whose materials are all in hand.
    constexpr float kPitch = 13.0f;
    const float list_y = win_y + 47.0f;
    const auto rows = static_cast<std::size_t>((win_h - 103.0f) / kPitch);
    if (entries.empty()) {
        painter.text(l_x + 2.0f, list_y + 10.0f, "No wishes yet", 7.4f, kMhDimText, 0.92f);
    }
    const std::size_t first = wish_pos_ >= rows ? wish_pos_ - rows + 1u : 0u;
    for (std::size_t i = first; i < entries.size() && i < first + rows; ++i) {
        const float y = list_y + static_cast<float>(i - first) * kPitch;
        const bool sel = i == wish_pos_;
        if (sel) draw_mh_select_bar(painter, l_x - 2.0f, y, l_w + 4.0f, kPitch - 1.0f);
        if (entries[i].ready) painter.rect(l_x + 2.0f, y + 4.5f, 3.0f, 3.0f, kMhArrowGreen, 1.0f);
        painter.text(l_x + 8.0f, y + 9.0f, fit_text(painter, entries[i].name, 7.0f, l_w - 10.0f), 7.0f,
                     rarity_color(entries[i].rarity), sel ? 1.0f : 0.9f, sel);
    }

    // Right: what the wishes take together, as have / need.
    painter.text(r_x, win_y + 16.5f, "[Materials]", 8.6f, kMhHeaderYellow, 0.98f, false);
    if (!entries.empty()) {
        const auto ready = std::count_if(entries.begin(), entries.end(), [](const auto &e) { return e.ready; });
        const std::string count = std::to_string(ready) + "/" + std::to_string(entries.size()) + " ready";
        painter.text(r_x + r_w - painter.measure(count, 7.2f) - 2.0f, win_y + 16.2f, count, 7.2f, kMhWhite, 0.95f);
    }
    painter.rect(r_x, win_y + 22.0f, r_w, 1.3f, kMhRuleGreen, 0.92f);
    if (entries.empty()) {
        painter.text(r_x + 2.0f, win_y + 40.0f, "At the smithy, hold SELECT for its trees: Square puts", 7.2f, kMhWhite, 0.92f);
        painter.text(r_x + 2.0f, win_y + 51.0f, "a weapon or armor piece here, held its whole line or set.", 7.2f, kMhWhite,
                     0.92f);
        return;
    }
    constexpr float kRow = 11.0f;
    const float col_w = (r_w - 6.0f) * 0.5f, top = win_y + 28.0f;
    const auto per_col = static_cast<std::size_t>((win_h - 36.0f) / kRow);
    const auto &needs = wish_view_.needs;
    for (std::size_t i = 0; i < needs.size() && i < per_col * 2u; ++i) {
        const WishNeed &n = needs[i];
        const float x = r_x + static_cast<float>(i / per_col) * (col_w + 6.0f);
        const float y = top + static_cast<float>(i % per_col) * kRow;
        const bool last = i + 1u == per_col * 2u && needs.size() > per_col * 2u;
        if (last) {
            painter.text(x + 2.0f, y + 8.5f, "+" + std::to_string(needs.size() - i) + " more", 7.0f, kMhDimText, 0.9f);
            break;
        }
        const ItemMeta meta = read_item_meta(memory, symbols_.item_table, n.item);
        const float name_x = draw_item_icon(painter, icons_, meta, n.item, x, y + 0.5f, 9.5f) ? x + 12.0f : x + 2.0f;
        const std::string have = std::to_string(n.have) + "/" + std::to_string(n.need);
        const float hw = painter.measure(have, 7.0f);
        const std::string name = fit_text(painter, resolve_item_name(memory, text_res, text_archive_, n.item), 7.0f,
                                          x + col_w - hw - 4.0f - name_x);
        painter.text(name_x, y + 8.5f, name, 7.0f, kMhWhite, 0.95f);
        painter.text(x + col_w - hw - 1.0f, y + 8.5f, have, 7.0f, n.have >= n.need ? kMhOkText : kMhErrText, 1.0f);
    }
}

const CombineRecipe *ItemLoadouts::recipe(std::size_t index) const {
    if (!live_.recipes) return nullptr;
    const auto &recipes = live_.recipes();
    return index < recipes.size() && recipes[index].result != 0u ? &recipes[index] : nullptr;
}

std::string ItemLoadouts::radial_slot_name(const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                                           const RadialSlot &slot) const {
    switch (slot.kind) {
    case RadialKind::item:
    case RadialKind::ammo: return resolve_item_name(memory, text_res, text_archive_, slot.id);
    case RadialKind::combine:
        if (const CombineRecipe *r = recipe(slot.id)) return resolve_item_name(memory, text_res, text_archive_, r->result);
        return "?";
    case RadialKind::gesture: return resolve_gesture_name(memory, text_res, text_archive_, slot.id);
    default: return slot.empty() ? std::string{"Empty"} : std::string{"?"};
    }
}

void ItemLoadouts::draw_slot_icon(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                  std::uint16_t item, float x, float y, float size, float opacity) const {
    draw_item_icon(painter, icons_, read_item_meta(memory, symbols_.item_table, item), item, x, y, size, opacity);
}

namespace {

// Small text with a dark drop shadow, readable over any icon.
void shadowed_text(mhf::overlay::Painter &painter, float x, float baseline, const std::string &text, float size,
                   mhf::overlay::Color color, float opacity) {
    painter.text(x + 0.6f, baseline + 0.6f, text, size, kMhFrameInk, 0.9f * opacity, true);
    painter.text(x, baseline, text, size, color, opacity, true);
}

void draw_sprite(mhf::overlay::Painter &painter, const WheelSprite &sprite, float cx, float cy, float side, float opacity) {
    if (sprite.valid())
        painter.image(cx - side * 0.5f, cy - side * 0.5f, side, sprite.pixels.data(), sprite.size, opacity);
}

// A plate in the cockpit's style: smoked panel with a brass rail, centred on cx; returns its left edge.
float draw_plate(mhf::overlay::Painter &painter, float cx, float y, float w, float h, float opacity) {
    const float x = cx - w * 0.5f;
    painter.rect(x + 1.0f, y + 1.0f, w - 2.0f, h - 2.0f, kMhPanelBg, 0.84f * opacity);
    draw_rect_border(painter, x, y, w, h, 0.8f, kMhFrameInk, 0.95f * opacity);
    draw_rect_border(painter, x + 0.8f, y + 0.8f, w - 1.6f, h - 1.6f, 0.9f, kMhBrassLight, 0.9f * opacity);
    return x;
}

} // namespace

void ItemLoadouts::draw_wheel(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                              std::size_t set,
                              float cx, float cy, std::optional<std::size_t> chosen, bool live, float opacity) const {
    const RadialWheelArt &art = radial_wheel_art(painter.scale());
    const RadialSet &slots = radial_sets_[std::min(set, kRadialSets - 1u)];
    draw_sprite(painter, art.links, cx, cy, kWheelLinks, opacity);
    draw_sprite(painter, art.hub[chosen ? *chosen + 1u : 0u], cx, cy, kWheelHub, opacity);
    const float rw = painter.font_ok() ? painter.measure("R", 6.6f, true) : 4.0f;
    painter.text(cx - rw * 0.5f, cy + 2.4f, "R", 6.6f, kMhWhite, opacity, true);

    for (std::size_t i = 0; i < kRadialSlots; ++i) {
        const float angle = static_cast<float>(i) * 2.0f * std::numbers::pi_v<float> / static_cast<float>(kRadialSlots);
        const float sx = cx + std::sin(angle) * kWheelRing, sy = cy - std::cos(angle) * kWheelRing;
        const RadialSlot &slot = slots[i];
        const bool sel = chosen == i;
        draw_sprite(painter, sel ? art.slot_chosen : slot.empty() ? art.slot_empty : art.slot_filled, sx, sy, kWheelSlot,
                    opacity);
        if (slot.empty()) continue;

        // What the slot makes or uses, whether it can be used now, and the number shown in its corner.
        std::uint16_t icon = slot.id;
        bool usable = true;
        std::string corner;
        mhf::overlay::Color corner_color = kMhWhite;
        if (slot.kind == RadialKind::gesture) {
            // A raised hand, and the gesture's name under it.
            draw_sprite(painter, art.gesture, sx, sy - 4.0f, kWheelGesture * 0.85f, opacity);
            const std::string name = fit_text(painter, resolve_gesture_name(memory, text_res, text_archive_, slot.id),
                                              5.4f, kWheelSlot - 6.0f);
            const float nw = painter.font_ok() ? painter.measure(name, 5.4f, true) : 12.0f;
            shadowed_text(painter, sx - nw * 0.5f, sy + 9.6f, name, 5.4f, kMhWhite, opacity);
            continue;
        }
        if (slot.kind == RadialKind::combine) {
            const CombineRecipe *r = recipe(slot.id);
            icon = r ? r->result : 0u;
            if (r && live && live_.pouch_count) {
                usable = live_.pouch_count(r->a) != 0u && live_.pouch_count(r->b) != 0u;
                if (usable && symbols_.item_table) {
                    const unsigned lim = item_stack_limit(memory, *symbols_.item_table, r->result);
                    if (lim != 0u && live_.pouch_count(r->result) >= lim) usable = false;
                }
            }
            if (r && live_.combine_rate)
                if (const auto rate = live_.combine_rate(slot.id); rate && *rate >= 0) corner = std::to_string(*rate) + "%";
            corner_color = kMhHeaderYellow;
        } else if (live && live_.pouch_count) {
            const unsigned have = live_.pouch_count(slot.id);
            usable = have != 0u;
            if (have != 0u) corner = std::to_string(have);
        }
        constexpr float kIcon = 16.0f;
        if (icon != 0u)
            draw_slot_icon(painter, memory, icon, sx - kIcon * 0.5f, sy - kIcon * 0.5f - 0.5f, kIcon,
                           (usable ? 1.0f : 0.45f) * opacity);
        if (!corner.empty()) {
            const float w = painter.font_ok() ? painter.measure(corner, 5.6f, true) : 8.0f;
            shadowed_text(painter, sx + 10.5f - w, sy + 11.0f, corner, 5.6f, corner_color, opacity);
        }
        if (!usable) draw_sprite(painter, art.cross, sx, sy, kWheelSlot, opacity);
    }
}

// The Radial tab's right window: the chosen set as the in-quest menu draws it, or the picker for the slot being set.
void ItemLoadouts::render_radial_tab(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                     std::uint32_t text_res, float x, float y, float w, float h) const {
    const RadialKind kind = radial_kind_of_set(radial_set_);
    const auto rate_text = [&](std::size_t index) -> std::string {
        const auto rate = live_.combine_rate ? live_.combine_rate(index) : std::nullopt;
        return rate && *rate >= 0 ? std::to_string(*rate) + "%" : std::string{"--%"};
    };
    const auto ingredients = [&](const CombineRecipe &r) {
        return resolve_item_name(memory, text_res, text_archive_, r.a) + " + " +
               resolve_item_name(memory, text_res, text_archive_, r.b);
    };

    if (radial_mode_ == RadialMode::picker) {
        painter.text(x, y + 16.5f, "[Slot " + std::to_string(radial_slot_ + 1) + ": " + kRadialSetNames[radial_set_] + "]",
                     8.6f, kMhHeaderYellow, 0.98f, false);
        const std::string pos = std::to_string(picker_pos_ + 1) + " / " + std::to_string(picker_.size());
        const float pw = painter.font_ok() ? painter.measure(pos, 7.6f, false) : 24.0f;
        painter.text(x + w - pw, y + 16.5f, pos, 7.6f, kMhWhite, 0.95f, false);
        painter.rect(x, y + 22.0f, w, 1.3f, kMhRuleGreen, 0.92f);
        constexpr std::size_t kRows = 8u;
        const std::size_t first = picker_pos_ >= kRows / 2u
            ? std::min(picker_pos_ - kRows / 2u, picker_.size() > kRows ? picker_.size() - kRows : 0u) : 0u;
        for (std::size_t r = 0; r < kRows && first + r < picker_.size(); ++r) {
            const std::size_t i = first + r;
            const float ry = y + 28.0f + static_cast<float>(r) * 21.0f;
            const bool sel = i == picker_pos_;
            const bool held = picker_[i].held;
            if (sel) draw_mh_select_bar(painter, x - 2.0f, ry, w + 4.0f, 18.5f);
            else painter.rect(x, ry, w, 18.5f, kMhCellBg, 0.55f);
            std::uint16_t item = picker_[i].id;
            std::string right;
            if (kind == RadialKind::combine) {
                const CombineRecipe *rec = recipe(picker_[i].id);
                item = rec ? rec->result : 0u;
                right = rate_text(picker_[i].id);
            }
            const float rw = right.empty() ? 0.0f : (painter.font_ok() ? painter.measure(right, 7.6f, false) : 18.0f);
            if (kind == RadialKind::gesture) {
                draw_sprite(painter, radial_wheel_art(painter.scale()).gesture, x + 11.0f, ry + 9.25f, 14.0f, 1.0f);
                painter.text(x + 22.0f, ry + 12.6f,
                             fit_text(painter, resolve_gesture_name(memory, text_res, text_archive_, item), 8.0f, w - 30.0f),
                             8.0f, kMhWhite, 0.98f, sel);
                continue;
            }
            if (item != 0u) draw_slot_icon(painter, memory, item, x + 4.0f, ry + 2.5f, 13.5f, held ? 1.0f : 0.5f);
            const ItemMeta meta = read_item_meta(memory, symbols_.item_table, item);
            const std::string name = fit_text(painter, resolve_item_name(memory, text_res, text_archive_, item), 8.0f,
                                              w - 30.0f - rw - 6.0f);
            painter.text(x + 22.0f, ry + 12.6f, name, 8.0f, sel ? kMhWhite : held ? rarity_color(meta.rarity) : kMhDimText,
                         0.98f, sel);
            if (!right.empty())
                painter.text(x + w - 4.0f - rw, ry + 12.6f, right, 7.6f, held ? kMhHeaderYellow : kMhDimText, 0.95f, false);
        }
        // What the chosen combination takes.
        if (kind == RadialKind::combine && picker_pos_ < picker_.size())
            if (const CombineRecipe *rec = recipe(picker_[picker_pos_].id)) {
                painter.rect(x, y + h - 26.0f, w, 1.0f, kMhRuleGreen, 0.7f);
                painter.text(x, y + h - 14.5f, fit_text(painter, ingredients(*rec), 7.6f, w), 7.6f, kMhDimText, 0.95f, false);
            }
        return;
    }

    painter.text(x, y + 16.5f, "[" + std::string{kRadialSetNames[radial_set_]} + "]", 8.6f, kMhHeaderYellow, 0.98f, false);
    const std::string hint = radial_mode_ == RadialMode::ring ? "Editing" : "Hold L + right stick in quests";
    const float hw = painter.font_ok() ? painter.measure(hint, 7.0f, false) : 60.0f;
    painter.text(x + w - hw, y + 16.5f, hint, 7.0f, radial_mode_ == RadialMode::ring ? kMhArrowGreen : kMhDimText, 0.95f,
                 false);
    painter.rect(x, y + 22.0f, w, 1.3f, kMhRuleGreen, 0.92f);

    const bool editing = radial_mode_ == RadialMode::ring;
    const float cx = x + w * 0.5f, cy = y + 30.0f + kWheelRing + kWheelSlot * 0.5f + 4.0f;
    draw_wheel(painter, memory, text_res, radial_set_, cx, cy, editing ? std::optional<std::size_t>{radial_slot_} : std::nullopt,
               false, 1.0f);

    // Under the wheel: the chosen slot's name, and what a combination takes.
    if (!editing) return;
    const RadialSlot &slot = radial_sets_[radial_set_][radial_slot_];
    const float py = cy + kWheelRing + kWheelSlot * 0.5f + 8.0f;
    const std::string name = fit_text(painter, radial_slot_name(memory, text_res, slot), 8.0f, w - 24.0f);
    const float nw = painter.font_ok() ? painter.measure(name, 8.0f, true) : 60.0f;
    draw_plate(painter, cx, py, nw + 18.0f, 15.0f, 1.0f);
    painter.text(cx - nw * 0.5f, py + 10.6f, name, 8.0f, slot.empty() ? kMhDimText : kMhHeaderYellow, 0.98f, true);
    if (slot.kind == RadialKind::combine)
        if (const CombineRecipe *rec = recipe(slot.id)) {
            const std::string parts = fit_text(painter, ingredients(*rec) + "   " + rate_text(slot.id), 7.2f, w - 8.0f);
            const float pw = painter.font_ok() ? painter.measure(parts, 7.2f, false) : 80.0f;
            painter.text(cx - pw * 0.5f, py + 26.0f, parts, 7.2f, kMhDimText, 0.95f, false);
        }
}

void ItemLoadouts::render_radial_wheel(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                      const RadialWheel &wheel, std::uint64_t now_us) const {
    constexpr float kCx = 240.0f, kCy = 128.0f;
    const float plate_y = kCy + kWheelRing + kWheelSlot * 0.5f + 5.0f;
    const std::uint32_t text_res = find_master_text_resource(memory, symbols_.resource_manager);
    if (!wheel.visible()) {
        // A moment's notice of the combination just made or missed.
        const auto [result, made] = live_.combine_notice ? live_.combine_notice(now_us) : std::pair<std::uint16_t, bool>{};
        if (result == 0u) return;
        const std::string text = made ? resolve_item_name(memory, text_res, text_archive_, result)
                                      : "Combination failed";
        const float tw = painter.font_ok() ? painter.measure(text, 7.6f, true) : 60.0f;
        const float left = draw_plate(painter, kCx, plate_y, tw + 36.0f, 16.0f, 1.0f);
        draw_slot_icon(painter, memory, result, left + 5.0f, plate_y + 2.0f, 12.0f, made ? 1.0f : 0.45f);
        painter.text(left + 21.0f, plate_y + 11.0f, text, 7.6f, made ? kMhOkText : kMhErrText, 0.98f, true);
        if (made) painter.text(left + 21.0f + tw + 3.0f, plate_y + 11.0f, "+", 7.6f, kMhOkText, 0.98f, true);
        return;
    }
    const float open = wheel.open_progress(now_us);
    const std::size_t set = std::min(wheel.set(), kRadialSets - 1u);
    const std::optional<std::size_t> chosen = wheel.chosen();
    draw_wheel(painter, memory, text_res, set, kCx, kCy, chosen, true, open);

    // Which set is up, as four pips over the wheel.
    const float pip_y = kCy - kWheelRing - kWheelSlot * 0.5f - 7.0f;
    for (std::size_t s = 0; s < kRadialSets; ++s) {
        const bool on = s == set;
        const float px = kCx - 13.5f + static_cast<float>(s) * 9.0f;
        painter.rect(px - 2.2f, pip_y - 2.2f, 4.4f, 4.4f, kMhFrameInk, 0.9f * open);
        painter.rect(px - 1.5f, pip_y - 1.5f, 3.0f, 3.0f, on ? kMhHeaderYellow : kMhDimText, (on ? 1.0f : 0.6f) * open);
    }
    // Under it, the chosen slot's name, or the set's.
    const bool named = chosen && !radial_sets_[set][*chosen].empty();
    const std::string set_name = kRadialSetNames[set];
    const std::string name = named ? radial_slot_name(memory, text_res, radial_sets_[set][*chosen])
                             : filled_slots(radial_sets_[set]) == 0u ? set_name + ": empty, fill it on the Loadouts Radial tab"
                                                                     : set_name + "  (R3)";
    const std::string shown = fit_text(painter, name, 7.6f, named ? 150.0f : 260.0f);
    const float nw = painter.font_ok() ? painter.measure(shown, 7.6f, named) : 60.0f;
    draw_plate(painter, kCx, plate_y, nw + 16.0f, 14.0f, open);
    painter.text(kCx - nw * 0.5f, plate_y + 10.0f, shown, 7.6f, named ? kMhHeaderYellow : kMhDimText, open, named);
}

} // namespace mhf::mhfu
