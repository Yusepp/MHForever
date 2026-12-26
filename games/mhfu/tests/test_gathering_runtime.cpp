// Synthetic guest functions and memory only: no executable, ISO or save data
// needed.
#include "check.hpp"
#include "gathering.hpp"
#include "mhf/psp/dialog.hpp"
#include "mhf/psp/host.hpp"
#include "mhfu_region_data.hpp"
#include <algorithm>
#include <bit>
#include <array>
#include <cstring>
#include <stdexcept>
using namespace mhf::psp;
namespace region = mhf::psp::generated::mhfu_region_data;
namespace {
constexpr std::uint32_t sys = 0x08810000, manager = 0x08890000, player = 0x08891000, bag = 0x08893000;
int probes = 0, actions = 0, fish_actions = 0;
bool static_target = true, fishing_spot = false;
std::uint16_t probed_type = 3;
constexpr std::uint32_t nodes = 0x08897000, dynamic_nodes = 0x08898000;
bool reject_action = false, throw_action = false;
std::uint8_t started_action = 0x51;
std::uint16_t expected_tool_slot = 2;
std::uint16_t last_used_item_id = 0;
void probe(Runtime &rt, Context &c) {
    ++probes;
    MHF_CHECK(c.gpr[4] == player);
    rt.memory().store16(c.gpr[5], probed_type);
    c.gpr[2] = static_target ? 0 : 0xffff;
    c.gpr[16] = 0xdeadbeef;
}
// Climb routines: the wall check turns the hunter (which the prompt must put back); the ledge probe answers yes even
// when it writes no height, as the game's does when its ray finds nothing.
bool climb_wall = false, climb_ledge = false;
[[maybe_unused]] void wall_check(Runtime &rt, Context &c) {
    MHF_CHECK(c.gpr[4] == player);
    rt.memory().store32(player + 0x1F4, std::uint32_t{0x4000});
    rt.memory().store16(player + 0x320, std::uint16_t{0x4000});
    c.gpr[2] = climb_wall ? 1u : 2u;
}
[[maybe_unused]] void ledge_probe(Runtime &rt, Context &c) {
    MHF_CHECK(c.gpr[4] == player && c.fpr[12] == 55.0f);
    if (climb_ledge) rt.memory().store32(c.gpr[5], std::bit_cast<std::uint32_t>(c.fpr[13] + 10.0f));
    c.gpr[2] = 1;
}
[[maybe_unused]] void fishing_probe(Runtime &, Context &c) {
    MHF_CHECK(c.gpr[4] == player);
    c.gpr[2] = fishing_spot ? 23u : 0u;
}
void stage_nodes(Runtime &, Context &c) { c.gpr[2] = nodes; }
void inventory(Runtime &, Context &c) {
    MHF_CHECK(c.gpr[4] == sys);
    c.gpr[2] = bag;
    c.gpr[6] = 0xbad;
}
void interact(Runtime &rt, Context &c) {
    if (throw_action) throw std::runtime_error("synthetic interaction failure");
    if (reject_action) return;
    ++actions;
    MHF_CHECK(c.gpr[4] == player && c.gpr[5] == 2);
    const auto slot = rt.memory().load16(player + 0x648);
    MHF_CHECK(slot == expected_tool_slot);
    last_used_item_id = rt.memory().load16(bag + 4u * slot);
    rt.memory().store8(player + 0x299, started_action);
    c.gpr[16] = 123;
}
[[maybe_unused]] void item_use(Runtime &rt, Context &c) {
    if (throw_action) throw std::runtime_error("synthetic item use failure");
    if (reject_action) return;
    ++fish_actions;
    MHF_CHECK(c.gpr[4] == player && c.gpr[5] == 0);
    const auto slot = rt.memory().load16(player + 0x648);
    MHF_CHECK(slot == expected_tool_slot);
    last_used_item_id = rt.memory().load16(bag + 4u * slot);
    rt.memory().store8(player + 0x299, std::uint8_t{0x4f});
}
} // namespace
int main() {
    RuntimeOptions options;
    options.interactive_dialogs = true;
    Runtime rt(options);
    if (!region::mh_gathering_probe || !region::mh_gathering_interact || !region::mh_inventory_slot) {
        mhf::mhfu::Gathering unmapped;
        unmapped.indicators = true;
        unmapped.automatic_tools = true;
        Context untouched{};
        const auto before = untouched;
        unmapped.update(rt, untouched);
        MHF_CHECK(unmapped.hint(rt).empty());
        MHF_CHECK(std::memcmp(&untouched, &before, sizeof untouched) == 0);
        return mhf::test::finish("test_gathering_runtime_unmapped");
    }
    std::vector<FunctionEntry> f{{*region::mh_gathering_probe, probe}, {*region::mh_gathering_interact, interact}};
    std::uint32_t overlay_min = std::min(*region::mh_gathering_probe, *region::mh_gathering_interact);
    std::uint32_t overlay_max = std::max(*region::mh_gathering_probe, *region::mh_gathering_interact);
    if constexpr (region::mh_fishing_probe && region::mh_item_use) {
        f.push_back({*region::mh_fishing_probe, fishing_probe});
        f.push_back({*region::mh_item_use, item_use});
        overlay_min = std::min({overlay_min, *region::mh_fishing_probe, *region::mh_item_use});
        overlay_max = std::max({overlay_max, *region::mh_fishing_probe, *region::mh_item_use});
    }
    if constexpr (region::mh_climb_wall_check && region::mh_climb_ledge_probe) {
        f.push_back({*region::mh_climb_wall_check, wall_check});
        f.push_back({*region::mh_climb_ledge_probe, ledge_probe});
        overlay_min = std::min({overlay_min, *region::mh_climb_wall_check, *region::mh_climb_ledge_probe});
        overlay_max = std::max({overlay_max, *region::mh_climb_wall_check, *region::mh_climb_ledge_probe});
    }
    std::sort(f.begin(), f.end(), [](const FunctionEntry &a, const FunctionEntry &b) { return a.address < b.address; });
    std::array<FunctionEntry, 2> main_functions{
        {{*region::mh_inventory_slot, inventory}, {*region::mh_stage_gathering_nodes, stage_nodes}}};
    const Program main_program{"synthetic", 0, 0, main_functions, {}, 0x08804000, 0x08910000, -1, {}};
    rt.add_program(main_program);
    const auto overlay_begin = overlay_min & ~0xfffu;
    const auto overlay_end = overlay_max + 0x1000u;
    const Program overlay{"synthetic_ovl_game_task", 0, 0, f, {}, overlay_begin, overlay_end, 71, {}};
    rt.add_overlay(overlay);
    MHF_CHECK(rt.activate_overlay(71));
    auto &m = rt.memory();
    m.store32(*region::mh_stage_manager, sys);
    m.store32(*region::mh_gathering_dynamic_nodes, dynamic_nodes);
    for (unsigned i = 0; i < 20; ++i)
        m.store16(dynamic_nodes + 4 + i * 32 + 16, std::uint16_t{0xffff});
    m.store16(nodes + 16, std::uint16_t{0});
    m.store16(nodes + 18, std::uint16_t{255});
    m.store16(nodes + 20, std::uint16_t{3});
    m.store32(nodes + 24, std::uint32_t{0xbf800000});
    m.store32(*region::mh_game_sys, sys);
    m.store32(*region::mh_player_manager, manager);
    m.store32(*region::mh_cockpit, std::uint32_t{0});
    m.store8(sys + 0x28, std::uint8_t{0});
    m.store32(manager + 0x0c, player);
    m.store16(bag + 8, std::uint16_t{0x91});
    m.store16(bag + 10, std::uint16_t{2});
    Context ctx{};
    ctx.gpr[29] = 0x09ff0000;
    ctx.gpr[16] = 42;
    const auto saved = ctx;
    mhf::mhfu::Gathering g;
    g.indicators = true;
    g.automatic_tools = true;
    g.language = 3;
    mhf::mhfu::GatheringArt art;
    for (auto &image : art) {
        image.size = 1;
        image.pixels = std::make_shared<const std::vector<std::uint32_t>>(1, 0);
    }
    g.set_icons(std::move(art));
    set_controller_state(rt, {});
    g.update(rt, ctx);
    MHF_CHECK(probes == 0 && actions == 0 && g.hint(rt).empty()); // invalid cockpit must fail closed
    m.store32(*region::mh_cockpit, std::uint32_t{0x08894000});
    g.update(rt, ctx);
    MHF_CHECK(probes == 1 && actions == 0);
    MHF_CHECK(g.hint(rt) == "○  Minar");
    ControllerState pad{};
    pad.buttons = 0x2000;
    set_controller_state(rt, pad);
    g.update(rt, ctx);
    MHF_CHECK(actions == 1);
    MHF_CHECK(std::memcmp(&ctx, &saved, sizeof ctx) == 0);
    g.update(rt, ctx);
    MHF_CHECK(actions == 1);
    set_controller_state(rt, {});
    m.store8(player + 0x299, std::uint8_t{0});
    g.update(rt, ctx);
    MHF_CHECK(m.load16(player + 0x648) == 0); // previous selection restored after the action
    m.store16(bag + 10, std::uint16_t{0});
    set_controller_state(rt, pad);
    g.update(rt, ctx);
    MHF_CHECK(actions == 1);
    MHF_CHECK(g.hint(rt) == "Minar - Sin herramienta");
    // A rejected stock interaction must not change the selected item.
    set_controller_state(rt, {});
    g.update(rt, ctx);
    m.store16(bag + 10, std::uint16_t{2});
    m.store16(player + 0x648, std::uint16_t{4});
    reject_action = true;
    set_controller_state(rt, pad);
    g.update(rt, ctx);
    MHF_CHECK(m.load16(player + 0x648) == 4 && actions == 1);
    reject_action = false;
    m.store8(sys + 0x10, std::uint8_t{1});
    g.update(rt, ctx);
    MHF_CHECK(g.hint(rt).empty());
    m.store8(sys + 0x10, std::uint8_t{0});
    m.store32(manager + 0x0c, std::uint32_t{0});
    g.update(rt, ctx);
    MHF_CHECK(g.hint(rt).empty());
    // Dismissing the frontend menu with Circle must consume that press until
    // release.
    m.store32(manager + 0x0c, player);
    m.store8(player + 0x299, std::uint8_t{0});
    bool frontend_blocked = true;
    g.input_blocked = [&] { return frontend_blocked; };
    set_controller_state(rt, {});
    g.update(rt, ctx);
    set_controller_state(rt, pad);
    g.update(rt, ctx);
    frontend_blocked = false;
    g.update(rt, ctx);
    MHF_CHECK(actions == 1);
    set_controller_state(rt, {});
    g.update(rt, ctx);
    set_controller_state(rt, pad);
    g.update(rt, ctx);
    MHF_CHECK(actions == 2);
    m.store8(player + 0x299, std::uint8_t{0});
    // Carving lives in the dynamic array, not in the original static-node probe.
    static_target = false;
    const auto corpse = dynamic_nodes + 4;
    m.store16(corpse + 16, std::uint16_t{1});
    m.store16(corpse + 18, std::uint16_t{2});
    m.store16(corpse + 20, std::uint16_t{2});
    m.store32(corpse + 12, std::uint32_t{0x42c80000}); // radius100
    set_controller_state(rt, {});
    g.update(rt, ctx);
    MHF_CHECK(g.hint(rt) == "○  Tallar");
    for (int i = 0; i < 5; ++i)
        g.update(rt, ctx);
    auto carve_sprites = g.sprites(rt);
    MHF_CHECK(carve_sprites.size() == 3);
    MHF_CHECK(std::memcmp(&ctx, &saved, sizeof ctx) == 0);
    m.store16(corpse + 18, std::uint16_t{0});
    g.update(rt, ctx);
    MHF_CHECK(g.hint(rt) == "Tallar - Agotado");
    auto depleted_sprites = g.sprites(rt);
    MHF_CHECK(depleted_sprites.size() == 3);
    if (carve_sprites.size() == 3 && depleted_sprites.size() == 3)
        MHF_CHECK(carve_sprites[2].pixels != depleted_sprites[2].pixels);
    m.store32(player + 0x200, std::uint32_t{0x43fa0000}); // x500 outside radius
    g.update(rt, ctx);
    MHF_CHECK(g.hint(rt).empty());
    auto fading = g.sprites(rt);
    MHF_CHECK(fading.size() == 1 && fading[0].alpha < 1.0f); // fades out smoothly after leaving a target
    for (int i = 0; i < 10; ++i)
        g.update(rt, ctx);
    MHF_CHECK(g.sprites(rt).empty()); // reaches 0 alpha cleanly (no residual hexagon)
    m.store32(player + 0x200, std::uint32_t{0});
    m.store16(corpse + 24, std::uint16_t{1}); // other area
    g.update(rt, ctx);
    MHF_CHECK(g.hint(rt).empty());
    m.store16(corpse + 24, std::uint16_t{0});
    m.store16(corpse + 16, std::uint16_t{0xffff}); // despawned
    g.update(rt, ctx);
    MHF_CHECK(g.hint(rt).empty());
    static_target = true;
    m.store16(nodes + 18, std::uint16_t{0});
    g.update(rt, ctx);
    set_controller_state(rt, pad);
    g.update(rt, ctx);
    MHF_CHECK(actions == 2 && g.hint(rt) == "Minar - Agotado");
    m.store16(nodes + 18, std::uint16_t{255});
    // Consumption can happen after the start call. Keep the tool until the action ends, including when it breaks.
    g.input_blocked = {};
    for (std::uint16_t type : {std::uint16_t{3}, std::uint16_t{4}}) {
        started_action = type == 3 ? std::uint8_t{0x51} : std::uint8_t{0x52};
        probed_type = type;
        m.store16(nodes + 20, type);
        for (int scenario = 0; scenario < 7; ++scenario) {
            mhf::mhfu::Gathering restore;
            restore.indicators = restore.automatic_tools = true;
            m.store32(manager + 0x0c, player);
            m.store8(player + 0x299, std::uint8_t{0});
            m.store16(player + 0x648, std::uint16_t{4});
            m.store16(bag + 8, type == 3 ? std::uint16_t{0x91} : std::uint16_t{0x95});
            m.store16(bag + 10, std::uint16_t{2});
            set_controller_state(rt, {});
            restore.update(rt, ctx);
            set_controller_state(rt, pad);
            const auto before_action = actions;
            throw_action = scenario == 5;
            try {
                restore.update(rt, ctx);
                MHF_CHECK(!throw_action);
            } catch (const std::runtime_error &) {
                MHF_CHECK(throw_action);
            }
            throw_action = false;
            if (scenario == 5) {
                MHF_CHECK(actions == before_action && m.load16(player + 0x648) == 4);
                continue;
            }
            MHF_CHECK(actions == before_action + 1 && m.load16(player + 0x648) == 2);
            restore.update(rt, ctx);
            MHF_CHECK(actions == before_action + 1 && m.load16(player + 0x648) == 2);
            if (scenario == 6) {
                // Selecting another item and then the tool again is still a deliberate selection.
                m.store16(player + 0x648, std::uint16_t{6});
                restore.update(rt, ctx);
                m.store16(player + 0x648, std::uint16_t{2});
                restore.update(rt, ctx);
            } else {
                m.store16(bag + 10, std::uint16_t{0}); // the last tool breaks during the animation
            }
            if (scenario == 1) m.store16(player + 0x648, std::uint16_t{6}); // another selection wins
            if (scenario == 2) restore.indicators = restore.automatic_tools = false;
            if (scenario == 3) restore.input_blocked = [] { return true; };
            if (scenario == 4) {
                m.store32(manager + 0x0c, std::uint32_t{0});
                restore.update(rt, ctx); // leaving the player discards the pending write
                m.store32(manager + 0x0c, player);
            }
            m.store8(player + 0x299, std::uint8_t{0});
            set_controller_state(rt, {});
            restore.update(rt, ctx);
            MHF_CHECK(m.load16(player + 0x648) == (scenario == 1 ? 6 : (scenario == 4 || scenario == 6) ? 2 : 4));
            MHF_CHECK(std::memcmp(&ctx, &saved, sizeof ctx) == 0);
        }
    }
    // Continuous mining and bug-catching while holding Circle (modern_carving + automatic_tools).
    for (std::uint16_t type : {std::uint16_t{3}, std::uint16_t{4}}) {
        started_action = type == 3 ? std::uint8_t{0x51} : std::uint8_t{0x52};
        probed_type = type;
        static_target = true;
        m.store16(nodes + 20, type);
        m.store16(nodes + 18, std::uint16_t{5});
        m.store32(manager + 0x0c, player);
        m.store8(player + 0x299, std::uint8_t{0});
        m.store16(player + 0x648, std::uint16_t{4}); // original item slot (e.g. Potion)
        m.store16(bag + 8, type == 3 ? std::uint16_t{0x90} : std::uint16_t{0x94});  // slot 2: Old Pickaxe / Bug Net
        m.store16(bag + 10, std::uint16_t{1});
        m.store16(bag + 20, type == 3 ? std::uint16_t{0x91} : std::uint16_t{0x95}); // slot 5: Iron Pickaxe / Bug Net
        m.store16(bag + 22, std::uint16_t{2});

        mhf::mhfu::Gathering hold;
        hold.indicators = hold.automatic_tools = hold.modern_carving = true;
        set_controller_state(rt, {});
        hold.update(rt, ctx);

        // Press and hold Circle: swing #1 starts with slot 2.
        expected_tool_slot = 2;
        const int start_actions = actions;
        set_controller_state(rt, pad);
        hold.update(rt, ctx);
        MHF_CHECK(actions == start_actions + 1 && m.load16(player + 0x648) == 2);

        // While animation is still playing, holding Circle does not re-trigger.
        hold.update(rt, ctx);
        MHF_CHECK(actions == start_actions + 1);

        // Swing #1 ends with 1-frame recovery rejection: original slot restored, latch stays active.
        m.store8(player + 0x299, std::uint8_t{0});
        reject_action = true;
        hold.update(rt, ctx);
        MHF_CHECK(actions == start_actions + 1 && m.load16(player + 0x648) == 4);
        reject_action = false;

        // First tool breaks (slot 2 -> 0); next ready frame automatically switches to backup slot 5!
        m.store16(bag + 10, std::uint16_t{0});
        expected_tool_slot = 5;
        hold.update(rt, ctx);
        MHF_CHECK(actions == start_actions + 2 && m.load16(player + 0x648) == 5);

        // Node depletes as swing #2 ends: stops cleanly and restores original slot 4.
        m.store8(player + 0x299, std::uint8_t{0});
        m.store16(nodes + 18, std::uint16_t{0});
        hold.update(rt, ctx);
        MHF_CHECK(actions == start_actions + 2 && m.load16(player + 0x648) == 4);

        // Without modern_carving, holding Circle does NOT repeat after swing #1 finishes.
        m.store16(nodes + 18, std::uint16_t{5});
        m.store16(bag + 10, std::uint16_t{2});
        m.store16(bag + 22, std::uint16_t{0});
        expected_tool_slot = 2;
        mhf::mhfu::Gathering single;
        single.indicators = single.automatic_tools = true;
        single.modern_carving = false;
        set_controller_state(rt, {});
        single.update(rt, ctx);
        set_controller_state(rt, pad);
        single.update(rt, ctx);
        MHF_CHECK(actions == start_actions + 3);
        m.store8(player + 0x299, std::uint8_t{0});
        single.update(rt, ctx);
        MHF_CHECK(actions == start_actions + 3 && m.load16(player + 0x648) == 4);
    }
    // Infinite virtual high-tier tools: mining (Mega Pickaxe 0x92), bugs (Mega Bug Net 0x96), fishing (Mega Fishing Fly 0x8F).
    {
        for (std::uint32_t i = 0; i < 25; ++i) {
            m.store16(bag + 4u * i, std::uint16_t{0});
            m.store16(bag + 4u * i + 2u, std::uint16_t{0});
        }
        mhf::mhfu::Gathering inf;
        inf.indicators = inf.automatic_tools = inf.modern_carving = inf.infinite_tools = true;
        inf.language = 1; // English
        m.store16(player + 0x648, std::uint16_t{3});
        m.store8(player + 0x299, std::uint8_t{0});

        // 1) Empty bag + mining: injects Mega Pickaxe into slot 24, repeats while held, deletes on end.
        static_target = true;
        fishing_spot = false;
        probed_type = 3;
        started_action = 0x51;
        m.store16(nodes + 20, std::uint16_t{3});
        m.store16(nodes + 18, std::uint16_t{4});
        expected_tool_slot = 24;
        set_controller_state(rt, {});
        inf.update(rt, ctx);
        MHF_CHECK(inf.hint(rt) == "○  Mine");
        const int inf_start = actions;
        set_controller_state(rt, pad);
        inf.update(rt, ctx);
        MHF_CHECK(actions == inf_start + 1 && last_used_item_id == mhf::mhfu::kMegaPickaxeId);
        MHF_CHECK(m.load16(bag + 4u * 24u) == mhf::mhfu::kMegaPickaxeId && m.load16(bag + 4u * 24u + 2u) == 1);
        // Swing #1 finishes while Circle stays held: immediately swings again with Mega Pickaxe.
        m.store8(player + 0x299, std::uint8_t{0});
        inf.update(rt, ctx);
        MHF_CHECK(actions == inf_start + 2 && last_used_item_id == mhf::mhfu::kMegaPickaxeId);
        // Release Circle and finish swing #2: virtual tool deleted and original slot 3 restored.
        set_controller_state(rt, {});
        m.store8(player + 0x299, std::uint8_t{0});
        inf.update(rt, ctx);
        MHF_CHECK(m.load16(bag + 4u * 24u) == 0 && m.load16(bag + 4u * 24u + 2u) == 0);
        MHF_CHECK(m.load16(player + 0x648) == 3);

        // 2) Full 25/25 bag: borrows slot 24 and restores exact original item after mining.
        for (std::uint32_t i = 0; i < 25; ++i) {
            m.store16(bag + 4u * i, static_cast<std::uint16_t>(0x10 + i));
            m.store16(bag + 4u * i + 2u, std::uint16_t{7});
        }
        set_controller_state(rt, pad);
        inf.update(rt, ctx);
        MHF_CHECK(actions == inf_start + 3 && last_used_item_id == mhf::mhfu::kMegaPickaxeId);
        set_controller_state(rt, {});
        m.store8(player + 0x299, std::uint8_t{0});
        inf.update(rt, ctx);
        MHF_CHECK(m.load16(bag + 4u * 24u) == 0x10 + 24 && m.load16(bag + 4u * 24u + 2u) == 7);
        MHF_CHECK(m.load16(player + 0x648) == 3);

        // 3) Empty bag + fishing: injects Mega Fishing Fly (0x8F), calls mh_item_use, hides prompt while fishing, cleans up.
        for (std::uint32_t i = 0; i < 25; ++i) {
            m.store16(bag + 4u * i, std::uint16_t{0});
            m.store16(bag + 4u * i + 2u, std::uint16_t{0});
        }
        static_target = false;
        fishing_spot = true;
        set_controller_state(rt, {});
        inf.update(rt, ctx);
        MHF_CHECK(inf.hint(rt) == "○  Fish");
        const int fish_start = fish_actions;
        set_controller_state(rt, pad);
        inf.update(rt, ctx);
        MHF_CHECK(fish_actions == fish_start + 1 && last_used_item_id == mhf::mhfu::kMegaFishingFlyId);
        MHF_CHECK(m.load8(player + 0x299) == 0x4f);
        // Actively fishing: prompt hidden so bobber view is clear.
        inf.update(rt, ctx);
        MHF_CHECK(inf.hint(rt).empty());
        // Fishing finishes: virtual Mega Fishing Fly deleted and original slot 3 restored.
        set_controller_state(rt, {});
        m.store8(player + 0x299, std::uint8_t{0});
        inf.update(rt, ctx);
        MHF_CHECK(m.load16(bag + 4u * 24u) == 0 && m.load16(bag + 4u * 24u + 2u) == 0);
        MHF_CHECK(m.load16(player + 0x648) == 3);

        fishing_spot = false;
        static_target = true;
    }
    expected_tool_slot = 2;
    m.store16(bag + 20, std::uint16_t{0});
    m.store16(bag + 22, std::uint16_t{0});
    started_action = 0x51;
    probed_type = 3;
    m.store16(nodes + 20, std::uint16_t{3});
    m.store16(bag + 8, std::uint16_t{0x91});
    const auto actions_before_dialog = actions;
    // Text-only fallback for every supported system language, including the non-ASCII glyphs.
    const std::array<std::array<const char *, 6>, 6> labels{{
        {"採掘", "虫捕り", "採集", "剥ぎ取り", "採集済み", "道具なし"},
        {"Mine", "Catch bugs", "Gather", "Carve", "Depleted", "No tool"},
        {"Miner", "Attraper des insectes", "Ramasser", "Dépecer", "Épuisé", "Sans outil"},
        {"Minar", "Atrapar insectos", "Recoger", "Tallar", "Agotado", "Sin herramienta"},
        {"Abbauen", "Käfer fangen", "Sammeln", "Ausweiden", "Erschöpft", "Kein Werkzeug"},
        {"Estrai", "Cattura insetti", "Raccogli", "Scuoia", "Esaurito", "Nessun attrezzo"},
    }};
    for (int language = 0; language < 6; ++language) {
        mhf::mhfu::Gathering localized;
        localized.indicators = localized.automatic_tools = true;
        localized.language = language;
        const auto &text = labels[static_cast<std::size_t>(language)];
        static_target = true;
        probed_type = 3;
        m.store16(nodes + 20, std::uint16_t{3});
        m.store16(nodes + 18, std::uint16_t{255});
        m.store16(bag + 8, std::uint16_t{0x91});
        m.store16(bag + 10, std::uint16_t{2});
        set_controller_state(rt, {});
        localized.update(rt, ctx);
        MHF_CHECK(localized.hint(rt) == std::string("○  ") + text[0]);
        m.store16(nodes + 18, std::uint16_t{0});
        localized.update(rt, ctx);
        MHF_CHECK(localized.hint(rt) == std::string(text[0]) + " - " + text[4]);
        m.store16(nodes + 18, std::uint16_t{255});
        m.store16(bag + 10, std::uint16_t{0});
        localized.update(rt, ctx);
        MHF_CHECK(localized.hint(rt) == std::string(text[0]) + " - " + text[5]);
        probed_type = 4;
        m.store16(nodes + 20, std::uint16_t{4});
        m.store16(bag + 8, std::uint16_t{0x95});
        m.store16(bag + 10, std::uint16_t{2});
        localized.update(rt, ctx);
        MHF_CHECK(localized.hint(rt) == std::string("○  ") + text[1]);
        probed_type = 0;
        m.store16(nodes + 20, std::uint16_t{0});
        localized.update(rt, ctx);
        MHF_CHECK(localized.hint(rt) == std::string("○  ") + text[2]);
        static_target = false;
        m.store16(corpse + 16, std::uint16_t{1});
        m.store16(corpse + 18, std::uint16_t{2});
        localized.update(rt, ctx);
        MHF_CHECK(localized.hint(rt) == std::string("○  ") + text[3]);
        MHF_CHECK(localized.sprites(rt).empty());
    }
    static_target = true;
    probed_type = 0;
    m.store16(nodes + 20, std::uint16_t{0});
    for (int language : {-1, 6, 100}) {
        mhf::mhfu::Gathering localized;
        localized.indicators = true;
        localized.language = language;
        localized.update(rt, ctx);
        MHF_CHECK(localized.hint(rt) == "○  Gather");
    }
    if constexpr (region::mh_climb_wall_check && region::mh_climb_ledge_probe) {
        // Nothing to gather: Circle's climb shows where it would start, and the hunter keeps facing the same way.
        static_target = false;
        const auto corpse_id = m.load16(corpse + 16);
        m.store16(corpse + 16, std::uint16_t{0xffff}); // no carcass in reach either
        m.store8(player + 0x298, std::uint8_t{0});
        m.store8(player + 0x299, std::uint8_t{0});
        m.store32(player + 0x1F4, std::uint32_t{0x1234});
        m.store16(player + 0x320, std::uint16_t{0x1234});
        mhf::mhfu::Gathering climbing;
        climbing.indicators = true;
        climbing.update(rt, ctx);
        MHF_CHECK(climbing.hint(rt).empty()); // the probe's bare yes, with no ledge height, is not a ledge
        MHF_CHECK(m.load32(player + 0x1F4) == 0x1234u && m.load16(player + 0x320) == 0x1234u);
        climb_ledge = true;
        climbing.update(rt, ctx);
        MHF_CHECK(climbing.hint(rt) == "○  Climb up");
        climb_wall = true;
        climbing.update(rt, ctx);
        MHF_CHECK(climbing.hint(rt) == "○  Climb");
        MHF_CHECK(m.load32(player + 0x1F4) == 0x1234u && m.load16(player + 0x320) == 0x1234u);
        m.store8(player + 0x299, std::uint8_t{0x47}); // busy gathering: no prompt
        climbing.update(rt, ctx);
        MHF_CHECK(climbing.hint(rt).empty());
        m.store8(player + 0x299, std::uint8_t{0});
        climb_wall = climb_ledge = false;
        m.store16(corpse + 16, corpse_id);
        static_target = true;
    }
    // Raw controller input must not leak into gameplay during a system dialog.
    m.store32(manager + 0x0c, player);
    set_controller_state(rt, {});
    g.update(rt, ctx);
    constexpr std::uint32_t dialog_params = 0x08896000;
    m.store32(dialog_params + 0x34, std::uint32_t{1});
    auto message = ctx;
    message.gpr[4] = dialog_params;
    rt.find_hle("sceUtility", 0x2AD8E239u)->handler(rt, message);
    MHF_CHECK(current_dialog(rt).kind == DialogView::Kind::Message);
    const auto probes_before = probes;
    set_controller_state(rt, pad);
    g.update(rt, ctx);
    MHF_CHECK(probes == probes_before && actions == actions_before_dialog && g.hint(rt).empty());
    // World cues: the area's mining and bug spots that have something left, up to the sentinel; read only when on.
    set_controller_state(rt, {});
    const auto put_node = [&](std::uint32_t i, float x, std::uint16_t remaining, std::uint16_t type) {
        m.store32(nodes + i * 24, std::bit_cast<std::uint32_t>(x));
        m.store32(nodes + i * 24 + 4, std::bit_cast<std::uint32_t>(20.0f));
        m.store32(nodes + i * 24 + 8, std::bit_cast<std::uint32_t>(-30.0f));
        m.store32(nodes + i * 24 + 12, std::bit_cast<std::uint32_t>(150.0f));
        m.store16(nodes + i * 24 + 18, remaining);
        m.store16(nodes + i * 24 + 20, type);
    };
    put_node(0, 100.0f, 5, 3);
    put_node(1, 200.0f, 0, 3); // used up
    put_node(2, 300.0f, 5, 0); // plants
    put_node(3, 400.0f, 1, 4);
    put_node(4, -1.0f, 5, 3); // sentinel
    put_node(5, 500.0f, 5, 3);
    m.store16(player + 0x29A, std::uint16_t{7});
    mhf::mhfu::Gathering cues;
    cues.update(rt, ctx);
    MHF_CHECK(cues.cue_spots().empty());
    cues.cue_level = 1;
    cues.update(rt, ctx);
    MHF_CHECK(cues.cue_area() == 7 && cues.cue_spots().size() == 2);
    if (cues.cue_spots().size() == 2) {
        MHF_CHECK((cues.cue_spots()[0].position == std::array{100.0f, 20.0f, -30.0f}) && !cues.cue_spots()[0].bugs);
        MHF_CHECK(cues.cue_spots()[1].position[0] == 400.0f && cues.cue_spots()[1].bugs);
    }
    return mhf::test::finish("test_gathering_runtime");
}
