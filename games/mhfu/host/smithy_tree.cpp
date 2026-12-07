#include "smithy_tree.hpp"

#include "master_text.hpp"
#include "mh_ui_style.hpp"
#include "mhf/psp/host.hpp"

#include <algorithm>
#include <cstdlib>

namespace mhf::mhfu {
namespace {

using namespace mhf::psp::buttons;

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

constexpr std::uint64_t kListHeartbeatUs = 80'000u;
constexpr std::uint64_t kOpenHeartbeatUs = 500'000u; // a slow first draw is not the list closing
constexpr std::uint64_t kSelectHoldOpenUs = 350'000u;
constexpr std::uint64_t kSelectPulseUs = 50'000u;
constexpr std::uint64_t kRepeatDelayUs = 300'000u, kRepeatUs = 80'000u;
constexpr std::uint64_t kToastUs = 2'000'000u;

// The 480 x 272 screen.
constexpr float kWinX = 10.0f, kWinY = 10.0f, kWinW = 460.0f, kWinH = 252.0f;
constexpr float kTreeX = 20.0f, kTreeY = 40.0f, kTreeW = 290.0f, kTreeH = 194.0f;
constexpr float kCellW = 84.0f, kCellH = 16.0f, kColPitch = 97.0f, kRowPitch = 19.4f;
constexpr int kVisibleCols = 3, kVisibleRows = 10;
constexpr float kSideX = 318.0f, kSideW = 144.0f;

constexpr const char *kClassNames[kWeaponClasses] = {"Great Sword", "Heavy Bowgun", "Hammer",      "Lance",
                                                    "Sword & Shield", "Light Bowgun", "Dual Swords", "Long Sword",
                                                    "Hunting Horn",   "Gunlance",     "Bow"};
// L1/R1 order: the blades, then the guns.
constexpr std::uint8_t kClassOrder[kWeaponClasses] = {4, 6, 0, 7, 2, 8, 3, 9, 5, 1, 10};

std::uint32_t text_group(std::uint8_t type) { return type == kBlademasterType ? kGroupBlademaster : kGroupGunner; }

} // namespace

void SmithyTree::mark_list(std::uint32_t list, bool improve, std::uint64_t now_us) noexcept {
    list_.store(list, std::memory_order_relaxed);
    improve_.store(improve, std::memory_order_relaxed);
    list_seen_us_.store(now_us, std::memory_order_release);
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

void SmithyTree::poll(psprecomp::GuestMemory &memory, std::uint32_t buttons, std::uint64_t now_us, bool enabled) {
    const std::uint32_t pressed = buttons & ~prev_buttons_;
    const bool repeat = buttons != 0u && buttons == prev_buttons_ && now_us >= repeat_at_us_;
    if (buttons != prev_buttons_) repeat_at_us_ = now_us + kRepeatDelayUs;
    else if (repeat) repeat_at_us_ = now_us + kRepeatUs;
    prev_buttons_ = buttons;
    if (release_guard_ && (buttons & (kSelect | kCross | kCircle)) == 0u) release_guard_ = false;

    if (!enabled || !list_live(now_us)) {
        open_ = weapon_list_ = select_holding_ = false;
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

    if ((pressed & (kCross | kSelect)) != 0u) {
        open_ = false;
        release_guard_ = true;
    } else if ((pressed & kCircle) != 0u) {
        jump(memory, now_us);
    } else if ((pressed & (kLTrigger | kRTrigger)) != 0u) {
        const auto *at = std::find(std::begin(kClassOrder), std::end(kClassOrder), class_);
        const std::ptrdiff_t i = at - std::begin(kClassOrder), n = std::size(kClassOrder);
        const std::ptrdiff_t next = (i + ((pressed & kLTrigger) != 0u ? n - 1 : 1)) % n;
        show_class(memory, kClassOrder[next], kNoNode);
    } else {
        move(repeat ? buttons : pressed);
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
    const std::int16_t node = SmithyCatalog::node_index(row->type, row->id);
    show_class(memory, catalog_->weapons()[static_cast<std::size_t>(node)].weapon_class, node);
    return true;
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
        if (catalog_->known(cell.node, progress_)) {
            const WeaponNode &w = catalog_->weapons()[static_cast<std::size_t>(cell.node)];
            names_[i] = read_text_entry(memory, text_res_, text_group(w.type), w.id).value_or("#" + std::to_string(w.id));
        }
    }
    scroll_col_ = scroll_row_ = 0;
    move(0u); // brings the cursor into view
}

void SmithyTree::move(std::uint32_t buttons) {
    if (cells_.empty()) return;
    const TreeCell here = cells_[cursor_];
    const auto parent_or_child = [&](bool right) -> std::int32_t {
        const WeaponNode &w = catalog_->weapons()[static_cast<std::size_t>(here.node)];
        if (!right) return w.parent == kNoNode ? -1 : cell_of_[static_cast<std::size_t>(w.parent)];
        for (const std::int16_t child : w.children) {
            if (cell_of_[static_cast<std::size_t>(child)] >= 0) return cell_of_[static_cast<std::size_t>(child)];
        }
        return -1;
    };
    std::int32_t to = -1;
    if ((buttons & (kUp | kDown)) != 0u) {
        const int row = static_cast<int>(here.row) + ((buttons & kUp) != 0u ? -1 : 1);
        if (row >= 0 && row < static_cast<int>(rows_.size())) {
            // The cell in that row nearest this column.
            to = static_cast<std::int32_t>(*std::min_element(rows_[static_cast<std::size_t>(row)].begin(),
                                                             rows_[static_cast<std::size_t>(row)].end(),
                                                             [&](std::size_t a, std::size_t b) {
                                                                 return std::abs(cells_[a].column - here.column) <
                                                                        std::abs(cells_[b].column - here.column);
                                                             }));
        }
    } else if ((buttons & (kLeft | kRight)) != 0u) {
        to = parent_or_child((buttons & kRight) != 0u);
    }
    if (to >= 0) cursor_ = static_cast<std::size_t>(to);
    const TreeCell &at = cells_[cursor_];
    scroll_col_ = std::clamp(scroll_col_, at.column - kVisibleCols + 1, static_cast<int>(at.column));
    scroll_row_ = std::clamp(scroll_row_, at.row - kVisibleRows + 1, static_cast<int>(at.row));
}

void SmithyTree::toast(std::string text, std::uint64_t now_us) {
    toast_ = std::move(text);
    toast_until_us_ = now_us + kToastUs;
}

// Moves the game's list to the weapon: on the forge list the weapon itself, on the improve list the weapon to upgrade.
void SmithyTree::jump(psprecomp::GuestMemory &memory, std::uint64_t now_us) {
    if (cells_.empty()) return;
    const std::int16_t node = cells_[cursor_].node;
    if (!catalog_->known(node, progress_)) return toast("Not discovered yet", now_us);
    const WeaponNode &w = catalog_->weapons()[static_cast<std::size_t>(node)];
    const bool improve = improve_.load(std::memory_order_relaxed);
    const WeaponNode &target = improve && w.parent != kNoNode && !progress_.owns(static_cast<std::size_t>(node))
                                   ? catalog_->weapons()[static_cast<std::size_t>(w.parent)]
                                   : w;
    const std::uint32_t list = list_.load(std::memory_order_relaxed);
    if (!memory.contains(list, kListSize) || memory.load8(list + kListMode) == kPagedMode) return;
    const std::uint32_t rows = memory.load32(list + kListRows), count = memory.load32(list + kListCount);
    if (count > kMaxRows || !memory.contains(rows, count * kRowSize)) return;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::uint32_t row = rows + i * kRowSize;
        if (memory.load8(row + 10u) != target.type || memory.load16(row + 12u) != target.id) continue;
        memory.store16(list + kListPage, static_cast<std::uint16_t>(i / kRowsPerPage));
        memory.store16(list + kListCursor, static_cast<std::uint16_t>(i % kRowsPerPage));
        open_ = false;
        release_guard_ = true;
        return;
    }
    toast(improve ? "Not in your equipment box" : "Not in this forge list", now_us);
}

std::uint64_t SmithyTree::ui_key(std::uint64_t now_us) const noexcept {
    const auto hold = select_holding_ && now_us >= select_hold_start_us_
                          ? std::min<std::uint64_t>((now_us - select_hold_start_us_) * 16u / kSelectHoldOpenUs, 16u)
                          : 0u;
    const bool toasting = now_us < toast_until_us_;
    return (static_cast<std::uint64_t>(open_) << 63u) | (static_cast<std::uint64_t>(toasting) << 62u) |
           (static_cast<std::uint64_t>(class_) << 48u) | (static_cast<std::uint64_t>(cursor_ & 0xFFFFu) << 32u) |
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

    // The help bar.
    const float hy = kWinY + kWinH - 17.0f;
    painter.rect(kWinX + 6.0f, hy - 2.0f, kWinW - 12.0f, 0.7f, kMhBrassDark, 0.9f);
    draw_ps_button(painter, kWinX + 10.0f, hy + 1.0f, 10.0f, 10.0f, "O", kBtnCircle, true);
    painter.text(kWinX + 24.0f, hy + 9.5f, improve_.load(std::memory_order_relaxed) ? "Go to weapon" : "Go to list",
                 7.0f, kMhWhite, 0.95f);
    draw_ps_button(painter, kWinX + 84.0f, hy + 1.0f, 10.0f, 10.0f, "X", kBtnCross, true);
    painter.text(kWinX + 98.0f, hy + 9.5f, "Back", 7.0f, kMhWhite, 0.95f);
    if (now_us < toast_until_us_) {
        const float tw = painter.measure(toast_, 7.0f) + 12.0f;
        painter.rrect(kWinX + kWinW - tw - 10.0f, hy - 0.5f, tw, 12.0f, 2.0f, kMhErrBg, 0.95f);
        painter.text(kWinX + kWinW - tw - 4.0f, hy + 8.5f, toast_, 7.0f, kMhErrText, 1.0f);
    }
}

void SmithyTree::draw_tree(mhf::overlay::Painter &painter) {
    painter.rect(kTreeX - 2.0f, kTreeY - 2.0f, kTreeW + 4.0f, kTreeH + 4.0f, kMhCellBg, 0.55f);
    if (cells_.empty()) {
        painter.text(kTreeX + 8.0f, kTreeY + 16.0f, "No weapons", 8.0f, kMhDimText, 0.9f);
        return;
    }
    const auto cell_x = [&](const TreeCell &c) { return kTreeX + static_cast<float>(c.column - scroll_col_) * kColPitch; };
    const auto cell_y = [&](const TreeCell &c) { return kTreeY + static_cast<float>(c.row - scroll_row_) * kRowPitch; };
    const auto visible = [&](const TreeCell &c) {
        return c.column >= scroll_col_ && c.column < scroll_col_ + kVisibleCols && c.row >= scroll_row_ &&
               c.row < scroll_row_ + kVisibleRows;
    };
    painter.clip(kTreeY - 1.0f, kTreeY + kTreeH);

    // Links: right-angle brass lines from a weapon to its upgrades, lit when the upgrade is known.
    for (const TreeCell &c : cells_) {
        const std::int16_t parent = catalog_->weapons()[static_cast<std::size_t>(c.node)].parent;
        const std::int32_t p = parent == kNoNode ? -1 : cell_of_[static_cast<std::size_t>(parent)];
        if (p < 0) continue;
        const TreeCell &from = cells_[static_cast<std::size_t>(p)];
        if (from.column + 1 < scroll_col_ || from.column >= scroll_col_ + kVisibleCols) continue;
        const float x0 = cell_x(from) + kCellW, xm = x0 + (kColPitch - kCellW) * 0.5f, x1 = cell_x(c);
        const float y0 = cell_y(from) + kCellH * 0.5f, y1 = cell_y(c) + kCellH * 0.5f;
        const bool known = catalog_->known(c.node, progress_);
        const mhf::overlay::Color col = known ? kMhBrassLight : kMhBrassDark;
        const float a = known ? 0.95f : 0.7f;
        painter.rect(x0, y0 - 0.5f, xm - x0, 1.0f, col, a);
        painter.rect(xm - 0.5f, std::min(y0, y1) - 0.5f, 1.0f, std::abs(y1 - y0) + 1.0f, col, a);
        painter.rect(xm, y1 - 0.5f, x1 - xm, 1.0f, col, a);
    }

    for (std::size_t i = 0; i < cells_.size(); ++i) {
        const TreeCell &c = cells_[i];
        if (!visible(c)) continue;
        const float x = cell_x(c), y = cell_y(c);
        const WeaponNode &w = catalog_->weapons()[static_cast<std::size_t>(c.node)];
        const bool known = !names_[i].empty();
        const bool owned = progress_.owns(static_cast<std::size_t>(c.node));
        painter.rect(x, y, kCellW, kCellH, kMhCellBg, 0.9f);
        if (i == cursor_) draw_mh_select_bar(painter, x, y, kCellW, kCellH);
        draw_rect_border(painter, x, y, kCellW, kCellH, 0.6f, owned ? kMhBrassLight : kMhBrassDark, 0.9f);
        const LoadoutSprite &icon = icons_.weapon_classes[class_];
        if (icon.valid()) {
            draw_tinted_icon(painter, x + 2.0f, y + 2.0f, 12.0f, icon, known ? rarity_color(w.rarity) : kMhDimText,
                             known ? 1.0f : 0.45f);
        }
        const std::string label = known ? fit_text(painter, names_[i], 6.6f, kCellW - 22.0f) : "????";
        painter.text(x + 16.0f, y + 11.0f, label, 6.6f, known ? rarity_color(w.rarity) : kMhDimText, known ? 1.0f : 0.8f);
        // Can be made now: a green mark; owned: a brass one.
        const bool ready = known && ((w.forgeable && catalog_->forge_status(w, progress_) == ForgeStatus::kReady) ||
                                     (w.parent != kNoNode && progress_.owns(static_cast<std::size_t>(w.parent)) &&
                                      SmithyCatalog::materials_in_hand(w.upgrade, progress_)));
        if (owned || ready) painter.rect(x + kCellW - 5.0f, y + 2.0f, 3.0f, 3.0f, owned ? kMhBrassLight : kMhArrowGreen, 1.0f);
    }
    painter.unclip();
}

void SmithyTree::draw_side(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory) {
    const float x = kSideX, w = kSideW;
    float y = kTreeY;
    painter.rect(x - 2.0f, y - 2.0f, w + 4.0f, kTreeH + 4.0f, kMhCellBg, 0.55f);
    if (cells_.empty()) return;
    const WeaponNode &n = catalog_->weapons()[static_cast<std::size_t>(cells_[cursor_].node)];
    const std::string &name = names_[cursor_];
    if (name.empty()) {
        painter.text(x + 4.0f, y + 12.0f, "????", 9.0f, kMhDimText, 0.9f, true);
        painter.text(x + 4.0f, y + 26.0f, "Not discovered yet.", 7.0f, kMhDimText, 0.9f);
        return;
    }
    painter.text(x + 4.0f, y + 12.0f, fit_text(painter, name, 9.0f, w - 8.0f), 9.0f, rarity_color(n.rarity), 1.0f, true);
    y += 24.0f;
    painter.text(x + 4.0f, y, "Rare " + std::to_string(n.rarity + 1u), 7.0f, rarity_color(n.rarity), 0.95f);
    painter.text(x + 60.0f, y, std::to_string(n.price) + "z", 7.0f, kMhWhite, 0.95f);
    if (progress_.owns(static_cast<std::size_t>(cells_[cursor_].node))) {
        painter.text(x + w - 30.0f, y, "Owned", 7.0f, kMhBrassLight, 0.95f, true);
    }
    y += 8.0f;

    const auto materials = [&](const char *title, const Materials &list) {
        y += 6.0f;
        painter.rect(x + 2.0f, y, w - 4.0f, 0.7f, kMhRuleGreen, 0.8f);
        y += 9.0f;
        painter.text(x + 4.0f, y, title, 7.2f, kMhHeaderYellow, 1.0f, true);
        for (const Material &m : list) {
            if (m.item == 0u) continue;
            y += 10.0f;
            const std::uint32_t have = progress_.count(m.item);
            const std::string count = std::to_string(have) + "/" + std::to_string(m.count);
            const float cw = painter.measure(count, 6.8f);
            const std::string item = read_text_entry(memory, text_res_, kGroupItems, m.item).value_or("#" + std::to_string(m.item));
            painter.text(x + 6.0f, y, fit_text(painter, item, 6.8f, w - cw - 14.0f), 6.8f, kMhWhite, 0.95f);
            painter.text(x + w - cw - 4.0f, y, count, 6.8f, have >= m.count ? kMhOkText : kMhErrText, 1.0f);
        }
    };
    if (n.forgeable && catalog_->forge_status(n, progress_) != ForgeStatus::kHidden) materials("Forge", n.forge);
    if (n.parent != kNoNode) {
        const WeaponNode &from = catalog_->weapons()[static_cast<std::size_t>(n.parent)];
        const std::string from_name = catalog_->known(n.parent, progress_)
                                          ? read_text_entry(memory, text_res_, text_group(from.type), from.id).value_or("?")
                                          : "????";
        materials("Upgrade", n.upgrade);
        y += 10.0f;
        painter.text(x + 6.0f, y, fit_text(painter, "from " + from_name, 6.8f, w - 10.0f), 6.8f, kMhDimText, 0.95f);
    }
}

} // namespace mhf::mhfu
