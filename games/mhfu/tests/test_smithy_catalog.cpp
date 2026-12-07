#include "smithy_catalog.hpp"
#include "check.hpp"

#include <cstdint>
#include <vector>

namespace {

using mhf::mhfu::ForgeStatus;
using mhf::mhfu::SmithyCatalog;

// A made-up layout: none of this is game data.
constexpr std::uint32_t kBladeWeapons = 0x09100000u, kGunWeapons = 0x09110000u, kBladeUpgrades = 0x09120000u,
                        kGunUpgrades = 0x09130000u, kForge = 0x09140000u, kClasses = 0x09150000u,
                        kGameSysPtr = 0x09160000u, kGameSys = 0x09200000u, kMultipliers = 0x09170000u,
                        kSharpGroups = 0x09180000u, kSharpRows = 0x09190000u;
constexpr mhf::mhfu::SmithySymbols kSymbols{kGameSysPtr,   kForge,     kBladeUpgrades, kGunUpgrades, kBladeWeapons,
                                            kGunWeapons,   kClasses,   kMultipliers,   kSharpGroups, kSharpRows};
constexpr std::uint8_t kClassA = 3u, kClassB = 4u;
constexpr std::uint16_t kModelA = 10u, kModelB = 11u;
constexpr std::uint16_t kOre = 100u, kBone = 101u, kKeyScale = 102u;

void blade(psprecomp::GuestMemory &mem, std::uint16_t id, std::uint16_t model, std::uint8_t rarity) {
    const std::uint32_t at = kBladeWeapons + id * 24u;
    mem.store16(at, model);
    mem.store8(at + 2u, rarity);
    mem.store32(at + 4u, 1000u * (rarity + 1u));
    mem.store8(at + 8u, 1u);   // sharpness row
    mem.store8(at + 9u, 2u);   // sharpness level: 150 + 2 * 50
    mem.store16(at + 10u, 50u); // raw attack
    mem.store8(at + 13u, static_cast<std::uint8_t>(-10));
    mem.store8(at + 14u, 3u);
    mem.store8(at + 15u, 25u);
    mem.store8(at + 18u, 2u);
}

void upgrades(psprecomp::GuestMemory &mem, std::uint16_t id, std::vector<std::uint16_t> children,
              std::uint16_t item = 0u, std::uint16_t count = 0u) {
    const std::uint32_t at = kBladeUpgrades + id * 28u;
    mem.store16(at, item);
    mem.store16(at + 2u, count);
    for (std::uint32_t k = 0; k < children.size(); ++k) mem.store16(at + 16u + k * 2u, children[k]);
}

std::uint32_t g_forge_records = 0;
void forge(psprecomp::GuestMemory &mem, std::uint16_t id, std::uint8_t show, std::uint16_t item, std::uint16_t count,
           bool key) {
    const std::uint32_t at = kForge + g_forge_records++ * 26u;
    mem.store8(at, mhf::mhfu::kBlademasterType);
    mem.store8(at + 1u, show);
    mem.store16(at + 2u, id);
    mem.store16(at + 4u, item);
    mem.store16(at + 6u, count);
    mem.store8(at + 20u, key ? 1u : 0u);
    mem.store8(at + 26u, 0xFFu); // the end marker, moved along by the next record
}

// Two lines in class A: 1 -> 2 -> 3 with a branch 1 -> 4, and 5 (needs a key material) -> 6. Class B: 7 (G rank)
// and 8, upgraded from 3 in class A.
SmithyCatalog sample_catalog(psprecomp::GuestMemory &mem) {
    g_forge_records = 0;
    mem.store8(kClasses + kModelA, kClassA);
    mem.store8(kClasses + kModelB, kClassB);
    for (std::uint32_t c = 0; c < mhf::mhfu::kWeaponClasses; ++c) {
        mem.store32(kMultipliers + c * 4u, 100u + c * 10u);
        mem.store32(kSharpGroups + c * 4u, kSharpRows);
    }
    for (std::uint32_t t = 0; t < 7u; ++t) mem.store16(kSharpRows + 14u + t * 2u, static_cast<std::uint16_t>(60u * (t + 1u)));
    for (std::uint16_t id = 1; id <= 6; ++id) blade(mem, id, kModelA, static_cast<std::uint8_t>(id - 1u));
    blade(mem, 7, kModelB, 7u);
    blade(mem, 8, kModelB, 8u);
    upgrades(mem, 1, {2, 4});
    upgrades(mem, 2, {3}, kBone, 1u);
    upgrades(mem, 3, {8}, kBone, 5u);
    upgrades(mem, 4, {}, kOre, 9u);
    upgrades(mem, 5, {6});
    forge(mem, 1, 1u, kOre, 2u, false);
    forge(mem, 5, 0u, kKeyScale, 1u, true);
    forge(mem, 7, 2u, kOre, 1u, false);
    forge(mem, 1, 0u, kBone, 99u, true); // a second record for 1 is ignored, as the forge list does
    auto catalog = SmithyCatalog::read(mem, kSymbols);
    MHF_CHECK(catalog.has_value());
    return *catalog;
}

void test_reads_stats() {
    psprecomp::GuestMemory mem;
    const SmithyCatalog catalog = sample_catalog(mem);
    const auto &st = catalog.weapons()[2].stats;
    MHF_CHECK(st.attack == 50u * (100u + kClassA * 10u) / 100u);
    MHF_CHECK(st.affinity == -10 && st.element == 3u && st.element_value == 250u && st.slots == 2u);
    MHF_CHECK(st.sharpness_max == 250u && st.sharpness[0] == 60u && st.sharpness[6] == 420u);
}

void test_reads_lines_and_branches() {
    psprecomp::GuestMemory mem;
    const SmithyCatalog catalog = sample_catalog(mem);
    const auto &w = catalog.weapons();
    MHF_CHECK(w[2].parent == 1 && w[3].parent == 2 && w[4].parent == 1 && w[1].parent == mhf::mhfu::kNoNode);
    MHF_CHECK(w[3].upgrade[0].item == kBone && w[3].upgrade[0].count == 5u);
    MHF_CHECK(w[1].forge.exists && w[1].forge.materials[0].item == kOre && w[1].forge.keys == 0u);
    MHF_CHECK(w[5].forge.keys == 1u && w[7].forge.show == 2u && w[7].weapon_class == kClassB);
    MHF_CHECK(w[1].forge.index == 0u && w[5].forge.index == 1u && w[7].forge.index == 2u);
    MHF_CHECK(w[4].price == 4000u && w[4].rarity == 3u);

    const auto cells = catalog.tree(kClassA);
    struct Want {
        std::int16_t node;
        std::uint8_t column;
        std::uint16_t row;
    };
    const Want want[] = {{1, 0, 0}, {2, 1, 0}, {3, 2, 0}, {4, 1, 1}, {5, 0, 2}, {6, 1, 2}};
    MHF_CHECK(cells.size() == std::size(want));
    for (std::size_t i = 0; i < cells.size() && i < std::size(want); ++i) {
        MHF_CHECK(cells[i].node == want[i].node && cells[i].column == want[i].column && cells[i].row == want[i].row);
    }
    const auto other = catalog.tree(kClassB);
    MHF_CHECK(other.size() == 2u && other[1].node == 8 && other[1].column == 0u && other[1].row == 1u);
    MHF_CHECK(SmithyCatalog::node_index(mhf::mhfu::kGunnerType, 2) == 1152);
    MHF_CHECK(SmithyCatalog::node_index(mhf::mhfu::kGunnerType, 354) == mhf::mhfu::kNoNode);
}

void own(psprecomp::GuestMemory &mem, std::uint32_t slot, std::uint16_t id) {
    const std::uint32_t at = kGameSys + 0x548u + slot * 12u;
    mem.store8(at + 1u, mhf::mhfu::kBlademasterType);
    mem.store16(at + 2u, id);
}

void test_progress_and_spoilers() {
    psprecomp::GuestMemory mem;
    const SmithyCatalog catalog = sample_catalog(mem);
    mem.store32(kGameSysPtr, kGameSys);
    const auto &w = catalog.weapons();

    auto p = mhf::mhfu::read_hunter_progress(mem, kSymbols, catalog);
    MHF_CHECK(p.has_value());
    MHF_CHECK(catalog.forge_status(w[1].forge, *p) == ForgeStatus::kListed);
    MHF_CHECK(catalog.forge_status(w[5].forge, *p) == ForgeStatus::kHidden);
    MHF_CHECK(catalog.forge_status(w[7].forge, *p) == ForgeStatus::kHidden);
    MHF_CHECK(catalog.known(1, *p) && !catalog.known(2, *p) && !catalog.known(5, *p) && !catalog.known(6, *p));

    // One ore in the box and one in the pouch; the key scale obtained once; G rank; owning 2 and 6.
    mem.store16(kGameSys + 0x3428u, kOre);
    mem.store16(kGameSys + 0x342Au, 1u);
    mem.store16(kGameSys + 0x6AEA6u + 8u, kOre);
    mem.store16(kGameSys + 0x6AEA6u + 10u, 1u);
    mem.store32(kGameSys + 0x6AC54u + (kKeyScale / 32u) * 4u, 1u << (kKeyScale % 32u));
    mem.store16(kGameSys + 0x4B8u, 14u);
    own(mem, 0, 2);
    own(mem, 999, 6);
    p = mhf::mhfu::read_hunter_progress(mem, kSymbols, catalog);
    MHF_CHECK(p.has_value() && p->count(kOre) == 2u);
    MHF_CHECK(catalog.forge_status(w[1].forge, *p) == ForgeStatus::kReady);
    MHF_CHECK(catalog.forge_status(w[5].forge, *p) == ForgeStatus::kListed);
    MHF_CHECK(catalog.forge_status(w[7].forge, *p) == ForgeStatus::kReady);
    MHF_CHECK(catalog.known(2, *p) && catalog.known(3, *p)); // owned, and the upgrade after an owned weapon
    MHF_CHECK(!catalog.known(4, *p)); // the parent 1 is not owned and 4 is not forged
    MHF_CHECK(catalog.known(6, *p));
    MHF_CHECK(!SmithyCatalog::materials_in_hand(w[3].upgrade, *p));
}

void test_missing_symbols() {
    psprecomp::GuestMemory mem;
    MHF_CHECK(!SmithyCatalog::read(mem, {}).has_value());
}

} // namespace

int main() {
    test_reads_lines_and_branches();
    test_reads_stats();
    test_progress_and_spoilers();
    test_missing_symbols();
    return mhf::test::finish("mhfu_smithy_catalog");
}
