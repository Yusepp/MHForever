#include "smithy_wishlist.hpp"
#include "check.hpp"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

using mhf::mhfu::HunterProgress;
using mhf::mhfu::kBlademasterType;
using mhf::mhfu::SmithyCatalog;
using mhf::mhfu::Wish;
using mhf::mhfu::Wishlist;

// Made-up items and weapons: none of this is game data.
constexpr std::uint16_t kOre = 10u, kBone = 11u, kScale = 12u;

// Weapon 0 is forged from 2 ore; 1 upgrades from 0 with 3 bone, or is forged from 1 scale; 2 upgrades from 1 with
// 1 scale and 1 ore. An armor piece (legs, id 4) is forged from 2 bone.
SmithyCatalog sample() {
    std::vector<mhf::mhfu::WeaponNode> weapons(3);
    for (std::uint16_t i = 0; i < 3; ++i) {
        weapons[i].type = kBlademasterType;
        weapons[i].id = i;
    }
    weapons[0].forge = {true, 1u, 0u, 0u, {{{kOre, 2u}}}};
    weapons[1].parent = 0;
    weapons[1].upgrade = {{{kBone, 3u}}};
    weapons[1].forge = {true, 1u, 0u, 1u, {{{kScale, 1u}}}};
    weapons[2].parent = 1;
    weapons[2].upgrade = {{{kScale, 1u}, {kOre, 1u}}};
    std::vector<mhf::mhfu::ArmorPiece> armor(mhf::mhfu::kArmorPieces[0]);
    armor[4].id = 4u;
    armor[4].forge = {true, 1u, 0u, 0u, {{{kBone, 2u}}}};
    return SmithyCatalog(std::move(weapons), std::move(armor));
}

HunterProgress hunter(bool owns_first) {
    HunterProgress p;
    p.held.assign(32u, 0u);
    p.held[kOre] = 5u;
    p.held[kBone] = 1u;
    p.owned.assign(3u, false);
    p.owned[0] = owns_first;
    return p;
}

// The cost follows the line: upgrade from an owned or wished parent, else forge.
void test_costs_and_needs() {
    const SmithyCatalog catalog = sample();
    const Wish w0{kBlademasterType, 0}, w1{kBlademasterType, 1}, w2{kBlademasterType, 2}, legs{0u, 4u};
    const HunterProgress none = hunter(false), owner = hunter(true);
    const std::vector<Wish> just1{w1};
    MHF_CHECK(mhf::mhfu::wish_cost(catalog, w1, just1, none) == &catalog.weapons()[1].forge.materials);
    MHF_CHECK(mhf::mhfu::wish_cost(catalog, w1, just1, owner) == &catalog.weapons()[1].upgrade);
    const std::vector<Wish> line{w0, w1};
    MHF_CHECK(mhf::mhfu::wish_cost(catalog, w1, line, none) == &catalog.weapons()[1].upgrade);
    // No forge recipe: always the upgrade.
    MHF_CHECK(mhf::mhfu::wish_cost(catalog, w2, std::vector<Wish>{w2}, none) == &catalog.weapons()[2].upgrade);
    MHF_CHECK(mhf::mhfu::wish_cost(catalog, legs, std::vector<Wish>{legs}, none) == &catalog.armor()[4].forge.materials);

    const std::vector<Wish> all{w0, w1, w2, legs};
    const auto needs = mhf::mhfu::wish_needs(catalog, all, none);
    MHF_CHECK(needs.size() == 3u);
    MHF_CHECK(needs[0].item == kOre && needs[0].need == 3u && needs[0].have == 5u);
    MHF_CHECK(needs[1].item == kBone && needs[1].need == 5u && needs[1].have == 1u);
    MHF_CHECK(needs[2].item == kScale && needs[2].need == 1u && needs[2].have == 0u);

    // Ready: every material in hand for the cost that applies (2 ore yes; 1 scale no; 2 bone with 1 no).
    MHF_CHECK(mhf::mhfu::wish_ready(catalog, w0, all, none));
    MHF_CHECK(!mhf::mhfu::wish_ready(catalog, w1, just1, none));
    MHF_CHECK(!mhf::mhfu::wish_ready(catalog, legs, all, none));
    // Upgrade-only weapon w2 is not ready without owning its parent w1, even with all upgrade materials in hand.
    HunterProgress rich = hunter(false);
    rich.held[kScale] = 5u;
    MHF_CHECK(!mhf::mhfu::wish_ready(catalog, w2, std::vector<Wish>{w2}, rich));
    rich.owned[1] = true;
    MHF_CHECK(mhf::mhfu::wish_ready(catalog, w2, std::vector<Wish>{w2}, rich));
    // Direct forge materials in hand mark w1 ready even when parent w0 is owned and upgrade mats are missing.
    HunterProgress forge_ready = hunter(true);
    forge_ready.held[kScale] = 1u;
    MHF_CHECK(mhf::mhfu::wish_ready(catalog, w1, std::vector<Wish>{w1}, forge_ready));
}

// The line stops at the first weapon the hunter owns.
void test_line() {
    const SmithyCatalog catalog = sample();
    const auto all = mhf::mhfu::wish_line(catalog, {kBlademasterType, 2}, hunter(false));
    MHF_CHECK(all.size() == 3u && all[0].id == 0u && all[2].id == 2u);
    const auto rest = mhf::mhfu::wish_line(catalog, {kBlademasterType, 2}, hunter(true));
    MHF_CHECK(rest.size() == 2u && rest[0].id == 1u);
    MHF_CHECK(mhf::mhfu::wish_line(catalog, {0u, 4u}, hunter(false)).empty());
}

// What is saved comes back; damaged, unknown and repeated lines are skipped.
void test_file() {
    const auto dir = std::filesystem::temp_directory_path() / "mhf_test_smithy_wishlist";
    std::filesystem::create_directories(dir);
    const std::string path = (dir / "loadouts.txt.wishlist").string();
    std::filesystem::remove(path);
    Wishlist list;
    list.load(path);
    MHF_CHECK(list.wishes().empty());
    const std::uint32_t v = list.version();
    MHF_CHECK(list.toggle({kBlademasterType, 7}) && list.version() != v);
    const Wish more[] = {{kBlademasterType, 7}, {2u, 3u}, {kBlademasterType, 60000u}};
    list.add(more);
    MHF_CHECK(list.wishes().size() == 2u);
    Wishlist again;
    again.load(path);
    MHF_CHECK(again.wishes() == list.wishes());
    MHF_CHECK(!again.toggle({2u, 3u}) && again.wishes().size() == 1u);
    {
        std::ofstream out(path, std::ios::trunc);
        out << "# x\n5 1\n5\n9 1\n5 1\nnope\n0 4\n";
    }
    again.load(path);
    MHF_CHECK(again.wishes().size() == 2u && again.wishes()[1] == (Wish{0u, 4u}));
    std::error_code ec;
    std::filesystem::remove_all(dir, ec);
}

} // namespace

int main() {
    test_costs_and_needs();
    test_line();
    test_file();
    return mhf::test::finish("mhfu_smithy_wishlist");
}
