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
constexpr int kTierPoints[] = {-20, -15, -10, 10, 15, 20}; // where a tree's skills turn on
constexpr std::size_t kSkillLines = 7u;                    // fits cleanly inside kRightY + kRightH (254) above help bar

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

// A set's name: the words its pieces' names start with ("Rathalos Helm", "Rathalos Mail" -> "Rathalos"), keeping
// any shared trailing rank suffix (" S", " U", " X", " Z"). When only one piece is discovered, strips common part nouns.
std::string set_label(const std::array<std::string, kArmorParts> &names) {
    static constexpr const char *kPartSuffixes[] = {
        " Helm",    " Cap",     " Headgear", " Mask",      " Hood",    " Hat",      " Crown",
        " Mail",    " Vest",    " Suit",     " Plate",     " Jacket",  " Jerkin",   " Tunic",
        " Vambraces", " Guards", " Braces",   " Gloves",    " Gauntlets", " Fists",
        " Tassets", " Coat",    " Faulds",   " Waist",     " Belt",    " Sash",     " Skirt",
        " Greaves", " Leggings", " Boots",   " Sabatons",  " Shoes",   " Treads",   " Pants",
    };
    static constexpr const char *kRankSuffixes[] = {" S", " U", " X", " Z"};
    std::string common;
    std::string common_rank;
    int count = 0;
    for (const std::string &raw_name : names) {
        if (raw_name.empty()) continue;
        const std::string name = normalize_armor_name(raw_name);
        std::string rank;
        for (const char *rs : kRankSuffixes) {
            if (name.size() > 2u && name.compare(name.size() - 2u, 2u, rs) == 0) {
                rank = rs;
                break;
            }
        }
        ++count;
        if (count == 1) {
            common = name;
            common_rank = rank;
            continue;
        }
        if (common_rank != rank) common_rank.clear();
        std::size_t n = 0;
        while (n < common.size() && n < name.size() && common[n] == name[n]) ++n;
        // Back to a word boundary: whole words only.
        if (n < common.size() && !(n < name.size() && name[n] == ' ' && common[n] == ' ')) {
            while (n > 0 && common[n - 1] != ' ') --n;
        }
        common.resize(n);
    }
    while (!common.empty() && common.back() == ' ') common.pop_back();
    if (count == 1) {
        std::string base = common_rank.empty() ? common : common.substr(0u, common.size() - common_rank.size());
        for (const char *suffix : kPartSuffixes) {
            const std::size_t slen = std::char_traits<char>::length(suffix);
            if (base.size() > slen && base.compare(base.size() - slen, slen, suffix) == 0) {
                base.resize(base.size() - slen);
                common = base + common_rank;
                break;
            }
        }
    } else if (!common.empty() && !common_rank.empty() &&
               (common.size() < 2u || common.compare(common.size() - 2u, 2u, common_rank) != 0)) {
        common += common_rank;
    }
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

// Rows of one rarity, or with a skill search the sets of every rarity with points in it, the most first.
void SmithyTree::show_armor(std::int16_t focus) {
    const auto &sets = armor_sets_;
    armor_rows_.clear();
    for (std::size_t s = 0; s < sets.size(); ++s) {
        const ArmorSet &set = sets[s];
        if ((set.flags & armor_mask()) == 0u || (set.flags & progress_.gender) == 0u) continue;
        if (armor_search_ == 0u && set.rarity != armor_rarity_) continue;
        ArmorRow row;
        row.set = s;
        bool any_known = false;
        bool has_focus = false;
        for (std::size_t c = 0; c < kArmorParts; ++c) {
            const std::int16_t piece = set.pieces[static_cast<std::size_t>(kColumnParts[c])];
            if (focus != kNoNode && piece == focus) has_focus = true;
            if (armor_known(piece)) {
                row.names[c] = armor_name(piece);
                any_known = true;
            }
        }
        // MH Wilds-style progression: hide completely undiscovered sets (0/5 pieces unlocked).
        if (!any_known && !has_focus) continue;
        set_skills(row);
        if (armor_search_ != 0u && row.searched <= 0) continue;
        row.label = set_label(row.names);
        armor_rows_.push_back(std::move(row));
    }
    if (armor_search_ != 0u) {
        std::stable_sort(armor_rows_.begin(), armor_rows_.end(), [&](const ArmorRow &a, const ArmorRow &b) {
            return a.searched != b.searched ? a.searched > b.searched : sets[a.set].rarity < sets[b.set].rarity;
        });
    }
    bool focused = false;
    for (std::size_t r = 0; r < armor_rows_.size() && !focused && focus != kNoNode; ++r) {
        const auto &pieces = sets[armor_rows_[r].set].pieces;
        for (std::size_t c = 0; c < kArmorParts && !focused; ++c) {
            if (pieces[static_cast<std::size_t>(kColumnParts[c])] != focus) continue;
            armor_row_ = r;
            armor_col_ = c;
            focused = true;
        }
    }
    if (!focused) armor_row_ = std::min(armor_row_, armor_rows_.empty() ? 0u : armor_rows_.size() - 1u);
    move_armor(0u);
}

int SmithyTree::tree_points(const ArmorPiece &piece, std::uint8_t tree) noexcept {
    int points = 0;
    for (const SkillPoints &s : piece.skills) {
        if (s.tree == tree) points += s.points;
    }
    return points;
}

// What the set's discovered pieces come to per tree, once per row (the panel draws from it every frame).
void SmithyTree::set_skills(ArmorRow &row) const {
    const ArmorSet &set = armor_sets_[row.set];
    row.skills.clear();
    row.all_known = true;
    for (std::size_t c = 0; c < kArmorParts; ++c) {
        const std::int16_t piece = set.pieces[static_cast<std::size_t>(kColumnParts[c])];
        if (piece == kNoNode) continue;
        if (row.names[c].empty()) {
            row.all_known = false;
            continue;
        }
        for (const SkillPoints &s : catalog_->armor()[static_cast<std::size_t>(piece)].skills) {
            if (s.tree == 0u) continue;
            auto it = std::find_if(row.skills.begin(), row.skills.end(), [&](const SetSkill &k) { return k.tree == s.tree; });
            if (it == row.skills.end()) row.skills.push_back({s.tree, s.points, 0u});
            else it->points += s.points;
        }
    }
    row.searched = 0;
    for (SetSkill &k : row.skills) {
        k.skill = catalog_->skill(k.tree, k.points);
        if (k.tree == armor_search_) row.searched = k.points;
    }
    std::stable_sort(row.skills.begin(), row.skills.end(), [](const SetSkill &a, const SetSkill &b) {
        return (a.skill != 0u) != (b.skill != 0u) ? a.skill != 0u : a.points > b.points;
    });
}

// The tab and class of the focused piece's set (else the hunter's weapon), then its rows.
void SmithyTree::show_armor_on(std::int16_t focus) {
    armor_gunner_ = progress_.weapon_type == kGunnerType;
    armor_row_ = armor_col_ = 0u;
    armor_scroll_ = 0;
    for (const ArmorSet &set : armor_sets_) {
        if (focus == kNoNode || std::find(set.pieces.begin(), set.pieces.end(), focus) == set.pieces.end()) continue;
        armor_rarity_ = set.rarity;
        if ((set.flags & armor_mask()) == 0u) armor_gunner_ = !armor_gunner_;
        break;
    }
    show_armor(focus);
    if (armor_search_ == 0u && armor_rows_.empty()) step_armor_rarity(1);
}

void SmithyTree::rebuild_search_trees() {
    std::vector<bool> seen(tree_names_.size(), false);
    for (std::size_t i = 0; i < catalog_->armor().size(); ++i) {
        const ArmorPiece &a = catalog_->armor()[i];
        if ((a.flags & armor_mask()) == 0u || (a.flags & progress_.gender) == 0u) continue;
        if (!armor_known(static_cast<std::int16_t>(i))) continue;
        for (const SkillPoints &s : a.skills) {
            if (s.tree != 0u && s.points > 0 && s.tree < seen.size()) seen[s.tree] = true;
        }
    }
    search_trees_.assign(1u, 0u);
    for (std::size_t t = 1; t < seen.size(); ++t) {
        if (seen[t]) search_trees_.push_back(static_cast<std::uint8_t>(t));
    }
    std::sort(search_trees_.begin() + 1, search_trees_.end(),
              [&](std::uint8_t a, std::uint8_t b) { return tree_name(a) < tree_name(b); });
}

// Triangle: the trees with points on a discovered piece this class and gender can wear, by name.
void SmithyTree::open_search() {
    rebuild_search_trees();
    const auto at = std::find(search_trees_.begin(), search_trees_.end(), armor_search_);
    search_cursor_ = at == search_trees_.end() ? 0u : static_cast<std::size_t>(at - search_trees_.begin());
    search_scroll_ = std::max(0, static_cast<int>(search_cursor_) - kVisibleRows / 2);
    search_open_ = true;
}

void SmithyTree::poll_search(std::uint32_t pressed, std::uint32_t moved) {
    if ((pressed & (kCross | kTriangle | kSelect)) != 0u) {
        search_open_ = false;
        return;
    }
    if ((pressed & kCircle) != 0u) {
        search_open_ = false;
        const std::int16_t at = armor_at();
        armor_search_ = search_trees_[search_cursor_];
        armor_row_ = 0u;
        armor_scroll_ = 0;
        show_armor(at);
        if (armor_search_ == 0u && armor_rows_.empty()) step_armor_rarity(1);
        return;
    }
    const int last = static_cast<int>(search_trees_.size()) - 1;
    int cursor = static_cast<int>(search_cursor_);
    if ((moved & kUp) != 0u) --cursor;
    if ((moved & kDown) != 0u) ++cursor;
    if ((moved & kLTrigger) != 0u) cursor -= kVisibleRows;
    if ((moved & kRTrigger) != 0u) cursor += kVisibleRows;
    search_cursor_ = static_cast<std::size_t>(std::clamp(cursor, 0, last));
    const int row = static_cast<int>(search_cursor_);
    search_scroll_ = std::max(0, std::clamp(search_scroll_, row - kVisibleRows + 1, row));
}

// L/R while searching: the next tree in the search list.
void SmithyTree::step_search(int step) {
    if (search_trees_.size() < 2u) return;
    const auto at = std::find(search_trees_.begin() + 1, search_trees_.end(), armor_search_);
    const auto n = static_cast<std::ptrdiff_t>(search_trees_.size() - 1u);
    const std::ptrdiff_t i = at == search_trees_.end() ? 0 : at - search_trees_.begin() - 1;
    armor_search_ = search_trees_[static_cast<std::size_t>((i + step + n) % n + 1)];
    armor_row_ = 0u;
    armor_scroll_ = 0;
    show_armor(kNoNode);
}

// L/R: the next rarity with at least one discovered set for this class and gender.
void SmithyTree::step_armor_rarity(int step) {
    const auto has_sets = [&](std::uint8_t rarity, bool require_known) {
        return std::any_of(armor_sets_.begin(), armor_sets_.end(), [&](const ArmorSet &set) {
            if (set.rarity != rarity || (set.flags & armor_mask()) == 0u || (set.flags & progress_.gender) == 0u) {
                return false;
            }
            if (!require_known) return true;
            return std::any_of(set.pieces.begin(), set.pieces.end(),
                               [&](std::int16_t piece) { return armor_known(piece); });
        });
    };
    for (int i = 1; i <= kRarities; ++i) {
        const auto rarity = static_cast<std::uint8_t>((armor_rarity_ + kRarities + step * i) % kRarities);
        if (!has_sets(rarity, true)) continue;
        armor_rarity_ = rarity;
        armor_row_ = 0u;
        armor_scroll_ = 0;
        return show_armor(kNoNode);
    }
    for (int i = 1; i <= kRarities; ++i) {
        const auto rarity = static_cast<std::uint8_t>((armor_rarity_ + kRarities + step * i) % kRarities);
        if (!has_sets(rarity, false)) continue;
        armor_rarity_ = rarity;
        armor_row_ = 0u;
        armor_scroll_ = 0;
        return show_armor(kNoNode);
    }
}

// Up and down move between sets (snapping to the nearest valid part if the row lacks armor_col_); left and right move
// between the parts a set has.
void SmithyTree::move_armor(std::uint32_t buttons) {
    if (armor_rows_.empty()) return;
    if ((buttons & kUp) != 0u && armor_row_ > 0u) --armor_row_;
    if ((buttons & kDown) != 0u && armor_row_ + 1u < armor_rows_.size()) ++armor_row_;
    const ArmorSet &set = armor_sets_[armor_rows_[armor_row_].set];
    const auto has = [&](std::size_t c) { return set.pieces[static_cast<std::size_t>(kColumnParts[c])] != kNoNode; };
    if (!has(armor_col_)) {
        std::size_t best = armor_col_;
        std::size_t best_dist = kArmorParts + 1u;
        for (std::size_t c = 0; c < kArmorParts; ++c) {
            if (!has(c)) continue;
            const std::size_t dist = c > armor_col_ ? c - armor_col_ : armor_col_ - c;
            if (dist < best_dist) {
                best_dist = dist;
                best = c;
            }
        }
        armor_col_ = best;
    }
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

// Every piece's name, read once (the sets are made from them).
void SmithyTree::read_armor_names(const psprecomp::GuestMemory &memory) {
    armor_names_.clear();
    armor_names_.reserve(catalog_->armor().size());
    for (const ArmorPiece &a : catalog_->armor()) {
        armor_names_.push_back(game_text(memory, armor_text_group(a.part), a.id).value_or("Armor " + std::to_string(a.id)));
    }
}

const std::string &SmithyTree::armor_name(std::int16_t piece) const { return armor_names_[static_cast<std::size_t>(piece)]; }

// The skill tree names and the names of the skills they turn on, read once with the sets.
void SmithyTree::read_skill_names(const psprecomp::GuestMemory &memory) {
    // Without the activation table: as far as the trees the armor uses.
    std::size_t trees = catalog_->skill_trees();
    for (const ArmorPiece &a : catalog_->armor()) {
        for (const SkillPoints &s : a.skills) trees = std::max<std::size_t>(trees, s.tree + 1u);
    }
    tree_names_.assign(trees, {});
    skill_names_.assign(256u, {});
    for (std::size_t t = 1; t < trees; ++t) {
        tree_names_[t] = game_text(memory, 0u, kFirstSkillTreeText + static_cast<std::uint32_t>(t))
                             .value_or("Skill " + std::to_string(t));
        for (const int points : kTierPoints) {
            const std::uint8_t skill = catalog_->skill(static_cast<std::uint8_t>(t), points);
            if (skill != 0u && skill_names_[skill].empty()) {
                skill_names_[skill] = game_text(memory, 0u, kFirstSkillText + skill).value_or(tree_names_[t]);
            }
        }
    }
}

const std::string &SmithyTree::tree_name(std::uint8_t tree) const {
    static const std::string kUnknown = "????";
    return tree < tree_names_.size() && !tree_names_[tree].empty() ? tree_names_[tree] : kUnknown;
}

const std::string &SmithyTree::skill_text(std::uint8_t skill) const {
    return skill < skill_names_.size() && !skill_names_[skill].empty() ? skill_names_[skill] : tree_name(0u);
}

void SmithyTree::draw_armor(mhf::overlay::Painter &painter) {
    painter.text(kRightX + 12.0f, kRightY + 18.0f, "Armor", 8.4f, kMhHeaderYellow, 1.0f, true);
    if (armor_search_ != 0u) {
        painter.text(kRightX + 52.0f, kRightY + 18.0f, fit_text(painter, tree_name(armor_search_), 8.0f, 58.0f), 8.0f,
                     kMhOkText, 1.0f, true);
    } else {
        painter.text(kRightX + 52.0f, kRightY + 18.0f, "Rare " + std::to_string(armor_rarity_ + 1u), 8.0f,
                     rarity_color(armor_rarity_), 1.0f, true);
    }
    painter.text(kRightX + 112.0f, kRightY + 17.5f, armor_gunner_ ? "Gunner" : "Blademaster", 7.4f, kMhWhite, 0.95f, true);

    painter.rect(kTreeX - 2.0f, kTreeY - 2.0f, kTreeW + 4.0f, kTreeH + 4.0f, kMhCellBg, 0.55f);
    if (search_open_) return draw_search(painter);
    const float cols_x = kTreeX + kLabelW + 4.0f;
    for (std::size_t c = 0; c < kArmorParts; ++c) {
        const LoadoutSprite &icon = part_icon(icons_, kColumnParts[c]);
        if (icon.valid()) draw_tinted_icon(painter, cols_x + static_cast<float>(c) * kColPitch + 5.0f, kTreeY, 11.0f, icon, kMhWhite);
    }
    if (armor_rows_.empty()) {
        painter.text(kTreeX + 8.0f, kTreeY + kHeadH + 12.0f, armor_search_ != 0u ? "No discovered set has it" : "No sets",
                     8.0f, kMhDimText, 0.9f);
        return;
    }
    const auto &sets = armor_sets_;
    for (int r = armor_scroll_; r < static_cast<int>(armor_rows_.size()) && r < armor_scroll_ + kVisibleRows; ++r) {
        const ArmorRow &row = armor_rows_[static_cast<std::size_t>(r)];
        const ArmorSet &set = sets[row.set];
        const float y = kTreeY + kHeadH + static_cast<float>(r - armor_scroll_) * kRowPitch;
        const bool any_known = row.label != "????";
        float label_w = kLabelW - 4.0f;
        if (armor_search_ != 0u) { // the set's points in the searched tree, at the label's end
            const std::string pts = signed_text(row.searched);
            const float pw = painter.measure(pts, 6.6f, true);
            const bool on = catalog_->skill(armor_search_, row.searched) != 0u;
            painter.text(kTreeX + kLabelW - pw - 1.0f, y + 9.5f, pts, 6.6f, on ? kMhOkText : kMhWhite, 1.0f, true);
            label_w -= pw + 3.0f;
        }
        painter.text(kTreeX + 2.0f, y + 9.5f, fit_text(painter, row.label, 6.6f, label_w), 6.6f,
                     any_known ? rarity_color(set.rarity) : kMhDimText, any_known ? 1.0f : 0.8f);
        for (std::size_t c = 0; c < kArmorParts; ++c) {
            const std::int16_t piece = set.pieces[static_cast<std::size_t>(kColumnParts[c])];
            const float x = cols_x + static_cast<float>(c) * kColPitch;
            const bool here = static_cast<std::size_t>(r) == armor_row_ && c == armor_col_;
            if (piece == kNoNode) {
                if (here) {
                    draw_mh_select_bar(painter, x, y, kCellW, kRowH);
                    draw_rect_border(painter, x, y, kCellW, kRowH, 1.0f, kMhArrowGreen, 0.9f);
                }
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
            // While searching, the pieces without the skill are faint.
            const bool helps = armor_search_ == 0u || tree_points(a, armor_search_) > 0;
            if (icon.valid()) {
                draw_tinted_icon(painter, x + 2.0f, y + 1.5f, kRowH - 3.0f, icon, known ? rarity_color(a.rarity) : kMhDimText,
                                 known && helps ? 1.0f : 0.45f);
            }
            if (!known) painter.text(x + 13.0f, y + 9.5f, "?", 6.6f, kMhDimText, 0.9f);
            if (wished(static_cast<std::uint8_t>(a.part), a.id)) {
                painter.rect(x + 1.0f, y + 1.0f, 1.6f, kRowH - 2.0f, kMhHeaderYellow, 1.0f);
            }
            constexpr float kBadge = 7.0f;
            if (owned) draw_owned_badge(painter, x + kCellW - kBadge - 1.0f, y + (kRowH - kBadge) * 0.5f, kBadge);
            const bool forge_ready = !progress_.box_full && zenny_shown_ >= a.price &&
                                     SmithyCatalog::forge_status(a.forge, progress_) == ForgeStatus::kReady;
            bool upgrade_ready = false;
            if (const auto *box_armor = progress_.armor_in_box(piece)) {
                if (const auto up = catalog_->armor_next_upgrade(piece, box_armor->level, progress_.g_rank)) {
                    upgrade_ready = zenny_shown_ >= up->cost && progress_.count(up->sphere.item) >= up->sphere.count;
                }
            }
            if (known && (forge_ready || upgrade_ready)) {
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
// The search list in the grid's place: every set, then the trees, with the skill +10 points turn on.
void SmithyTree::draw_search(mhf::overlay::Painter &painter) {
    painter.text(kTreeX + 4.0f, kTreeY + 9.0f, "Skill search", 7.4f, kMhHeaderYellow, 1.0f, true);
    for (int r = search_scroll_; r < static_cast<int>(search_trees_.size()) && r < search_scroll_ + kVisibleRows; ++r) {
        const std::uint8_t tree = search_trees_[static_cast<std::size_t>(r)];
        const float y = kTreeY + kHeadH + static_cast<float>(r - search_scroll_) * kRowPitch;
        const bool here = static_cast<std::size_t>(r) == search_cursor_;
        if (here) draw_mh_select_bar(painter, kTreeX, y, kTreeW, kRowH);
        if (tree == 0u) {
            painter.text(kTreeX + 6.0f, y + 9.5f, "Every set (by rarity)", 6.8f, kMhWhite, 0.95f);
            continue;
        }
        painter.text(kTreeX + 6.0f, y + 9.5f, tree_name(tree), 6.8f, tree == armor_search_ ? kMhOkText : kMhWhite, 0.95f);
        const std::uint8_t skill = catalog_->skill(tree, 10);
        if (skill != 0u) {
            painter.text(kTreeX + kTreeW * 0.45f, y + 9.5f, fit_text(painter, skill_text(skill), 6.6f, kTreeW * 0.55f - 6.0f),
                         6.6f, kMhDimText, 0.9f);
        }
    }
    const int total = static_cast<int>(search_trees_.size());
    if (total > kVisibleRows) {
        const float area = kTreeH - kHeadH;
        const float start = area * static_cast<float>(search_scroll_) / static_cast<float>(total);
        const float size = std::max(6.0f, area * static_cast<float>(kVisibleRows) / static_cast<float>(total));
        painter.rect(kTreeX + kTreeW + 0.5f, kTreeY + kHeadH + start, 1.5f, size, kMhBrassLight, 0.8f);
    }
}

void SmithyTree::draw_armor_info(mhf::overlay::Painter &painter) {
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
    const bool owned = progress_.owns_armor(at);
    const auto *box_armor = progress_.armor_in_box(at);
    std::string owned_badge;
    if (box_armor != nullptr) {
        const std::uint8_t max_lv = catalog_->armor_max_level(at, progress_.g_rank);
        owned_badge = "Lv " + std::to_string(box_armor->level + 1u) + "/" + std::to_string(max_lv + 1u);
    } else if (owned) {
        owned_badge = "Owned";
    }
    const float badge_w = owned_badge.empty() ? 0.0f : painter.measure(owned_badge, 6.8f, true) + 4.0f;
    painter.text(x + 96.0f, y,
                 fit_text(painter, "You have " + std::to_string(zenny_shown_) + "z", 6.8f,
                          w - 96.0f - (badge_w > 0.0f ? badge_w + 2.0f : 2.0f)),
                 6.8f, kMhDimText, 0.95f);
    if (!owned_badge.empty()) {
        painter.text(x + w - badge_w + 4.0f, y, owned_badge, 6.8f, kMhBrassLight, 0.95f, true);
    }

    constexpr float kSize = 7.0f, kLine = 10.0f;
    y += kLine + 1.0f;
    const float dw = painter.text(x, y, "Defense", kSize, kMhDimText, 0.95f);
    const std::uint16_t cur_def =
        box_armor ? catalog_->armor_defense(at, box_armor->level, progress_.g_rank) : std::uint16_t{a.defense};
    const std::string def_txt =
        box_armor && box_armor->level > 0u ? std::to_string(cur_def) + " (" + std::to_string(a.defense) + ")"
                                           : std::to_string(cur_def);
    painter.text(x + dw + 3.0f, y, def_txt, kSize, kMhWhite, 1.0f, true);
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
        painter.text(px, py, fit_text(painter, tree_name(s.tree), 6.6f, w * 0.5f - pw - 8.0f), 6.6f,
                     s.tree == armor_search_ ? kMhOkText : kMhWhite, 0.95f);
        painter.text(px + w * 0.5f - pw - 6.0f, py, pts, 6.6f, s.points > 0 ? kMhOkText : kMhErrText, 1.0f, true);
        ++shown;
    }
}

// The set's skill points over its discovered pieces: skills that are on first, named after the skill.
void SmithyTree::draw_set_skills(mhf::overlay::Painter &painter, float x, float y, float w) {
    if (armor_rows_.empty()) return;
    const ArmorRow &row = armor_rows_[armor_row_];
    y += 4.0f;
    painter.rect(x, y, w, 0.7f, kMhRuleGreen, 0.8f);
    y += 9.0f;
    painter.text(x + 2.0f, y, row.all_known ? "Set skills" : "Set skills (so far)", 7.0f, kMhHeaderYellow, 1.0f, true);
    for (std::size_t i = 0; i < row.skills.size() && i < kSkillLines; ++i) {
        y += 9.0f;
        const SetSkill &k = row.skills[i];
        const std::string pts = signed_text(k.points);
        const float pw = painter.measure(pts, 6.6f);
        const auto colour = k.skill == 0u ? kMhDimText : k.points > 0 ? kMhOkText : kMhErrText;
        const std::string &name = k.skill != 0u ? skill_text(k.skill) : tree_name(k.tree);
        painter.text(x + 4.0f, y, fit_text(painter, name, 6.6f, w - pw - 12.0f), 6.6f, k.skill != 0u ? colour : kMhWhite,
                     k.skill != 0u ? 1.0f : 0.7f);
        painter.text(x + w - pw - 2.0f, y, pts, 6.6f, colour, 1.0f);
    }
}

} // namespace mhf::mhfu
