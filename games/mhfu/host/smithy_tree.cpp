#include "smithy_tree.hpp"

#include "master_text.hpp"
#include "mh_ui_style.hpp"

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace mhf::mhfu {
namespace {

using namespace mhf::psp::buttons;
using mhf::overlay::Color;

// The smithy List* (lobby_task.ovl; the same in the four releases).
constexpr std::uint32_t kListRows = 16u;     // u32: 16-byte rows, +10 type u8, +12 id u16
constexpr std::uint32_t kListMode = 41u;     // u8: 4 for the 100-a-page lists (not the weapon lists)
constexpr std::uint32_t kListPage = 50u;     // s16: the page, 8 rows each
constexpr std::uint32_t kListInfo = 0x22u;   // u8: Info level, 0 the list alone
constexpr std::uint32_t kListCursor = 60u;   // s16: the highlighted row on the page
constexpr std::uint32_t kListSelected = 64u; // u32: page * 8 + cursor, set by the game from the two above
constexpr std::uint32_t kListCount = 72u;    // u32: rows
constexpr std::uint32_t kListSize = 80u;
constexpr std::uint32_t kRowSize = 16u, kRowsPerPage = 8u, kMaxRows = 2000u, kPagedMode = 4u;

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
constexpr std::uint64_t kSelectPulseUs = 50'000u;
constexpr std::uint64_t kRepeatDelayUs = 300'000u, kRepeatUs = 80'000u;
constexpr std::uint64_t kToastUs = 2'000'000u;
constexpr float kStickDeadzone = 0.5f;

// The 480 x 272 screen.
constexpr float kWinX = 10.0f, kWinY = 10.0f, kWinW = 460.0f, kWinH = 252.0f;
constexpr float kTreeX = 20.0f, kTreeY = 40.0f, kTreeW = 290.0f, kTreeH = 194.0f;
constexpr float kSideX = 318.0f, kSideW = 144.0f;
constexpr float kHelpY = kWinY + kWinH - 17.0f;
// The game's model box (where its smithy screen draws the weapon), left as a window in the 3D view.
constexpr float kHoleX = 10.0f, kHoleY = 105.0f, kHoleW = 220.0f, kHoleH = 149.0f;

// Tree zoom levels: far shows the shape only, near the full names.
struct ZoomLevel {
    float cell_w, cell_h, col_pitch, row_pitch, text;
};
constexpr ZoomLevel kZooms[] = {{26.0f, 8.0f, 32.0f, 10.0f, 0.0f},
                                {84.0f, 16.0f, 97.0f, 19.4f, 6.6f},
                                {128.0f, 22.0f, 145.0f, 26.0f, 8.0f}};
constexpr int kZoomLevels = static_cast<int>(std::size(kZooms));
int visible(float area, float cell, float pitch) { return static_cast<int>((area - cell) / pitch) + 1; }

constexpr const char *kClassNames[kWeaponClasses] = {"Great Sword", "Heavy Bowgun", "Hammer",      "Lance",
                                                    "Sword & Shield", "Light Bowgun", "Dual Swords", "Long Sword",
                                                    "Hunting Horn",   "Gunlance",     "Bow"};
// L1/R1 order: the blades, then the guns.
constexpr std::uint8_t kClassOrder[kWeaponClasses] = {4, 6, 0, 7, 2, 8, 3, 9, 5, 1, 10};

constexpr const char *kElementNames[] = {"", "Fire", "Water", "Thunder", "Dragon", "Ice"};
constexpr Color kElementColors[] = {{}, {1.0f, 0.47f, 0.32f}, {0.42f, 0.66f, 1.0f}, {1.0f, 0.9f, 0.35f},
                                    {0.78f, 0.48f, 0.92f}, {0.7f, 0.92f, 1.0f}};
constexpr const char *kStatusNames[] = {"", "Poison", "Paralysis", "Sleep"};
constexpr Color kStatusColors[] = {{}, {0.78f, 0.45f, 0.88f}, {0.96f, 0.86f, 0.3f}, {0.56f, 0.76f, 0.96f}};
constexpr Color kSharpColors[] = {{0.85f, 0.2f, 0.18f}, {0.95f, 0.55f, 0.15f}, {0.95f, 0.88f, 0.2f},
                                  {0.36f, 0.84f, 0.3f}, {0.26f, 0.55f, 0.96f}, {0.96f, 0.96f, 0.96f},
                                  {0.76f, 0.42f, 0.96f}};
constexpr std::uint16_t kSharpCap = 450u, kSharpPlusOne = 50u;

std::uint32_t text_group(std::uint8_t type) { return type == kBlademasterType ? kGroupBlademaster : kGroupGunner; }

std::uint32_t stick_dirs(const mhf::psp::ControllerState &in) {
    const float x = (static_cast<float>(in.lx) - 128.0f) / 127.0f, y = (static_cast<float>(in.ly) - 128.0f) / 127.0f;
    return (x < -kStickDeadzone ? kLeft : 0u) | (x > kStickDeadzone ? kRight : 0u) | (y < -kStickDeadzone ? kUp : 0u) |
           (y > kStickDeadzone ? kDown : 0u);
}

std::int32_t stick_axis(std::uint8_t raw, bool minus, bool plus) {
    if (minus) return -127;
    if (plus) return 127;
    return std::clamp(static_cast<std::int32_t>(raw) - 128, -127, 127);
}

std::string signed_text(int value) { return (value > 0 ? "+" : "") + std::to_string(value); }

} // namespace

void SmithyTree::mark_list(std::uint32_t list, bool improve, std::uint64_t now_us) noexcept {
    list_.store(list, std::memory_order_relaxed);
    improve_.store(improve, std::memory_order_relaxed);
    list_seen_us_.store(now_us, std::memory_order_release);
}

void SmithyTree::drive_model(psprecomp::GuestMemory &memory, std::uint32_t model, std::uint32_t pad) noexcept {
    if (!model_view_.load(std::memory_order_acquire) || !memory.contains(model, kModelSize)) return;
    if (model_reset_.exchange(false, std::memory_order_relaxed)) {
        memory.store32(model + kModelPanX, std::bit_cast<std::uint32_t>(0.0f));
        memory.store32(model + kModelPanY, std::bit_cast<std::uint32_t>(0.0f));
    }
    memory.store8(model + kModelZoom, model_zoom_.load(std::memory_order_relaxed) ? 1u : 0u);
    // The view holds the game's own spin still and turns the model by the player's turn instead.
    const auto turn = static_cast<std::uint32_t>(model_turn_.exchange(0, std::memory_order_relaxed));
    memory.store32(model + kModelTurn, memory.load32(model + kModelTurn) + turn - kModelSpin);
    if (memory.contains(pad, kPadStickY + 1u)) {
        memory.store8(pad + kPadStickX, static_cast<std::uint8_t>(model_pan_x_.load(std::memory_order_relaxed)));
        memory.store8(pad + kPadStickY, static_cast<std::uint8_t>(model_pan_y_.load(std::memory_order_relaxed)));
    }
}

bool SmithyTree::list_live(std::uint64_t now_us) const noexcept {
    const std::uint64_t seen = list_seen_us_.load(std::memory_order_acquire);
    const std::uint64_t allowance = open_ ? kOpenHeartbeatUs : kListHeartbeatUs;
    return seen != 0u && now_us >= seen && now_us - seen <= allowance;
}

bool SmithyTree::shown(std::uint64_t now_us) const noexcept { return list_live(now_us) && (open_ || weapon_list_); }

std::uint32_t SmithyTree::game_button_clear_mask() const noexcept {
    return weapon_list_ && !open_ && sort_pulse_until_us_ == 0u ? kSelect : 0u;
}

std::uint32_t SmithyTree::game_button_force_mask() const noexcept {
    return weapon_list_ && !open_ && sort_pulse_until_us_ != 0u ? kSelect : 0u;
}

const WeaponNode &SmithyTree::node(std::int16_t index) const {
    return catalog_->weapons()[static_cast<std::size_t>(index)];
}

std::optional<WeaponNode> SmithyTree::selected_row(const psprecomp::GuestMemory &memory) const noexcept {
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    if (list == 0u || !memory.contains(list, kListSize) || memory.load8(list + kListInfo) != 0u) return std::nullopt;
    const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
    const std::uint32_t at = memory.load32(list + kListSelected);
    if (count == 0u || count > kMaxRows || at >= count || !memory.contains(rows, count * kRowSize)) return std::nullopt;
    WeaponNode row;
    row.type = memory.load8(rows + at * kRowSize + 10u);
    row.id = memory.load16(rows + at * kRowSize + 12u);
    if (SmithyCatalog::node_index(row.type, row.id) == kNoNode) return std::nullopt;
    return row;
}

void SmithyTree::poll(psprecomp::GuestMemory &memory, const mhf::psp::ControllerState &input, std::uint64_t now_us,
                      bool enabled) {
    // The left stick moves like the d-pad, except in the 3D view where it moves the model.
    const std::uint32_t buttons = input.buttons | (view_ == View::kTree ? stick_dirs(input) : 0u);
    const std::uint32_t pressed = buttons & ~prev_buttons_;
    const bool repeat = buttons != 0u && buttons == prev_buttons_ && now_us >= repeat_at_us_;
    if (buttons != prev_buttons_) repeat_at_us_ = now_us + kRepeatDelayUs;
    else if (repeat) repeat_at_us_ = now_us + kRepeatUs;
    prev_buttons_ = buttons;
    if (release_guard_ && (buttons & (kSelect | kCross | kCircle)) == 0u) release_guard_ = false;

    if (!enabled || !list_live(now_us)) {
        open_ = weapon_list_ = select_holding_ = false;
        view_ = View::kTree;
        model_view_.store(false, std::memory_order_release);
        sort_pulse_until_us_ = 0u;
        return;
    }
    if (!open_) {
        weapon_list_ = selected_row(memory).has_value();
        if (sort_pulse_until_us_ != 0u && now_us >= sort_pulse_until_us_) sort_pulse_until_us_ = 0u;
        if (!weapon_list_ || release_guard_) {
            select_holding_ = false;
            return;
        }
        if ((buttons & kSelect) == 0u) {
            // A tap goes on to the list as the game's own SELECT.
            if (select_holding_) sort_pulse_until_us_ = now_us + kSelectPulseUs;
            select_holding_ = false;
        } else if (!select_holding_) {
            select_holding_ = true;
            select_hold_start_us_ = now_us;
        } else if (now_us - select_hold_start_us_ >= kSelectHoldOpenUs) {
            select_holding_ = false;
            release_guard_ = true;
            open_ = open(memory);
        }
        return;
    }

    if (view_ == View::kModel) return poll_model_view(memory, input, pressed, now_us);
    if ((pressed & (kCross | kSelect)) != 0u) {
        close(memory, false);
    } else if ((pressed & kCircle) != 0u) {
        jump(memory, now_us);
    } else if ((pressed & kStart) != 0u) {
        if (cells_.empty()) return;
        if (names_[cursor_].empty()) return toast("Not discovered yet", now_us);
        const WeaponNode &w = node(cells_[cursor_].node);
        view_ = View::kModel;
        model_shown_ = show_list_row(memory, w);
        model_zoom_.store(false, std::memory_order_relaxed);
        model_turn_.store(0, std::memory_order_relaxed);
        model_reset_.store(true, std::memory_order_relaxed);
        model_view_.store(true, std::memory_order_release);
        last_poll_us_ = now_us;
    } else if ((pressed & (kTriangle | kSquare)) != 0u) {
        const int zoom = std::clamp(zoom_ + ((pressed & kTriangle) != 0u ? 1 : -1), 0, kZoomLevels - 1);
        if (zoom != zoom_) {
            zoom_ = zoom;
            move(0u); // keeps the cursor in view
        }
    } else if ((pressed & (kLTrigger | kRTrigger)) != 0u) {
        const auto *at = std::find(std::begin(kClassOrder), std::end(kClassOrder), class_);
        const std::ptrdiff_t i = at - std::begin(kClassOrder), n = std::size(kClassOrder);
        const std::ptrdiff_t next = (i + ((pressed & kLTrigger) != 0u ? n - 1 : 1)) % n;
        show_class(memory, kClassOrder[next], kNoNode);
    } else {
        move(repeat ? buttons : pressed);
    }
}

// The 3D view: the d-pad and left stick move the model, L/R and the right stick turn it.
void SmithyTree::poll_model_view(psprecomp::GuestMemory &memory, const mhf::psp::ControllerState &input,
                                 std::uint32_t pressed, std::uint64_t now_us) {
    const double dt = static_cast<double>(std::min<std::uint64_t>(now_us - last_poll_us_, 100'000u)) / 1e6;
    last_poll_us_ = now_us;
    if ((pressed & (kStart | kCross | kSelect)) != 0u) {
        view_ = View::kTree;
        model_view_.store(false, std::memory_order_release);
        if ((pressed & kSelect) != 0u) close(memory, false);
        return;
    }
    if ((pressed & kCircle) != 0u) {
        model_view_.store(false, std::memory_order_release);
        view_ = View::kTree;
        return jump(memory, now_us);
    }
    if ((pressed & kTriangle) != 0u) model_zoom_.store(!model_zoom_.load(std::memory_order_relaxed), std::memory_order_relaxed);
    if ((pressed & kSquare) != 0u) {
        model_zoom_.store(false, std::memory_order_relaxed);
        model_reset_.store(true, std::memory_order_relaxed);
    }
    // Only the d-pad itself moves the model: the right stick also presses the d-pad, and it turns instead.
    const std::uint32_t dpad = input.buttons & input.dpad_buttons;
    model_pan_x_.store(stick_axis(input.lx, (dpad & kLeft) != 0u, (dpad & kRight) != 0u), std::memory_order_relaxed);
    model_pan_y_.store(stick_axis(input.ly, (dpad & kUp) != 0u, (dpad & kDown) != 0u), std::memory_order_relaxed);
    double turn = input.right_stick_x;
    if ((input.buttons & kLTrigger) != 0u) turn -= 1.0;
    if ((input.buttons & kRTrigger) != 0u) turn += 1.0;
    if (std::abs(turn) > 0.15) {
        model_turn_.fetch_add(static_cast<std::int32_t>(std::clamp(turn, -1.0, 1.0) * kTurnPerSecond * dt),
                              std::memory_order_relaxed);
    }
}

bool SmithyTree::open(const psprecomp::GuestMemory &memory) {
    const auto row = selected_row(memory);
    if (!row) return false;
    if (!catalog_) catalog_ = SmithyCatalog::read(memory, symbols_);
    if (!catalog_) return false;
    auto progress = read_hunter_progress(memory, symbols_, *catalog_);
    if (!progress) return false;
    progress_ = std::move(*progress);
    text_res_ = find_master_text_resource(memory, resource_manager_);
    toast_until_us_ = 0u;
    view_ = View::kTree;
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    list_page_ = memory.load16(list + kListPage);
    list_cursor_ = memory.load16(list + kListCursor);
    const std::int16_t at = SmithyCatalog::node_index(row->type, row->id);
    show_class(memory, node(at).weapon_class, at);
    return true;
}

// `keep_list`: the list stays where the tree moved it (Circle); otherwise it goes back to where it was.
void SmithyTree::close(psprecomp::GuestMemory &memory, bool keep_list) {
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    if (!keep_list && memory.contains(list, kListSize)) {
        memory.store16(list + kListPage, list_page_);
        memory.store16(list + kListCursor, list_cursor_);
    }
    open_ = false;
    view_ = View::kTree;
    model_view_.store(false, std::memory_order_release);
    release_guard_ = true;
}

void SmithyTree::show_class(const psprecomp::GuestMemory &memory, std::uint8_t weapon_class, std::int16_t focus) {
    class_ = weapon_class;
    cells_ = catalog_->tree(weapon_class);
    cell_of_.assign(catalog_->weapons().size(), -1);
    rows_.clear();
    names_.assign(cells_.size(), {});
    cursor_ = 0u;
    for (std::size_t i = 0; i < cells_.size(); ++i) {
        const TreeCell &cell = cells_[i];
        cell_of_[static_cast<std::size_t>(cell.node)] = static_cast<std::int32_t>(i);
        if (cell.row >= rows_.size()) rows_.resize(cell.row + 1u);
        rows_[cell.row].push_back(i);
        if (cell.node == focus) cursor_ = i;
        if (catalog_->known(cell.node, progress_)) names_[i] = weapon_name(memory, node(cell.node));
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
    if ((buttons & kUp) != 0u) {
        to = nearest([&](const TreeCell &c) { return c.row < here.row; }, 2, 3);
    } else if ((buttons & kDown) != 0u) {
        to = nearest([&](const TreeCell &c) { return c.row > here.row; }, 2, 3);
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
    scroll_col_ = std::clamp(scroll_col_, at.column - cols + 1, static_cast<int>(at.column));
    scroll_row_ = std::clamp(scroll_row_, static_cast<int>(at.row) - rows + 1, static_cast<int>(at.row));
}

void SmithyTree::toast(std::string text, std::uint64_t now_us) {
    toast_ = std::move(text);
    toast_until_us_ = now_us + kToastUs;
}

std::optional<std::uint32_t> SmithyTree::list_row_of(const psprecomp::GuestMemory &memory,
                                                     const WeaponNode &w) const noexcept {
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    if (!memory.contains(list, kListSize) || memory.load8(list + kListMode) == kPagedMode) return std::nullopt;
    const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
    if (count > kMaxRows || !memory.contains(rows, count * kRowSize)) return std::nullopt;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t row = rows + i * kRowSize;
        if (memory.load8(row + 10u) == w.type && memory.load16(row + 12u) == w.id) return i;
    }
    return std::nullopt;
}

// Highlights the weapon's row in the game's list (the game then shows its model and materials).
bool SmithyTree::show_list_row(psprecomp::GuestMemory &memory, const WeaponNode &w) {
    const auto row = list_row_of(memory, w);
    if (!row) return false;
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    memory.store16(list + kListPage, static_cast<std::uint16_t>(*row / kRowsPerPage));
    memory.store16(list + kListCursor, static_cast<std::uint16_t>(*row % kRowsPerPage));
    return true;
}

// Moves the game's list to the weapon: on the forge list the weapon itself, on the improve list the weapon to upgrade.
void SmithyTree::jump(psprecomp::GuestMemory &memory, std::uint64_t now_us) {
    if (cells_.empty()) return;
    const std::int16_t at = cells_[cursor_].node;
    if (names_[cursor_].empty()) return toast("Not discovered yet", now_us);
    const WeaponNode &w = node(at);
    const bool improve = improve_.load(std::memory_order_relaxed);
    const WeaponNode &target = improve && w.parent != kNoNode && !progress_.owns(static_cast<std::size_t>(at))
                                   ? node(w.parent)
                                   : w;
    if (show_list_row(memory, target)) return close(memory, true);
    toast(improve ? "Not in your equipment box" : "Not in this forge list", now_us);
}

std::string SmithyTree::weapon_name(const psprecomp::GuestMemory &memory, const WeaponNode &w) const {
    if (auto live = read_text_entry(memory, text_res_, text_group(w.type), w.id)) return *live;
    if (auto disk = read_text_entry_from_bytes(text_archive_, text_group(w.type), w.id)) return *disk;
    return "Weapon " + std::to_string(w.id);
}

std::string SmithyTree::item_name(const psprecomp::GuestMemory &memory, std::uint16_t item) const {
    if (auto live = read_text_entry(memory, text_res_, kGroupItems, item)) return *live;
    if (auto disk = read_text_entry_from_bytes(text_archive_, kGroupItems, item)) return *disk;
    return "Item " + std::to_string(item);
}

std::uint64_t SmithyTree::ui_key(std::uint64_t now_us) const noexcept {
    const auto hold = select_holding_ && now_us >= select_hold_start_us_
                          ? std::min<std::uint64_t>((now_us - select_hold_start_us_) * 16u / kSelectHoldOpenUs, 16u)
                          : 0u;
    const bool toasting = now_us < toast_until_us_;
    const auto bit = [](bool b, unsigned at) { return static_cast<std::uint64_t>(b) << at; };
    return bit(open_, 63u) | bit(toasting, 62u) | bit(view_ == View::kModel, 61u) | bit(model_shown_, 60u) |
           bit(model_zoom_.load(std::memory_order_relaxed), 59u) | (static_cast<std::uint64_t>(zoom_ & 3) << 56u) |
           (static_cast<std::uint64_t>(class_ & 0xFu) << 48u) | (static_cast<std::uint64_t>(cursor_ & 0xFFFFu) << 32u) |
           (static_cast<std::uint64_t>(scroll_col_ & 0xFF) << 24u) | (static_cast<std::uint64_t>(scroll_row_ & 0xFFFF) << 8u) |
           hold;
}

void SmithyTree::render(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint64_t now_us) {
    if (!open_) {
        // The hold prompt, top right, above the list.
        constexpr float x = 352.0f, y = 6.0f, w = 120.0f, h = 14.0f;
        const float progress = select_holding_ ? std::min(1.0f, static_cast<float>(now_us - select_hold_start_us_) /
                                                                    static_cast<float>(kSelectHoldOpenUs))
                                               : 0.0f;
        draw_mh_ribbon(painter, x, y, w, h, progress);
        draw_ps_button(painter, x + 4.0f, y + 2.5f, 26.0f, 9.0f, "SELECT", kMhWhite, false);
        painter.text(x + 34.0f, y + 10.0f, "Hold: Weapon Tree", 7.0f, kMhWhite, 0.95f, false);
        return;
    }
    if (view_ == View::kModel) {
        draw_model_view(painter, memory);
    } else {
        draw_mh_window(painter, kWinX, kWinY, kWinW, kWinH, 0.92f);
        draw_mh_ribbon(painter, kWinX + 6.0f, kWinY + 7.0f, kWinW - 12.0f, 17.0f);
        if (icons_.weapon_classes[class_].valid()) {
            draw_tinted_icon(painter, kWinX + 12.0f, kWinY + 8.0f, 15.0f, icons_.weapon_classes[class_], kMhWhite);
        }
        painter.text(kWinX + 32.0f, kWinY + 20.0f, kClassNames[class_], 9.0f, kMhHeaderYellow, 1.0f, true);
        draw_ps_button(painter, kWinX + 200.0f, kWinY + 10.5f, 14.0f, 10.0f, "L", kMhWhite, false);
        draw_ps_button(painter, kWinX + 218.0f, kWinY + 10.5f, 14.0f, 10.0f, "R", kMhWhite, false);
        painter.text(kWinX + 236.0f, kWinY + 19.0f, "Class", 7.0f, kMhDimText, 0.95f);
        painter.text(kWinX + 330.0f, kWinY + 19.0f, improve_.load(std::memory_order_relaxed) ? "Upgrade" : "Forge", 8.0f,
                     kMhWhite, 0.95f, true);
        draw_tree(painter);
        draw_side(painter, memory);
        draw_help(painter, kHelpY);
    }
    if (now_us < toast_until_us_) {
        const float tw = painter.measure(toast_, 7.0f) + 12.0f;
        const float ty = view_ == View::kModel ? 242.0f : kHelpY - 14.0f;
        painter.rrect(kWinX + kWinW - tw - 10.0f, ty - 0.5f, tw, 12.0f, 2.0f, kMhErrBg, 0.95f);
        painter.text(kWinX + kWinW - tw - 4.0f, ty + 8.5f, toast_, 7.0f, kMhErrText, 1.0f);
    }
}

void SmithyTree::draw_help(mhf::overlay::Painter &painter, float y) {
    painter.rect(kWinX + 6.0f, y - 2.0f, kWinW - 12.0f, 0.7f, kMhBrassDark, 0.9f);
    float x = kWinX + 10.0f;
    const auto hint = [&](const char *key, float kw, Color fg, bool round, const char *action) {
        draw_ps_button(painter, x, y + 1.0f, kw, 10.0f, key, fg, round);
        x += kw + 3.0f;
        x += painter.text(x, y + 9.5f, action, 6.8f, kMhWhite, 0.95f) + 8.0f;
    };
    const bool improve = improve_.load(std::memory_order_relaxed);
    if (view_ == View::kModel) {
        hint("Stick", 22.0f, kMhWhite, false, "Move");
        hint("L/R", 18.0f, kMhWhite, false, "Turn");
        hint("△", 10.0f, kBtnTriangle, true, "Zoom");
        hint("□", 10.0f, kBtnSquare, true, "Reset");
        hint("START", 24.0f, kMhWhite, false, "Tree");
    } else {
        hint("L/R", 18.0f, kMhWhite, false, "Class");
        hint("△", 10.0f, kBtnTriangle, true, "Zoom in");
        hint("□", 10.0f, kBtnSquare, true, "Zoom out");
        hint("START", 24.0f, kMhWhite, false, "3D model");
    }
    hint("O", 10.0f, kBtnCircle, true, improve ? "Go to weapon" : "Go to list");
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
            const std::string label = known ? fit_text(painter, names_[i], z.text, x + z.cell_w - tx - 6.0f) : "????";
            painter.text(tx, y + z.cell_h * 0.5f + z.text * 0.36f, label, z.text, tint, known ? 1.0f : 0.8f);
        }
        // Can be made now: a green mark; owned: a brass one.
        const bool ready = known && ((w.forgeable && catalog_->forge_status(w, progress_) == ForgeStatus::kReady) ||
                                     (w.parent != kNoNode && progress_.owns(static_cast<std::size_t>(w.parent)) &&
                                      SmithyCatalog::materials_in_hand(w.upgrade, progress_)));
        if (owned || ready) painter.rect(x + z.cell_w - 5.0f, y + 2.0f, 3.0f, 3.0f, owned ? kMhBrassLight : kMhArrowGreen, 1.0f);
    }
    painter.unclip();

    // Where the view is in the whole tree: thin bars along the bottom and right edges.
    int max_col = 0;
    for (const TreeCell &c : cells_) max_col = std::max(max_col, static_cast<int>(c.column));
    const auto bar = [&](float at, float length, int first, int shown, int total, bool across) {
        if (total <= shown) return;
        const float start = length * static_cast<float>(first) / static_cast<float>(total);
        const float size = std::max(6.0f, length * static_cast<float>(shown) / static_cast<float>(total));
        if (across) painter.rect(kTreeX + start, at, size, 1.5f, kMhBrassLight, 0.8f);
        else painter.rect(at, kTreeY + start, 1.5f, size, kMhBrassLight, 0.8f);
    };
    bar(kTreeY + kTreeH + 0.5f, kTreeW, scroll_col_, cols, max_col + 1, true);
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

// The forge and upgrade materials, as have/need; returns the y under them.
float SmithyTree::draw_materials(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                                 const WeaponNode &n, float x, float y, float w) {
    const auto list = [&](const char *title, const Materials &items) {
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
            painter.text(x + 4.0f, y, fit_text(painter, item_name(memory, m.item), 6.6f, w - cw - 12.0f), 6.6f, kMhWhite, 0.95f);
            painter.text(x + w - cw - 2.0f, y, count, 6.6f, have >= m.count ? kMhOkText : kMhErrText, 1.0f);
        }
    };
    if (n.forgeable && catalog_->forge_status(n, progress_) != ForgeStatus::kHidden) list("Forge", n.forge);
    if (n.parent != kNoNode) {
        const std::string from = catalog_->known(n.parent, progress_) ? weapon_name(memory, node(n.parent)) : "????";
        list("Upgrade", n.upgrade);
        y += 9.0f;
        painter.text(x + 4.0f, y, fit_text(painter, "from " + from, 6.6f, w - 6.0f), 6.6f, kMhDimText, 0.95f);
    }
    return y;
}

void SmithyTree::draw_side(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory) {
    const float x = kSideX, w = kSideW;
    float y = kTreeY;
    painter.rect(x - 2.0f, y - 2.0f, w + 4.0f, kTreeH + 4.0f, kMhCellBg, 0.55f);
    if (cells_.empty()) return;
    const std::int16_t at = cells_[cursor_].node;
    const WeaponNode &n = node(at);
    const std::string &name = names_[cursor_];
    if (name.empty()) {
        painter.text(x + 4.0f, y + 12.0f, "????", 9.0f, kMhDimText, 0.9f, true);
        painter.text(x + 4.0f, y + 26.0f, "Not discovered yet.", 7.0f, kMhDimText, 0.9f);
        return;
    }
    painter.text(x + 4.0f, y + 11.0f, fit_text(painter, name, 8.6f, w - 8.0f), 8.6f, rarity_color(n.rarity), 1.0f, true);
    y += 21.0f;
    painter.text(x + 4.0f, y, "Rare " + std::to_string(n.rarity + 1u), 6.8f, rarity_color(n.rarity), 0.95f);
    painter.text(x + 46.0f, y, std::to_string(n.price) + "z", 6.8f, kMhWhite, 0.95f);
    if (progress_.owns(static_cast<std::size_t>(at))) painter.text(x + w - 30.0f, y, "Owned", 6.8f, kMhBrassLight, 0.95f, true);
    y += 10.0f;
    y = draw_stats(painter, n, x + 4.0f, y, w - 8.0f);
    draw_materials(painter, memory, n, x + 2.0f, y - 6.0f, w - 4.0f);
}

// The 3D view: panels around the game's model box, which stays uncovered.
void SmithyTree::draw_model_view(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory) {
    if (cells_.empty()) return;
    const std::int16_t at = cells_[cursor_].node;
    const WeaponNode &n = node(at);

    // Header: name, rarity, price, and the materials in two columns.
    draw_mh_window(painter, kWinX, 4.0f, kWinW, kHoleY - 6.0f, 0.94f);
    draw_mh_ribbon(painter, kWinX + 6.0f, 10.0f, kWinW - 12.0f, 16.0f);
    const LoadoutSprite &sprite = icons_.weapon_classes[class_];
    if (sprite.valid()) draw_tinted_icon(painter, kWinX + 12.0f, 10.5f, 15.0f, sprite, rarity_color(n.rarity));
    painter.text(kWinX + 32.0f, 22.0f, fit_text(painter, names_[cursor_], 9.0f, 250.0f), 9.0f, rarity_color(n.rarity), 1.0f, true);
    painter.text(kWinX + 300.0f, 21.5f, "Rare " + std::to_string(n.rarity + 1u), 7.0f, kMhWhite, 0.95f);
    painter.text(kWinX + 346.0f, 21.5f, std::to_string(n.price) + "z", 7.0f, kMhWhite, 0.95f);
    if (progress_.owns(static_cast<std::size_t>(at))) painter.text(kWinX + 410.0f, 21.5f, "Owned", 7.0f, kMhBrassLight, 1.0f, true);
    WeaponNode forge_only = n, upgrade_only = n;
    forge_only.parent = kNoNode;
    upgrade_only.forgeable = false;
    draw_materials(painter, memory, forge_only, kWinX + 12.0f, 24.0f, 210.0f);
    draw_materials(painter, memory, upgrade_only, kWinX + 238.0f, 24.0f, 210.0f);

    // Stats, right of the model.
    constexpr float kRightX = kHoleX + kHoleW + 4.0f, kRightW = kWinX + kWinW - kRightX;
    draw_mh_window(painter, kRightX, kHoleY, kRightW, kHoleH, 0.94f);
    painter.text(kRightX + 10.0f, kHoleY + 16.0f, kClassNames[class_], 8.0f, kMhHeaderYellow, 1.0f, true);
    painter.rect(kRightX + 8.0f, kHoleY + 20.0f, kRightW - 16.0f, 0.7f, kMhRuleGreen, 0.8f);
    draw_stats(painter, n, kRightX + 10.0f, kHoleY + 32.0f, kRightW - 20.0f);

    // The model's frame; inside it, the game's own model box, or why there is no model.
    draw_rect_border(painter, kHoleX - 1.0f, kHoleY - 1.0f, kHoleW + 2.0f, kHoleH + 2.0f, 1.2f, kMhBrassLight, 0.95f);
    if (!model_shown_) {
        painter.rect(kHoleX, kHoleY, kHoleW, kHoleH, kMhPanelBg, 0.96f);
        const char *why = improve_.load(std::memory_order_relaxed) ? "Only weapons in your box can be shown here."
                                                                   : "Only weapons in this forge list can be shown.";
        painter.text(kHoleX + 10.0f, kHoleY + kHoleH * 0.5f, why, 6.8f, kMhDimText, 0.95f);
    }

    // The help bar, over the game's.
    painter.rect(0.0f, 255.0f, 480.0f, 17.0f, kMhPanelBg, 0.96f);
    draw_help(painter, 258.0f);
}

} // namespace mhf::mhfu
