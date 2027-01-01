#include "smithy_tree.hpp"
#include "check.hpp"

#include <bit>
#include <cstdint>
#include <cstring>
#include <vector>

namespace {

using mhf::mhfu::kBlademasterType;
using mhf::mhfu::SmithySymbols;
using mhf::mhfu::SmithyTree;
namespace btn = mhf::psp::buttons;

// Synthetic GuestMemory layout matching lobby_task.ovl's List* struct offsets.
constexpr std::uint32_t kBladeWeapons = 0x09100000u, kGunWeapons = 0x09110000u, kBladeUpgrades = 0x09120000u,
                        kGunUpgrades = 0x09130000u, kForge = 0x09140000u, kClasses = 0x09150000u,
                        kGameSysPtr = 0x09160000u, kGameSys = 0x09200000u, kMultipliers = 0x09170000u,
                        kSharpGroups = 0x09180000u, kSharpRows = 0x09190000u, kList = 0x09300000u;
constexpr SmithySymbols kSymbols{kGameSysPtr,  kForge,       kBladeUpgrades, kGunUpgrades, kBladeWeapons,
                                 kGunWeapons,  kClasses,     kMultipliers,   kSharpGroups, kSharpRows,
                                 std::nullopt, std::nullopt, std::nullopt,   std::nullopt, std::nullopt};

constexpr std::uint32_t kListRows = 16u, kListBoxSlot = 28u, kListState = 33u, kListGoods = 36u, kListAction = 37u,
                        kListPart = 38u, kListYesNo = 40u, kListMode = 41u, kListModelFlag = 43u,
                        kListModelState = 44u, kListClass = 48u, kListPage = 50u, kListPages = 52u, kListTop = 58u,
                        kListCursor = 60u, kListSelected = 64u, kListCount = 72u, kListOwnRows = 108u,
                        kListModelLoaded = 0x9E1Au;
constexpr std::uint32_t kRowSize = 16u, kRowsPerPage = 8u, kPagedRowsPerPage = 100u;
constexpr std::uint32_t kGameDecide = 0x2000u, kGameCancel = 0x4000u;

void write_row(psprecomp::GuestMemory &mem, std::uint32_t index, std::uint8_t type, std::uint16_t id) {
    const std::uint32_t at = kList + kListOwnRows + index * kRowSize;
    mem.store32(at, 1000u);
    mem.store32(at + 4u, 0u);
    mem.store16(at + 8u, 0u);
    mem.store16(at + 10u, type);
    mem.store16(at + 12u, id);
    mem.store16(at + 14u, static_cast<std::uint16_t>(index));
}

void init_list(psprecomp::GuestMemory &mem, std::uint8_t goods, std::uint32_t count) {
    mem.store32(kList + kListRows, kList + kListOwnRows);
    mem.store8(kList + kListGoods, goods);
    mem.store8(kList + kListAction, 0u);
    mem.store8(kList + kListPart, 0u);
    mem.store8(kList + kListMode, 2u);
    mem.store8(kList + kListClass, 0u);
    mem.store16(kList + kListPage, 0u);
    mem.store16(kList + kListPages, static_cast<std::uint16_t>((count + kRowsPerPage - 1u) / kRowsPerPage));
    mem.store16(kList + kListCursor, 0u);
    mem.store32(kList + kListSelected, 0u);
    mem.store32(kList + kListCount, count);
    mem.store8(kList + kListModelFlag, 0u);
    mem.store8(kList + kListModelState, 0u);
    mem.store8(kList + kListModelLoaded, 1u);
}

// Mirrors mh_smithy_create_list_update / mh_smithy_improve_list_update's model reload check:
// the game reads old `list->selected` at entry, computes `page * 8 + cursor` at exit, and only triggers a model reload
// when `old_selected != new_selected` OR `list->model_loaded (0x9E1A) == 0`.
bool run_game_list_frame(psprecomp::GuestMemory &mem) {
    const std::uint32_t prev_selected = mem.load32(kList + kListSelected);
    const bool invalidated = mem.load8(kList + kListModelLoaded) == 0u;
    const std::uint32_t new_selected =
        static_cast<std::uint32_t>(mem.load16(kList + kListPage)) * kRowsPerPage + mem.load16(kList + kListCursor);
    mem.store32(kList + kListSelected, new_selected);
    const bool changed = prev_selected != new_selected;
    if (changed || invalidated) {
        mem.store8(kList + kListModelFlag, 0u);
        mem.store8(kList + kListModelState, 0u);
        mem.store8(kList + kListModelLoaded, 1u);
        return true;
    }
    return false;
}

void setup_weapon_tables(psprecomp::GuestMemory &mem) {
    constexpr std::uint16_t kModel = 10u, kOre = 100u;
    constexpr std::uint8_t kClass = 0u;
    mem.store8(kClasses + kModel, kClass);
    for (std::uint32_t c = 0; c < mhf::mhfu::kWeaponClasses; ++c) {
        mem.store32(kMultipliers + c * 4u, 100u);
        mem.store32(kSharpGroups + c * 4u, kSharpRows);
    }
    for (std::uint16_t id = 1; id <= 3; ++id) {
        const std::uint32_t at = kBladeWeapons + id * 24u;
        mem.store16(at, kModel);
        mem.store8(at + 2u, 0u);
        mem.store32(at + 4u, 1000u);
    }
    // Weapons 1 and 2 are both in the forge list (and discovered via show=1); 1 -> 2 is a line.
    mem.store16(kBladeUpgrades + 1u * 28u + 16u, 2u);
    for (std::uint32_t r = 0; r < 2u; ++r) {
        const std::uint32_t at = kForge + r * 26u;
        mem.store8(at, kBlademasterType);
        mem.store8(at + 1u, 1u);
        mem.store16(at + 2u, static_cast<std::uint16_t>(r + 1u));
        mem.store16(at + 4u, kOre);
        mem.store16(at + 6u, 1u);
        mem.store8(at + 26u, 0xFFu);
    }
    mem.store32(kGameSysPtr, kGameSys);
}

void test_weapon_tree_move_triggers_model_reload() {
    psprecomp::GuestMemory mem;
    setup_weapon_tables(mem);
    init_list(mem, 0u, 2u);
    write_row(mem, 0u, kBlademasterType, 1u);
    write_row(mem, 1u, kBlademasterType, 2u);

    SmithyTree tree{kSymbols, std::nullopt};
    tree.mark_list(kList, false, 1'000'000u);

    // Open the tree with SELECT on row 0 (weapon 1).
    mhf::psp::ControllerState input{};
    input.buttons = btn::kSelect;
    tree.poll(mem, input, 1'010'000u, true);
    MHF_CHECK(tree.model_up());
    MHF_CHECK(!run_game_list_frame(mem)); // stayed on weapon 1

    // Release SELECT, then press Right to move from weapon 1 to weapon 2 (row 1).
    input.buttons = 0u;
    tree.poll(mem, input, 1'020'000u, true);
    input.buttons = btn::kRight;
    input.dpad_buttons = btn::kRight;
    tree.poll(mem, input, 1'030'000u, true);

    MHF_CHECK(run_game_list_frame(mem));
    MHF_CHECK(mem.load32(kList + kListSelected) == 1u);
}

void test_extra_row_append_and_reuse_trigger_model_reload() {
    psprecomp::GuestMemory mem;
    init_list(mem, 0u, 2u);
    write_row(mem, 0u, kBlademasterType, 1u);
    write_row(mem, 1u, kBlademasterType, 2u);

    SmithyTree tree{kSymbols, std::nullopt};
    // First extra row: appended at index 2 while game's selected is 0.
    tree.place_extra_row(mem, kList, {kBlademasterType, 10u, 0u}, {1000u, 0u, 0u});
    MHF_CHECK(run_game_list_frame(mem));
    MHF_CHECK(mem.load32(kList + kListSelected) == 2u);

    // Second extra row: reuses index 2 in place for a different weapon (id 11).
    // Even though row index stays 2, the loaded model must be invalidated so the game reloads weapon 11.
    tree.place_extra_row(mem, kList, {kBlademasterType, 11u, 1u}, {2000u, 0u, 0u});
    MHF_CHECK(run_game_list_frame(mem));
    MHF_CHECK(mem.load32(kList + kListSelected) == 2u);
}

void test_focus_and_spot_and_armor_part_switch_trigger_model_reload() {
    psprecomp::GuestMemory mem;
    init_list(mem, 1u, 2u); // armor create list, part 0 (head -> type 1)
    write_row(mem, 0u, 1u, 10u);
    write_row(mem, 1u, 1u, 11u);

    SmithyTree tree{kSymbols, std::nullopt};
    // Focusing a different row on the same part must leave kListSelected stale so the game detects the change.
    MHF_CHECK(tree.focus_list_row(mem, kList, 1u, 11u));
    MHF_CHECK(run_game_list_frame(mem));
    MHF_CHECK(mem.load32(kList + kListSelected) == 1u);

    // Restoring back to row 0 via put_list_spot must also trigger a reload.
    tree.put_list_spot(mem, kList, 0u, 0u);
    MHF_CHECK(run_game_list_frame(mem));
    MHF_CHECK(mem.load32(kList + kListSelected) == 0u);

    // Switching from Head row 0 to Chest (type 2) row 0: the row index is 0 before and after,
    // so aim_armor_list must invalidate the loaded model to force the game to load the Chest model.
    MHF_CHECK(tree.aim_armor_list(mem, kList, 2u, 0u));
    write_row(mem, 0u, 2u, 20u); // simulates mh_smithy_armor_list_build
    MHF_CHECK(tree.focus_list_row(mem, kList, 2u, 20u));
    MHF_CHECK(run_game_list_frame(mem));
    MHF_CHECK(mem.load32(kList + kListSelected) == 0u);
}

void test_cross_list_weapon_upgrade_and_forge_choice() {
    psprecomp::GuestMemory mem;
    setup_weapon_tables(mem);
    // Give weapon 2 upgrade materials (kOre x1), zenny (5000z), ore in item box (10), and parent weapon 1 in box slot 105.
    constexpr std::uint16_t kOre = 100u;
    mem.store16(kBladeUpgrades + 2u * 28u, kOre);
    mem.store16(kBladeUpgrades + 2u * 28u + 2u, 1u);
    mem.store32(kGameSys + 0x696F0u, 5000u);
    mem.store16(kGameSys + 0x3428u, kOre);
    mem.store16(kGameSys + 0x342Au, 10u);
    const std::uint32_t box_slot = 105u; // page 1, cursor 5 in 100-per-page paged mode
    mem.store8(kGameSys + 0x548u + box_slot * 12u + 1u, kBlademasterType);
    mem.store16(kGameSys + 0x548u + box_slot * 12u + 2u, 1u);

    // Start on Create Weapon (State 6, action 0, mode 2) with weapons 1 and 2 listed.
    init_list(mem, 0u, 2u);
    mem.store8(kList + kListState, 6u);
    write_row(mem, 0u, kBlademasterType, 1u);
    write_row(mem, 1u, kBlademasterType, 2u);

    SmithyTree tree{kSymbols, std::nullopt};
    std::uint64_t t = 1'000'000u;
    tree.mark_list(kList, false, t);

    // Open tree on weapon 1, move Right to weapon 2 (which is BOTH forgeable and upgradable from owned weapon 1).
    mhf::psp::ControllerState in{};
    in.buttons = btn::kSelect;
    tree.poll(mem, in, t += 10'000u, true);
    MHF_CHECK(tree.model_up());
    in.buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);
    in.buttons = in.dpad_buttons = btn::kRight;
    tree.poll(mem, in, t += 10'000u, true);
    in.buttons = in.dpad_buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);

    // Circle opens confirm (defaults to Upgrade); Right switches to Forge; Left switches back to Upgrade; Circle buys!
    const std::uint64_t key_tree = tree.ui_key(t);
    in.buttons = btn::kCircle;
    tree.poll(mem, in, t += 10'000u, true);
    const std::uint64_t key_up = tree.ui_key(t);
    MHF_CHECK(key_up != key_tree);
    in.buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);
    in.buttons = in.dpad_buttons = btn::kRight;
    tree.poll(mem, in, t += 10'000u, true);
    const std::uint64_t key_forge = tree.ui_key(t);
    MHF_CHECK(key_forge != key_up); // UI key changes when switching Forge <-> Upgrade
    in.buttons = in.dpad_buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);
    in.buttons = in.dpad_buttons = btn::kLeft;
    tree.poll(mem, in, t += 10'000u, true);
    MHF_CHECK(tree.ui_key(t) == key_up); // back on Upgrade
    in.buttons = in.dpad_buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);
    in.buttons = btn::kCircle;
    tree.poll(mem, in, t += 10'000u, true); // confirms Upgrade!

    // Drive simulated MHFU smithy state machine:
    // 1. State 6 (Create) -> menu_frame returns Cancel -> State 3 -> Cancel -> State 2.
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameCancel);
    mem.store8(kList + kListState, 3u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameCancel);
    mem.store8(kList + kListState, 2u);

    // 2. State 2 -> sets action=1 (Improve) and returns Decide -> Equipment Box (State 6, mode 4, 1000 slots).
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);
    MHF_CHECK(mem.load8(kList + kListAction) == 1u);
    mem.store8(kList + kListState, 6u);
    mem.store8(kList + kListMode, 4u);
    mem.store32(kList + kListCount, 200u);
    mem.store16(kList + kListTop, 0u);
    mem.store16(kList + kListCursor, 0u);
    mem.store32(kList + kListSelected, 0u);
    for (std::uint32_t i = 0; i < 200u; ++i) {
        mem.store16(kList + kListOwnRows + i * kRowSize + 8u, 2u); // empty
    }
    write_row(mem, box_slot, kBlademasterType, 1u); // parent weapon 1 at slot 105

    // 3. State 6 Equipment Box: frame 1 writes top=1, cursor=5; game updates selected=105; frame 2 presses Decide!
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == 0u);
    MHF_CHECK(mem.load16(kList + kListTop) == 1u && mem.load16(kList + kListCursor) == 5u);
    mem.store32(kList + kListSelected,
                static_cast<std::uint32_t>(mem.load16(kList + kListTop)) * kPagedRowsPerPage +
                    mem.load16(kList + kListCursor));
    MHF_CHECK(mem.load32(kList + kListSelected) == box_slot);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);

    // 4. State 7 Improve sub-list for slot 105, row 0 = weapon 2.
    mem.store8(kList + kListState, 7u);
    mem.store8(kList + kListMode, 2u);
    mem.store32(kList + kListBoxSlot, box_slot);
    mem.store32(kList + kListCount, 1u);
    mem.store16(kList + kListPage, 0u);
    mem.store16(kList + kListCursor, 0u);
    mem.store32(kList + kListSelected, 0u);
    write_row(mem, 0u, kBlademasterType, 2u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);

    // 5. State 8 Question (Yes) -> State 9 Message -> upgrade executes -> back to State 6 (Improve) -> auto-returns to Create!
    mem.store8(kList + kListState, 8u);
    mem.store8(kList + kListYesNo, 1u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);
    MHF_CHECK(mem.load8(kList + kListYesNo) == 0u);
    // Simulate upgrade mutating box slot 105 from weapon 1 -> weapon 2
    mem.store16(kGameSys + 0x548u + box_slot * 12u + 2u, 2u);
    mem.store8(kList + kListState, 9u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);

    // Return to Create (since tree opened on Create): State 6(Improve) -> Cancel -> State 2 -> action=0 Decide -> State 3 Decide -> State 6(Create) Done!
    mem.store8(kList + kListState, 6u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameCancel);
    mem.store8(kList + kListState, 2u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);
    MHF_CHECK(mem.load8(kList + kListAction) == 0u);
    mem.store8(kList + kListState, 3u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);
    mem.store8(kList + kListState, 6u);
    mem.store8(kList + kListMode, 2u);
    mem.store32(kList + kListCount, 2u);
    mem.store32(kList + kListSelected, 0u);
    write_row(mem, 0u, kBlademasterType, 1u);
    write_row(mem, 1u, kBlademasterType, 2u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == 0u); // finishes BuyResult::kDone!

    // Poll completes the buy and reopens the tree on Create with weapon 2 owned.
    in.buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);
    MHF_CHECK(tree.model_up());
}

// Minimal valid master-text archive containing one armor piece name at (group, entry).
std::vector<std::uint8_t> make_text_archive(std::uint32_t group, std::uint32_t entry, const char *name) {
    // Master text format: count u32, then (count) u32 group offsets; each group has entry_count u32 + entry u32 offsets.
    const std::uint32_t groups = group + 1u;
    const std::uint32_t entries = entry + 1u;
    const std::uint32_t group_off = 4u + groups * 4u;
    const std::uint32_t str_off = 4u + entries * 4u;
    const std::size_t nlen = std::strlen(name) + 1u;
    std::vector<std::uint8_t> buf(group_off + str_off + nlen, 0u);
    auto put32 = [&](std::size_t at, std::uint32_t v) { std::memcpy(buf.data() + at, &v, 4u); };
    put32(0u, groups);
    for (std::uint32_t g = 0; g < groups; ++g) put32(4u + g * 4u, group_off);
    put32(group_off, entries);
    for (std::uint32_t e = 0; e < entries; ++e) put32(group_off + 4u + e * 4u, str_off);
    std::memcpy(buf.data() + group_off + str_off, name, nlen);
    return buf;
}

void test_armor_upgrade_from_create_and_improve_box() {
    psprecomp::GuestMemory mem;
    setup_weapon_tables(mem);
    constexpr std::uint32_t kArmorForge = 0x091A0000u, kArmorTables = 0x091B0000u, kArmorTableSize = 0x5000u;
    constexpr std::uint32_t kSphereTable = 0x091E0000u, kCostTable = 0x091E1000u;
    constexpr std::uint16_t kSphere = 500u;
    for (std::uint32_t k = 0; k < mhf::mhfu::kArmorParts; ++k) {
        mem.store32(kClasses - 20u + k * 4u, kArmorTables + k * kArmorTableSize);
    }
    for (std::uint32_t t = 0; t < mhf::mhfu::kArmorUpgradeTiers; ++t) {
        mem.store16(kSphereTable + t * 28u, kSphere);
        mem.store16(kSphereTable + t * 28u + 2u, 1u);
        mem.store32(kCostTable + t * 8u, std::bit_cast<std::uint32_t>(0.5f));
        mem.store32(kCostTable + t * 8u + 4u, std::bit_cast<std::uint32_t>(0.0f));
    }
    // Head piece id 1: price 1000, def 20, caps {3, 5, 7, 9, 11, 13, 15}
    const std::uint32_t head_at = kArmorTables + 1u * kArmorTableSize + 1u * 40u;
    mem.store8(head_at + 4u, 15u);
    mem.store8(head_at + 5u, 0u);
    mem.store32(head_at + 8u, 1000u);
    mem.store8(head_at + 12u, 20u);
    for (std::uint32_t k = 0; k < 7u; ++k) mem.store8(head_at + 20u + k, static_cast<std::uint8_t>(3u + k * 2u));
    // Forge record for Head id 1
    mem.store8(kArmorForge, 1u);
    mem.store8(kArmorForge + 1u, 1u);
    mem.store16(kArmorForge + 2u, 1u);
    mem.store16(kArmorForge + 4u, 100u);
    mem.store16(kArmorForge + 6u, 1u);
    mem.store8(kArmorForge + 26u, 0xFFu);

    // Hunter owns Head id 1 at box slot 42 (level 0 = Lv 1), has 5000z and 5 Armor Spheres.
    mem.store32(kGameSys + 0x696F0u, 5000u);
    mem.store16(kGameSys + 0x3428u, kSphere);
    mem.store16(kGameSys + 0x342Au, 5u);
    constexpr std::uint32_t kSlot = 42u;
    mem.store8(kGameSys + 0x548u + kSlot * 12u + 1u, 1u);
    mem.store16(kGameSys + 0x548u + kSlot * 12u + 2u, 1u);
    mem.store16(kGameSys + 0x548u + kSlot * 12u + 4u, 0u);

    SmithySymbols sym = kSymbols;
    sym.armor_forge_recipes = kArmorForge;
    sym.armor_upgrade_spheres = kSphereTable;
    sym.armor_upgrade_costs = kCostTable;

    // Master text group 13 = Head (kGroupHead = 13). Verify opening from Improve Armor (action 1, mode 4)!
    const auto text = make_text_archive(13u, 1u, "Bone Helm");
    SmithyTree tree{sym, std::nullopt};
    tree.set_text_archive(&text);

    init_list(mem, 1u, 100u); // armor list
    mem.store8(kList + kListState, 6u);
    mem.store8(kList + kListAction, 1u); // Improve Armor!
    mem.store8(kList + kListMode, 4u);   // Equipment Box
    for (std::uint32_t i = 0; i < 100u; ++i) mem.store16(kList + kListOwnRows + i * kRowSize + 8u, 2u);
    write_row(mem, kSlot, 1u, 1u); // Head 1 in box slot 42
    mem.store32(kList + kListSelected, 0u); // cursor on empty slot 0 -> tree must still open!

    std::uint64_t t = 2'000'000u;
    tree.mark_list(kList, false, t);
    mhf::psp::ControllerState in{};
    in.buttons = btn::kSelect;
    tree.poll(mem, in, t += 10'000u, true);
    MHF_CHECK(tree.model_up()); // opened Armor Sets directly from Improve Armor!
    in.buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);

    // Circle -> Confirm (defaults to Upgrade Armor because piece is owned & upgradable); Circle again -> buys!
    in.buttons = btn::kCircle;
    tree.poll(mem, in, t += 10'000u, true);
    in.buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);
    in.buttons = btn::kCircle;
    tree.poll(mem, in, t += 10'000u, true);

    // Already on Improve Armor Equipment Box (State 6, action 1, mode 4): selects slot 42 directly (no Cancel needed!).
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == 0u);
    MHF_CHECK(mem.load16(kList + kListTop) == 0u && mem.load16(kList + kListCursor) == kSlot);
    mem.store32(kList + kListSelected, kSlot);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);

    // State 7 Armor upgrade sub-list (1 row: Head 1) -> Decide -> State 8 Yes -> State 9 -> State 7 Done!
    mem.store8(kList + kListState, 7u);
    mem.store8(kList + kListMode, 2u);
    mem.store32(kList + kListBoxSlot, kSlot);
    mem.store32(kList + kListCount, 1u);
    mem.store32(kList + kListSelected, 0u);
    write_row(mem, 0u, 1u, 1u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);

    mem.store8(kList + kListState, 8u);
    mem.store8(kList + kListYesNo, 1u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == kGameDecide);
    MHF_CHECK(mem.load8(kList + kListYesNo) == 0u);
    mem.store16(kGameSys + 0x548u + kSlot * 12u + 4u, 1u); // level incremented 0 -> 1 (Lv 2)
    mem.store8(kList + kListState, 7u);
    MHF_CHECK(tree.menu_frame(mem, kList, t += 16'000u) == 0u); // Done (stays on Improve since opened on Improve)

    in.buttons = 0u;
    tree.poll(mem, in, t += 10'000u, true);
    MHF_CHECK(tree.model_up());
}

} // namespace

int main() {
    test_weapon_tree_move_triggers_model_reload();
    test_extra_row_append_and_reuse_trigger_model_reload();
    test_focus_and_spot_and_armor_part_switch_trigger_model_reload();
    test_cross_list_weapon_upgrade_and_forge_choice();
    test_armor_upgrade_from_create_and_improve_box();
    return mhf::test::finish("mhfu_smithy_tree");
}
