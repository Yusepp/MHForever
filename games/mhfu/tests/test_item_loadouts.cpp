#include "item_loadouts.hpp"
#include "radial_wheel_art.hpp"
#include "check.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

constexpr std::uint32_t kGameSysPtrAddr = 0x089C7508u;
constexpr std::uint32_t kGameSysAddr = 0x09020000u;
constexpr std::uint32_t kPouchBase = kGameSysAddr + 0x6AEA6u;
constexpr std::uint32_t kBoxBase = kGameSysAddr + 0x3428u;

void set_slot(psprecomp::GuestMemory &mem, std::uint32_t base, std::size_t idx, std::uint16_t id, std::uint16_t count) {
    const std::uint32_t addr = base + static_cast<std::uint32_t>(idx) * 4u;
    mem.store16(addr, id);
    mem.store16(addr + 2u, count);
}

void test_save_and_restock_roundtrip() {
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 0u); // Village

    // Pouch has 10 Potions (id=10) and 5 Mega Potions (id=11).
    set_slot(mem, kPouchBase, 0, 10u, 10u);
    set_slot(mem, kPouchBase, 1, 11u, 5u);
    // Box has 50 Potions (id=10) and 20 Mega Potions (id=11).
    set_slot(mem, kBoxBase, 0, 10u, 50u);
    set_slot(mem, kBoxBase, 1, 11u, 20u);

    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    MHF_CHECK(loadouts.can_use_loadouts(mem));
    MHF_CHECK(loadouts.save_preset(mem, 0).ok);

    // Simulate returning from a quest with 3 Potions left and 0 Mega Potions.
    set_slot(mem, kPouchBase, 0, 10u, 3u);
    set_slot(mem, kPouchBase, 1, 0u, 0u);

    const auto res = loadouts.apply_preset(mem, 0);
    MHF_CHECK(res.ok);
    // Pouch restocked to 10 Potions and 5 Mega Potions.
    MHF_CHECK(mem.load16(kPouchBase + 0u) == 10u && mem.load16(kPouchBase + 2u) == 10u);
    MHF_CHECK(mem.load16(kPouchBase + 4u) == 11u && mem.load16(kPouchBase + 6u) == 5u);
    // Box counts conserved: 50 + 3 - 10 = 43 Potions, 20 - 5 = 15 Mega Potions.
    MHF_CHECK(mem.load16(kBoxBase + 0u) == 10u && mem.load16(kBoxBase + 2u) == 43u);
    MHF_CHECK(mem.load16(kBoxBase + 4u) == 11u && mem.load16(kBoxBase + 6u) == 15u);
}

void test_blocked_during_quest() {
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 2u); // Active quest

    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    MHF_CHECK(!loadouts.can_use_loadouts(mem));
    MHF_CHECK(!loadouts.save_preset(mem, 0).ok);
}

void test_armor_set_save_and_equip_after_box_sort() {
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 0u); // Village

    constexpr std::uint32_t kEqBase = kGameSysAddr + 0x4C0u;
    constexpr std::uint32_t kEqBox = kGameSysAddr + 0x548u;
    constexpr std::uint32_t kEqIdx = kGameSysAddr + 0x4A0u + 16416u;

    // Equip weapon (slot 0) at box index 2, head (slot 2) at box index 5.
    auto put_piece = [&](std::uint32_t addr, std::uint8_t type, std::uint8_t id) {
        mem.store8(addr + 1u, type);
        mem.store8(addr + 2u, id);
    };
    put_piece(kEqBase + 0u * 12u, 5u, 42u);
    put_piece(kEqBox + 2u * 12u, 5u, 42u);
    mem.store16(kEqIdx + 0u * 2u, 2u);

    put_piece(kEqBase + 2u * 12u, 2u, 19u);
    put_piece(kEqBox + 5u * 12u, 2u, 19u);
    mem.store16(kEqIdx + 2u * 2u, 5u);

    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    MHF_CHECK(loadouts.save_armor_preset(mem, 0).ok);

    // Equip different gear AND move saved pieces to new box slots (simulating box sort!).
    put_piece(kEqBase + 0u * 12u, 5u, 99u);
    put_piece(kEqBase + 2u * 12u, 2u, 88u);
    put_piece(kEqBox + 2u * 12u, 0u, 0u);
    put_piece(kEqBox + 5u * 12u, 0u, 0u);
    put_piece(kEqBox + 12u * 12u, 5u, 42u);
    put_piece(kEqBox + 15u * 12u, 2u, 19u);

    MHF_CHECK(loadouts.apply_armor_preset(mem, 0).ok);
    MHF_CHECK(mem.load8(kEqBase + 0u * 12u + 2u) == 42u);
    MHF_CHECK(mem.load16(kEqIdx + 0u * 2u) == 12u);
    MHF_CHECK(mem.load8(kEqBase + 2u * 12u + 2u) == 19u);
    MHF_CHECK(mem.load16(kEqIdx + 2u * 2u) == 15u);
}

void test_select_tap_sorts_and_hold_opens() {
    using namespace mhf::psp::buttons;
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 0u); // Village

    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    loadouts.mark_box_open(100'000u);
    loadouts.poll_box_ui(mem, 0u, 100'000u, true);
    MHF_CHECK(!loadouts.panel_open());
    MHF_CHECK(loadouts.game_button_clear_mask() == kSelect);
    MHF_CHECK(loadouts.game_button_force_mask() == 0u);

    // Short tap (< 0.35s) forwards a clean SELECT sort pulse without opening the panel.
    loadouts.mark_box_open(120'000u);
    loadouts.poll_box_ui(mem, kSelect, 120'000u, true);
    MHF_CHECK(!loadouts.panel_open());
    MHF_CHECK(loadouts.select_hold_progress(220'000u) > 0.2f);
    loadouts.mark_box_open(220'000u);
    loadouts.poll_box_ui(mem, 0u, 220'000u, true);
    MHF_CHECK(!loadouts.panel_open());
    MHF_CHECK(loadouts.game_button_force_mask() == kSelect);
    MHF_CHECK(loadouts.game_button_clear_mask() == 0u);

    // After pulse expires, SELECT is masked again.
    loadouts.mark_box_open(300'000u);
    loadouts.poll_box_ui(mem, 0u, 300'000u, true);
    MHF_CHECK(loadouts.game_button_force_mask() == 0u);
    MHF_CHECK(loadouts.game_button_clear_mask() == kSelect);

    // Holding SELECT for >= 0.35s opens Loadouts without firing a sort pulse.
    loadouts.mark_box_open(320'000u);
    loadouts.poll_box_ui(mem, kSelect, 320'000u, true);
    loadouts.mark_box_open(700'000u);
    loadouts.poll_box_ui(mem, kSelect, 700'000u, true);
    MHF_CHECK(loadouts.panel_open());
    MHF_CHECK(loadouts.suppress_game_input());
    MHF_CHECK(loadouts.game_button_force_mask() == 0u);

    // Closing with Cross and releasing does not emit an accidental sort pulse.
    loadouts.mark_box_open(740'000u);
    loadouts.poll_box_ui(mem, 0u, 740'000u, true);
    loadouts.mark_box_open(760'000u);
    loadouts.poll_box_ui(mem, kCross, 760'000u, true);
    MHF_CHECK(!loadouts.panel_open());
    loadouts.mark_box_open(780'000u);
    loadouts.poll_box_ui(mem, 0u, 780'000u, true);
    MHF_CHECK(loadouts.game_button_force_mask() == 0u);
}

// The open panel lives through a slow frame (the first draw of the Radial tab builds its art), and on the Radial tab a
// stick points at a slot instead of stepping to the next one with the d-pad taps the right stick makes.
void test_panel_slow_frame_and_radial_stick() {
    using namespace mhf::psp::buttons;
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 0u);
    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    std::uint64_t t = 100'000u;
    const auto poll = [&](std::uint32_t buttons, mhf::mhfu::LoadoutStick stick = {}, bool heartbeat = true) {
        t += 20'000u;
        if (heartbeat) loadouts.mark_box_open(t);
        loadouts.poll_box_ui(mem, buttons, t, true, stick);
    };
    poll(kSelect);
    t += 400'000u;
    poll(kSelect);
    MHF_CHECK(loadouts.panel_open());
    poll(0u);
    poll(kRTrigger);
    poll(0u);
    poll(kRTrigger); // to the Radial tab
    poll(0u);
    t += 200'000u; // a slow first draw: no heartbeat for 220 ms
    poll(0u, {}, false);
    MHF_CHECK(loadouts.panel_open());
    poll(kCircle); // into the ring
    poll(0u);
    // Nothing pressed: the look holds still, so the overlay is not drawn again; a press changes it.
    const auto idle_key = loadouts.box_ui_key(t);
    poll(0u);
    MHF_CHECK(loadouts.box_ui_key(t) == idle_key);
    poll(kRight);
    MHF_CHECK(loadouts.box_ui_key(t) != idle_key);
    poll(0u);
    poll(kLeft);
    poll(0u);
    poll(kRight, {1.0f, 0.0f, kRight}); // the right stick held right: slot 2, not one step on
    MHF_CHECK(loadouts.radial_slot() == 2u);
    poll(kDown | kLeft, {-0.7f, 0.7f, kDown | kLeft});
    MHF_CHECK(loadouts.radial_slot() == 5u);
    poll(0u);
    poll(kRight); // the d-pad itself still steps
    MHF_CHECK(loadouts.radial_slot() == 6u);
    // The box really closing under the panel still closes it.
    t += 600'000u;
    poll(0u, {}, false);
    MHF_CHECK(!loadouts.panel_open());
}

void test_rename_loadout_and_osk() {
    using namespace mhf::psp::buttons;
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 0u);

    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    // Open panel via hold SELECT
    loadouts.mark_box_open(100'000u);
    loadouts.poll_box_ui(mem, kSelect, 100'000u, true);
    loadouts.mark_box_open(500'000u);
    loadouts.poll_box_ui(mem, kSelect, 500'000u, true);
    MHF_CHECK(loadouts.panel_open());

    // Press Square to open Rename OSK
    loadouts.mark_box_open(520'000u);
    loadouts.poll_box_ui(mem, kSquare, 520'000u, true);
    MHF_CHECK(loadouts.renaming());

    // Type 'A' via OSK (row 0, col 0) with Circle, then 'K' (row 1, col 0), then physical keyboard "47", then Confirm with START
    loadouts.mark_box_open(540'000u);
    loadouts.poll_box_ui(mem, kCircle, 540'000u, true);
    loadouts.mark_box_open(560'000u);
    loadouts.poll_box_ui(mem, kDown, 560'000u, true);
    loadouts.mark_box_open(580'000u);
    loadouts.poll_box_ui(mem, kCircle, 580'000u, true);
    loadouts.handle_text_input("47");
    loadouts.mark_box_open(600'000u);
    loadouts.poll_box_ui(mem, kStart, 600'000u, true);

    MHF_CHECK(!loadouts.renaming());
    MHF_CHECK(loadouts.preset(0).name == "AK47");

    // Clear the selected set with two-tap SELECT confirmation (first tap arms, second tap clears).
    loadouts.mark_box_open(620'000u);
    loadouts.poll_box_ui(mem, 0u, 620'000u, true);
    loadouts.mark_box_open(640'000u);
    loadouts.poll_box_ui(mem, kSelect, 640'000u, true);
    MHF_CHECK(loadouts.preset(0).name == "AK47"); // armed, not yet wiped
    loadouts.mark_box_open(660'000u);
    loadouts.poll_box_ui(mem, 0u, 660'000u, true);
    loadouts.mark_box_open(680'000u);
    loadouts.poll_box_ui(mem, kSelect, 680'000u, true);
    MHF_CHECK(!loadouts.has_preset(0));
    MHF_CHECK(loadouts.preset(0).name.empty());
}

// A damaged armor file (hand-edited, cut short) loads what it can instead of stopping the game.
void test_damaged_armor_file_loads() {
    const auto dir = std::filesystem::temp_directory_path() / "mhf_test_item_loadouts";
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "loadouts.txt").string();
    std::ofstream(path, std::ios::trunc) << "0 10:1\n";
    std::ofstream(path + ".armor", std::ios::trunc) << "0 3 0102030405060708090a0b0c 4 zz02030405060708090a0b0c\n"
                                                    << "1 5 1g02030405060708090a0b0c\n";
    mhf::mhfu::ItemLoadouts loadouts({}, path);
    loadouts.load_from_disk();
    loadouts.save_to_disk();
    std::string text;
    {
        std::ifstream in(path + ".armor"); // closed before the folder goes: Windows won't delete an open file
        text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    }
    MHF_CHECK(text.find("0102030405060708090a0b0c") != std::string::npos); // the good piece stays
    MHF_CHECK(text.find("zz") == std::string::npos && text.find("1g") == std::string::npos);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec); // a leftover temp folder is no failure
}

// Radial sets: what is saved comes back, damaged lines are skipped, and the stick picks the slot it points at.
void test_radial_sets() {
    using mhf::mhfu::RadialKind;
    const auto dir = std::filesystem::temp_directory_path() / "mhf_test_radial_sets";
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "loadouts.txt.radial").string();
    mhf::mhfu::RadialSets sets{};
    sets[0][0] = {RadialKind::item, 13};
    sets[3][7] = {RadialKind::gesture, 2};
    mhf::mhfu::save_radial_sets(path, sets);
    MHF_CHECK(mhf::mhfu::load_radial_sets(path) == sets);
    MHF_CHECK(mhf::mhfu::filled_slots(sets[0]) == 1u && mhf::mhfu::filled_slots(sets[1]) == 0u);
    {
        std::ofstream out(path, std::ios::trunc);
        out << "0 1 item 20\n9 0 item 1\n0 9 item 1\n1 2 wand 5\n1 3 item\n2 4 ammo 70000\n";
    }
    const auto damaged = mhf::mhfu::load_radial_sets(path);
    MHF_CHECK(damaged[0][1] == (mhf::mhfu::RadialSlot{RadialKind::item, 20}));
    MHF_CHECK(mhf::mhfu::filled_slots(damaged[0]) + mhf::mhfu::filled_slots(damaged[1]) +
                  mhf::mhfu::filled_slots(damaged[2]) + mhf::mhfu::filled_slots(damaged[3]) == 1u);
    MHF_CHECK(mhf::mhfu::filled_slots(mhf::mhfu::load_radial_sets((dir / "missing").string())[0]) == 0u);
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);

    using mhf::mhfu::radial_slot_at;
    MHF_CHECK(!radial_slot_at(0.1f, 0.1f, 0.5f));
    MHF_CHECK(radial_slot_at(0.0f, -1.0f, 0.5f) == 0u); // up
    MHF_CHECK(radial_slot_at(0.7f, -0.7f, 0.5f) == 1u); // up-right
    MHF_CHECK(radial_slot_at(1.0f, 0.0f, 0.5f) == 2u);  // right
    MHF_CHECK(radial_slot_at(0.0f, 1.0f, 0.5f) == 4u);  // down
    MHF_CHECK(radial_slot_at(-1.0f, 0.0f, 0.5f) == 6u); // left
    MHF_CHECK(radial_slot_at(-0.3f, -1.0f, 0.5f) == 0u); // a little left of up is still the top
}

// The in-quest wheel: a quick L tap uses nothing, holding shows it, the stick chooses, letting go of L uses.
void test_radial_wheel() {
    using W = mhf::mhfu::RadialWheel;
    W w;
    auto in = [](bool l, std::uint64_t t, float x = 0.0f, float y = 0.0f) {
        W::Input i;
        i.allowed = true;
        i.l_held = l;
        i.x = x;
        i.y = y;
        i.now_us = t;
        return i;
    };
    MHF_CHECK(!w.step(in(true, 0)) && !w.visible());
    MHF_CHECK(!w.step(in(false, 50'000)) && !w.visible()); // a tap
    MHF_CHECK(!w.step(in(true, 100'000)) && !w.visible());
    MHF_CHECK(!w.step(in(true, 310'000)) && w.visible()); // held long enough
    MHF_CHECK(!w.step(in(true, 320'000, 1.0f, 0.0f)) && w.chosen() == 2u);
    MHF_CHECK(!w.step(in(true, 330'000, 0.4f, 0.0f)) && w.chosen() == 2u); // between: kept
    MHF_CHECK(w.step(in(false, 340'000, 1.0f, 0.0f)) == 2u && !w.visible());
    // Coming back to the centre gives up the choice; a flick opens it at once.
    w.step(in(true, 400'000));
    w.step(in(true, 405'000, 0.0f, -1.0f));
    MHF_CHECK(w.visible() && w.chosen() == 0u);
    w.step(in(true, 410'000));
    MHF_CHECK(!w.step(in(false, 420'000)));
    // A stick pushed for the camera when L goes down counts only after it comes back.
    MHF_CHECK(!w.step(in(true, 500'000, 1.0f, 0.0f)) && !w.visible());
    MHF_CHECK(!w.step(in(false, 520'000, 1.0f, 0.0f)));
    // R3 cycles the sets while it is up; a menu shuts it.
    w.step(in(true, 1'000'000));
    w.step(in(true, 1'005'000, 0.0f, -1.0f));
    auto r3 = in(true, 1'010'000);
    r3.r3_pressed = true;
    w.step(r3);
    MHF_CHECK(w.set() == 1u);
    auto menu = in(true, 1'020'000, 0.0f, -1.0f);
    menu.allowed = false;
    MHF_CHECK(!w.step(menu) && !w.visible());
    MHF_CHECK(!w.step(in(false, 1'030'000)));
}

// What each set may hold, from the item table's use bytes, and the recipes read through their per-item index.
void test_radial_catalog() {
    using namespace mhf::mhfu;
    psprecomp::GuestMemory mem;
    constexpr std::uint32_t kItems = 0x08A00000u, kIndex = 0x08B00000u, kRecipes = 0x08B10000u;
    const auto item = [&](std::uint16_t id, std::uint8_t group, std::uint8_t use, std::uint8_t stack) {
        const std::uint32_t e = kItems + id * 24u;
        mem.store8(e, group);
        mem.store8(e + 1u, use);
        mem.store8(e + 3u, stack);
    };
    item(10, 0, 1, 10);  // a potion
    item(96, 2, 2, 99);  // ammo
    item(128, 3, 0, 20); // a coating
    item(200, 0, 0, 99); // a material
    MHF_CHECK(item_use(mem, kItems, 10) == ItemUse::usable && item_stack_limit(mem, kItems, 10) == 10u);
    MHF_CHECK(item_use(mem, kItems, 96) == ItemUse::ammo && item_use(mem, kItems, 128) == ItemUse::coating);
    MHF_CHECK(item_use(mem, kItems, 200) == ItemUse::none && item_use(mem, kItems, 0) == ItemUse::none);
    item(864, 0, 1, 10); // First-Aid Med: quest-only (bit 4); Ration has 5
    mem.store8(kItems + 864u * 24u + 4u, 4u);
    item(865, 0, 1, 10);
    mem.store8(kItems + 865u * 24u + 4u, 5u);
    mem.store8(kItems + 10u * 24u + 4u, 1u); // other flags are not quest-only
    MHF_CHECK(item_quest_only(mem, kItems, 864) && item_quest_only(mem, kItems, 865));
    MHF_CHECK(!item_quest_only(mem, kItems, 10) && !item_quest_only(mem, kItems, 0));
    MHF_CHECK(radial_takes_item(RadialKind::item, ItemUse::usable) && !radial_takes_item(RadialKind::item, ItemUse::ammo));
    MHF_CHECK(radial_takes_item(RadialKind::ammo, ItemUse::coating) && !radial_takes_item(RadialKind::ammo, ItemUse::none));
    MHF_CHECK(radial_kind_of_set(1) == RadialKind::combine && radial_kind_of_set(4) == RadialKind::empty);

    // Item 10 has recipe 0 (with 11, makes 12); item 20 points at recipe 1, whose other item is lower: left out.
    mem.store8(kIndex + 2u * 10u, 1);
    mem.store8(kIndex + 2u * 10u + 1u, 0);
    mem.store8(kIndex + 2u * 20u, 1);
    mem.store8(kIndex + 2u * 20u + 1u, 1);
    mem.store16(kRecipes, 11);
    mem.store16(kRecipes + 2u, 12);
    mem.store16(kRecipes + 10u, 5);
    mem.store16(kRecipes + 12u, 13);
    const auto recipes = read_combine_recipes(mem, kIndex, kRecipes);
    MHF_CHECK(recipes.size() == kCombineRecipeCount);
    MHF_CHECK(recipes[0].a == 10u && recipes[0].b == 11u && recipes[0].result == 12u);
    MHF_CHECK(recipes[1].result == 0u);
}

// The wheel's pieces: square, the right size for the scale, see-through outside their shapes.
void test_radial_wheel_art() {
    using namespace mhf::mhfu;
    const RadialWheelArt &art = radial_wheel_art(2.0f);
    MHF_CHECK(art.slot_filled.valid() && art.slot_filled.size == static_cast<int>(kWheelSlot * 2.0f));
    const auto alpha = [](const WheelSprite &s, int x, int y) { return s.pixels[static_cast<std::size_t>(y) * s.size + x] >> 24u; };
    MHF_CHECK(alpha(art.slot_filled, art.slot_filled.size / 2, art.slot_filled.size / 2) > 200u && alpha(art.slot_filled, 0, 0) == 0u);
    MHF_CHECK(art.hub[0].pixels != art.hub[1].pixels && art.hub[1].pixels != art.hub[2].pixels);
    MHF_CHECK(radial_wheel_art(3.0f).slot_filled.size == static_cast<int>(kWheelSlot * 3.0f));
}

void test_full_box_no_duplicate_pouch_stacks() {
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 0u);

    // Preset wants 10 Potions (id=10).
    set_slot(mem, kPouchBase, 0, 10u, 10u);
    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    MHF_CHECK(loadouts.save_preset(mem, 0).ok);

    // Fill all 1000 box slots: slot 0 has 5 Potions (id=10), rest are full stacks of item 999.
    set_slot(mem, kBoxBase, 0, 10u, 5u);
    for (std::size_t b = 1; b < mhf::mhfu::kItemBoxSlots; ++b) set_slot(mem, kBoxBase, b, 999u, 99u);
    // Pouch has 4 Potions in slot 0 and an undepositable item (id=500, count=2) in slot 1.
    set_slot(mem, kPouchBase, 0, 10u, 4u);
    set_slot(mem, kPouchBase, 1, 500u, 2u);
    // Zero-count stale slot 2 should be cleaned up cleanly.
    set_slot(mem, kPouchBase, 2, 123u, 0u);

    const auto res = loadouts.apply_preset(mem, 0);
    MHF_CHECK(res.ok);
    // Potions were deposited into box slot 0 (5+4=9) and withdrawn back to slot 0 (count=9, 1 short) — NEVER duplicated!
    int potion_slots = 0;
    for (std::size_t p = 0; p < mhf::mhfu::kItemPouchSlots; ++p) {
        if (mem.load16(kPouchBase + static_cast<std::uint32_t>(p) * 4u) == 10u) ++potion_slots;
    }
    MHF_CHECK(potion_slots == 1);
    MHF_CHECK(mem.load16(kPouchBase + 0u) == 10u && mem.load16(kPouchBase + 2u) == 9u);
    MHF_CHECK(mem.load16(kPouchBase + 8u) == 0u); // stale zero-count slot cleared
}

void test_armor_upgraded_fallback_and_hybrid_guard() {
    psprecomp::GuestMemory mem;
    mem.store32(kGameSysPtrAddr, kGameSysAddr);
    mem.store8(kGameSysAddr + 0x2Eu, 0u);

    constexpr std::uint32_t kEqBase = kGameSysAddr + 0x4C0u;
    constexpr std::uint32_t kEqBox = kGameSysAddr + 0x548u;
    constexpr std::uint32_t kEqIdx = kGameSysAddr + 0x4A0u + 16416u;

    auto put_piece = [&](std::uint32_t addr, std::uint8_t lvl, std::uint8_t type, std::uint8_t id) {
        mem.store8(addr + 0u, lvl);
        mem.store8(addr + 1u, type);
        mem.store8(addr + 2u, id);
    };
    // Save a Gunner set (weapon type 6, id 10; head type 2, id 20).
    put_piece(kEqBase + 0u * 12u, 0u, 6u, 10u);
    put_piece(kEqBox + 0u * 12u, 0u, 6u, 10u);
    mem.store16(kEqIdx + 0u * 2u, 0u);
    put_piece(kEqBase + 2u * 12u, 1u, 2u, 20u);
    put_piece(kEqBox + 1u * 12u, 1u, 2u, 20u);
    mem.store16(kEqIdx + 2u * 2u, 1u);

    mhf::mhfu::ItemLoadouts loadouts({kGameSysPtrAddr, std::nullopt, std::nullopt, std::nullopt, std::nullopt, std::nullopt});
    MHF_CHECK(loadouts.save_armor_preset(mem, 0).ok);

    // Upgrade the head piece's level (byte 0: 1 -> 5) and equip a different Gunner weapon: fallback still finds & equips it!
    put_piece(kEqBox + 1u * 12u, 5u, 2u, 20u);
    put_piece(kEqBase + 2u * 12u, 0u, 0u, 0u);
    MHF_CHECK(loadouts.apply_armor_preset(mem, 0).ok);
    MHF_CHECK(loadouts.take_equip_refresh_pending());
    MHF_CHECK(!loadouts.take_equip_refresh_pending());
    MHF_CHECK(mem.load8(kEqBase + 2u * 12u + 0u) == 5u && mem.load8(kEqBase + 2u * 12u + 2u) == 20u);

    // Now sell the Gunner weapon and equip a Blademaster weapon (type 5): applying Gunner set MUST fail (no hybrid!).
    put_piece(kEqBox + 0u * 12u, 0u, 0u, 0u);
    put_piece(kEqBase + 0u * 12u, 0u, 5u, 77u);
    put_piece(kEqBase + 2u * 12u, 0u, 2u, 99u);
    MHF_CHECK(!loadouts.apply_armor_preset(mem, 0).ok);
    MHF_CHECK(!loadouts.take_equip_refresh_pending());
    MHF_CHECK(mem.load8(kEqBase + 2u * 12u + 2u) == 99u); // head untouched
}

void test_radial_face_block_and_r3_reset() {
    using namespace mhf::mhfu;
    RadialWheel w;
    // Holding L + face button before wheel shows blocks it until L is released.
    RadialWheel::Input in{true, true, true, false, 0.0f, 0.0f, 100'000u};
    MHF_CHECK(!w.step(in).has_value() && !w.visible());
    in.face_held = false;
    in.now_us = 500'000u;
    MHF_CHECK(!w.step(in).has_value() && !w.visible()); // still blocked while L held
    in.l_held = false;
    in.now_us = 600'000u;
    MHF_CHECK(!w.step(in).has_value());
    // Fresh L hold without face button opens normally.
    in.l_held = true;
    in.now_us = 700'000u;
    MHF_CHECK(!w.step(in).has_value() && !w.visible());
    in.now_us = 950'000u;
    MHF_CHECK(!w.step(in).has_value() && w.visible());
    // Point at slot 0, relax into hysteresis band (0.35), press R3 -> chosen_ must clear!
    in.y = -0.8f;
    in.now_us = 960'000u;
    w.step(in);
    MHF_CHECK(w.chosen() == std::optional<std::size_t>{0u});
    in.y = -0.35f;
    in.r3_pressed = true;
    in.now_us = 970'000u;
    w.step(in);
    MHF_CHECK(w.set() == 1u && !w.chosen().has_value());
}

} // namespace

int main() {
    test_save_and_restock_roundtrip();
    test_blocked_during_quest();
    test_armor_set_save_and_equip_after_box_sort();
    test_select_tap_sorts_and_hold_opens();
    test_panel_slow_frame_and_radial_stick();
    test_rename_loadout_and_osk();
    test_damaged_armor_file_loads();
    test_radial_sets();
    test_radial_wheel();
    test_radial_catalog();
    test_radial_wheel_art();
    test_full_box_no_duplicate_pouch_stacks();
    test_armor_upgraded_fallback_and_hybrid_guard();
    test_radial_face_block_and_r3_reset();
    return mhf::test::finish("mhfu_item_loadouts");
}
