#include "smithy_tree.hpp"
#include "check.hpp"

#include <cstdint>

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
                                 std::nullopt, std::nullopt, std::nullopt};

constexpr std::uint32_t kListRows = 16u, kListGoods = 36u, kListAction = 37u, kListPart = 38u, kListMode = 41u,
                        kListModelFlag = 43u, kListModelState = 44u, kListClass = 48u, kListPage = 50u,
                        kListPages = 52u, kListCursor = 60u, kListSelected = 64u, kListCount = 72u,
                        kListOwnRows = 108u, kListModelLoaded = 0x9E1Au;
constexpr std::uint32_t kRowSize = 16u, kRowsPerPage = 8u;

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

} // namespace

int main() {
    test_weapon_tree_move_triggers_model_reload();
    test_extra_row_append_and_reuse_trigger_model_reload();
    test_focus_and_spot_and_armor_part_switch_trigger_model_reload();
    return mhf::test::finish("mhfu_smithy_tree");
}
