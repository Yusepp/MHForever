#include "smithy_tree.hpp"

#include "item_icons.hpp"

#include "master_text.hpp"
#include "mh_ui_style.hpp"
#include "smithy_tree_draw.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <limits>

namespace mhf::mhfu {
namespace {

using namespace mhf::psp::buttons;
using mhf::overlay::Color;
using namespace smithy_draw;

// The smithy List* (lobby_task.ovl; the same in the four releases).
constexpr std::uint32_t kListRows = 16u;     // u32: 16-byte rows, +8 state u16, +10 type u8, +12 id u16
constexpr std::uint32_t kListBoxSlot = 28u;  // u32: equipment box slot selected when entering State 7
constexpr std::uint32_t kListMode = 41u;     // u8: 4 for the 100-a-page equipment box lists
constexpr std::uint32_t kListModelFlag = 43u;  // u8: 1 pauses model display/load until reload triggers
constexpr std::uint32_t kListModelState = 44u; // u8: 0 idle, 1 start async load, 2 finalize model
constexpr std::uint32_t kListPage = 50u;     // s16: the page, 8 rows each
constexpr std::uint32_t kListInfo = 0x22u;   // u8: Info level, 0 the list alone
constexpr std::uint32_t kListCursor = 60u;   // s16: the highlighted row on the page
constexpr std::uint32_t kListSelected = 64u; // u32: page * 8 + cursor (or top * 100 + cursor in paged mode)
constexpr std::uint32_t kListModelLoaded = 0x9E1Au; // u8: 0 triggers auto-preview model reload (all 4 regions)
constexpr std::uint32_t kListCount = 72u;    // u32: rows
constexpr std::uint32_t kListSize = 80u;
constexpr std::uint32_t kListPages = 52u;    // s16: pages, (rows + 7) / 8
constexpr std::uint32_t kListGoods = 36u;    // u8: 0 weapons, 1 armor (kGoodsArmor)
constexpr std::uint32_t kListAction = 37u;   // u8: 0 create, 1 improve
constexpr std::uint32_t kListOwnRows = 108u; // the forge lists' rows are kept here, and kListRows points to them
constexpr std::uint8_t kGoodsArmor = 1u;
// The create armor list: one part and class at a time, as its builder (mh_smithy_armor_list_build) reads them.
constexpr std::uint32_t kListPart = 38u;    // u8: head, chest, arms, waist, legs (armor types 1-4, 0)
constexpr std::uint32_t kListClass = 48u;   // u8: 0 every class, 1 blademaster, 2 gunner
constexpr std::uint32_t kListTop = 58u;     // s16: page in kPagedMode (100/page); reset when rebuilding create list
constexpr std::uint32_t kListRebuilt = 80u; // u8: 1 keeps the builder from repeating its box-full message
constexpr std::uint32_t kHunterGender = 1248u; // u8 in the list's owner (List +0): 0 male, 1 female
std::uint8_t part_of_type(std::uint8_t type) { return static_cast<std::uint8_t>((type + kArmorParts - 1u) % kArmorParts); }
std::uint8_t type_of_part(std::uint8_t part) { return static_cast<std::uint8_t>((part + 1u) % kArmorParts); }
constexpr std::uint32_t kRowSize = 16u, kRowsPerPage = 8u, kPagedRowsPerPage = 100u, kMaxRows = 2000u, kPagedMode = 4u;
constexpr std::uint16_t kRowEmpty = 2u;
constexpr std::uint32_t kGameDecide = 0x2000u, kGameCancel = 0x4000u;

// The smithy Model* (lobby_task.ovl). Its update adds kModelSpin to the turn every frame and moves it by the game's
// stick within limits per weapon class; L toggles a 2x zoom.
constexpr std::uint32_t kModelTurn = 500u;   // s32: 65536 = a full turn
constexpr std::uint32_t kModelPanX = 4352u;  // f32
constexpr std::uint32_t kModelPanY = 4356u;  // f32
constexpr std::uint32_t kModelZoom = 4349u;  // u8: 1 = 2x
constexpr std::uint32_t kModelSize = 4360u;
constexpr std::uint32_t kModelSpin = 182u;
constexpr std::uint32_t kPadStickX = 2u, kPadStickY = 4u; // s8 in the game's Pad*
constexpr double kTurnPerSecond = 65536.0 / 3.0;          // a full turn in three seconds

constexpr std::uint64_t kListHeartbeatUs = 80'000u;
constexpr std::uint64_t kOpenHeartbeatUs = 500'000u; // a slow first draw is not the list closing
constexpr std::uint64_t kSelectHoldOpenUs = 350'000u;
constexpr std::uint64_t kWishHoldUs = 500'000u; // Square held this long wishes for a whole line or set
constexpr std::uint64_t kWishCheckUs = 1'000'000u, kWishNoticeUs = 4'000'000u;
constexpr std::uint64_t kWishSettleUs = 2'500'000u, kWishReturnNoticeUs = 6'000'000u; // back in town after a quest
constexpr std::uint64_t kOpenPendingUs = 5'000'000u;
// The smithy's states (List* +33): its menus, transitions, then the lists the player browses.
constexpr std::uint32_t kStateWeaponChoice = 2u, kStateWeaponType = 3u, kStateWaitEnter = 4u, kStateWaitExit = 5u,
                        kStateCreateList = 6u, kStateImproveList = 7u, kStateQuestion = 8u, kStateLastMessage = 13u;
constexpr std::uint64_t kBuySeekUs = 1'500'000u;   // the row never came, or the game said no at once
constexpr std::uint64_t kBuyGiveUpUs = 20'000'000u; // the game never got back to its list
constexpr std::uint64_t kRepeatDelayUs = 300'000u, kRepeatUs = 80'000u;
constexpr std::uint64_t kToastUs = 2'000'000u;
constexpr float kStickDeadzone = 0.5f;


// Tree zoom levels: far shows the shape only, near the full names.
struct ZoomLevel {
    float cell_w, cell_h, col_pitch, row_pitch, text;
};
constexpr ZoomLevel kZooms[] = {{24.0f, 8.0f, 30.0f, 10.0f, 0.0f},
                                {66.0f, 14.0f, 77.0f, 17.0f, 6.2f},
                                {104.0f, 20.0f, 118.0f, 24.0f, 7.6f}};
constexpr int kZoomLevels = static_cast<int>(std::size(kZooms));
int visible(float area, float cell, float pitch) { return static_cast<int>((area - cell) / pitch) + 1; }

constexpr const char *kClassNames[kWeaponClasses] = {"Great Sword", "Heavy Bowgun", "Hammer",      "Lance",
                                                    "Sword & Shield", "Light Bowgun", "Dual Swords", "Long Sword",
                                                    "Hunting Horn",   "Gunlance",     "Bow"};
// L1/R1 order: the blades, then the guns.
constexpr std::uint8_t kClassOrder[kWeaponClasses] = {4, 6, 0, 7, 2, 8, 3, 9, 5, 1, 10};

constexpr const char *kElementNames[] = {"", "Fire", "Water", "Thunder", "Dragon", "Ice"};
constexpr const char *kStatusNames[] = {"", "Poison", "Paralysis", "Sleep"};
constexpr Color kStatusColors[] = {{}, {0.78f, 0.45f, 0.88f}, {0.96f, 0.86f, 0.3f}, {0.56f, 0.76f, 0.96f}};
constexpr Color kSharpColors[] = {{0.85f, 0.2f, 0.18f}, {0.95f, 0.55f, 0.15f}, {0.95f, 0.88f, 0.2f},
                                  {0.36f, 0.84f, 0.3f}, {0.26f, 0.55f, 0.96f}, {0.96f, 0.96f, 0.96f},
                                  {0.76f, 0.42f, 0.96f}};
constexpr std::uint16_t kSharpCap = 450u, kSharpPlusOne = 50u;

std::uint32_t text_group(std::uint8_t type) { return type == kBlademasterType ? kGroupBlademaster : kGroupGunner; }

std::uint32_t stick_dirs(const mhf::psp::ControllerState &in) {
    const float x = (static_cast<float>(in.lx) - 128.0f) / 127.0f, y = (static_cast<float>(in.ly) - 128.0f) / 127.0f;
    // One direction, the stronger axis: a slightly diagonal stick doesn't jump two ways.
    if (std::max(std::abs(x), std::abs(y)) < kStickDeadzone) return 0u;
    if (std::abs(x) > std::abs(y)) return x < 0.0f ? kLeft : kRight;
    return y < 0.0f ? kUp : kDown;
}

std::int32_t stick_axis(std::uint8_t raw, bool minus, bool plus) {
    if (minus) return -127;
    if (plus) return 127;
    return std::clamp(static_cast<std::int32_t>(raw) - 128, -127, 127);
}


// What the list shows for a pick: 0 for nothing, so a change of pick re-aims the list.
template <typename Pick> std::uint32_t preview_key(const std::optional<Pick> &p) {
    return p ? 1u << 24u | std::uint32_t{p->type} << 16u | p->id : 0u;
}

} // namespace

void SmithyTree::mark_list(std::uint32_t list, bool improve, std::uint64_t now_us) noexcept {
    list_.store(list, std::memory_order_relaxed);
    improve_.store(improve, std::memory_order_relaxed);
    list_seen_us_.store(now_us, std::memory_order_release);
}

void SmithyTree::drive_model(psprecomp::GuestMemory &memory, std::uint32_t model, std::uint32_t pad) noexcept {
    if (!model_open_.load(std::memory_order_acquire) || !memory.contains(model, kModelSize)) return;
    const bool control = model_control_.load(std::memory_order_relaxed);
    const std::uint32_t was = memory.load32(model + kModelTurn);
    if (model_reset_.exchange(false, std::memory_order_relaxed)) {
        memory.store32(model + kModelPanX, std::bit_cast<std::uint32_t>(0.0f));
        memory.store32(model + kModelPanY, std::bit_cast<std::uint32_t>(0.0f));
        model_turn_written_ = was + 1u; // not ours yet: no spin added this frame
    }
    memory.store8(model + kModelZoom, model_zoom_.load(std::memory_order_relaxed) ? 1u : 0u);
    // The model spins on its own: the game's spin when it turns it, else ours. The player's turn replaces the spin on
    // the frames it comes in.
    const auto turn = static_cast<std::uint32_t>(model_turn_.exchange(0, std::memory_order_relaxed));
    const bool game_spun = was != model_turn_written_;
    std::uint32_t now = was;
    if (turn != 0u) now = (game_spun ? was - kModelSpin : was) + turn;
    else if (!game_spun) now = was + kModelSpin;
    memory.store32(model + kModelTurn, now);
    model_turn_written_ = now;
    if (memory.contains(pad, kPadStickY + 1u)) {
        memory.store8(pad + kPadStickX, static_cast<std::uint8_t>(control ? model_pan_x_.load(std::memory_order_relaxed) : 0));
        memory.store8(pad + kPadStickY, static_cast<std::uint8_t>(control ? model_pan_y_.load(std::memory_order_relaxed) : 0));
    }
}

SmithyTree::ExtraRowRequest SmithyTree::take_extra_row() noexcept {
    const std::uint64_t want = extra_want_.exchange(kExtraNone, std::memory_order_acquire);
    ExtraRowRequest r;
    if (want == kExtraDrop) {
        r.want = ExtraRowWant::kDrop;
    } else if ((want & kExtraRestore) != 0u) {
        r.want = ExtraRowWant::kRestore;
        r.spot = {static_cast<std::uint8_t>(want), static_cast<std::uint8_t>(want >> 8u),
                  static_cast<std::uint16_t>(want >> 16u), static_cast<std::uint16_t>(want >> 32u)};
    } else if ((want & kExtraPlace) != 0u) {
        r.want = ExtraRowWant::kPlace;
        r.row = {static_cast<std::uint8_t>(want >> 32u), static_cast<std::uint16_t>(want >> 16u),
                 static_cast<std::uint16_t>(want)};
    }
    return r;
}

namespace {
// The forge list's own rows, when `list` is a forge list (weapons or armor) the extra row can go in.
std::optional<std::uint32_t> forge_rows(const psprecomp::GuestMemory &memory, std::uint32_t list) noexcept {
    if (!memory.contains(list, kListOwnRows) || memory.load8(list + kListGoods) > kGoodsArmor || memory.load8(list + kListAction) != 0u ||
        memory.load8(list + kListMode) == kPagedMode || memory.load32(list + kListRows) != list + kListOwnRows) {
        return std::nullopt;
    }
    return list + kListOwnRows;
}

void set_rows(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint32_t count) noexcept {
    memory.store32(list + kListCount, count);
    memory.store16(list + kListPages, static_cast<std::uint16_t>((count + kRowsPerPage - 1u) / kRowsPerPage));
}

// Resets the list's 3D model state (matching lobby_task.ovl on a row change) when a row's contents change at the same
// index (extra-row reuse or armor part/class rebuild), where the game's prev_selected != new_selected check won't fire.
void invalidate_model(psprecomp::GuestMemory &memory, std::uint32_t list) noexcept {
    if (!memory.contains(list, kListModelState + 1u)) return;
    memory.store8(list + kListModelFlag, 1u);
    memory.store8(list + kListModelState, 0u);
    if (memory.contains(list + kListModelLoaded, 1u)) memory.store8(list + kListModelLoaded, 0u);
}
} // namespace

// The row goes after the game's rows (or over the extra row already there), as the builder writes its rows: price,
// name, state, type, id, forge record.
void SmithyTree::place_extra_row(psprecomp::GuestMemory &memory, std::uint32_t list, const ExtraRow &row,
                                 const ExtraRowFields &fields) noexcept {
    const auto rows = forge_rows(memory, list);
    if (!rows) return;
    const std::uint32_t count = memory.load32(list + kListCount);
    const bool reuse = list == extra_list_ && count == extra_index_ + 1u;
    const std::uint32_t index = reuse ? extra_index_ : count;
    if (index + 1u >= kMaxRows || !memory.contains(*rows, (index + 1u) * kRowSize)) return;
    const std::uint32_t at = *rows + index * kRowSize;
    memory.store32(at, fields.price);
    memory.store32(at + 4u, fields.name);
    memory.store16(at + 8u, fields.state);
    memory.store16(at + 10u, row.type);
    memory.store16(at + 12u, row.id);
    memory.store16(at + 14u, row.recipe);
    set_rows(memory, list, index + 1u);
    memory.store16(list + kListPage, static_cast<std::uint16_t>(index / kRowsPerPage));
    memory.store16(list + kListCursor, static_cast<std::uint16_t>(index % kRowsPerPage));
    // Leave kListSelected for the game's list update so prev_selected != new_selected triggers a 3D model reload;
    // when reusing the already-selected index in place, invalidate the model state explicitly.
    if (memory.load32(list + kListSelected) == index) invalidate_model(memory, list);
    extra_list_ = list;
    extra_index_ = index;
}

bool SmithyTree::aim_armor_list(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint8_t type,
                                std::uint8_t cls) noexcept {
    if (type >= kArmorParts || !forge_rows(memory, list) || memory.load8(list + kListGoods) != kGoodsArmor) return false;
    const std::uint8_t part = part_of_type(type);
    if (memory.load8(list + kListPart) == part && memory.load8(list + kListClass) == cls) return false;
    // What the game's own class switch writes before it rebuilds the list.
    memory.store8(list + kListPart, part);
    memory.store8(list + kListClass, cls);
    memory.store16(list + kListPage, 0u);
    memory.store16(list + kListTop, 0u);
    memory.store16(list + kListCursor, 0u);
    memory.store32(list + kListSelected, 0u);
    memory.store8(list + kListRebuilt, 1u);
    invalidate_model(memory, list); // the new part may also focus row 0
    extra_list_ = 0u; // the builder writes its rows over the extra one
    return true;
}

bool SmithyTree::focus_list_row(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint8_t type,
                                std::uint16_t id) noexcept {
    const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
    if (count > kMaxRows || !memory.contains(rows, count * kRowSize)) return false;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t row = rows + i * kRowSize;
        if (memory.load8(row + 10u) != type || memory.load16(row + 12u) != id) continue;
        memory.store16(list + kListPage, static_cast<std::uint16_t>(i / kRowsPerPage));
        memory.store16(list + kListCursor, static_cast<std::uint16_t>(i % kRowsPerPage));
        return true;
    }
    return false;
}

void SmithyTree::put_list_spot(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint16_t page,
                               std::uint16_t cursor) noexcept {
    if (!memory.contains(list, kListSize)) return;
    const bool fits = std::uint32_t{page} * kRowsPerPage + cursor < memory.load32(list + kListCount);
    memory.store16(list + kListPage, fits ? page : 0u);
    memory.store16(list + kListCursor, fits ? cursor : 0u);
}

void SmithyTree::drop_extra_row(psprecomp::GuestMemory &memory, std::uint32_t list) noexcept {
    if (list != extra_list_ || !forge_rows(memory, list)) return;
    if (memory.load32(list + kListCount) == extra_index_ + 1u) set_rows(memory, list, extra_index_);
    extra_list_ = 0u;
}

bool SmithyTree::list_live(std::uint64_t now_us) const noexcept {
    const std::uint64_t seen = list_seen_us_.load(std::memory_order_acquire);
    const std::uint64_t allowance = open_ ? kOpenHeartbeatUs : kListHeartbeatUs;
    return seen != 0u && now_us >= seen && now_us - seen <= allowance;
}

std::uint32_t SmithyTree::menu_frame(psprecomp::GuestMemory &memory, std::uint32_t list,
                                     std::uint64_t now_us) noexcept {
    constexpr std::uint32_t kState = 33u; // u8
    if (!memory.contains(list, kListSize) || memory.load8(list + kListGoods) > kGoodsArmor) return 0u;
    const std::uint8_t state = memory.load8(list + kState);
    // An active buy owns the smithy state machine (including crossing States 2 and 3 between Create and Improve).
    if (buy_want_.load(std::memory_order_acquire) != 0u) return buy_frame(memory, list, state, now_us);
    // Create/Improve and the weapon type (or armor part) menu after it: a SELECT hold on either opens the tree.
    if (state == kStateWeaponChoice || state == kStateWeaponType) {
        const bool armor = memory.load8(list + kListGoods) == kGoodsArmor;
        menu_armor_.store(armor, std::memory_order_relaxed);
        menu_no_tree_.store(false, std::memory_order_relaxed);
        menu_seen_us_.store(now_us, std::memory_order_release);
        if (state == kStateWeaponChoice) return menu_decide_.exchange(false, std::memory_order_acquire) ? kGameDecide : 0u;
        // Here only the type is left to take: the decide meant for Create/Improve is spent too.
        const bool through = menu_through_.load(std::memory_order_acquire);
        if (through) menu_decide_.store(false, std::memory_order_relaxed);
        return through ? kGameDecide : 0u;
    }
    return 0u;
}

// After a SELECT hold, or a buy that ended on the menus: the game takes the highlighted menu choices into the list,
// and the tree opens on it. Input stays the tree's meanwhile.
void SmithyTree::go_through_menu(std::uint64_t now_us) noexcept {
    release_guard_ = open_pending_ = true;
    open_pending_until_us_ = now_us + kOpenPendingUs;
    menu_through_.store(true, std::memory_order_release);
    menu_decide_.store(true, std::memory_order_release);
}

// Game thread. Drives the game's smithy state machine natively through Forge (Create) or Upgrade (Improve) for both
// weapons and armor — including backing out to State 2 to switch between Create and Improve when needed, and returning
// to Create afterward when the tree opened there so 3D previews keep working.
std::uint32_t SmithyTree::buy_frame(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint8_t state,
                                    std::uint64_t now_us) noexcept {
    const std::uint32_t seq = buy_want_.load(std::memory_order_acquire);
    if (seq == 0u || !memory.contains(list, kListSize)) return 0u;
    if (seq != g_buy_seq_) { // a new buy
        g_buy_seq_ = seq;
        g_buy_req_ = buy_req_;
        g_buy_asked_ = false;
        g_buy_extra_sent_ = false;
        g_buy_decided_us_ = 0u;
        g_buy_decided_key_ = 0u;
        g_buy_started_us_ = now_us;
        g_buy_seek_us_ = now_us;
    }
    const auto finish = [&](BuyResult result) -> std::uint32_t {
        if (result == BuyResult::kDone) {
            list_.store(list, std::memory_order_relaxed);
            list_seen_us_.store(now_us, std::memory_order_release);
        }
        buy_want_.store(0u, std::memory_order_release);
        g_buy_seq_ = 0u;
        buy_result_.store(static_cast<std::uint8_t>(result), std::memory_order_release);
        return 0u;
    };
    if (now_us >= g_buy_started_us_ && now_us - g_buy_started_us_ >= kBuyGiveUpUs) return finish(BuyResult::kRefused);

    constexpr std::uint32_t kYesNo = 40u; // u8: the question's cursor, 0 Yes
    if (state == kStateQuestion) {
        g_buy_asked_ = true;
        memory.store8(list + kYesNo, 0u);
        return kGameDecide;
    }
    if (state > kStateQuestion && state <= kStateLastMessage) { // the game's messages: close them
        g_buy_asked_ = true;
        return kGameDecide;
    }
    if (state == kStateWaitEnter || state == kStateWaitExit) return 0u; // let transition animation finish
    if (state < kStateWeaponChoice) return finish(g_buy_asked_ ? BuyResult::kLeft : BuyResult::kRefused);

    const bool returning = g_buy_asked_ && g_buy_req_.return_to_create;
    const bool want_improve = returning ? false : g_buy_req_.want_improve;

    if (state == kStateWeaponChoice) {
        if (g_buy_asked_ && !returning) return finish(BuyResult::kLeft);
        memory.store8(list + kListAction, want_improve ? 1u : 0u);
        g_buy_seek_us_ = now_us;
        return kGameDecide;
    }
    if (state == kStateWeaponType) {
        if (g_buy_asked_ && !returning) return finish(BuyResult::kLeft);
        if (want_improve) return kGameCancel; // back to State 2 to switch to Improve
        if (g_buy_req_.is_armor && g_buy_req_.target_type < kArmorParts) {
            memory.store8(list + kListPart, part_of_type(g_buy_req_.target_type));
        }
        g_buy_seek_us_ = now_us;
        return kGameDecide;
    }

    const auto select_row = [&](std::uint32_t at, std::uint32_t step_key) -> std::uint32_t {
        if (step_key != g_buy_decided_key_) g_buy_decided_us_ = 0u;
        if (memory.load32(list + kListSelected) != at) {
            if (memory.load8(list + kListMode) == kPagedMode) {
                memory.store16(list + kListTop, static_cast<std::uint16_t>(at / kPagedRowsPerPage));
                memory.store16(list + kListCursor, static_cast<std::uint16_t>(at % kPagedRowsPerPage));
            } else {
                memory.store16(list + kListPage, static_cast<std::uint16_t>(at / kRowsPerPage));
                memory.store16(list + kListCursor, static_cast<std::uint16_t>(at % kRowsPerPage));
            }
            return 0u;
        }
        if (g_buy_decided_us_ == 0u) {
            g_buy_decided_us_ = now_us;
            g_buy_decided_key_ = step_key;
            return kGameDecide;
        }
        // Taken but still on the list: the game said no (its refusal sound played).
        return now_us >= g_buy_decided_us_ && now_us - g_buy_decided_us_ >= kBuySeekUs ? finish(BuyResult::kRefused)
                                                                                       : 0u;
    };

    if (state == kStateImproveList) {
        if (g_buy_asked_) return returning ? kGameCancel : finish(BuyResult::kDone);
        if (!want_improve) return kGameCancel;
        if (g_buy_req_.box_slot != kNoBoxSlot && memory.load32(list + kListBoxSlot) != g_buy_req_.box_slot) {
            return kGameCancel; // wrong box item open: back out to the Equipment Box
        }
        const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
        if (count == 0u || count > kMaxRows || !memory.contains(rows, count * kRowSize)) {
            return now_us >= g_buy_seek_us_ && now_us - g_buy_seek_us_ >= kBuySeekUs ? finish(BuyResult::kRefused) : 0u;
        }
        std::optional<std::uint32_t> at;
        for (std::uint32_t i = 0; i < count; ++i) {
            const std::uint32_t row = rows + i * kRowSize;
            if (memory.load8(row + 10u) == g_buy_req_.target_type && memory.load16(row + 12u) == g_buy_req_.target_id) {
                at = i;
                break;
            }
        }
        if (!at) return finish(BuyResult::kRefused);
        return select_row(*at, 0x20000000u | std::uint32_t{g_buy_req_.target_type} << 16u | g_buy_req_.target_id);
    }

    if (state != kStateCreateList) return 0u;
    const bool on_improve = memory.load8(list + kListAction) != 0u;
    if (g_buy_asked_) return returning && on_improve ? kGameCancel : finish(BuyResult::kDone);
    if (on_improve != want_improve) {
        if (!on_improve) drop_extra_row(memory, list);
        g_buy_decided_us_ = 0u;
        g_buy_decided_key_ = 0u;
        return kGameCancel; // back out to State 2 to switch between Create and Improve
    }

    const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
    if (count > kMaxRows || !memory.contains(rows, count * kRowSize)) return 0u;

    if (want_improve) {
        // Equipment Box (kPagedMode): pick the exact box slot (or first selectable matching copy).
        std::optional<std::uint32_t> at;
        if (g_buy_req_.box_slot < count) {
            const std::uint32_t row = rows + g_buy_req_.box_slot * kRowSize;
            if (memory.load16(row + 8u) == 0u && memory.load8(row + 10u) == g_buy_req_.box_type &&
                memory.load16(row + 12u) == g_buy_req_.box_id) {
                at = g_buy_req_.box_slot;
            }
        }
        if (!at) {
            for (std::uint32_t i = 0; i < count; ++i) {
                const std::uint32_t row = rows + i * kRowSize;
                if (memory.load16(row + 8u) == 0u && memory.load8(row + 10u) == g_buy_req_.box_type &&
                    memory.load16(row + 12u) == g_buy_req_.box_id) {
                    at = i;
                    break;
                }
            }
        }
        if (!at) return finish(BuyResult::kRefused);
        return select_row(*at, 0x10000000u | *at);
    }

    // Create list: find the equipment, or ask serve_smithy_extra_row to aim/place it once on the Create list.
    std::optional<std::uint32_t> at;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t row = rows + i * kRowSize;
        if (memory.load8(row + 10u) == g_buy_req_.target_type && memory.load16(row + 12u) == g_buy_req_.target_id) {
            at = i;
            break;
        }
    }
    if (!at) {
        if (!g_buy_extra_sent_) {
            extra_want_.store(kExtraPlace | std::uint64_t{g_buy_req_.target_type} << 32u |
                                  std::uint64_t{g_buy_req_.target_id} << 16u | g_buy_req_.forge_recipe,
                              std::memory_order_release);
            g_buy_extra_sent_ = true;
            g_buy_seek_us_ = now_us;
        }
        return now_us >= g_buy_seek_us_ && now_us - g_buy_seek_us_ >= kBuySeekUs ? finish(BuyResult::kRefused) : 0u;
    }
    return select_row(*at, 0x30000000u | std::uint32_t{g_buy_req_.target_type} << 16u | g_buy_req_.target_id);
}

bool SmithyTree::menu_live(std::uint64_t now_us) const noexcept {
    const std::uint64_t seen = menu_seen_us_.load(std::memory_order_acquire);
    return seen != 0u && now_us >= seen && now_us - seen <= kListHeartbeatUs;
}

bool SmithyTree::shown(std::uint64_t now_us) const noexcept {
    return buying_ || (list_live(now_us) && (open_ || weapon_list_)) || (menu_up_ && menu_live(now_us));
}

std::uint32_t SmithyTree::game_button_clear_mask() const noexcept {
    return (weapon_list_ || menu_up_) && !open_ ? kSelect : 0u;
}

// Create / Improve: holding SELECT takes the highlighted choice as the game's decide button would, and the
// tree opens on the list that comes up. The player's input stays from the game meanwhile.
void SmithyTree::poll_menu(std::uint32_t buttons, std::uint64_t now_us) {
    weapon_list_ = false;
    if ((buttons & kSelect) == 0u || release_guard_ || open_pending_) {
        select_holding_ = false;
        return;
    }
    if (!select_holding_) {
        select_holding_ = true;
        select_hold_start_us_ = now_us;
        return;
    }
    if (now_us - select_hold_start_us_ < kSelectHoldOpenUs) return;
    select_holding_ = false;
    go_through_menu(now_us);
}

const WeaponNode &SmithyTree::node(std::int16_t index) const {
    return catalog_->weapons()[static_cast<std::size_t>(index)];
}

std::optional<SmithyTree::ListRow> SmithyTree::selected_row(const psprecomp::GuestMemory &memory) const noexcept {
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    if (list == 0u || !memory.contains(list, kListSize) || memory.load8(list + kListInfo) != 0u) return std::nullopt;
    const std::uint8_t goods = memory.load8(list + kListGoods);
    if (goods > kGoodsArmor) return std::nullopt;
    const bool armor = goods == kGoodsArmor;
    const bool improve = memory.load8(list + kListAction) != 0u;
    const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
    const std::uint32_t at = memory.load32(list + kListSelected);
    const auto matches = [&](std::uint32_t idx) -> std::optional<ListRow> {
        const std::uint32_t r = rows + idx * kRowSize;
        if (memory.load16(r + 8u) == kRowEmpty) return std::nullopt;
        const ListRow row{memory.load8(r + 10u), memory.load16(r + 12u)};
        if (!armor && SmithyCatalog::node_index(row.type, row.id) != kNoNode) return row;
        if (armor && row.id != 0u && SmithyCatalog::armor_index(row.type, row.id) != kNoNode) return row;
        return std::nullopt;
    };
    if (count > 0u && count <= kMaxRows && memory.contains(rows, count * kRowSize)) {
        if (at < count) {
            if (auto row = matches(at)) return row;
        }
        // Equipment Box (Improve Weapon / Improve Armor): cursor may be on an empty slot or the other gear type.
        if (improve) {
            for (std::uint32_t i = 0; i < count; ++i) {
                if (memory.load16(rows + i * kRowSize + 8u) == 0u) {
                    if (auto row = matches(i)) return row;
                }
            }
        }
    }
    if (improve) return ListRow{armor ? std::uint8_t{1u} : kBlademasterType, 0u};
    return std::nullopt;
}

std::optional<SmithyTree::Pick> SmithyTree::pick() const {
    if (armor_) {
        const std::int16_t at = armor_at();
        if (at == kNoNode) return std::nullopt;
        const ArmorPiece &a = catalog_->armor()[static_cast<std::size_t>(at)];
        return Pick{static_cast<std::uint8_t>(a.part), a.id, a.rarity, a.price, &a.forge, armor_known(at),
                    progress_.owns_armor(at)};
    }
    if (cells_.empty()) return std::nullopt;
    const std::int16_t at = cells_[cursor_].node;
    const WeaponNode &w = node(at);
    return Pick{w.type, w.id, w.rarity, w.price, &w.forge, !names_[cursor_].empty(),
                progress_.owns(static_cast<std::size_t>(at))};
}

const std::string &SmithyTree::pick_name() const {
    static const std::string kNone;
    if (armor_) {
        return armor_rows_.empty() ? kNone : armor_rows_[armor_row_].names[armor_col_];
    }
    return cells_.empty() ? kNone : names_[cursor_];
}

void SmithyTree::poll(psprecomp::GuestMemory &memory, const mhf::psp::ControllerState &input, std::uint64_t now_us,
                      bool enabled) {
    // The right stick also presses the d-pad: here it turns the model instead. The left stick moves like the d-pad,
    // except in model control where it moves the model.
    const std::uint32_t right_stick = input.buttons & ~input.dpad_buttons & (kUp | kDown | kLeft | kRight);
    const std::uint32_t buttons = (input.buttons & ~right_stick) | (view_ == View::kTree ? stick_dirs(input) : 0u);
    const std::uint32_t pressed = buttons & ~prev_buttons_;
    const bool repeat = buttons != 0u && buttons == prev_buttons_ && now_us >= repeat_at_us_;
    if (buttons != prev_buttons_) repeat_at_us_ = now_us + kRepeatDelayUs;
    else if (repeat) repeat_at_us_ = now_us + kRepeatUs;
    prev_buttons_ = buttons;
    if (release_guard_ && input.buttons == 0u) release_guard_ = false;
    if (open_pending_ && (!enabled || now_us >= open_pending_until_us_)) {
        open_pending_ = reopen_back_ = false;
        std::fprintf(stderr, "[smithy-tree] no weapon list came up from the menu\n");
    }
    if (!open_pending_) menu_through_.store(false, std::memory_order_release);

    if (buying_) {
        if (!enabled) buying_ = false;
        else return poll_buy(memory, now_us);
    }
    menu_up_ = enabled && !open_ && menu_live(now_us) && !menu_no_tree_.load(std::memory_order_relaxed);
    if (menu_up_) return poll_menu(buttons, now_us);
    select_holding_ = false;
    if (!enabled || !list_live(now_us)) {
        if (open_) close(memory);
        weapon_list_ = false;
        return;
    }
    if (!open_) {
        const auto row = selected_row(memory);
        weapon_list_ = row.has_value();
        list_armor_ = row && row->type < kArmorParts;
        // SELECT opens the tree (the list never sees it, see game_button_clear_mask), or the list came from the menu.
        if (weapon_list_ && (open_pending_ || (!release_guard_ && (pressed & kSelect) != 0u))) {
            open_pending_ = false;
            menu_through_.store(false, std::memory_order_release);
            const bool from_buy = buy_left_done_;
            buy_left_done_ = false;
            open_ = open(memory, reopen_back_);
            reopen_back_ = false;
            if (!open_) {
                std::fprintf(stderr, "[smithy-tree] could not open: the game's tables were not read\n");
            } else if (from_buy) {
                const auto after = pick();
                if (armor_ && buy_mode_ == CraftMode::kUpgrade) {
                    const auto *owned = after ? progress_.armor_in_box(armor_at()) : nullptr;
                    if (owned && owned->level > buy_armor_level_) {
                        toast("Upgraded " + pick_name() + " to Lv " + std::to_string(owned->level + 1u), now_us);
                    } else {
                        toast("The smithy couldn't upgrade it", now_us);
                    }
                } else if (after && after->owned) {
                    wishlist_.remove({after->type, after->id});
                    toast((buy_mode_ == CraftMode::kUpgrade ? "Upgraded to " : "Forged ") + pick_name(), now_us);
                } else {
                    toast("The smithy couldn't make it", now_us);
                }
            }
            last_poll_us_ = now_us;
        }
        return;
    }

    turn_model(input, now_us);
    if (view_ == View::kConfirm) {
        if (confirm_can_switch_ && (pressed & (kLeft | kRight | kUp | kDown)) != 0u) {
            confirm_mode_ = confirm_mode_ == CraftMode::kForge ? CraftMode::kUpgrade : CraftMode::kForge;
        } else if ((pressed & kCircle) != 0u) {
            buy(memory, now_us);
        } else if ((pressed & (kCross | kSelect)) != 0u) {
            view_ = View::kTree;
        }
        return;
    }
    if (search_open_) return poll_search(pressed, repeat ? buttons : pressed);
    if ((pressed & kCircle) != 0u) return jump(memory, now_us);
    if (view_ == View::kModel) {
        if ((pressed & (kStart | kCross)) != 0u) {
            view_ = View::kTree;
            model_control_.store(false, std::memory_order_relaxed);
        } else if ((pressed & kSelect) != 0u) {
            close(memory);
        } else {
            poll_model_control(input, pressed);
        }
        return;
    }
    if (poll_wish(buttons, pressed, now_us)) return;
    // On the armor screen SELECT switches between blademaster and gunner sets.
    if ((pressed & (armor_ ? kCross : kCross | kSelect)) != 0u) {
        close(memory);
    } else if ((pressed & kStart) != 0u) {
        const auto p = pick();
        if (!model_shown_) return toast(!p || !p->known ? "Not discovered yet" : "No model here", now_us);
        view_ = View::kModel;
        model_control_.store(true, std::memory_order_relaxed);
    } else if (armor_) {
        if ((pressed & (kLTrigger | kRTrigger)) != 0u) {
            const int step = (pressed & kLTrigger) != 0u ? -1 : 1;
            if (armor_search_ != 0u) step_search(step);
            else step_armor_rarity(step);
        } else if ((pressed & kTriangle) != 0u) {
            open_search();
        } else if ((pressed & kSelect) != 0u) {
            armor_gunner_ = !armor_gunner_;
            if (armor_search_ != 0u) rebuild_search_trees();
            show_armor(armor_at());
            if (armor_search_ != 0u && armor_rows_.empty()) {
                armor_search_ = 0u;
                show_armor(kNoNode);
                if (armor_rows_.empty()) step_armor_rarity(1);
                toast("No discovered set with that skill", now_us);
            }
        } else {
            move_armor(repeat ? buttons : pressed);
        }
    } else if ((pressed & kTriangle) != 0u) {
        zoom_ = (zoom_ + 1) % kZoomLevels;
        move(0u); // keeps the cursor in view
    } else if ((pressed & (kLTrigger | kRTrigger)) != 0u) {
        const auto *at = std::find(std::begin(kClassOrder), std::end(kClassOrder), class_);
        const std::ptrdiff_t i = at - std::begin(kClassOrder), n = std::size(kClassOrder);
        const std::ptrdiff_t next = (i + ((pressed & kLTrigger) != 0u ? n - 1 : 1)) % n;
        show_class(memory, kClassOrder[next], kNoNode);
    } else {
        move(repeat ? buttons : pressed);
    }
    preview(memory);
}

// The right stick turns the model; in model control L/R too.
void SmithyTree::turn_model(const mhf::psp::ControllerState &input, std::uint64_t now_us) {
    const double dt = static_cast<double>(std::min<std::uint64_t>(now_us - last_poll_us_, 100'000u)) / 1e6;
    last_poll_us_ = now_us;
    double turn = input.right_stick_x;
    if (view_ == View::kModel) {
        if ((input.buttons & kLTrigger) != 0u) turn -= 1.0;
        if ((input.buttons & kRTrigger) != 0u) turn += 1.0;
    }
    if (std::abs(turn) > 0.15) {
        model_turn_.fetch_add(static_cast<std::int32_t>(std::clamp(turn, -1.0, 1.0) * kTurnPerSecond * dt),
                              std::memory_order_relaxed);
    }
}

// Model control: the d-pad and left stick move the model, Triangle zooms, Square puts it back.
void SmithyTree::poll_model_control(const mhf::psp::ControllerState &input, std::uint32_t pressed) {
    if ((pressed & kTriangle) != 0u) model_zoom_.store(!model_zoom_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if ((pressed & kSquare) != 0u) {
        model_zoom_.store(false, std::memory_order_relaxed);
        model_reset_.store(true, std::memory_order_relaxed);
    }
    const std::uint32_t dpad = input.buttons & input.dpad_buttons;
    model_pan_x_.store(stick_axis(input.lx, (dpad & kLeft) != 0u, (dpad & kRight) != 0u), std::memory_order_relaxed);
    model_pan_y_.store(stick_axis(input.ly, (dpad & kUp) != 0u, (dpad & kDown) != 0u), std::memory_order_relaxed);
}

// The list follows the cursor, so the game shows the equipment's model. Undiscovered equipment stays hidden.
void SmithyTree::preview(psprecomp::GuestMemory &memory) {
    const auto p = pick();
    const std::uint32_t key = preview_key(p);
    if (key == previewed_) return;
    previewed_ = key;
    model_shown_ = false;
    if (!p || !p->known) return;
    if (show_list_row(memory, *p)) {
        model_shown_ = true;
    } else if (extra_row_allowed(memory, *p)) {
        want_extra_row(*p);
        model_shown_ = true;
    }
    if (model_shown_) model_reset_.store(true, std::memory_order_relaxed);
}

void SmithyTree::want_extra_row(const Pick &p) noexcept {
    extra_want_.store(kExtraPlace | std::uint64_t{p.type} << 32u | std::uint64_t{p.id} << 16u | p.forge->index,
                      std::memory_order_release);
}

std::uint32_t SmithyTree::zenny(const psprecomp::GuestMemory &memory) const noexcept {
    constexpr std::uint32_t kZenny = 0x696F0u; // GameSys: u32
    const std::uint32_t game_sys = symbols_.game_sys ? memory.load32(*symbols_.game_sys) : 0u;
    return memory.contains(game_sys + kZenny, 4u) ? memory.load32(game_sys + kZenny) : 0u;
}

bool SmithyTree::open(psprecomp::GuestMemory &memory, bool back) {
    const auto row = selected_row(memory);
    const bool armor = row ? row->type < kArmorParts : armor_;
    back = back && (armor ? buy_armor_ : buy_node_) != kNoNode;
    if (!row && !back) return false;
    if (!catalog_) catalog_ = SmithyCatalog::read(memory, symbols_);
    if (!catalog_) return false;
    auto progress = read_hunter_progress(memory, symbols_, *catalog_);
    if (!progress) return false;
    progress_ = std::move(*progress);
    zenny_shown_ = zenny(memory);
    text_res_ = find_master_text_resource(memory, resource_manager_);
    toast_until_us_ = 0u;
    view_ = View::kTree;
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    if (list == 0u || !memory.contains(list, kListSize)) return false;
    const std::uint8_t cur_mode = memory.load8(list + kListMode);
    const std::uint8_t cur_action = memory.load8(list + kListAction);
    const bool list_changed = !back || cur_mode != list_mode_ || cur_action != list_action_;
    if (!row) { // the list was rebuilt under its highlight: back to its top
        memory.store16(list + kListPage, 0u);
        memory.store16(list + kListTop, 0u);
        memory.store16(list + kListCursor, 0u);
    }
    // Keep the list's spot from before a buy unless the list switched between Create and Improve.
    if (!armor || list_changed) {
        list_mode_ = cur_mode;
        list_action_ = cur_action;
        list_page_ = memory.load16(list + kListPage);
        list_top_ = memory.load16(list + kListTop);
        list_cursor_ = memory.load16(list + kListCursor);
    }
    if (armor && list_changed && cur_action == 0u) {
        list_part_ = type_of_part(memory.load8(list + kListPart) % kArmorParts);
        list_class_ = memory.load8(list + kListClass);
    }
    // The hunter's gender, as the armor list filters it.
    const std::uint32_t owner = memory.load32(list);
    if (memory.contains(owner + kHunterGender, 1u) && memory.load8(owner + kHunterGender) <= 1u) {
        progress_.gender = memory.load8(owner + kHunterGender) == 0u ? kArmorMale : kArmorFemale;
    }
    armor_ = armor;
    if (armor && armor_sets_.empty() && (text_res_ != 0u || text_archive_ != nullptr)) {
        read_armor_names(memory);
        armor_sets_ = group_armor_sets(catalog_->armor(), armor_names_);
        read_skill_names(memory);
    }
    if (armor) {
        const std::int16_t at = row && row->id != 0u ? SmithyCatalog::armor_index(row->type, row->id) : kNoNode;
        if (back) {
            show_armor(buy_armor_);
            armor_scroll_ = buy_scroll_row_;
            move_armor(0u);
        } else {
            show_armor_on(at);
        }
    } else {
        const std::int16_t at = row && row->id != 0u ? SmithyCatalog::node_index(row->type, row->id) : kNoNode;
        const std::int16_t focus = back ? buy_node_ : at;
        const std::uint8_t cls = focus != kNoNode ? node(focus).weapon_class : kClassOrder[0];
        show_class(memory, cls, focus);
        if (back) {
            scroll_col_ = buy_scroll_col_;
            scroll_row_ = buy_scroll_row_;
            move(0u);
        }
    }
    // The list is on the row already, or preview() moves it (Equipment Box mode 4 has no 3D model preview).
    const auto p = pick();
    previewed_ = cur_mode != kPagedMode && row && p && p->type == row->type && p->id == row->id ? preview_key(p) : 0u;
    model_shown_ = previewed_ != 0u;
    model_zoom_.store(false, std::memory_order_relaxed);
    model_turn_.store(0, std::memory_order_relaxed);
    model_control_.store(false, std::memory_order_relaxed);
    model_reset_.store(true, std::memory_order_relaxed);
    model_open_.store(true, std::memory_order_release);
    if (back && !model_shown_) preview(memory);
    return true;
}

// The list goes back to where it was when the tree opened, without the extra row.
void SmithyTree::close(psprecomp::GuestMemory &memory) {
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    const bool valid = memory.contains(list, kListSize);
    const bool create_list = valid && memory.load8(list + kListAction) == 0u;
    if (create_list) {
        extra_want_.store(armor_ ? kExtraRestore | std::uint64_t{list_cursor_} << 32u | std::uint64_t{list_page_} << 16u |
                                       std::uint64_t{list_class_} << 8u | list_part_
                                 : kExtraDrop,
                          std::memory_order_release);
    }
    search_open_ = false;
    armor_search_ = 0u;
    if (valid && memory.load8(list + kListAction) == list_action_ && memory.load8(list + kListMode) == list_mode_) {
        if (list_mode_ == kPagedMode) memory.store16(list + kListTop, list_top_);
        else memory.store16(list + kListPage, list_page_);
        memory.store16(list + kListCursor, list_cursor_);
    }
    open_ = false;
    view_ = View::kTree;
    model_open_.store(false, std::memory_order_release);
    model_control_.store(false, std::memory_order_relaxed);
    release_guard_ = true;
}

void SmithyTree::show_class(const psprecomp::GuestMemory &memory, std::uint8_t weapon_class, std::int16_t focus) {
    class_ = static_cast<std::uint8_t>(weapon_class % kWeaponClasses);
    // The layout never changes: worked out once per class.
    auto &layout = class_cells_[class_];
    if (layout.empty()) layout = catalog_->tree(class_);
    cells_ = layout;
    cell_of_.assign(catalog_->weapons().size(), -1);
    rows_.clear();
    names_.assign(cells_.size(), {});
    ready_.assign(cells_.size(), false);
    cursor_ = 0u;
    max_col_ = 0;
    for (std::size_t i = 0; i < cells_.size(); ++i) {
        const TreeCell &cell = cells_[i];
        cell_of_[static_cast<std::size_t>(cell.node)] = static_cast<std::int32_t>(i);
        if (cell.row >= rows_.size()) rows_.resize(cell.row + 1u);
        rows_[cell.row].push_back(i);
        if (cell.node == focus) cursor_ = i;
        max_col_ = std::max(max_col_, static_cast<int>(cell.column));
        if (!catalog_->known(cell.node, progress_)) continue;
        const WeaponNode &w = node(cell.node);
        names_[i] = weapon_name(memory, w);
        // Can be made now via Forge or Upgrade (with enough zenny and materials).
        const bool has_upgrade_mat =
            std::any_of(w.upgrade.begin(), w.upgrade.end(), [](const Material &m) { return m.item != 0u; });
        const bool forge_ready =
            !progress_.box_full && w.forge.exists && SmithyCatalog::forge_status(w.forge, progress_) == ForgeStatus::kReady;
        const bool upgrade_ready = w.parent != kNoNode && progress_.weapon_box_slot(w.parent) != kNoBoxSlot &&
                                   has_upgrade_mat && SmithyCatalog::materials_in_hand(w.upgrade, progress_);
        ready_[i] = zenny_shown_ >= w.price && (forge_ready || upgrade_ready);
    }
    scroll_col_ = scroll_row_ = 0;
    move(0u); // brings the cursor into view
}

// Left goes to the weapon this one upgrades from and right to its upgrade nearest this row; up and down to the nearest
// weapon above or below. Where a line ends, left and right go to the nearest weapon that way.
void SmithyTree::move(std::uint32_t buttons) {
    if (cells_.empty()) return;
    const TreeCell here = cells_[cursor_];
    const WeaponNode &w = node(here.node);
    // The nearest cell that way: rows cost `row_cost`, columns `col_cost`.
    const auto nearest = [&](auto in_direction, int row_cost, int col_cost) {
        std::int32_t best = -1;
        int best_cost = std::numeric_limits<int>::max();
        for (std::size_t i = 0; i < cells_.size(); ++i) {
            const TreeCell &c = cells_[i];
            if (!in_direction(c)) continue;
            const int cost = std::abs(static_cast<int>(c.row) - static_cast<int>(here.row)) * row_cost +
                             std::abs(c.column - here.column) * col_cost;
            if (cost < best_cost) {
                best_cost = cost;
                best = static_cast<std::int32_t>(i);
            }
        }
        return best;
    };
    std::int32_t to = -1;
    // Up and down stay in the column (the next weapon at the same upgrade step), else the closest row, else any.
    const auto vertical = [&](bool up) {
        const auto ahead = [&](const TreeCell &c) { return up ? c.row < here.row : c.row > here.row; };
        std::int32_t to = nearest([&](const TreeCell &c) { return ahead(c) && c.column == here.column; }, 1, 0);
        if (to < 0) to = nearest(ahead, 8, 12);
        return to;
    };
    if ((buttons & kUp) != 0u) {
        to = vertical(true);
    } else if ((buttons & kDown) != 0u) {
        to = vertical(false);
    } else if ((buttons & kLeft) != 0u) {
        if (w.parent != kNoNode) to = cell_of_[static_cast<std::size_t>(w.parent)];
        if (to < 0) to = nearest([&](const TreeCell &c) { return c.column < here.column; }, 3, 2);
    } else if ((buttons & kRight) != 0u) {
        int best_rows = std::numeric_limits<int>::max();
        for (const std::int16_t child : w.children) {
            const std::int32_t c = cell_of_[static_cast<std::size_t>(child)];
            if (c < 0) continue;
            const int rows = std::abs(static_cast<int>(cells_[static_cast<std::size_t>(c)].row) - static_cast<int>(here.row));
            if (rows < best_rows) {
                best_rows = rows;
                to = c;
            }
        }
        if (to < 0) to = nearest([&](const TreeCell &c) { return c.column > here.column; }, 3, 2);
    }
    if (to >= 0) cursor_ = static_cast<std::size_t>(to);
    const ZoomLevel &z = kZooms[zoom_];
    const int cols = visible(kTreeW, z.cell_w, z.col_pitch), rows = visible(kTreeH, z.cell_h, z.row_pitch);
    const TreeCell &at = cells_[cursor_];
    // One cell of context around the cursor where there is room.
    const int mc = cols >= 3 ? 1 : 0, mr = rows >= 3 ? 1 : 0;
    scroll_col_ = std::max(0, std::clamp(scroll_col_, at.column - cols + 1 + mc, static_cast<int>(at.column) - mc));
    scroll_row_ = std::max(0, std::clamp(scroll_row_, static_cast<int>(at.row) - rows + 1 + mr, static_cast<int>(at.row) - mr));
}

void SmithyTree::toast(std::string text, std::uint64_t now_us) {
    toast_ = std::move(text);
    toast_until_us_ = now_us + kToastUs;
    ++toast_seq_;
}

std::optional<std::uint32_t> SmithyTree::list_row_of(const psprecomp::GuestMemory &memory, std::uint8_t type,
                                                     std::uint16_t id) const noexcept {
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    if (!memory.contains(list, kListSize) || memory.load8(list + kListMode) == kPagedMode) return std::nullopt;
    const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
    if (count > kMaxRows || !memory.contains(rows, count * kRowSize)) return std::nullopt;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t row = rows + i * kRowSize;
        if (memory.load8(row + 10u) == type && memory.load16(row + 12u) == id) return i;
    }
    return std::nullopt;
}

// Highlights the row in the game's list (the game then updates kListSelected and reloads its model and materials).
bool SmithyTree::show_list_row(psprecomp::GuestMemory &memory, const Pick &p) {
    const auto row = list_row_of(memory, p.type, p.id);
    if (!row) return false;
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    memory.store16(list + kListPage, static_cast<std::uint16_t>(*row / kRowsPerPage));
    memory.store16(list + kListCursor, static_cast<std::uint16_t>(*row % kRowsPerPage));
    return true;
}

const std::string &SmithyTree::wish_name(const psprecomp::GuestMemory &memory, const Wish &wish) {
    if (wish.type >= kArmorParts) return weapon_name(memory, node(SmithyCatalog::node_index(wish.type, wish.id)));
    if (armor_names_.empty()) read_armor_names(memory);
    return armor_name(SmithyCatalog::armor_index(wish.type, wish.id));
}

void SmithyTree::watch_wishes(const psprecomp::GuestMemory &memory, WishWatch where, std::uint64_t now_us) {
    if (where == WishWatch::kElsewhere) return;
    if (where == WishWatch::kQuest) {
        quested_ = true;
        settling_ = false;
    } else if (quested_ && !settling_) {
        settling_ = true; // back from a quest: check once the town is up
        wish_check_us_ = now_us + kWishSettleUs;
    }
    if (now_us < wish_check_us_ || wishlist_.wishes().empty()) return;
    wish_check_us_ = now_us + kWishCheckUs;
    if (!catalog_) catalog_ = SmithyCatalog::read(memory, symbols_);
    if (!catalog_) return;
    const auto progress = read_hunter_progress(memory, symbols_, *catalog_);
    if (!progress) return;
    const std::vector<Wish> &wishes = wishlist_.wishes();
    std::vector<bool> ready(wishes.size());
    for (std::size_t i = 0; i < wishes.size(); ++i) ready[i] = wish_ready(*catalog_, wishes[i], wishes, *progress);
    // Back in town after a quest: every wish that can be made. Otherwise those that just came together (the first
    // check, or one after the list changed, only notes what is ready already).
    const bool returned = where == WishWatch::kTown && quested_;
    const bool compare = wish_ready_.size() == ready.size() && wish_ready_version_ == wishlist_.version();
    std::size_t first = ready.size(), count = 0;
    for (std::size_t i = 0; i < ready.size(); ++i) {
        if (!ready[i] || (!returned && (!compare || wish_ready_[i]))) continue;
        if (count++ == 0u) first = i;
    }
    if (count != 0u) {
        text_res_ = find_master_text_resource(memory, resource_manager_);
        notice_ = wish_name(memory, wishes[first]);
        if (count > 1u) notice_ += " and " + std::to_string(count - 1u) + " more";
        notice_ += returned ? " can be made at the smithy" : " can be made";
        notice_until_us_ = now_us + (returned ? kWishReturnNoticeUs : kWishNoticeUs);
    }
    if (returned) quested_ = settling_ = false;
    wish_ready_ = std::move(ready);
    wish_ready_version_ = wishlist_.version();
}

void SmithyTree::render_wish_notice(mhf::overlay::Painter &painter) const {
    const std::string &text = notice_;
    const float tw = painter.measure(text, 7.6f, true);
    const float w = tw + 62.0f, x = (480.0f - w) * 0.5f, y = 34.0f;
    draw_mh_window(painter, x, y, w, 20.0f, 0.9f);
    painter.text(x + 9.0f, y + 13.5f, "Wishlist", 7.0f, kMhHeaderYellow, 1.0f, true);
    painter.text(x + 53.0f, y + 13.5f, text, 7.6f, kMhOkText, 1.0f, true);
}

WishView SmithyTree::wishlist_view(const psprecomp::GuestMemory &memory) {
    WishView view;
    if (wishlist_.wishes().empty()) return view;
    if (!catalog_) catalog_ = SmithyCatalog::read(memory, symbols_);
    if (!catalog_) return view;
    const auto progress = read_hunter_progress(memory, symbols_, *catalog_);
    if (!progress) return view;
    text_res_ = find_master_text_resource(memory, resource_manager_);
    const std::vector<Wish> &wishes = wishlist_.wishes();
    for (const Wish &w : wishes) {
        WishView::Entry e{w, {}, 0u, false};
        if (w.type < kArmorParts) {
            const std::int16_t piece = SmithyCatalog::armor_index(w.type, w.id);
            if (static_cast<std::size_t>(piece) >= catalog_->armor().size()) continue;
            e.rarity = catalog_->armor()[static_cast<std::size_t>(piece)].rarity;
        } else {
            e.rarity = node(SmithyCatalog::node_index(w.type, w.id)).rarity;
        }
        e.name = wish_name(memory, w);
        e.ready = wish_ready(*catalog_, w, wishes, *progress);
        view.entries.push_back(std::move(e));
    }
    view.needs = wish_needs(*catalog_, wishes, *progress);
    return view;
}

bool SmithyTree::poll_wish(std::uint32_t buttons, std::uint32_t pressed, std::uint64_t now_us) {
    if ((buttons & kSquare) != 0u) {
        if ((pressed & kSquare) != 0u) {
            square_since_us_ = now_us;
            square_held_ = false;
        } else if (square_since_us_ != 0u && !square_held_ && now_us - square_since_us_ >= kWishHoldUs) {
            square_held_ = true;
            wish_many(now_us);
        }
        return square_since_us_ != 0u;
    }
    if (square_since_us_ == 0u) return false;
    if (!square_held_) wish_one(now_us);
    square_since_us_ = 0u;
    return true;
}

void SmithyTree::wish_one(std::uint64_t now_us) {
    const auto p = pick();
    if (!p || !p->known) return toast("Not discovered yet", now_us);
    toast(wishlist_.toggle({p->type, p->id}) ? "On the wishlist: " + pick_name() : "Off the wishlist: " + pick_name(),
          now_us);
}

void SmithyTree::wish_many(std::uint64_t now_us) {
    std::vector<Wish> wishes;
    if (armor_) {
        if (armor_rows_.empty()) return;
        for (const std::int16_t piece : armor_sets_[armor_rows_[armor_row_].set].pieces) {
            if (piece == kNoNode || !armor_known(piece)) continue;
            const ArmorPiece &a = catalog_->armor()[static_cast<std::size_t>(piece)];
            wishes.push_back({static_cast<std::uint8_t>(a.part), a.id});
        }
    } else if (!cells_.empty()) {
        const std::int16_t at = cells_[cursor_].node;
        const WeaponNode &n = node(at);
        if (progress_.owns(static_cast<std::size_t>(at))) return toast("Already owned", now_us);
        // The weapons before it the hunter doesn't own, as far back as they are discovered.
        for (const Wish &w : wish_line(*catalog_, {n.type, n.id}, progress_)) {
            if (catalog_->known(SmithyCatalog::node_index(w.type, w.id), progress_)) wishes.push_back(w);
        }
    }
    if (wishes.empty()) return toast("Not discovered yet", now_us);
    wishlist_.add(wishes);
    toast(std::string(armor_ ? "Set" : "Line") + " on the wishlist (" + std::to_string(wishes.size()) + ")", now_us);
}

SmithyTree::CraftOptions SmithyTree::craft_options(const Pick &p) const {
    CraftOptions opts;
    opts.can_forge = p.forge->exists && (p.forge->show != kForgeShowGRank || progress_.g_rank);
    if (armor_) {
        const std::int16_t at = armor_at();
        if (const auto *owned = progress_.armor_in_box(at)) {
            if (auto up = catalog_->armor_next_upgrade(at, owned->level, progress_.g_rank)) {
                opts.can_upgrade = true;
                opts.armor_upgrade = up;
                opts.box_slot = owned->box_slot;
                opts.box_item = {p.type, p.id};
            }
        }
        return opts;
    }
    if (cells_.empty()) return opts;
    const WeaponNode &w = node(cells_[cursor_].node);
    const bool has_upgrade_mat =
        std::any_of(w.upgrade.begin(), w.upgrade.end(), [](const Material &m) { return m.item != 0u; });
    if (w.parent != kNoNode && has_upgrade_mat) {
        const std::uint16_t slot = progress_.weapon_box_slot(w.parent);
        if (slot != kNoBoxSlot) {
            const WeaponNode &from = node(w.parent);
            opts.can_upgrade = true;
            opts.box_slot = slot;
            opts.box_item = {from.type, from.id};
        }
    }
    return opts;
}

// Circle: opens the tree's confirm dialog for forging, upgrading, or choosing between both when both are available.
void SmithyTree::jump(psprecomp::GuestMemory &memory, std::uint64_t now_us) {
    const auto p = pick();
    if (!p) return;
    if (!p->known) return toast("Not discovered yet", now_us);
    const CraftOptions opts = craft_options(*p);
    if (!opts.can_forge && !opts.can_upgrade) {
        if (armor_) {
            const std::int16_t at = armor_at();
            if (progress_.armor_in_box(at) != nullptr) {
                const bool more_in_g = !progress_.g_rank &&
                                       catalog_->armor_max_level(at, true) > catalog_->armor_max_level(at, false);
                return toast(more_in_g ? "Max level (more in G rank)" : "Already at max level", now_us);
            }
            if (p->forge->exists && p->forge->show == kForgeShowGRank && !progress_.g_rank) {
                return toast("Can be forged in G rank", now_us);
            }
            return toast("Not made at the smithy", now_us);
        }
        const WeaponNode &w = node(cells_[cursor_].node);
        if (w.parent != kNoNode) {
            const WeaponNode &from = node(w.parent);
            const std::string parent_name =
                catalog_->known(w.parent, progress_) ? weapon_name(memory, from) : "the previous weapon";
            return toast("Needs " + parent_name + " in your box to upgrade", now_us);
        }
        if (p->forge->exists && p->forge->show == kForgeShowGRank && !progress_.g_rank) {
            return toast("Can be forged in G rank", now_us);
        }
        return toast("Not made at the smithy", now_us);
    }

    confirm_can_switch_ = opts.can_forge && opts.can_upgrade;
    if (confirm_can_switch_) {
        if (armor_) {
            confirm_mode_ = CraftMode::kUpgrade; // already owned & upgradable: default to upgrading it
        } else {
            const BuyCheck up = buy_check(memory, *p, CraftMode::kUpgrade, opts);
            const BuyCheck fg = buy_check(memory, *p, CraftMode::kForge, opts);
            const bool up_ok = up.materials && up.zenny >= up.cost;
            const bool fg_ok = fg.materials && fg.zenny >= fg.cost && !progress_.box_full;
            if (up_ok != fg_ok) confirm_mode_ = up_ok ? CraftMode::kUpgrade : CraftMode::kForge;
            else confirm_mode_ = CraftMode::kUpgrade;
        }
    } else {
        confirm_mode_ = opts.can_upgrade ? CraftMode::kUpgrade : CraftMode::kForge;
    }
    model_control_.store(false, std::memory_order_relaxed);
    model_pan_x_.store(0, std::memory_order_relaxed);
    model_pan_y_.store(0, std::memory_order_relaxed);
    view_ = View::kConfirm;
}

SmithyTree::BuyCheck SmithyTree::buy_check(const psprecomp::GuestMemory &memory, const Pick &p, CraftMode mode,
                                           const CraftOptions &opts) const {
    BuyCheck c;
    c.zenny = zenny(memory);
    if (mode == CraftMode::kUpgrade) {
        if (armor_) {
            if (opts.armor_upgrade) {
                c.cost = opts.armor_upgrade->cost;
                c.materials = progress_.count(opts.armor_upgrade->sphere.item) >= opts.armor_upgrade->sphere.count;
            }
        } else {
            c.cost = p.price;
            c.materials = SmithyCatalog::materials_in_hand(node(cells_[cursor_].node).upgrade, progress_);
        }
    } else {
        c.cost = p.price;
        c.materials = SmithyCatalog::forge_status(*p.forge, progress_) == ForgeStatus::kReady;
    }
    return c;
}

// Yes on the tree's question: the game thread drives the game's own buy (buy_frame); the tree stays up.
void SmithyTree::buy(psprecomp::GuestMemory &memory, std::uint64_t now_us) {
    const auto p = pick();
    if (!p) return;
    const CraftOptions opts = craft_options(*p);
    const bool want_improve = confirm_mode_ == CraftMode::kUpgrade;
    if (want_improve ? !opts.can_upgrade : !opts.can_forge) return;
    const BuyCheck c = buy_check(memory, *p, confirm_mode_, opts);
    if (!c.materials) return toast(armor_ && want_improve ? "Not enough Armor Spheres" : "Not enough materials", now_us);
    if (c.zenny < c.cost) return toast("Not enough zenny", now_us);
    if (!want_improve && progress_.box_full) return toast("Equipment box is full", now_us);

    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    const bool on_create = memory.contains(list, kListSize) && memory.load8(list + kListAction) == 0u;
    if (!want_improve && on_create && !list_row_of(memory, p->type, p->id)) want_extra_row(*p);

    BuyRequest req;
    req.want_improve = want_improve;
    req.is_armor = armor_;
    req.return_to_create = on_create && want_improve; // return to Create so 3D previews stay active
    req.target_type = p->type;
    req.target_id = p->id;
    req.forge_recipe = p->forge->exists ? p->forge->index : 0u;
    req.box_type = want_improve ? opts.box_item.type : p->type;
    req.box_id = want_improve ? opts.box_item.id : p->id;
    req.box_slot = want_improve ? opts.box_slot : kNoBoxSlot;

    buy_mode_ = confirm_mode_;
    buy_zenny_before_ = c.zenny;
    if (armor_) {
        const auto *owned = progress_.armor_in_box(armor_at());
        buy_armor_level_ = owned ? owned->level : 0u;
    }

    buy_seq_ = (buy_seq_ % 0x7FFFFFFFu) + 1u;
    buy_req_ = req;
    buy_result_.store(0u, std::memory_order_release);
    buy_want_.store(buy_seq_, std::memory_order_release);
    buying_ = true;
    view_ = View::kTree;
    if (armor_) {
        buy_armor_ = armor_at();
        buy_scroll_row_ = armor_scroll_;
    } else {
        buy_node_ = cells_[cursor_].node;
        buy_scroll_col_ = scroll_col_;
        buy_scroll_row_ = scroll_row_;
    }
    buy_since_us_ = now_us;
}

void SmithyTree::poll_buy(psprecomp::GuestMemory &memory, std::uint64_t now_us) {
    auto result = static_cast<BuyResult>(buy_result_.load(std::memory_order_acquire));
    if (result == BuyResult::kRunning) {
        if (now_us - buy_since_us_ < kBuyGiveUpUs) return;
        buy_want_.store(0u, std::memory_order_release);
        result = BuyResult::kRefused;
    }
    buying_ = false;
    buy_result_.store(0u, std::memory_order_release);
    if (result == BuyResult::kLeft) { // the game went back to its menus: through them again, as a SELECT hold does
        open_ = false;
        model_open_.store(false, std::memory_order_release);
        reopen_back_ = true;
        buy_left_done_ = true;
        return go_through_menu(now_us);
    }
    open_ = list_live(now_us) && open(memory, true);
    if (!open_) {
        model_open_.store(false, std::memory_order_release);
        release_guard_ = true;
        return;
    }
    last_poll_us_ = now_us;
    const auto after = pick();
    if (result == BuyResult::kDone && armor_ && buy_mode_ == CraftMode::kUpgrade) {
        const auto *owned = after ? progress_.armor_in_box(armor_at()) : nullptr;
        if (owned && owned->level > buy_armor_level_) {
            toast("Upgraded " + pick_name() + " to Lv " + std::to_string(owned->level + 1u), now_us);
        } else {
            toast("The smithy couldn't upgrade it", now_us);
        }
        return;
    }
    if (result == BuyResult::kDone && after && after->owned) {
        wishlist_.remove({after->type, after->id});
        toast((buy_mode_ == CraftMode::kUpgrade ? "Upgraded to " : "Forged ") + pick_name(), now_us);
    } else {
        toast("The smithy couldn't make it", now_us);
    }
}

// Discovered equipment only, on a forge (Create) list, and the G rank ones from G rank on.
bool SmithyTree::extra_row_allowed(const psprecomp::GuestMemory &memory, const Pick &p) const noexcept {
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    const bool create_list =
        memory.contains(list, kListSize) && memory.load8(list + kListAction) == 0u && memory.load8(list + kListMode) != kPagedMode;
    return weapon_list_ && create_list && p.known && p.forge->exists &&
           (p.forge->show != kForgeShowGRank || progress_.g_rank);
}

// Names are read from the game's text once, then kept.
const std::string &SmithyTree::weapon_name(const psprecomp::GuestMemory &memory, const WeaponNode &w) {
    const std::int16_t at = SmithyCatalog::node_index(w.type, w.id);
    static const std::string kNone;
    if (at == kNoNode) return kNone;
    weapon_names_.resize(catalog_->weapons().size());
    std::string &name = weapon_names_[static_cast<std::size_t>(at)];
    if (name.empty()) name = game_text(memory, text_group(w.type), w.id).value_or("Weapon " + std::to_string(w.id));
    return name;
}

const std::string &SmithyTree::item_name(const psprecomp::GuestMemory &memory, std::uint16_t item) {
    if (item >= item_names_.size()) item_names_.resize(item + 1u);
    std::string &name = item_names_[item];
    if (name.empty()) name = game_text(memory, kGroupItems, item).value_or("Item " + std::to_string(item));
    return name;
}

// The SELECT hold on the menu, 0-16.
std::uint64_t SmithyTree::hold_steps(std::uint64_t now_us) const noexcept {
    if (!select_holding_ || now_us < select_hold_start_us_) return 0u;
    return std::min<std::uint64_t>((now_us - select_hold_start_us_) * 16u / kSelectHoldOpenUs, 16u);
}

std::uint64_t SmithyTree::ui_key(std::uint64_t now_us) const noexcept {
    const bool toasting = now_us < toast_until_us_;
    const auto bit = [](bool b, unsigned at) { return static_cast<std::uint64_t>(b) << at; };
    // The armor screen packs its tab, cursor and scroll where the tree keeps its own.
    // With the skill search: the searched tree and the search list's cursor and scroll while it is up.
    const std::uint64_t tab = armor_ ? armor_rarity_ : class_;
    const std::uint64_t cursor = !armor_ ? cursor_ : search_open_ ? search_cursor_ : armor_row_ * kArmorParts + armor_col_;
    const std::uint64_t col = armor_ ? (armor_search_ & 0x7Fu) | (armor_gunner_ ? 0x80u : 0u)
                                     : static_cast<std::uint64_t>(scroll_col_);
    const std::uint64_t row = static_cast<std::uint64_t>(!armor_ ? scroll_row_ : search_open_ ? search_scroll_ : armor_scroll_);
    const std::uint64_t zoom = armor_ ? (search_open_ ? 1u : 0u) : static_cast<std::uint64_t>(zoom_ & 3);
    const bool prompt_armor = open_ ? armor_ : (menu_up_ ? menu_armor_.load(std::memory_order_relaxed) : list_armor_);
    const std::uint64_t key = bit(open_, 63u) | bit(toasting, 62u) | bit(view_ == View::kModel, 61u) | bit(model_shown_, 60u) |
           bit(model_zoom_.load(std::memory_order_relaxed), 59u) | (zoom << 56u) |
           ((tab & 0xFu) << 48u) | ((cursor & 0xFFFFu) << 32u) | ((col & 0xFFu) << 24u) | ((row & 0xFFFFu) << 8u) |
           bit(menu_up_, 7u) | bit(view_ == View::kConfirm, 6u) | bit(buying_, 5u) | bit(prompt_armor, 4u) | hold_steps(now_us);
    // Mixed in: only a change matters, and the wishlist/toast/confirm-mode can change in place.
    return key ^ (std::uint64_t{wishlist_.version()} * 0x9E3779B97F4A7C15ull) ^
           (toasting ? std::uint64_t{toast_seq_} * 0xBF58476D1CE4E5B9ull : 0u) ^
           (view_ == View::kConfirm && confirm_mode_ == CraftMode::kUpgrade ? 0xD1B54A32D192ED03ull : 0u);
}

void SmithyTree::render(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint64_t now_us) {
    if (!open_) {
        // The prompt, top right: hold on the menu (the ribbon fills), press on the list.
        constexpr float x = 352.0f, y = 6.0f, w = 120.0f, h = 14.0f;
        draw_mh_ribbon(painter, x, y, w, h, static_cast<float>(hold_steps(now_us)) / 16.0f);
        draw_ps_button(painter, x + 4.0f, y + 2.5f, 26.0f, 9.0f, "SELECT", kMhWhite, false);
        const bool armor = menu_up_ ? menu_armor_.load(std::memory_order_relaxed) : list_armor_;
        const char *what = armor ? (menu_up_ ? "Hold: Armor Sets" : "Armor Sets")
                                 : (menu_up_ ? "Hold: Weapon Tree" : "Weapon Tree");
        painter.text(x + 34.0f, y + 10.0f, what, 7.0f, kMhWhite, 0.95f, false);
        return;
    }
    // Everything but the model box: the edges beside it, the two windows and the help bar.
    painter.rect(0.0f, kHoleY - 1.0f, kHoleX - 1.0f, kHoleH + 2.0f, kMhPanelBg, 0.96f);
    painter.rect(kHoleX + kHoleW + 1.0f, kHoleY - 1.0f, kRightX - kHoleX - kHoleW - 1.0f, kHoleH + 2.0f, kMhPanelBg, 0.96f);
    painter.rect(0.0f, 255.0f, 480.0f, 17.0f, kMhPanelBg, 0.96f);
    draw_mh_window(painter, kInfoX, kInfoY, kInfoW, kInfoH, 0.94f);
    draw_mh_window(painter, kRightX, kRightY, kRightW, kRightH, 0.94f);

    // The header: the class, or the armor tab.
    draw_mh_ribbon(painter, kRightX + 6.0f, kRightY + 6.0f, kRightW - 12.0f, 16.0f);
    draw_ps_button(painter, kRightX + 196.0f, kRightY + 8.5f, 14.0f, 10.0f, "L", kMhWhite, false);
    draw_ps_button(painter, kRightX + 213.0f, kRightY + 8.5f, 14.0f, 10.0f, "R", kMhWhite, false);
    if (armor_) {
        draw_armor(painter);
        draw_armor_info(painter);
    } else {
        if (icons_.weapon_classes[class_].valid()) {
            draw_tinted_icon(painter, kRightX + 10.0f, kRightY + 6.5f, 15.0f, icons_.weapon_classes[class_], kMhWhite);
        }
        painter.text(kRightX + 29.0f, kRightY + 18.0f, kClassNames[class_], 8.4f, kMhHeaderYellow, 1.0f, true);
        painter.text(kRightX + 132.0f, kRightY + 17.5f, "Forge / Upgrade", 6.8f, kMhWhite, 0.95f, true);
        draw_tree(painter);
        draw_info(painter);
    }
    if (armor_) {
        // The piece's forge materials and next armor-sphere upgrade (when owned), plus the set's skill points.
        const std::int16_t at = armor_at();
        if (at != kNoNode && armor_known(at)) {
            const auto &piece = catalog_->armor()[static_cast<std::size_t>(at)];
            float mat_y = kMatY;
            if (piece.forge.exists && SmithyCatalog::forge_status(piece.forge, progress_) != ForgeStatus::kHidden) {
                mat_y = draw_materials(painter, memory, "Forge", piece.forge.materials, kTreeX, mat_y, 108.0f) + 2.0f;
            }
            draw_armor_upgrade(painter, memory, at, kTreeX, mat_y, 108.0f);
        }
        draw_set_skills(painter, kTreeX + 114.0f, kMatY, 110.0f);
    } else if (!cells_.empty() && !names_[cursor_].empty()) {
        const WeaponNode &n = node(cells_[cursor_].node);
        if (n.forge.exists && catalog_->forge_status(n.forge, progress_) != ForgeStatus::kHidden) {
            draw_materials(painter, memory, "Forge", n.forge.materials, kTreeX, kMatY, 108.0f);
        }
        if (n.parent != kNoNode) {
            constexpr float x = kTreeX + 114.0f, w = 110.0f;
            const float y = draw_materials(painter, memory, "Upgrade", n.upgrade, x, kMatY, w) + 9.0f;
            const std::string from = catalog_->known(n.parent, progress_) ? weapon_name(memory, node(n.parent)) : "????";
            painter.text(x + 4.0f, y, fit_text(painter, "from " + from, 6.6f, w - 6.0f), 6.6f, kMhDimText, 0.95f);
        }
    }

    // The model's frame: green while the stick moves it. Without a model, why.
    const bool control = view_ == View::kModel;
    draw_rect_border(painter, kHoleX - 1.0f, kHoleY - 1.0f, kHoleW + 2.0f, kHoleH + 2.0f, control ? 1.6f : 1.2f,
                     control ? kMhArrowGreen : kMhBrassLight, 0.95f);
    if (!model_shown_) {
        painter.rect(kHoleX, kHoleY, kHoleW, kHoleH, kMhPanelBg, 0.96f);
        const auto p = pick();
        const std::uint32_t list = list_.load(std::memory_order_relaxed);
        const bool on_improve =
            memory.contains(list, kListSize) && (memory.load8(list + kListAction) != 0u || memory.load8(list + kListMode) == kPagedMode);
        const char *why = !p ? "" : !p->known ? "????"
                          : on_improve ? "Open from Create list to preview 3D models."
                          : !p->forge->exists
                              ? (armor_ ? "Not made at the smithy." : "Made by upgrading: no model on this list.")
                          : (p->forge->show == kForgeShowGRank && !progress_.g_rank) ? "Forged from G rank on."
                              : "Not on the forge list yet.";
        const float tw = painter.measure(why, 6.8f);
        painter.text(kHoleX + (kHoleW - tw) * 0.5f, kHoleY + kHoleH * 0.5f, why, 6.8f, kMhDimText, 0.95f);
    }
    if (buying_) { // the game's question and messages show in the model box: the tree covers them
        painter.rect(kHoleX, kHoleY, kHoleW, kHoleH, kMhPanelBg, 1.0f);
        const char *what = buy_mode_ == CraftMode::kUpgrade ? "Upgrading..." : "Forging...";
        const float tw = painter.measure(what, 8.0f, true);
        painter.text(kHoleX + (kHoleW - tw) * 0.5f, kHoleY + kHoleH * 0.5f, what, 8.0f, kMhHeaderYellow, 1.0f, true);
    }
    draw_help(painter, kHelpY);
    if (view_ == View::kConfirm) draw_confirm(painter, memory);

    if (now_us < toast_until_us_) {
        const float tw = painter.measure(toast_, 7.0f) + 12.0f;
        const float tx = kRightX + kRightW - tw - 8.0f, ty = kTreeY + kTreeH - 14.0f;
        painter.rrect(tx, ty, tw, 12.0f, 2.0f, kMhErrBg, 0.95f);
        painter.text(tx + 6.0f, ty + 9.0f, toast_, 7.0f, kMhErrText, 1.0f);
    }
}

void SmithyTree::draw_help(mhf::overlay::Painter &painter, float y) {
    float x = 8.0f;
    const auto hint = [&](const char *key, float kw, Color fg, bool round, const char *action) {
        draw_ps_button(painter, x, y + 1.0f, kw, 10.0f, key, fg, round);
        x += kw + 3.0f;
        x += painter.text(x, y + 9.5f, action, 6.6f, kMhWhite, 0.95f) + 7.0f;
    };
    if (view_ == View::kConfirm || buying_) {
        if (buying_) return;
        if (confirm_can_switch_) hint("◄►", 16.0f, kMhWhite, false, "Forge / Upgrade");
        hint("O", 10.0f, kBtnCircle, true, confirm_mode_ == CraftMode::kUpgrade ? "Upgrade" : "Forge");
        hint("X", 10.0f, kBtnCross, true, "Cancel");
        return;
    }
    if (view_ == View::kModel) {
        hint("Stick", 22.0f, kMhWhite, false, "Move");
        hint("L/R", 18.0f, kMhWhite, false, "Turn");
        hint("△", 10.0f, kBtnTriangle, true, "Zoom");
        hint("□", 10.0f, kBtnSquare, true, "Reset");
        hint("START", 24.0f, kMhWhite, false, "Done");
    } else if (armor_ && search_open_) {
        hint("O", 10.0f, kBtnCircle, true, "Search");
        hint("L/R", 18.0f, kMhWhite, false, "Page");
        hint("X", 10.0f, kBtnCross, true, "Cancel");
        return;
    } else if (armor_) {
        hint("L/R", 18.0f, kMhWhite, false, armor_search_ != 0u ? "Skill" : "Rarity");
        hint("△", 10.0f, kBtnTriangle, true, "Skills");
        hint("□", 10.0f, kBtnSquare, true, "Wish");
        hint("SELECT", 30.0f, kMhWhite, false, armor_gunner_ ? "Blademaster" : "Gunner");
        hint("START", 24.0f, kMhWhite, false, "Move model");
    } else {
        hint("L/R", 18.0f, kMhWhite, false, "Class");
        hint("△", 10.0f, kBtnTriangle, true, "Zoom");
        hint("□", 10.0f, kBtnSquare, true, "Wish");
        hint("R-Stick", 28.0f, kMhWhite, false, "Turn");
        hint("START", 24.0f, kMhWhite, false, "Move model");
    }
    const char *circle_label = "Forge";
    if (const auto p = pick(); p && p->known) {
        const CraftOptions opts = craft_options(*p);
        if (opts.can_forge && opts.can_upgrade) circle_label = "Forge/Upgr";
        else if (opts.can_upgrade) circle_label = "Upgrade";
    }
    hint("O", 10.0f, kBtnCircle, true, circle_label);
    hint("X", 10.0f, kBtnCross, true, "Back");
}

void SmithyTree::draw_tree(mhf::overlay::Painter &painter) {
    painter.rect(kTreeX - 2.0f, kTreeY - 2.0f, kTreeW + 4.0f, kTreeH + 4.0f, kMhCellBg, 0.55f);
    if (cells_.empty()) {
        painter.text(kTreeX + 8.0f, kTreeY + 16.0f, "No weapons", 8.0f, kMhDimText, 0.9f);
        return;
    }
    const ZoomLevel &z = kZooms[zoom_];
    const int cols = visible(kTreeW, z.cell_w, z.col_pitch), rows = visible(kTreeH, z.cell_h, z.row_pitch);
    const auto cell_x = [&](const TreeCell &c) { return kTreeX + static_cast<float>(c.column - scroll_col_) * z.col_pitch; };
    const auto cell_y = [&](const TreeCell &c) {
        return kTreeY + static_cast<float>(static_cast<int>(c.row) - scroll_row_) * z.row_pitch;
    };
    const auto in_view = [&](const TreeCell &c) {
        return c.column >= scroll_col_ && c.column < scroll_col_ + cols && static_cast<int>(c.row) >= scroll_row_ &&
               static_cast<int>(c.row) < scroll_row_ + rows;
    };
    painter.clip(kTreeY - 1.0f, kTreeY + kTreeH);

    // Links: right-angle brass lines from a weapon to its upgrades, lit when the upgrade is known.
    for (std::size_t i = 0; i < cells_.size(); ++i) {
        const TreeCell &c = cells_[i];
        const std::int16_t parent = node(c.node).parent;
        const std::int32_t p = parent == kNoNode ? -1 : cell_of_[static_cast<std::size_t>(parent)];
        if (p < 0) continue;
        const TreeCell &from = cells_[static_cast<std::size_t>(p)];
        if (from.column + 1 < scroll_col_ || from.column >= scroll_col_ + cols) continue;
        const float x0 = std::max(cell_x(from) + z.cell_w, kTreeX), xm = cell_x(from) + z.cell_w + (z.col_pitch - z.cell_w) * 0.5f;
        const float x1 = std::min(cell_x(c), kTreeX + kTreeW);
        const float y0 = cell_y(from) + z.cell_h * 0.5f, y1 = cell_y(c) + z.cell_h * 0.5f;
        const bool known = !names_[i].empty();
        const Color col = known ? kMhBrassLight : kMhBrassDark;
        const float a = known ? 0.95f : 0.7f;
        if (xm > x0) painter.rect(x0, y0 - 0.5f, xm - x0, 1.0f, col, a);
        if (xm >= kTreeX && xm <= kTreeX + kTreeW) {
            painter.rect(xm - 0.5f, std::min(y0, y1) - 0.5f, 1.0f, std::abs(y1 - y0) + 1.0f, col, a);
        }
        if (x1 > xm) painter.rect(std::max(xm, kTreeX), y1 - 0.5f, x1 - std::max(xm, kTreeX), 1.0f, col, a);
    }

    for (std::size_t i = 0; i < cells_.size(); ++i) {
        const TreeCell &c = cells_[i];
        if (!in_view(c)) continue;
        const float x = cell_x(c), y = cell_y(c);
        const WeaponNode &w = node(c.node);
        const bool known = !names_[i].empty();
        const bool owned = progress_.owns(static_cast<std::size_t>(c.node));
        const Color tint = known ? rarity_color(w.rarity) : kMhDimText;
        painter.rect(x, y, z.cell_w, z.cell_h, kMhCellBg, 0.9f);
        if (owned) painter.rect(x, y, z.cell_w, z.cell_h, kMhBrassDark, 0.35f); // owned: a warm cell
        const float badge = std::min(z.cell_h - 2.0f, 9.0f);
        if (i == cursor_) draw_mh_select_bar(painter, x, y, z.cell_w, z.cell_h);
        draw_rect_border(painter, x, y, z.cell_w, z.cell_h, i == cursor_ ? 1.0f : 0.6f,
                         i == cursor_ ? kMhArrowGreen : owned ? kMhBrassLight : kMhBrassDark, 0.9f);
        if (z.text == 0.0f) {
            // Far: a rarity-coloured bar, no text.
            painter.rect(x + 2.0f, y + 2.5f, z.cell_w - 4.0f, z.cell_h - 5.0f, tint, known ? 0.9f : 0.35f);
        } else {
            const float icon = z.cell_h - 4.0f;
            const LoadoutSprite &sprite = icons_.weapon_classes[class_];
            if (sprite.valid()) draw_tinted_icon(painter, x + 2.0f, y + 2.0f, icon, sprite, tint, known ? 1.0f : 0.45f);
            const float tx = x + icon + 4.0f;
            const std::string label = known ? fit_text(painter, names_[i], z.text, x + z.cell_w - tx - (owned ? badge + 4.0f : 6.0f)) : "????";
            painter.text(tx, y + z.cell_h * 0.5f + z.text * 0.36f, label, z.text, tint, known ? 1.0f : 0.8f);
        }
        if (wished(w.type, w.id)) painter.rect(x + 1.0f, y + 1.0f, 1.6f, z.cell_h - 2.0f, kMhHeaderYellow, 1.0f);
        // Owned: a brass check badge on the right edge; can be made now: a green dot beside it.
        const bool ready = ready_[i];
        if (owned) draw_owned_badge(painter, x + z.cell_w - badge - 1.0f, y + (z.cell_h - badge) * 0.5f, badge);
        if (ready) {
            const float rx = x + z.cell_w - (owned ? badge + 5.0f : 5.0f);
            painter.rect(rx, y + 2.0f, 3.0f, 3.0f, kMhArrowGreen, 1.0f);
        }
    }
    painter.unclip();

    // Where the view is in the whole tree: thin bars along the bottom and right edges.
    const auto bar = [&](float at, float length, int first, int shown, int total, bool across) {
        if (total <= shown) return;
        const float start = length * static_cast<float>(first) / static_cast<float>(total);
        const float size = std::max(6.0f, length * static_cast<float>(shown) / static_cast<float>(total));
        if (across) painter.rect(kTreeX + start, at, size, 1.5f, kMhBrassLight, 0.8f);
        else painter.rect(at, kTreeY + start, 1.5f, size, kMhBrassLight, 0.8f);
    };
    bar(kTreeY + kTreeH + 0.5f, kTreeW, scroll_col_, cols, max_col_ + 1, true);
    bar(kTreeX + kTreeW + 0.5f, kTreeH, scroll_row_, rows, static_cast<int>(rows_.size()), false);
}

// The Info page's figures; returns the y under them.
float SmithyTree::draw_stats(mhf::overlay::Painter &painter, const WeaponNode &n, float x, float y, float w) {
    const WeaponStats &st = n.stats;
    constexpr float kSize = 7.0f, kLine = 9.5f;
    const auto pair = [&](float px, const std::string &label, const std::string &value, Color c) {
        const float lw = painter.text(px, y, label, kSize, kMhDimText, 0.95f);
        painter.text(px + lw + 3.0f, y, value, kSize, c, 1.0f, true);
    };
    pair(x, "Attack", std::to_string(st.attack), kMhWhite);
    if (st.affinity != 0) pair(x + w * 0.5f, "Affinity", signed_text(st.affinity) + "%", st.affinity > 0 ? kMhOkText : kMhErrText);
    if (n.type != kBlademasterType) return y + kLine;
    y += kLine;
    float px = x;
    if (st.element > 0 && st.element < std::size(kElementNames)) {
        pair(px, kElementNames[st.element], std::to_string(st.element_value), kElementColors[st.element]);
        px = x + w * 0.5f;
    }
    if (st.status > 0 && st.status < std::size(kStatusNames)) {
        pair(px, kStatusNames[st.status], std::to_string(st.status_value), kStatusColors[st.status]);
        px = x + w;
    }
    if (px != x) y += kLine;
    // Slots as three rings, filled for each slot; the defense bonus beside them.
    const float lw = painter.text(x, y, "Slots", kSize, kMhDimText, 0.95f);
    for (int s = 0; s < 3; ++s) {
        const float cx = x + lw + 4.0f + static_cast<float>(s) * 8.0f;
        painter.rrect(cx, y - 5.5f, 6.0f, 6.0f, 3.0f, kMhBrassLight, 0.95f, s < st.slots ? 0.0f : 0.8f);
    }
    if (st.defense != 0) pair(x + w * 0.5f, "Defense", signed_text(st.defense), kMhOkText);
    y += kLine - 2.0f;
    // Sharpness: the bar as forged, and faintly what Sharpness+1 adds.
    if (st.sharpness[6] == 0u) return y;
    const float scale = w / static_cast<float>(kSharpCap);
    const auto plus = static_cast<std::uint16_t>(std::min<unsigned>(st.sharpness_max + kSharpPlusOne, kSharpCap));
    painter.rect(x - 1.0f, y - 1.0f, w + 2.0f, 6.0f, kMhFrameInk, 0.95f);
    std::uint16_t from = 0;
    for (std::size_t t = 0; t < st.sharpness.size(); ++t) {
        const std::uint16_t to = std::min(st.sharpness[t], plus);
        if (to <= from) continue;
        const std::uint16_t base_end = std::min(to, st.sharpness_max);
        if (base_end > from) {
            painter.rect(x + from * scale, y, (base_end - from) * scale, 4.0f, kSharpColors[t], 1.0f);
        }
        if (to > std::max(from, st.sharpness_max)) {
            const std::uint16_t s = std::max(from, st.sharpness_max);
            painter.rect(x + s * scale, y + 1.0f, (to - s) * scale, 2.0f, kSharpColors[t], 0.45f);
        }
        from = to;
    }
    return y + 9.0f;
}

// A titled list of materials, each with its icon and have/need; returns the y of its last line.
float SmithyTree::draw_materials(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                 const char *title, const Materials &items, float x, float y, float w) {
    y += 4.0f;
    painter.rect(x, y, w, 0.7f, kMhRuleGreen, 0.8f);
    y += 9.0f;
    painter.text(x + 2.0f, y, title, 7.0f, kMhHeaderYellow, 1.0f, true);
    for (const Material &m : items) {
        if (m.item == 0u) continue;
        y += 9.0f;
        const std::uint32_t have = progress_.count(m.item);
        const std::string count = std::to_string(have) + "/" + std::to_string(m.count);
        const float cw = painter.measure(count, 6.6f);
        const ItemMeta meta = read_item_meta(memory, symbols_.item_table, m.item);
        const float name_x = draw_item_icon(painter, icons_, meta, m.item, x + 2.0f, y - 7.0f, 8.5f) ? x + 12.0f : x + 4.0f;
        painter.text(name_x, y, fit_text(painter, item_name(memory, m.item), 6.6f, x + w - cw - 6.0f - name_x), 6.6f,
                     kMhWhite, 0.95f);
        painter.text(x + w - cw - 2.0f, y, count, 6.6f, have >= m.count ? kMhOkText : kMhErrText, 1.0f);
    }
    return y;
}

// The armor piece's next armor-sphere upgrade (shown under Forge materials when owned).
void SmithyTree::draw_armor_upgrade(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                    std::int16_t piece, float x, float y, float w) {
    const auto *owned = progress_.armor_in_box(piece);
    if (!owned) return;
    y += 4.0f;
    painter.rect(x, y, w, 0.7f, kMhRuleGreen, 0.8f);
    y += 9.0f;
    const auto up = catalog_->armor_next_upgrade(piece, owned->level, progress_.g_rank);
    if (!up) {
        const std::uint8_t max_lv = catalog_->armor_max_level(piece, progress_.g_rank);
        painter.text(x + 2.0f, y, "Upgrade (Max Lv " + std::to_string(max_lv + 1u) + ")", 6.8f, kMhDimText, 0.95f, true);
        return;
    }
    const std::string hdr =
        "Upgrade Lv" + std::to_string(owned->level + 1u) + " > " + std::to_string(up->next_level + 1u);
    painter.text(x + 2.0f, y, hdr, 6.8f, kMhHeaderYellow, 1.0f, true);
    const std::string cost_txt = std::to_string(up->cost) + "z";
    const float cost_w = painter.measure(cost_txt, 6.4f);
    painter.text(x + w - cost_w - 2.0f, y, cost_txt, 6.4f, zenny_shown_ >= up->cost ? kMhWhite : kMhErrText, 0.95f);
    y += 9.0f;
    const std::uint32_t have = progress_.count(up->sphere.item);
    const std::string count = std::to_string(have) + "/" + std::to_string(up->sphere.count);
    const float cw = painter.measure(count, 6.6f);
    const ItemMeta meta = read_item_meta(memory, symbols_.item_table, up->sphere.item);
    const float name_x = draw_item_icon(painter, icons_, meta, up->sphere.item, x + 2.0f, y - 7.0f, 8.5f) ? x + 12.0f : x + 4.0f;
    painter.text(name_x, y, fit_text(painter, item_name(memory, up->sphere.item), 6.6f, x + w - cw - 6.0f - name_x),
                 6.6f, kMhWhite, 0.95f);
    painter.text(x + w - cw - 2.0f, y, count, 6.6f, have >= up->sphere.count ? kMhOkText : kMhErrText, 1.0f);
}

// The tree's question: Forge or Upgrade (with an interactive mode switcher when both are available).
void SmithyTree::draw_confirm(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory) {
    const auto p = pick();
    if (!p) return;
    const CraftOptions opts = craft_options(*p);
    const bool upgrading = confirm_mode_ == CraftMode::kUpgrade;
    const BuyCheck c = buy_check(memory, *p, confirm_mode_, opts);
    constexpr float bw = 236.0f, bh = 104.0f, bx = (480.0f - bw) * 0.5f, by = 74.0f;
    painter.fill_all(kMhPanelBg, 0.35f);
    draw_mh_window(painter, bx, by, bw, bh, 0.97f);
    draw_mh_ribbon(painter, bx + 6.0f, by + 6.0f, bw - 12.0f, 16.0f);

    if (confirm_can_switch_) {
        // Two-tab selector: [ Forge ]  [ Upgrade ]
        constexpr float tab_w = 88.0f, tab_h = 13.0f;
        const float tx0 = bx + (bw - tab_w * 2.0f - 8.0f) * 0.5f;
        const float tx1 = tx0 + tab_w + 8.0f;
        const float ty = by + 7.5f;
        const auto tab = [&](float tx, const char *label, bool active) {
            if (active) draw_mh_select_bar(painter, tx, ty, tab_w, tab_h);
            draw_rect_border(painter, tx, ty, tab_w, tab_h, active ? 1.0f : 0.6f,
                             active ? kMhArrowGreen : kMhBrassDark, active ? 0.95f : 0.65f);
            const float tw = painter.measure(label, 7.6f, active);
            painter.text(tx + (tab_w - tw) * 0.5f, ty + 10.0f, label, 7.6f, active ? kMhHeaderYellow : kMhDimText,
                         active ? 1.0f : 0.85f, active);
        };
        tab(tx0, "Forge", !upgrading);
        tab(tx1, "Upgrade", upgrading);
    } else {
        const char *title = upgrading ? (armor_ ? "Upgrade Armor?" : "Upgrade?") : "Forge?";
        painter.text(bx + 12.0f, by + 17.5f, title, 8.0f, kMhHeaderYellow, 1.0f, true);
    }

    float y = by + 35.0f;
    painter.text(bx + 12.0f, y, fit_text(painter, pick_name(), 8.0f, bw - 24.0f), 8.0f, rarity_color(p->rarity), 1.0f,
                 true);
    if (upgrading) {
        y += 10.5f;
        if (armor_ && opts.armor_upgrade) {
            const auto &up = *opts.armor_upgrade;
            const std::string sub = "Lv " + std::to_string(up.next_level) + " > Lv " +
                                    std::to_string(up.next_level + 1u) + "    Def " + std::to_string(up.cur_defense) +
                                    " > " + std::to_string(up.next_defense);
            painter.text(bx + 12.0f, y, sub, 6.8f, kMhOkText, 0.95f, true);
        } else if (!armor_ && node(cells_[cursor_].node).parent != kNoNode) {
            const WeaponNode &from = node(node(cells_[cursor_].node).parent);
            painter.text(bx + 12.0f, y, fit_text(painter, "from " + weapon_name(memory, from), 6.8f, bw - 24.0f), 6.8f,
                         kMhDimText, 0.95f);
        }
    }

    const bool rich = c.zenny >= c.cost;
    y += 13.0f;
    painter.text(bx + 12.0f, y, "Cost", 7.0f, kMhWhite, 0.95f);
    painter.text(bx + 72.0f, y, std::to_string(c.cost) + "z", 7.0f, kMhWhite, 0.95f, true);
    y += 10.5f;
    painter.text(bx + 12.0f, y, "Zenny", 7.0f, kMhWhite, 0.95f);
    const std::string after = rich ? std::to_string(c.zenny) + "z  >  " + std::to_string(c.zenny - c.cost) + "z"
                                   : std::to_string(c.zenny) + "z  (not enough)";
    painter.text(bx + 72.0f, y, after, 7.0f, rich ? kMhWhite : kMhErrText, 0.95f);
    y += 10.5f;
    if (armor_ && upgrading && opts.armor_upgrade) {
        const auto &sp = opts.armor_upgrade->sphere;
        const std::uint32_t have = progress_.count(sp.item);
        painter.text(bx + 12.0f, y, "Sphere", 7.0f, kMhWhite, 0.95f);
        const std::string sp_txt =
            item_name(memory, sp.item) + "  (" + std::to_string(have) + "/" + std::to_string(sp.count) + ")";
        painter.text(bx + 72.0f, y, fit_text(painter, sp_txt, 7.0f, bw - 82.0f), 7.0f,
                     c.materials ? kMhArrowGreen : kMhErrText, 0.95f, true);
    } else {
        painter.text(bx + 12.0f, y, "Materials", 7.0f, kMhWhite, 0.95f);
        const bool box_full = !upgrading && progress_.box_full;
        painter.text(bx + 72.0f, y, box_full ? "Box full" : c.materials ? "Ready" : "Missing", 7.0f,
                     !box_full && c.materials ? kMhArrowGreen : kMhErrText, 0.95f, true);
    }
}

// The weapon at the cursor: name, rarity, price, stats.
void SmithyTree::draw_info(mhf::overlay::Painter &painter) {
    const float x = kInfoX + 8.0f, w = kInfoW - 16.0f;
    draw_mh_ribbon(painter, kInfoX + 6.0f, kInfoY + 6.0f, kInfoW - 12.0f, 16.0f);
    if (cells_.empty()) return;
    const std::int16_t at = cells_[cursor_].node;
    const WeaponNode &n = node(at);
    const std::string &name = names_[cursor_];
    if (name.empty()) {
        painter.text(x + 2.0f, kInfoY + 18.0f, "????", 8.6f, kMhDimText, 0.9f, true);
        painter.text(x, kInfoY + 38.0f, "Not discovered yet.", 7.0f, kMhDimText, 0.9f);
        return;
    }
    painter.text(x + 2.0f, kInfoY + 18.0f, fit_text(painter, name, 8.6f, w - 4.0f), 8.6f, rarity_color(n.rarity), 1.0f, true);
    float y = kInfoY + 34.0f;
    painter.text(x, y, "Rare " + std::to_string(n.rarity + 1u), 6.8f, rarity_color(n.rarity), 0.95f);
    painter.text(x + 46.0f, y, std::to_string(n.price) + "z", 6.8f, kMhWhite, 0.95f);
    const bool owned = progress_.owns(static_cast<std::size_t>(at));
    painter.text(x + 96.0f, y,
                 fit_text(painter, "You have " + std::to_string(zenny_shown_) + "z", 6.8f,
                          w - 96.0f - (owned ? 34.0f : 2.0f)),
                 6.8f, kMhDimText, 0.95f);
    if (owned) painter.text(x + w - 30.0f, y, "Owned", 6.8f, kMhBrassLight, 0.95f, true);
    y += 11.0f;
    draw_stats(painter, n, x, y, w);
}

} // namespace mhf::mhfu
