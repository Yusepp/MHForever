// The smithy tree's armor screen: one tab per rarity, a row per set, a column per part (see smithy_tree.hpp).

#include "smithy_tree.hpp"

#include "master_text.hpp"
#include "mh_ui_style.hpp"
#include "smithy_tree_draw.hpp"

#include <algorithm>
#include <cstddef>
#include <utility>

namespace mhf::mhfu {
namespace {

using namespace mhf::psp::buttons;
using namespace smithy_draw;
using mhf::overlay::Color;

// Columns left to right, head to legs, as the game's equipment screens order them.
constexpr std::array<ArmorPart, kArmorParts> kColumnParts{ArmorPart::kHead, ArmorPart::kChest, ArmorPart::kArms,
                                                           ArmorPart::kWaist, ArmorPart::kLegs};
constexpr std::uint8_t kRarities = 10u;
// The grid: part icons over the columns, then a row per set.
constexpr float kHeadH = 13.0f, kRowPitch = 15.0f, kRowH = 13.0f, kLabelW = 100.0f, kColPitch = 24.0f, kCellW = 22.0f;
constexpr int kVisibleRows = static_cast<int>((kTreeH - kHeadH) / kRowPitch);
constexpr std::uint32_t kFirstSkillTreeText = 806u; // master text group 0: skill tree names, 806 + tree id
constexpr std::uint32_t kFirstSkillText = 906u;     // and the skills they turn on, 906 + skill
// Resistances as stored (fire, water, thunder, ice, dragon) with their element colours.
constexpr const char *kResistNames[] = {"Fire", "Water", "Thndr", "Ice", "Drgn"};
constexpr std::size_t kResistColor[] = {1u, 2u, 3u, 5u, 4u};

std::uint32_t armor_text_group(ArmorPart part) {
    switch (part) {
        case ArmorPart::kHead: return kGroupHead;
        case ArmorPart::kChest: return kGroupChest;
        case ArmorPart::kArms: return kGroupArms;
        case ArmorPart::kWaist: return kGroupWaist;
        case ArmorPart::kLegs: break;
    }
    return kGroupLegs;
}

// A set's name: the words its pieces' names start with ("Rathalos Helm", "Rathalos Mail" -> "Rathalos"), else the
// first name.
std::string set_label(const std::array<std::string, kArmorParts> &names) {
    std::string common;
    bool first = true;
    for (const std::string &name : names) {
        if (name.empty()) continue;
        if (first) {
            common = name;
            first = false;
            continue;
        }
        std::size_t n = 0;
        while (n < common.size() && n < name.size() && common[n] == name[n]) ++n;
        // Back to a word boundary: whole words only.
        if (n < common.size() && !(n < name.size() && name[n] == ' ' && common[n] == ' ')) {
            while (n > 0 && common[n - 1] != ' ') --n;
        }
        common.resize(n);
    }
    while (!common.empty() && common.back() == ' ') common.pop_back();
    if (!common.empty()) return common;
    for (const std::string &name : names) {
        if (!name.empty()) return name;
    }
    return "????";
}

const LoadoutSprite &part_icon(const LoadoutIcons &icons, ArmorPart part) {
    switch (part) {
        case ArmorPart::kHead: return icons.head;
        case ArmorPart::kChest: return icons.chest_armor;
        case ArmorPart::kArms: return icons.arms;
        case ArmorPart::kWaist: return icons.waist;
        case ArmorPart::kLegs: break;
    }
    return icons.legs;
}

} // namespace

bool SmithyTree::armor_known(std::int16_t piece) const noexcept {
    if (piece == kNoNode) return false;
    return progress_.owns_armor(piece) ||
           SmithyCatalog::forge_status(catalog_->armor()[static_cast<std::size_t>(piece)].forge, progress_) !=
               ForgeStatus::kHidden;
}

std::int16_t SmithyTree::armor_at() const noexcept {
    if (armor_rows_.empty()) return kNoNode;
    const ArmorSet &set = armor_sets_[armor_rows_[armor_row_].set];
    return set.pieces[static_cast<std::size_t>(kColumnParts[armor_col_])];
}

std::uint8_t SmithyTree::armor_mask() const noexcept { return armor_gunner_ ? kArmorGunner : kArmorBlademaster; }

void SmithyTree::show_armor(const psprecomp::GuestMemory &memory, std::int16_t focus) {
    const auto &sets = armor_sets_;
    armor_rows_.clear();
    bool focused = false;
    for (std::size_t s = 0; s < sets.size(); ++s) {
        const ArmorSet &set = sets[s];
        if (set.rarity != armor_rarity_ || (set.flags & armor_mask()) == 0u || (set.flags & progress_.gender) == 0u) continue;
        ArmorRow row;
        row.set = s;
        for (std::size_t c = 0; c < kArmorParts; ++c) {
            const std::int16_t piece = set.pieces[static_cast<std::size_t>(kColumnParts[c])];
            if (armor_known(piece)) row.names[c] = armor_name(memory, piece);
            if (piece != kNoNode && piece == focus) {
                armor_row_ = armor_rows_.size();
                armor_col_ = c;
                focused = true;
            }
        }
        row.label = set_label(row.names);
        armor_rows_.push_back(std::move(row));
    }
    if (!focused) armor_row_ = std::min(armor_row_, armor_rows_.empty() ? 0u : armor_rows_.size() - 1u);
    move_armor(0u);
}

// The tab and class of the focused piece's set (else the hunter's weapon), then its rows.
void SmithyTree::show_armor_on(const psprecomp::GuestMemory &memory, std::int16_t focus) {
    armor_gunner_ = progress_.weapon_type == kGunnerType;
    armor_row_ = armor_col_ = 0u;
    armor_scroll_ = 0;
    for (const ArmorSet &set : armor_sets_) {
        if (focus == kNoNode || std::find(set.pieces.begin(), set.pieces.end(), focus) == set.pieces.end()) continue;
        armor_rarity_ = set.rarity;
        if ((set.flags & armor_mask()) == 0u) armor_gunner_ = !armor_gunner_;
        break;
    }
    show_armor(memory, focus);
    if (armor_rows_.empty()) step_armor_rarity(memory, 1);
}

// L/R: the next rarity with sets for this class.
void SmithyTree::step_armor_rarity(const psprecomp::GuestMemory &memory, int step) {
    const auto has_sets = [&](std::uint8_t rarity) {
        return std::any_of(armor_sets_.begin(), armor_sets_.end(), [&](const ArmorSet &set) {
            return set.rarity == rarity && (set.flags & armor_mask()) != 0u && (set.flags & progress_.gender) != 0u;
        });
    };
    for (int i = 1; i <= kRarities; ++i) {
        const auto rarity = static_cast<std::uint8_t>((armor_rarity_ + kRarities + step * i) % kRarities);
        if (!has_sets(rarity)) continue;
        armor_rarity_ = rarity;
        armor_row_ = 0u;
        armor_scroll_ = 0;
        return show_armor(memory, kNoNode);
    }
}

// Up and down move between sets in the same part; left and right between the parts a set has.
void SmithyTree::move_armor(std::uint32_t buttons) {
    if (armor_rows_.empty()) return;
    if ((buttons & kUp) != 0u && armor_row_ > 0u) --armor_row_;
    if ((buttons & kDown) != 0u && armor_row_ + 1u < armor_rows_.size()) ++armor_row_;
    const ArmorSet &set = armor_sets_[armor_rows_[armor_row_].set];
    const auto has = [&](std::size_t c) { return set.pieces[static_cast<std::size_t>(kColumnParts[c])] != kNoNode; };
    if ((buttons & (kLeft | kRight)) != 0u) {
        const bool right = (buttons & kRight) != 0u;
        for (std::size_t c = armor_col_; right ? c + 1u < kArmorParts : c > 0u;) {
            c = right ? c + 1u : c - 1u;
            if (!has(c)) continue;
            armor_col_ = c;
            break;
        }
    }
    const int row = static_cast<int>(armor_row_);
    armor_scroll_ = std::max(0, std::clamp(armor_scroll_, row - kVisibleRows + 1, row));
}

std::optional<std::string> SmithyTree::game_text(const psprecomp::GuestMemory &memory, std::uint32_t group,
                                                 std::uint32_t entry) const {
    if (auto live = read_text_entry(memory, text_res_, group, entry)) return live;
    if (text_archive_) return read_text_entry_from_bytes(*text_archive_, group, entry);
    return std::nullopt;
}

std::string SmithyTree::armor_name(const psprecomp::GuestMemory &memory, std::int16_t piece) const {
    const ArmorPiece &a = catalog_->armor()[static_cast<std::size_t>(piece)];
    return game_text(memory, armor_text_group(a.part), a.id).value_or("Armor " + std::to_string(a.id));
}

std::string SmithyTree::skill_name(const psprecomp::GuestMemory &memory, std::uint8_t tree) const {
    return game_text(memory, 0u, kFirstSkillTreeText + tree).value_or("Skill " + std::to_string(tree));
}

void SmithyTree::draw_armor(mhf::overlay::Painter &painter) {
    painter.text(kRightX + 12.0f, kRightY + 18.0f, "Armor", 8.4f, kMhHeaderYellow, 1.0f, true);
    painter.text(kRightX + 52.0f, kRightY + 18.0f, "Rare " + std::to_string(armor_rarity_ + 1u), 8.0f,
                 rarity_color(armor_rarity_), 1.0f, true);
    painter.text(kRightX + 112.0f, kRightY + 17.5f, armor_gunner_ ? "Gunner" : "Blademaster", 7.4f, kMhWhite, 0.95f, true);

    painter.rect(kTreeX - 2.0f, kTreeY - 2.0f, kTreeW + 4.0f, kTreeH + 4.0f, kMhCellBg, 0.55f);
    const float cols_x = kTreeX + kLabelW + 4.0f;
    for (std::size_t c = 0; c < kArmorParts; ++c) {
        const LoadoutSprite &icon = part_icon(icons_, kColumnParts[c]);
        if (icon.valid()) draw_tinted_icon(painter, cols_x + static_cast<float>(c) * kColPitch + 5.0f, kTreeY, 11.0f, icon, kMhWhite);
    }
    if (armor_rows_.empty()) {
        painter.text(kTreeX + 8.0f, kTreeY + kHeadH + 12.0f, "No sets", 8.0f, kMhDimText, 0.9f);
        return;
    }
    const auto &sets = armor_sets_;
    for (int r = armor_scroll_; r < static_cast<int>(armor_rows_.size()) && r < armor_scroll_ + kVisibleRows; ++r) {
        const ArmorRow &row = armor_rows_[static_cast<std::size_t>(r)];
        const ArmorSet &set = sets[row.set];
        const float y = kTreeY + kHeadH + static_cast<float>(r - armor_scroll_) * kRowPitch;
        const bool any_known = row.label != "????";
        painter.text(kTreeX + 2.0f, y + 9.5f, fit_text(painter, row.label, 6.6f, kLabelW - 4.0f), 6.6f,
                     any_known ? rarity_color(set.rarity) : kMhDimText, any_known ? 1.0f : 0.8f);
        for (std::size_t c = 0; c < kArmorParts; ++c) {
            const std::int16_t piece = set.pieces[static_cast<std::size_t>(kColumnParts[c])];
            const float x = cols_x + static_cast<float>(c) * kColPitch;
            const bool here = static_cast<std::size_t>(r) == armor_row_ && c == armor_col_;
            if (piece == kNoNode) {
                painter.rect(x + kCellW * 0.5f - 3.0f, y + kRowH * 0.5f - 0.5f, 6.0f, 1.0f, kMhBrassDark, 0.8f);
                continue;
            }
            const ArmorPiece &a = catalog_->armor()[static_cast<std::size_t>(piece)];
            const bool known = !row.names[c].empty();
            const bool owned = progress_.owns_armor(piece);
            painter.rect(x, y, kCellW, kRowH, kMhCellBg, 0.9f);
            if (owned) painter.rect(x, y, kCellW, kRowH, kMhBrassDark, 0.35f);
            if (here) draw_mh_select_bar(painter, x, y, kCellW, kRowH);
            draw_rect_border(painter, x, y, kCellW, kRowH, here ? 1.0f : 0.6f,
                             here ? kMhArrowGreen : owned ? kMhBrassLight : kMhBrassDark, 0.9f);
            const LoadoutSprite &icon = part_icon(icons_, a.part);
            if (icon.valid()) {
                draw_tinted_icon(painter, x + 2.0f, y + 1.5f, kRowH - 3.0f, icon, known ? rarity_color(a.rarity) : kMhDimText,
                                 known ? 1.0f : 0.45f);
            }
            if (!known) painter.text(x + 13.0f, y + 9.5f, "?", 6.6f, kMhDimText, 0.9f);
            constexpr float kBadge = 7.0f;
            if (owned) draw_owned_badge(painter, x + kCellW - kBadge - 1.0f, y + (kRowH - kBadge) * 0.5f, kBadge);
            if (known && SmithyCatalog::forge_status(a.forge, progress_) == ForgeStatus::kReady) {
                painter.rect(x + kCellW - (owned ? kBadge + 5.0f : 5.0f), y + 2.0f, 3.0f, 3.0f, kMhArrowGreen, 1.0f);
            }
        }
    }
    // Where the view is in the tab: a thin bar along the right edge.
    const int total = static_cast<int>(armor_rows_.size());
    if (total > kVisibleRows) {
        const float area = kTreeH - kHeadH;
        const float start = area * static_cast<float>(armor_scroll_) / static_cast<float>(total);
        const float size = std::max(6.0f, area * static_cast<float>(kVisibleRows) / static_cast<float>(total));
        painter.rect(kTreeX + kTreeW + 0.5f, kTreeY + kHeadH + start, 1.5f, size, kMhBrassLight, 0.8f);
    }
}

// The piece at the cursor: name, rarity, price, defense, slots, resistances and skill points.
void SmithyTree::draw_armor_info(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory) {
    const float x = kInfoX + 8.0f, w = kInfoW - 16.0f;
    draw_mh_ribbon(painter, kInfoX + 6.0f, kInfoY + 6.0f, kInfoW - 12.0f, 16.0f);
    const std::int16_t at = armor_at();
    if (at == kNoNode) {
        painter.text(x + 2.0f, kInfoY + 18.0f, armor_rows_.empty() ? "" : "No piece", 8.6f, kMhDimText, 0.9f, true);
        return;
    }
    const std::string &name = pick_name();
    if (name.empty()) {
        painter.text(x + 2.0f, kInfoY + 18.0f, "????", 8.6f, kMhDimText, 0.9f, true);
        painter.text(x, kInfoY + 38.0f, "Not discovered yet.", 7.0f, kMhDimText, 0.9f);
        return;
    }
    const ArmorPiece &a = catalog_->armor()[static_cast<std::size_t>(at)];
    painter.text(x + 2.0f, kInfoY + 18.0f, fit_text(painter, name, 8.6f, w - 4.0f), 8.6f, rarity_color(a.rarity), 1.0f, true);
    float y = kInfoY + 34.0f;
    painter.text(x, y, "Rare " + std::to_string(a.rarity + 1u), 6.8f, rarity_color(a.rarity), 0.95f);
    painter.text(x + 46.0f, y, std::to_string(a.price) + "z", 6.8f, kMhWhite, 0.95f);
    painter.text(x + 96.0f, y, "You have " + std::to_string(zenny_shown_) + "z", 6.8f, kMhDimText, 0.95f);
    if (progress_.owns_armor(at)) painter.text(x + w - 30.0f, y, "Owned", 6.8f, kMhBrassLight, 0.95f, true);

    constexpr float kSize = 7.0f, kLine = 10.0f;
    y += kLine + 1.0f;
    const float dw = painter.text(x, y, "Defense", kSize, kMhDimText, 0.95f);
    painter.text(x + dw + 3.0f, y, std::to_string(a.defense), kSize, kMhWhite, 1.0f, true);
    const float sx = x + w * 0.5f;
    const float lw = painter.text(sx, y, "Slots", kSize, kMhDimText, 0.95f);
    for (int s = 0; s < 3; ++s) {
        painter.rrect(sx + lw + 4.0f + static_cast<float>(s) * 8.0f, y - 5.5f, 6.0f, 6.0f, 3.0f, kMhBrassLight, 0.95f,
                      s < a.slots ? 0.0f : 0.8f);
    }
    y += kLine;
    for (std::size_t k = 0; k < a.resist.size(); ++k) {
        const float rx = x + static_cast<float>(k) * (w / 5.0f);
        const float nw = painter.text(rx, y, kResistNames[k], 6.4f, kElementColors[kResistColor[k]], 0.95f);
        const int v = a.resist[k];
        painter.text(rx + nw + 2.0f, y, signed_text(v), 6.4f, v < 0 ? kMhErrText : kMhWhite, 0.95f, true);
    }
    y += kLine;
    // Skill points, two to a line.
    int shown = 0;
    for (const SkillPoints &s : a.skills) {
        if (s.tree == 0u || s.points == 0) continue;
        const float px = x + static_cast<float>(shown % 2) * (w * 0.5f);
        const float py = y + static_cast<float>(shown / 2) * 9.0f;
        const std::string pts = signed_text(s.points);
        const float pw = painter.measure(pts, 6.6f, true);
        painter.text(px, py, fit_text(painter, skill_name(memory, s.tree), 6.6f, w * 0.5f - pw - 8.0f), 6.6f, kMhWhite, 0.95f);
        painter.text(px + w * 0.5f - pw - 6.0f, py, pts, 6.6f, s.points > 0 ? kMhOkText : kMhErrText, 1.0f, true);
        ++shown;
    }
}

// The set's skill points over its discovered pieces, the strongest first.
void SmithyTree::draw_set_skills(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, float x, float y,
                                 float w) {
    if (armor_rows_.empty()) return;
    const ArmorRow &row = armor_rows_[armor_row_];
    const ArmorSet &set = armor_sets_[row.set];
    std::vector<std::pair<std::uint8_t, int>> totals;
    bool all_known = true;
    for (std::size_t c = 0; c < kArmorParts; ++c) {
        const std::int16_t piece = set.pieces[static_cast<std::size_t>(kColumnParts[c])];
        if (piece == kNoNode) continue;
        if (row.names[c].empty()) {
            all_known = false;
            continue;
        }
        for (const SkillPoints &s : catalog_->armor()[static_cast<std::size_t>(piece)].skills) {
            if (s.tree == 0u) continue;
            auto it = std::find_if(totals.begin(), totals.end(), [&](const auto &t) { return t.first == s.tree; });
            if (it == totals.end()) totals.emplace_back(s.tree, s.points);
            else it->second += s.points;
        }
    }
    // Skills that are on come first, then the other trees by points.
    const auto on = [&](const auto &t) { return catalog_->skill(t.first, t.second) != 0u; };
    std::stable_sort(totals.begin(), totals.end(), [&](const auto &a, const auto &b) {
        return on(a) != on(b) ? on(a) : a.second > b.second;
    });
    y += 4.0f;
    painter.rect(x, y, w, 0.7f, kMhRuleGreen, 0.8f);
    y += 9.0f;
    painter.text(x + 2.0f, y, all_known ? "Set skills" : "Set skills (so far)", 7.0f, kMhHeaderYellow, 1.0f, true);
    constexpr std::size_t kLines = 8u;
    for (std::size_t i = 0; i < totals.size() && i < kLines; ++i) {
        y += 9.0f;
        const auto [tree, points] = totals[i];
        const std::uint8_t skill = catalog_->skill(tree, points);
        const std::string pts = signed_text(points);
        const float pw = painter.measure(pts, 6.6f);
        const std::string name = skill != 0u ? game_text(memory, 0u, kFirstSkillText + skill).value_or(skill_name(memory, tree))
                                             : skill_name(memory, tree);
        const auto colour = skill == 0u ? kMhDimText : points > 0 ? kMhOkText : kMhErrText;
        painter.text(x + 4.0f, y, fit_text(painter, name, 6.6f, w - pw - 12.0f), 6.6f, skill != 0u ? colour : kMhWhite,
                     skill != 0u ? 1.0f : 0.7f);
        painter.text(x + w - pw - 2.0f, y, pts, 6.6f, colour, 1.0f);
    }
}

} // namespace mhf::mhfu
