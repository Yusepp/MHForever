#include "smithy_wishlist.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace mhf::mhfu {
namespace {

[[nodiscard]] bool is_weapon(const Wish &wish) noexcept {
    return wish.type == kBlademasterType || wish.type == kGunnerType;
}

[[nodiscard]] bool valid(const Wish &wish) noexcept {
    return is_weapon(wish) ? SmithyCatalog::node_index(wish.type, wish.id) != kNoNode
                           : SmithyCatalog::armor_index(wish.type, wish.id) != kNoNode;
}

} // namespace

void Wishlist::load(std::string path) {
    path_ = std::move(path);
    wishes_.clear();
    std::ifstream in(path_);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream iss(line);
        unsigned type = 0, id = 0;
        if (!(iss >> type >> id) || type > 0xFFu || id > 0xFFFFu) continue;
        const Wish wish{static_cast<std::uint8_t>(type), static_cast<std::uint16_t>(id)};
        if (valid(wish) && !contains(wish)) wishes_.push_back(wish);
    }
    ++version_;
}

bool Wishlist::contains(const Wish &wish) const noexcept {
    return std::find(wishes_.begin(), wishes_.end(), wish) != wishes_.end();
}

bool Wishlist::toggle(const Wish &wish) {
    if (contains(wish)) {
        remove(wish);
        return false;
    }
    if (!valid(wish)) return false;
    wishes_.push_back(wish);
    changed();
    return true;
}

void Wishlist::add(std::span<const Wish> wishes) {
    const std::size_t before = wishes_.size();
    for (const Wish &wish : wishes) {
        if (valid(wish) && !contains(wish)) wishes_.push_back(wish);
    }
    if (wishes_.size() != before) changed();
}

void Wishlist::remove(const Wish &wish) {
    const auto at = std::find(wishes_.begin(), wishes_.end(), wish);
    if (at == wishes_.end()) return;
    wishes_.erase(at);
    changed();
}

void Wishlist::changed() {
    ++version_;
    if (path_.empty()) return;
    const std::string tmp = path_ + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return;
        out << "# MHForever smithy wishlist (type id)\n";
        for (const Wish &wish : wishes_) out << unsigned{wish.type} << ' ' << wish.id << '\n';
        out.close();
        if (!out.good()) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path_, ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

const Materials *wish_cost(const SmithyCatalog &catalog, const Wish &wish, std::span<const Wish> wishes,
                           const HunterProgress &progress) noexcept {
    if (!is_weapon(wish)) {
        const std::int16_t piece = SmithyCatalog::armor_index(wish.type, wish.id);
        if (piece == kNoNode || static_cast<std::size_t>(piece) >= catalog.armor().size()) return nullptr;
        const ForgeRecipe &forge = catalog.armor()[static_cast<std::size_t>(piece)].forge;
        return forge.exists ? &forge.materials : nullptr;
    }
    const std::int16_t index = SmithyCatalog::node_index(wish.type, wish.id);
    if (index == kNoNode || static_cast<std::size_t>(index) >= catalog.weapons().size()) return nullptr;
    const WeaponNode &n = catalog.weapons()[static_cast<std::size_t>(index)];
    if (n.parent != kNoNode) {
        const WeaponNode &parent = catalog.weapons()[static_cast<std::size_t>(n.parent)];
        const bool parent_wished = std::find(wishes.begin(), wishes.end(), Wish{parent.type, parent.id}) != wishes.end();
        if (!n.forge.exists || parent_wished || progress.owns(static_cast<std::size_t>(n.parent))) return &n.upgrade;
    }
    return n.forge.exists ? &n.forge.materials : nullptr;
}

bool wish_ready(const SmithyCatalog &catalog, const Wish &wish, std::span<const Wish> wishes,
                const HunterProgress &progress) noexcept {
    const Materials *cost = wish_cost(catalog, wish, wishes, progress);
    const auto has_mat = [](const Materials &mats) {
        return std::any_of(mats.begin(), mats.end(), [](const Material &m) { return m.item != 0u; });
    };
    if (is_weapon(wish)) {
        const std::int16_t index = SmithyCatalog::node_index(wish.type, wish.id);
        if (index == kNoNode || static_cast<std::size_t>(index) >= catalog.weapons().size()) return false;
        const WeaponNode &n = catalog.weapons()[static_cast<std::size_t>(index)];
        if (cost == &n.upgrade) {
            const bool can_upgrade = n.parent != kNoNode && progress.owns(static_cast<std::size_t>(n.parent)) &&
                                     has_mat(n.upgrade) && SmithyCatalog::materials_in_hand(n.upgrade, progress);
            if (can_upgrade) return true;
            // Direct forge still counts when the player already has its forge materials.
            return n.forge.exists && SmithyCatalog::forge_status(n.forge, progress) == ForgeStatus::kReady;
        }
        return n.forge.exists && SmithyCatalog::forge_status(n.forge, progress) == ForgeStatus::kReady;
    }
    return cost && has_mat(*cost) && SmithyCatalog::materials_in_hand(*cost, progress);
}

std::vector<WishNeed> wish_needs(const SmithyCatalog &catalog, std::span<const Wish> wishes,
                                 const HunterProgress &progress) {
    std::vector<WishNeed> needs;
    for (const Wish &wish : wishes) {
        const Materials *cost = wish_cost(catalog, wish, wishes, progress);
        if (!cost) continue;
        for (const Material &m : *cost) {
            if (m.item == 0u || m.count == 0u) continue;
            auto at = std::find_if(needs.begin(), needs.end(), [&](const WishNeed &n) { return n.item == m.item; });
            if (at == needs.end()) at = needs.insert(needs.end(), {m.item, 0u, progress.count(m.item)});
            at->need += m.count;
        }
    }
    return needs;
}

std::vector<Wish> wish_line(const SmithyCatalog &catalog, const Wish &wish, const HunterProgress &progress) {
    std::vector<Wish> line;
    std::int16_t at = is_weapon(wish) ? SmithyCatalog::node_index(wish.type, wish.id) : kNoNode;
    // Parents never loop in the game's tables, but a bound keeps a damaged table from hanging the tree.
    for (std::size_t guard = 0; at != kNoNode && guard < catalog.weapons().size(); ++guard) {
        if (static_cast<std::size_t>(at) >= catalog.weapons().size() || progress.owns(static_cast<std::size_t>(at))) {
            break;
        }
        const WeaponNode &n = catalog.weapons()[static_cast<std::size_t>(at)];
        line.push_back({n.type, n.id});
        at = n.parent;
    }
    std::reverse(line.begin(), line.end());
    return line;
}

} // namespace mhf::mhfu
