#include "gathering.hpp"
#include "gathering_logic.hpp"
#include "mhf/psp/dialog.hpp"
#include "mhf/psp/host.hpp"
#include "mhf/psp/trace.hpp"
#include "mhfu_region_data.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstdio>
#include <limits>
#include <string_view>
#include <utility>

namespace mhf::mhfu {
namespace region = psp::generated::mhfu_region_data;
namespace {

constexpr std::uint32_t kGameSysPlayerSlot = 0x28, kGameSysMenu = 0x10;
constexpr std::uint32_t kPlayerManagerPlayers = 0x0C, kPlayerSlots = 6;
constexpr std::uint32_t kCockpitMenu = 0x604, kCockpitWindow = 0x52F;
constexpr std::uint32_t kPlayerPosition = 0x200, kPlayerArea = 0x29A, kPlayerReady = 0x325;
constexpr std::uint32_t kPlayerGroup = 0x298, kPlayerFacing = 0x1F4, kPlayerTurn = 0x320, kPlayerMoveFlags = 0x410;
// The gesture the Start menu asks for (1 to 12), read by the movement routine (all four releases).
constexpr std::uint32_t kPlayerGestureRequest = 0x565;
constexpr std::uint32_t kPlayerAction = 0x299, kPlayerTransportFlags = 0x614, kPlayerSelectedItem = 0x648;
constexpr std::uint32_t kQuestObjectives = 0x728, kObjectiveStride = 8, kMaxObjectives = 2;
constexpr std::uint32_t kObjectiveDelivery = 0x02, kObjectiveActive = 0x10, kObjectiveCleared = 0x20;
constexpr std::uint32_t kNodeId = 16, kNodeRemaining = 18, kNodeType = 20;
constexpr std::uint32_t kDynamicNodes = 20, kDynamicNodeSize = 32, kStaticNodeSize = 24;
constexpr std::uint32_t kInventorySlots = 25, kCircle = 0x2000;
constexpr std::uint8_t kGatherAction = 0x47, kCarveAction = 0x4a, kFishingAction = 0x4f, kMiningAction = 0x51, kBugAction = 0x52;
constexpr std::uint16_t kFishingSpotKind = 23, kSupplyBoxKind = 24, kDeliveryBoxKind = 33;
constexpr std::uint64_t kHintLifetimeUs = 150'000;

struct HintText {
    const char *mine, *bugs, *fish, *gather, *carve, *supply_box, *delivery_box, *depleted, *no_tool, *no_deliverable,
        *climb, *climb_up;
};
constexpr std::array<HintText, 6> kHints{{
    {"採掘", "虫捕り", "釣り", "採集", "剥ぎ取り", "支給品BOX", "納品BOX", "採集済み", "道具なし", "納品物なし", "つかまる", "よじ登る"},
    {"Mine", "Catch bugs", "Fish", "Gather", "Carve", "Supply Box", "Delivery Box", "Depleted", "No tool", "Nothing to deliver", "Climb", "Climb up"},
    {"Miner", "Attraper des insectes", "Pêcher", "Ramasser", "Dépecer", "Boîte de fournitures", "Boîte de livraison", "Épuisé", "Sans outil", "Rien à livrer", "Grimper", "Escalader"},
    {"Minar", "Atrapar insectos", "Pescar", "Recoger", "Tallar", "Caja de suministros", "Caja de entregas", "Agotado", "Sin herramienta", "Nada que entregar", "Trepar", "Escalar"},
    {"Abbauen", "Käfer fangen", "Angeln", "Sammeln", "Ausweiden", "Vorratsbox", "Lieferbox", "Erschöpft", "Kein Werkzeug", "Nichts abzugeben", "Klettern", "Hochklettern"},
    {"Estrai", "Cattura insetti", "Pesca", "Raccogli", "Scuoia", "Cassa scorte", "Cassa consegne", "Esaurito", "Nessun attrezzo", "Nulla da consegnare", "Arrampicati", "Scala"},
}};

struct Target {
    std::uint32_t index;
    std::uint16_t type, remaining;
    bool carving;
    bool fishing;
    bool supply_box;
    bool delivery_box;
};

[[maybe_unused]] bool has_deliverable_item(const psprecomp::GuestMemory &m, std::uint32_t player,
                                           std::span<const GatheringItem> items) noexcept {
    // Carrying a transport item (egg, powderstone, etc.) can always be delivered at the Red Box.
    if ((m.load32(player + kPlayerTransportFlags) & 1u) != 0u) return true;
    if constexpr (region::mh_quest_manager) {
        const std::uint32_t qm = m.load32(*region::mh_quest_manager);
        if (qm != 0u && (qm & 3u) == 0u && m.contains(qm, kQuestObjectives + kMaxObjectives * kObjectiveStride)) {
            for (std::uint32_t i = 0; i < kMaxObjectives; ++i) {
                const std::uint32_t slot = qm + kQuestObjectives + i * kObjectiveStride;
                const std::uint32_t flags = m.load32(slot);
                const std::uint16_t target_id = m.load16(slot + 4u);
                const std::uint16_t remaining = m.load16(slot + 6u);
                if ((flags & kObjectiveActive) != 0u && (flags & kObjectiveCleared) == 0u &&
                    (flags & kObjectiveDelivery) != 0u && remaining > 0u && target_id != 0u) {
                    for (const auto &item : items) {
                        if (item.id == target_id && item.count > 0u) return true;
                    }
                }
            }
        }
    }
    return false;
}

[[maybe_unused]] std::uint16_t pick_virtual_slot(std::span<const GatheringItem> items) noexcept {
    for (std::size_t i = items.size(); i-- > 0;) {
        if (items[i].id == 0 || items[i].count == 0) return static_cast<std::uint16_t>(i);
    }
    return static_cast<std::uint16_t>(items.size() - 1u);
}

// Read-only: gathering checks and inventory access must preserve the interrupted guest context.
std::optional<Target> read_target(psp::Runtime &rt, const psp::Context &ctx, std::uint32_t player,
                                  std::uint32_t scratch) {
    auto &m = rt.memory();
    auto query = ctx;
    query.gpr[4] = player;
    query.gpr[5] = scratch + 12;
    query.gpr[6] = scratch;
    m.store16(scratch + 12, std::uint16_t{0xffff});
    rt.call(query, *region::mh_gathering_probe);
    auto index = query.gpr[2] & 0xffffu;
    auto type = m.load16(scratch + 12);
    std::uint16_t remaining = 0;
    bool dynamic = false;
    if (index == 0xffffu) {
        // The stock carving query scans these dynamic corpse/tail targets.
        // Read only, with bounds/finite checks; never invoke reward/consumption
        // routines.
        const auto targets = m.load32(*region::mh_gathering_dynamic_nodes);
        if (!m.contains(targets, 4 + kDynamicNodes * kDynamicNodeSize)) return {};
        const auto number = [](std::uint32_t bits) { return std::bit_cast<float>(bits); };
        const float px = number(m.load32(player + kPlayerPosition));
        const float py = number(m.load32(player + kPlayerPosition + 4));
        const float pz = number(m.load32(player + kPlayerPosition + 8));
        if (!std::isfinite(px) || !std::isfinite(py) || !std::isfinite(pz)) return {};
        for (unsigned i = 0; i < kDynamicNodes; ++i) {
            const auto node = targets + 4 + i * kDynamicNodeSize;
            if (m.load16(node + kNodeId) == 0xffff || m.load16(node + 24) != m.load16(player + kPlayerArea)) continue;
            const float x = number(m.load32(node)), y = number(m.load32(node + 4));
            const float z = number(m.load32(node + 8)), radius = number(m.load32(node + 12));
            if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(radius) || radius < 0 ||
                py < y - 200 || py >= y + 100 || (px - x) * (px - x) + (pz - z) * (pz - z) > radius * radius)
                continue;
            index = m.load16(node + kNodeId);
            type = m.load16(node + kNodeType);
            remaining = m.load16(node + kNodeRemaining);
            dynamic = true;
            break;
        }
        if (!dynamic) {
            if constexpr (region::mh_fishing_probe) {
                auto fish_call = ctx;
                fish_call.gpr[4] = player;
                fish_call.gpr[5] = scratch;
                fish_call.gpr[6] = scratch + 16;
                fish_call.gpr[7] = scratch + 20;
                rt.call(fish_call, *region::mh_fishing_probe);
                const std::uint16_t stage_kind = static_cast<std::uint16_t>(fish_call.gpr[2] & 0xffffu);
                if (stage_kind == kFishingSpotKind) {
                    return Target{0, 0, 1, false, true, false, false};
                }
                if (stage_kind == kSupplyBoxKind) {
                    const bool carrying = (m.load32(player + kPlayerTransportFlags) & 1u) != 0u;
                    return Target{0, 0, static_cast<std::uint16_t>(carrying ? 0u : 1u), false, false, true, false};
                }
                if (stage_kind == kDeliveryBoxKind) {
                    return Target{0, 0, 1, false, false, false, true};
                }
            }
            return {};
        }
    } else {
        // The static probe ignores the remaining-use field; inspect the matched
        // node.
        const auto stage = m.load32(*region::mh_stage_manager);
        if (!m.contains(stage, 0x64)) return {};
        auto list_call = ctx;
        list_call.gpr[4] = stage;
        list_call.gpr[5] = m.load16(player + kPlayerArea);
        rt.call(list_call, *region::mh_stage_gathering_nodes);
        auto node = list_call.gpr[2];
        bool found = false;
        for (unsigned i = 0; i < 512 && m.contains(node, kStaticNodeSize); ++i, node += kStaticNodeSize) {
            if (m.load32(node) == 0xbf800000u) break; // x=-1 sentinel
            if (m.load16(node + kNodeId) != index || m.load16(node + kNodeType) != type) continue;
            if (m.load32(node) != m.load32(scratch) || m.load32(node + 4) != m.load32(scratch + 4) ||
                m.load32(node + 8) != m.load32(scratch + 8))
                continue;
            remaining = m.load16(node + kNodeRemaining);
            found = true;
            break;
        }
        if (!found) return {};
    }
    return Target{index, type, remaining, dynamic && type == 2, false, false, false};
}

// Whether the game's own Circle climb (the movement routine runs it on Circle) would start here: ivy or a net the
// hunter touches, or a ledge whose top is 60 to 300 units over the feet just ahead. Read-only: the wall check turns
// the hunter to face the wall it finds, which is put back.
enum class Climb { none, wall, ledge };
// Unused where the caller's region has no climb routines mapped.
[[maybe_unused]] Climb read_climb(psp::Runtime &rt, const psp::Context &ctx, std::uint32_t player, std::uint32_t scratch) {
    if constexpr (region::mh_climb_wall_check && region::mh_climb_ledge_probe) {
        auto &m = rt.memory();
        const auto facing = m.load32(player + kPlayerFacing);
        const auto turn = m.load16(player + kPlayerTurn);
        auto wall = ctx;
        wall.gpr[4] = player;
        rt.call(wall, *region::mh_climb_wall_check);
        m.store32(player + kPlayerFacing, facing);
        m.store16(player + kPlayerTurn, turn);
        if ((wall.gpr[2] & 0xffu) == 1u) return Climb::wall;
        // The game skips the ledges while this flag is up.
        if ((m.load32(player + kPlayerMoveFlags) & 4u) != 0u) return Climb::none;
        // The routine's three probes, as (reach ahead, lowest top, band height). It also answers yes when its ray
        // finds nothing, so only a top it wrote out counts.
        constexpr std::array<std::array<float, 3>, 3> kProbes{{{55, 60, 120}, {55, 180, 30}, {55, 210, 90}}};
        for (const auto &probe : kProbes) {
            m.store32(scratch + 24, std::bit_cast<std::uint32_t>(std::numeric_limits<float>::quiet_NaN()));
            auto ledge = ctx;
            ledge.gpr[4] = player;
            ledge.gpr[5] = scratch + 24;
            ledge.fpr[12] = probe[0];
            ledge.fpr[13] = probe[1];
            ledge.fpr[14] = probe[2];
            rt.call(ledge, *region::mh_climb_ledge_probe);
            if (ledge.gpr[2] != 0u && std::isfinite(std::bit_cast<float>(m.load32(scratch + 24)))) return Climb::ledge;
        }
    }
    return Climb::none;
}

} // namespace

void Gathering::read_cue_spots([[maybe_unused]] psp::Runtime &rt, [[maybe_unused]] const psp::Context &ctx,
                               [[maybe_unused]] std::uint32_t player) {
    if (cue_level.load(std::memory_order_relaxed) == 0) return cue_spots_.clear();
    if constexpr (region::mh_stage_manager && region::mh_stage_gathering_nodes) {
        auto &m = rt.memory();
        const auto stage = m.load32(*region::mh_stage_manager);
        if (!m.contains(stage, 0x64)) return;
        const auto area = m.load16(player + kPlayerArea);
        static const bool trace = psp::trace_enabled("gathering");
        const bool entered = trace && area != cue_area_;
        cue_area_ = area;
        static unsigned updates = 0;
        if (trace && updates++ % 60u == 0u) { // every two seconds
            const auto at = [&](std::uint32_t axis) {
                return std::bit_cast<float>(m.load32(player + kPlayerPosition + axis * 4u));
            };
            std::fprintf(stderr, "[gathering] area=%u hunter x=%.0f y=%.0f z=%.0f cues=%zu\n", area, at(0), at(1), at(2),
                         cue_spots_.size());
        }
        auto call = ctx;
        call.gpr[4] = stage;
        call.gpr[5] = area;
        rt.call(call, *region::mh_stage_gathering_nodes);
        std::vector<CueSpot> spots;
        auto node = call.gpr[2];
        for (unsigned i = 0; i < 512 && m.contains(node, kStaticNodeSize); ++i, node += kStaticNodeSize) {
            if (m.load32(node) == 0xbf800000u) break; // x=-1 sentinel
            const auto type = m.load16(node + kNodeType);
            const auto remaining = m.load16(node + kNodeRemaining);
            const auto number = [&](std::uint32_t offset) { return std::bit_cast<float>(m.load32(node + offset)); };
            const CueSpot spot{{number(0), number(4), number(8)}, type == 4};
            if (entered)
                std::fprintf(stderr, "[gathering] area=%u tool=%u left=%u x=%.0f y=%.0f z=%.0f radius=%.0f\n", area, type,
                             remaining, spot.position[0], spot.position[1], spot.position[2], number(12));
            if ((type != 3 && type != 4) || remaining == 0) continue;
            if (std::ranges::all_of(spot.position, [](float v) { return std::isfinite(v); })) spots.push_back(spot);
        }
        {
            std::lock_guard<std::mutex> lock(cue_mutex_);
            cue_spots_ = std::move(spots);
            cue_area_.store(area, std::memory_order_release);
        }
    }
}

void Gathering::clear_cue_spots() noexcept {
    std::lock_guard<std::mutex> lock(cue_mutex_);
    cue_spots_.clear();
    cue_area_.store(0u, std::memory_order_release);
}

void Gathering::reset_repeat() noexcept {
    repeat_ = {};
    repeat_remaining_ = 0xffff;
    repeat_target_ = 0xffffffffu;
    reward_received_ = false;
    hold_crouched_pose_ = false;
    pose_next_cycle_ = false;
}

void Gathering::update(psp::Runtime &rt, psp::Context &ctx) {
    if (busy_) return;
    visual_active_ = false;
    struct Fade {
        std::uint8_t &alpha;
        const bool &active;
        ~Fade() { alpha = gathering_alpha(alpha, active); }
    } fade{alpha_, visual_active_};
    const bool circle = (psp::controller_state(rt).buttons & kCircle) != 0;
    const bool pressed = circle && !held_;
    held_ = circle;
    hint_.clear();
    updated_ = rt.now_us();
    if constexpr (region::mh_gathering_probe && region::mh_gathering_interact && region::mh_inventory_slot &&
                  region::mh_game_sys && region::mh_player_manager && region::mh_cockpit &&
                  region::mh_gathering_dynamic_nodes && region::mh_stage_manager && region::mh_stage_gathering_nodes) {
        auto &m = rt.memory();
        auto cleanup_virtual = [&](const std::optional<VirtualTool> &vt) {
            if (!vt || !m.contains(vt->bag + 4u * vt->slot, 4u)) return;
            const std::uint32_t addr = vt->bag + 4u * vt->slot;
            const std::uint16_t cur_id = m.load16(addr);
            if (vt->saved.id == 0) {
                if (cur_id == vt->tool_id) {
                    m.store16(addr, std::uint16_t{0});
                    m.store16(addr + 2u, std::uint16_t{0});
                }
            } else {
                m.store16(addr, vt->saved.id);
                m.store16(addr + 2u, vt->saved.count);
            }
        };
        auto clear_selection = [&]() {
            if (selection_) {
                cleanup_virtual(selection_->virtual_tool);
                selection_.reset();
            }
        };
        const auto *overlay = rt.active_overlay_at(*region::mh_gathering_probe);
        if (!overlay || !std::string_view(overlay->name).ends_with("_ovl_game_task")) {
            clear_selection();
            clear_cue_spots();
            radial_ready_ = false;
            reset_repeat();
            tool_repeat_ = {};
            return;
        }
        const auto sys = m.load32(*region::mh_game_sys), manager = m.load32(*region::mh_player_manager);
        if (!m.contains(sys, 0x29) || !m.contains(manager, 0x24)) {
            clear_selection();
            clear_cue_spots();
            radial_ready_ = false;
            reset_repeat();
            tool_repeat_ = {};
            return;
        }
        const auto slot = m.load8(sys + kGameSysPlayerSlot);
        if (slot >= kPlayerSlots) {
            clear_selection();
            clear_cue_spots();
            radial_ready_ = false;
            reset_repeat();
            tool_repeat_ = {};
            return;
        }
        const auto player = m.load32(manager + kPlayerManagerPlayers + slot * 4u);
        if (!m.contains(player, 0x696)) {
            clear_selection();
            clear_cue_spots();
            radial_ready_ = false;
            reset_repeat();
            tool_repeat_ = {};
            return;
        }
        trace_action(rt, player);
        read_cue_spots(rt, ctx, player);
        // Keep the tool selected (and any temporary virtual tool present) until the action finishes.
        // Never undo a later selection or write to a player that has left.
        if (selection_) {
            if (selection_->player != player || m.load8(player + kPlayerReady) > 1 ||
                m.load16(player + kPlayerSelectedItem) != selection_->tool) {
                clear_selection();
            } else if (m.load8(player + kPlayerAction) != selection_->action) {
                m.store16(player + kPlayerSelectedItem, selection_->previous);
                clear_selection();
            }
        }
        update_radial(rt, ctx, sys, player, std::exchange(radial_item, std::uint16_t{0}),
                      std::exchange(radial_combine, std::uint16_t{0}), std::exchange(radial_gesture, std::uint8_t{0}));
        if (!modern_carving || !circle) {
            reset_repeat();
            tool_repeat_ = {};
        }
        if (!automatic_tools && !infinite_tools) tool_repeat_ = {};
        if (!indicators && !quest_box_icons && !automatic_tools && !modern_carving && !infinite_tools) return;
        if ((input_blocked && input_blocked()) || psp::current_dialog(rt).kind != psp::DialogView::Kind::None) {
            reset_repeat();
            tool_repeat_ = {};
            return;
        }
        const auto cockpit = m.load32(*region::mh_cockpit);
        if (!m.contains(cockpit, 0x605) || m.load8(sys + kGameSysMenu) != 0 || m.load8(cockpit + kCockpitMenu) != 0 ||
            m.load8(cockpit + kCockpitWindow) != 0) {
            reset_repeat();
            tool_repeat_ = {};
            return;
        }
        if (m.load8(player + kPlayerReady) > 1) {
            reset_repeat();
            tool_repeat_ = {};
            return;
        }
        if (!scratch_) {
            const auto block = rt.allocate_kernel_block("gathering-query", 32);
            if (!block) return;
            scratch_ = *block;
        }
        busy_ = true;
        struct Guard {
            bool &b;
            ~Guard() { b = false; }
        } guard{busy_};
        // Every guest call gets a copy: probe/accessor/interaction must not clobber
        // the interrupted game's context.
        const auto target = read_target(rt, ctx, player, scratch_);
        const auto action = m.load8(player + kPlayerAction);
        const auto area = m.load16(player + kPlayerArea);
        std::uint8_t repeat_action = 0;
        if (target && target->remaining != 0 && !target->fishing && !target->supply_box && !target->delivery_box &&
            (target->carving || (target->type != 3 && target->type != 4)))
            repeat_action = target->carving ? kCarveAction : kGatherAction;
        const bool repeatable = modern_carving && target && target->remaining != 0 && repeat_action != 0;
        const bool same_target = target && repeat_.player == player && repeat_.area == area &&
                                 repeat_.target == target->index && repeat_.type == target->type;
        if (repeat_.armed || repeat_.working) {
            if (repeat_.player != player || repeat_.area != area || (target && !same_target)) {
                reset_repeat();
            } else if (repeat_.working && action == repeat_.action) {
                // Keep the target latched through the game's normal gathering or carving animation.
            } else if (repeat_.armed && action == repeat_.action && m.load8(player + kPlayerReady) == 1) {
                repeat_.armed = false;
                repeat_.working = true;
            } else if (repeat_.armed && action == 0 && repeatable && same_target) {
                // Wait for the first action to start; the game's own Circle handling starts it.
            } else {
                reset_repeat();
            }
        } else if (repeatable && circle && action == repeat_action && m.load8(player + kPlayerReady) == 1) {
            // Circle may have started the action just before this hook first observed the target.
            repeat_ = {player, target->index, target->type, area, repeat_action, false, true};
        } else if (repeatable && circle && action == 0 && m.load8(player + kPlayerReady) == 0) {
            // Arm on the same target before the game's first action starts.
            repeat_ = {player, target->index, target->type, area, repeat_action, true, false};
        }
        if (!target) {
            tool_repeat_ = {};
            // Free on foot (idle, walking or running) with nothing to gather: show where Circle climbs.
            const bool on_foot = hunter_free_on_foot(m.load8(player + kPlayerGroup), action);
            if (indicators && on_foot && (m.load32(player + kPlayerMoveFlags) & 8u) == 0u) {
                if (const auto climb = read_climb(rt, ctx, player, scratch_); climb != Climb::none) {
                    const auto &text = kHints[language >= 0 && static_cast<std::size_t>(language) < kHints.size()
                                                 ? static_cast<std::size_t>(language) : 1u];
                    visual_active_ = true;
                    kind_ = GatheringKind::climb;
                    unavailable_ = false;
                    button_ = true;
                    hint_ = std::string{"○  "} + (climb == Climb::wall ? text.climb : text.climb_up);
                }
            }
            return;
        }
        const auto [index, type, remaining, carving, fishing, supply_box, delivery_box] = *target;
        if (repeat_.working && modern_carving) {
            if (repeat_target_ != index) {
                repeat_target_ = index;
                repeat_remaining_ = remaining;
                reward_received_ = false;
                hold_crouched_pose_ = false;
                pose_next_cycle_ = false;
            }
            else if (remaining < repeat_remaining_) {
                reward_received_ = true; repeat_remaining_ = remaining;
                hold_crouched_pose_ = remaining != 0; pose_next_cycle_ = false;
            }
            else if (remaining > repeat_remaining_) { repeat_remaining_ = remaining; reward_received_ = false; }
        }
        auto bag_call = ctx;
        bag_call.gpr[4] = sys;
        bag_call.gpr[5] = 0;
        rt.call(bag_call, *region::mh_inventory_slot);
        const auto bag = bag_call.gpr[2];
        if (!m.contains(bag, kInventorySlots * 4)) return;
        std::array<GatheringItem, kInventorySlots> items{};
        for (std::uint32_t i = 0; i < kInventorySlots; ++i)
            items[i] = {m.load16(bag + 4u * i), m.load16(bag + 4u * i + 2)};
        const bool deliverable = delivery_box && has_deliverable_item(m, player, items);
        const auto decision = decide_gathering(
            {index, type, items, remaining == 0, carving, fishing, infinite_tools, supply_box, delivery_box, deliverable});
        const bool box_kind = decision.kind == GatheringKind::supply_box || decision.kind == GatheringKind::delivery_box;
        const bool tool_kind = decision.kind == GatheringKind::mining || decision.kind == GatheringKind::bugs ||
                               decision.kind == GatheringKind::fishing;
        const bool allow_tool_circle = automatic_tools || infinite_tools;
        const bool has_usable_tool = decision.tool_slot.has_value() || decision.uses_virtual_tool;
        const bool show_prompt = box_kind ? quest_box_icons : indicators;
        // Hide the fishing prompt while actively fishing so the screen stays clear for the bobber.
        visual_active_ = show_prompt && decision.kind != GatheringKind::none && !(fishing && action == kFishingAction);
        kind_ = decision.kind;
        unavailable_ = !decision.available;
        button_ = decision.available &&
                  (box_kind || decision.kind == GatheringKind::gather || decision.kind == GatheringKind::carve ||
                   (tool_kind && allow_tool_circle && has_usable_tool));
        if (visual_active_) {
            const auto &text = kHints[language >= 0 && static_cast<std::size_t>(language) < kHints.size()
                                         ? static_cast<std::size_t>(language) : 1u];
            if (decision.kind == GatheringKind::mining)
                hint_ = text.mine;
            else if (decision.kind == GatheringKind::bugs)
                hint_ = text.bugs;
            else if (decision.kind == GatheringKind::fishing)
                hint_ = text.fish;
            else if (decision.kind == GatheringKind::gather)
                hint_ = text.gather;
            else if (decision.kind == GatheringKind::carve)
                hint_ = text.carve;
            else if (decision.kind == GatheringKind::supply_box)
                hint_ = text.supply_box;
            else if (decision.kind == GatheringKind::delivery_box)
                hint_ = text.delivery_box;
            if (decision.kind == GatheringKind::delivery_box) {
                if (!decision.available)
                    hint_.append(" - ").append(text.no_deliverable);
                else
                    hint_ = "○  " + hint_;
            } else if (remaining == 0) {
                hint_.append(" - ").append(text.depleted);
            } else if (tool_kind) {
                if (!has_usable_tool)
                    hint_.append(" - ").append(text.no_tool);
                else if (allow_tool_circle)
                    hint_ = "○  " + hint_;
            } else if (!hint_.empty())
                hint_ = "○  " + hint_;
        }
        if (!tool_kind) {
            tool_repeat_ = {};
            return;
        }
        const auto expected_action = decision.kind == GatheringKind::mining ? kMiningAction
                                     : decision.kind == GatheringKind::bugs ? kBugAction
                                                                            : kFishingAction;
        const bool repeatable_tool = decision.kind == GatheringKind::mining || decision.kind == GatheringKind::bugs;
        if (tool_repeat_.active) {
            const bool same_tool_target = tool_repeat_.player == player && tool_repeat_.area == area &&
                                          tool_repeat_.target == index && tool_repeat_.type == type;
            if (!repeatable_tool || !same_tool_target || !decision.available || !has_usable_tool ||
                (action != tool_repeat_.action && action != 0)) {
                tool_repeat_ = {};
            }
        } else if (modern_carving && allow_tool_circle && repeatable_tool && circle && decision.available &&
                   has_usable_tool && action == expected_action) {
            tool_repeat_ = ToolRepeat{player, index, type, area, expected_action, true};
        }
        const bool want_tool = pressed || (tool_repeat_.active && circle && action == 0);
        if (!allow_tool_circle || !want_tool || !has_usable_tool || !decision.available) return;
        if (action == kMiningAction || action == kBugAction || action == kFishingAction) return;

        std::uint16_t use_slot = 0;
        std::optional<VirtualTool> vt;
        if (decision.uses_virtual_tool) {
            use_slot = pick_virtual_slot(items);
            vt = VirtualTool{bag, use_slot, decision.virtual_tool_id, items[use_slot]};
            m.store16(bag + 4u * use_slot, decision.virtual_tool_id);
            m.store16(bag + 4u * use_slot + 2u, std::uint16_t{1});
        } else {
            use_slot = *decision.tool_slot;
        }

        const auto previous_slot = m.load16(player + kPlayerSelectedItem);
        m.store16(player + kPlayerSelectedItem, use_slot);
        try {
            auto interact = ctx;
            interact.gpr[4] = player;
            if (decision.kind == GatheringKind::fishing) {
                if constexpr (region::mh_item_use) {
                    interact.gpr[5] = 0;
                    rt.call(interact, *region::mh_item_use);
                }
            } else {
                interact.gpr[5] = 2;
                rt.call(interact, *region::mh_gathering_interact);
            }
        } catch (...) {
            m.store16(player + kPlayerSelectedItem, previous_slot);
            cleanup_virtual(vt);
            throw;
        }
        if (m.load8(player + kPlayerAction) != expected_action) {
            m.store16(player + kPlayerSelectedItem, previous_slot);
            cleanup_virtual(vt);
        } else {
            selection_ = Selection{player, previous_slot, use_slot, expected_action, vt};
            if (modern_carving && repeatable_tool)
                tool_repeat_ = ToolRepeat{player, index, type, area, expected_action, true};
        }
    }
}

unsigned Gathering::pouch_count(std::uint16_t id) const noexcept {
    if (id == 0u) return 0u;
    constexpr std::size_t kRealPouchSlots = 24u;
    unsigned n = 0;
    for (std::size_t i = 0; i < kRealPouchSlots && i < radial_pouch_.size(); ++i)
        if (radial_pouch_[i].id == id) n += radial_pouch_[i].count;
    return n;
}

// MHF_TRACE=actions: each change of the hunter's action (group at +0x298, action at +0x299), with the player bytes
// that changed since the last one, for mapping the game's actions.
void Gathering::trace_action(psp::Runtime &rt, std::uint32_t player) {
    static const bool enabled = psp::trace_enabled("actions");
    if (!enabled) return;
    auto &m = rt.memory();
    constexpr std::uint32_t kFirst = 0x180, kLast = 0x780;
    const std::uint8_t group = m.load8(player + kPlayerGroup), action = m.load8(player + kPlayerAction);
    if (player == traced_player_ && group == traced_group_ && action == traced_action_) return;
    std::string changed;
    if (player == traced_player_ && traced_bytes_.size() == kLast - kFirst) {
        for (std::uint32_t o = kFirst; o < kLast && changed.size() < 900; ++o) {
            const std::uint8_t now = m.load8(player + o);
            if (now != traced_bytes_[o - kFirst]) {
                char item[24];
                std::snprintf(item, sizeof item, " %x:%02x>%02x", o, traced_bytes_[o - kFirst], now);
                changed += item;
            }
        }
    }
    std::fprintf(stderr, "[mhfu][actions] t=%llu group=%u action=%u (was %u/%u) area=%u buttons=%05x%s\n",
                 static_cast<unsigned long long>(rt.now_us() / 1000u), group, action, traced_group_, traced_action_,
                 m.load16(player + kPlayerArea), psp::controller_state(rt).buttons, changed.c_str());
    traced_player_ = player;
    traced_group_ = group;
    traced_action_ = action;
    traced_bytes_.resize(kLast - kFirst);
    for (std::uint32_t o = kFirst; o < kLast; ++o) traced_bytes_[o - kFirst] = m.load8(player + o);
}

const std::vector<CombineRecipe> &Gathering::ensure_combine_recipes(const psprecomp::GuestMemory &m) {
    if constexpr (region::mh_combine_index && region::mh_combine_recipes) {
        if (recipes_.empty()) recipes_ = read_combine_recipes(m, *region::mh_combine_index, *region::mh_combine_recipes);
    }
    return recipes_;
}

std::optional<int> Gathering::combine_rate(std::size_t recipe) const noexcept {
    if (!rates_known_ || recipe >= rates_.size()) return std::nullopt;
    return rates_[recipe];
}

void Gathering::refresh_combine_rates(psp::Runtime &rt, psp::Context &ctx) {
    if constexpr (region::mh_combine_system && region::mh_combine_pair_rate && region::mh_combine_index &&
                  region::mh_combine_recipes) {
        auto &m = rt.memory();
        if (recipes_.empty()) recipes_ = read_combine_recipes(m, *region::mh_combine_index, *region::mh_combine_recipes);
        const auto system = m.load32(*region::mh_combine_system);
        if (recipes_.empty() || system == 0u) return;
        // The game's own rate for each pair; the combo books option hooks its end (mh_combine_rate_done).
        std::array<std::int8_t, kCombineRecipeCount> rates{};
        for (std::size_t i = 0; i < recipes_.size(); ++i) {
            if (recipes_[i].result == 0u) {
                rates[i] = -1;
                continue;
            }
            auto call = ctx;
            call.gpr[4] = system;
            call.gpr[5] = recipes_[i].a;
            call.gpr[6] = recipes_[i].b;
            call.gpr[7] = 0;
            rt.call(call, *region::mh_combine_pair_rate);
            const auto rate = static_cast<std::int32_t>(call.gpr[2]);
            rates[i] = static_cast<std::int8_t>(rate < 0 ? -1 : std::min(rate, 100));
        }
        if (!rates_known_ || rates != rates_) ++radial_version_;
        rates_ = rates;
        rates_known_ = true;
    }
}

void Gathering::make_combination(psp::Runtime &rt, psp::Context &ctx, std::uint32_t player, std::size_t recipe) {
    if constexpr (region::mh_combine_system && region::mh_combine_items && region::mh_pouch_add && region::mh_item_table) {
        auto &m = rt.memory();
        if (recipe >= recipes_.size() || recipes_[recipe].result == 0u) return;
        const CombineRecipe r = recipes_[recipe];
        if (pouch_count(r.a) == 0u || pouch_count(r.b) == 0u || (r.a == r.b && pouch_count(r.a) < 2u)) return;
        // Only when the result has somewhere to go: not already at stack limit, and either a partial stack of it,
        // an empty pouch slot (first 24 slots only — slot 24 is not a pouch slot), or a slot an ingredient frees.
        constexpr std::size_t kRealPouchSlots = 24u;
        const unsigned limit = item_stack_limit(m, *region::mh_item_table, r.result);
        const unsigned have_result = pouch_count(r.result);
        bool has_space = false;
        if (limit == 0u || have_result < limit) {
            if (have_result > 0u) {
                has_space = true; // existing stack still has room
            } else if (pouch_count(r.a) == 1u || pouch_count(r.b) == 1u) {
                has_space = true; // an ingredient stack will be freed
            } else {
                for (std::size_t i = 0; i < kRealPouchSlots && i < radial_pouch_.size(); ++i) {
                    if (radial_pouch_[i].id == 0u || radial_pouch_[i].count == 0u) {
                        has_space = true;
                        break;
                    }
                }
            }
        }
        if (!has_space) {
            combine_outcome_ = {r.result, false, rt.now_us()};
            ++radial_version_;
            return;
        }
        const auto system = m.load32(*region::mh_combine_system);
        if (system == 0u) return;
        if (!scratch_) {
            const auto block = rt.allocate_kernel_block("gathering-query", 32);
            if (!block) return;
            scratch_ = *block;
        }
        m.store8(scratch_, 0);
        auto call = ctx;
        call.gpr[4] = system;
        call.gpr[5] = scratch_;
        call.gpr[6] = player;
        call.gpr[7] = r.a;
        call.gpr[8] = r.b;
        call.gpr[9] = 0;
        rt.call(call, *region::mh_combine_items); // rolls the rate and takes both ingredients
        const auto result = static_cast<std::int32_t>(call.gpr[2]);
        const auto count = m.load8(scratch_);
        const bool made = result > 0 && count != 0u;
        // The game's menu adds the result itself; here it goes straight to the pouch.
        if (made) {
            auto add = ctx;
            add.gpr[4] = player;
            add.gpr[5] = static_cast<std::uint32_t>(result);
            add.gpr[6] = count;
            add.gpr[7] = 0;
            rt.call(add, *region::mh_pouch_add);
        }
        combine_outcome_ = {made ? static_cast<std::uint16_t>(result) : r.result, made, rt.now_us()};
        ++radial_version_;
    }
}

void Gathering::update_radial(psp::Runtime &rt, psp::Context &ctx, std::uint32_t sys, std::uint32_t player,
                              std::uint16_t use, std::uint16_t combine, std::uint8_t gesture) {
    auto &m = rt.memory();
    const auto cockpit = m.load32(*region::mh_cockpit);
    // Not the cockpit window: holding L opens the item bar, which sets it.
    const bool has_cockpit = m.contains(cockpit, 0x605);
    const std::uint32_t not_ready = (input_blocked && input_blocked() ? 1u : 0u) |
                                    (psp::current_dialog(rt).kind != psp::DialogView::Kind::None ? 2u : 0u) |
                                    (!has_cockpit ? 4u : 0u) | (m.load8(sys + kGameSysMenu) != 0 ? 8u : 0u) |
                                    (has_cockpit && m.load8(cockpit + kCockpitMenu) != 0 ? 16u : 0u) |
                                    (m.load8(player + kPlayerReady) > 1 ? 32u : 0u);
    radial_ready_ = not_ready == 0u;
    static const bool trace = psp::trace_enabled("actions");
    if (trace && not_ready != traced_not_ready_) {
        std::fprintf(stderr,
                     "[mhfu][actions] t=%llu radial not_ready=%02x (1 input 2 dialog 4 cockpit 8 game menu 16 cockpit "
                     "menu 32 busy) game=%u cockpit=%u window=%u ready=%u buttons=%05x\n",
                     static_cast<unsigned long long>(rt.now_us() / 1000u), not_ready, m.load8(sys + kGameSysMenu),
                     has_cockpit ? m.load8(cockpit + kCockpitMenu) : 0u, has_cockpit ? m.load8(cockpit + kCockpitWindow) : 0u,
                     m.load8(player + kPlayerReady), psp::controller_state(rt).buttons);
        traced_not_ready_ = not_ready;
    }
    radial_ready_at_ = rt.now_us();
    // The game's combination rates (one call per recipe): once for the loadout tab, then only while the Combinations
    // radial set is open (at once on open and each second after, since skills and books can change them mid-quest).
    const bool combine_open = radial_open && radial_combine_set;
    const bool opened = combine_open && !rates_open_;
    rates_open_ = combine_open;
    const bool second = radial_ready_at_ - rates_at_ >= 1'000'000u;
    if (radial_ready_ && (opened || ((!rates_known_ || combine_open) && second))) {
        rates_at_ = radial_ready_at_;
        refresh_combine_rates(rt, ctx);
    }
    if (!radial_ready_ || (!radial_open && use == 0u && combine == 0u && gesture == 0u)) return;
    if (gesture_request_allowed(gesture, m.load8(player + kPlayerGroup), m.load8(player + kPlayerAction),
                                m.load8(player + kPlayerGestureRequest)))
        m.store8(player + kPlayerGestureRequest, gesture);
    auto bag_call = ctx; // a copy: the interrupted game's registers stay as they were
    bag_call.gpr[4] = sys;
    bag_call.gpr[5] = 0;
    rt.call(bag_call, *region::mh_inventory_slot);
    const auto bag = bag_call.gpr[2];
    if (!m.contains(bag, kInventorySlots * 4)) return;
    for (std::uint32_t i = 0; i < kInventorySlots; ++i) {
        const GatheringItem item{m.load16(bag + 4u * i), m.load16(bag + 4u * i + 2)};
        if (item.id != radial_pouch_[i].id || item.count != radial_pouch_[i].count) ++radial_version_;
        radial_pouch_[i] = item;
    }
    if (combine != 0u) make_combination(rt, ctx, player, combine - 1u);
    // Not while a gathering tool is still selected for its action.
    if (use == 0u || selection_) return;
    const auto slot = std::ranges::find_if(radial_pouch_, [&](const GatheringItem &i) { return i.id == use && i.count != 0; });
    if (slot == radial_pouch_.end()) return;
    if constexpr (region::mh_item_use) {
        const auto use_slot = static_cast<std::uint16_t>(slot - radial_pouch_.begin());
        const auto previous = m.load16(player + kPlayerSelectedItem);
        const auto before = m.load8(player + kPlayerAction);
        m.store16(player + kPlayerSelectedItem, use_slot);
        try {
            auto call = ctx;
            call.gpr[4] = player;
            call.gpr[5] = 0;
            rt.call(call, *region::mh_item_use);
        } catch (...) {
            m.store16(player + kPlayerSelectedItem, previous);
            throw;
        }
        // The game turned it down (a weapon out, mid-attack): as it was. Taken: the item bar is put back afterwards.
        if (const auto after = m.load8(player + kPlayerAction); after == before)
            m.store16(player + kPlayerSelectedItem, previous);
        else
            selection_ = Selection{player, previous, use_slot, after, std::nullopt};
    }
}

bool Gathering::repeat_available(psp::Runtime &rt, psp::Context &ctx, std::uint32_t player) {
    if (!modern_carving || !repeat_.working || (psp::controller_state(rt).buttons & kCircle) == 0 ||
        (input_blocked && input_blocked()) || psp::current_dialog(rt).kind != psp::DialogView::Kind::None ||
        !scratch_ || busy_)
        return false;
    auto &m = rt.memory();
    if (player != repeat_.player || !m.contains(player, kPlayerAction + 1) ||
        m.load8(player + kPlayerAction) != repeat_.action ||
        m.load16(player + kPlayerArea) != repeat_.area)
        return false;
    busy_ = true;
    struct Guard {
        bool &busy;
        ~Guard() { busy = false; }
    } guard{busy_};
    const auto target = read_target(rt, ctx, player, scratch_);
    const bool available = target && target->index == repeat_.target && target->type == repeat_.type &&
                           target->remaining != 0 &&
                           (target->carving || (target->type != 3 && target->type != 4));
    return available;
}

bool Gathering::preserve_action(psp::Runtime &rt, psp::Context &ctx) {
    return repeat_available(rt, ctx, ctx.gpr[20]);
}

void Gathering::choose_crouched_pose(psp::Runtime &rt, psp::Context &ctx) {
    if (ctx.gpr[4] == repeat_.player && repeat_.action == kCarveAction && repeat_available(rt, ctx, ctx.gpr[4]))
        ctx.gpr[6] = 0x60u;
}

void Gathering::animation_sample(psp::Runtime &rt, psp::Context &ctx) {
    if (modern_carving && hold_crouched_pose_ && repeat_.working &&
        (psp::controller_state(rt).buttons & kCircle) && ctx.gpr[4] >= repeat_.player + 0x1200u &&
        ctx.gpr[4] < repeat_.player + 0x4100u && std::isfinite(ctx.fpr[12]))
        ctx.fpr[12] = 100.0f;
}

void Gathering::animation_update(psp::Runtime &rt, psp::Context &ctx) {
    if (hold_crouched_pose_ && repeat_.working && ctx.gpr[4] == repeat_.player + 0x80u &&
        rt.memory().contains(ctx.gpr[4] + 16u, 4u)) {
        const auto clock = std::bit_cast<float>(rt.memory().load32(ctx.gpr[4] + 16u));
        if (clock < 20.0f) pose_next_cycle_ = true;
        if (pose_next_cycle_ && clock >= 100.0f) hold_crouched_pose_ = false;
    }
    if (!(psp::controller_state(rt).buttons & kCircle) || !repeat_.working) hold_crouched_pose_ = false;
    if (!modern_carving || !repeat_.working || ctx.gpr[4] != repeat_.player + 0x80u ||
        !(psp::controller_state(rt).buttons & kCircle)) return;
    auto &memory = rt.memory();
    const auto object = ctx.gpr[4];
    if (!memory.contains(object, 32u)) return;
    const auto clock = std::bit_cast<float>(memory.load32(object + 16u));
    const auto step = std::bit_cast<float>(memory.load32(object + 20u));
    const auto end = std::bit_cast<float>(memory.load32(object + 28u));
    if (clock < 20.0f) reward_received_ = false;
    const float extra = reward_received_ ? step : step * 0.25f;
    if (std::isfinite(clock) && std::isfinite(step) && std::isfinite(end) && step > 0.0f &&
        clock >= 0.0f && clock + step + extra < end)
        memory.store32(object + 16u, std::bit_cast<std::uint32_t>(clock + extra));
}

std::string Gathering::hint(psp::Runtime &rt) const {
    const bool is_box = kind_ == GatheringKind::supply_box || kind_ == GatheringKind::delivery_box;
    const bool enabled = is_box ? quest_box_icons : indicators;
    return enabled && rt.now_us() - updated_ < kHintLifetimeUs ? hint_ : std::string{};
}
std::vector<overlay::HintSprite> Gathering::sprites(psp::Runtime &rt) const {
    const bool is_box = kind_ == GatheringKind::supply_box || kind_ == GatheringKind::delivery_box;
    const bool enabled = is_box ? quest_box_icons : indicators;
    if (!enabled || !art_ || rt.now_us() - updated_ >= kHintLifetimeUs)
        return {};
    return gathering_sprites(*art_, kind_, alpha_, button_, unavailable_);
}
} // namespace mhf::mhfu
