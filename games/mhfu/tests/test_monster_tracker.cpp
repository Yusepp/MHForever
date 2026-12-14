#include "monster_tracker.hpp"
#include "check.hpp"

#include <cstdint>

namespace {

constexpr std::uint32_t kGameSysPtr = 0x089C7508u;
constexpr std::uint32_t kPlayerMgrPtr = 0x09A4AE04u;
constexpr std::uint32_t kEnemyMgrPtr = 0x09C0D430u;
constexpr std::uint32_t kSpeciesTable = 0x09BB3C20u;
constexpr std::uint32_t kQuestMgrPtr = 0x08A5DD4Cu;

constexpr std::uint32_t kGameSys = 0x09020000u;
constexpr std::uint32_t kPlayerMgr = 0x09030000u;
constexpr std::uint32_t kPlayer = 0x09031000u;
constexpr std::uint32_t kEnemyMgr = 0x09040000u;
constexpr std::uint32_t kEnemy = 0x09050000u;
constexpr std::uint32_t kQuestMgr = 0x09060000u;

void setup_scene(psprecomp::GuestMemory &mem, std::uint8_t species, std::int16_t hp, std::int16_t max_hp, std::uint16_t area) {
    mem.store32(kGameSysPtr, kGameSys);
    mem.store32(kPlayerMgrPtr, kPlayerMgr);
    mem.store32(kEnemyMgrPtr, kEnemyMgr);
    mem.store32(kQuestMgrPtr, kQuestMgr);

    mem.store8(kGameSys + 0x28u, 0u);
    mem.store8(kGameSys + 0x2Eu, 2u); // active quest
    mem.store32(kPlayerMgr + 0x0Cu, kPlayer);
    mem.store16(kPlayer + 0x29Au, 3u); // player in area 3

    mem.store32(kEnemyMgr + 0x1220u, kEnemy);
    mem.store32(kEnemy + 0x04u, 1u); // bit 0 = active
    mem.store8(kEnemy + 0x1E8u, species);
    mem.store16(kEnemy + 0x29Au, area);
    mem.store16(kEnemy + 0x2E4u, static_cast<std::uint16_t>(hp));
    mem.store16(kEnemy + 0x41Eu, static_cast<std::uint16_t>(max_hp));
    mem.store8(kEnemy + 0x3D0u, 0u);
    mem.store16(kEnemy + 0x3D2u, 0u);

    // Mark species as large monster (scale_group = 1).
    mem.store8(kSpeciesTable + static_cast<std::uint32_t>(species) * 0x1D0u + 0x14Fu, 1u);
}

void test_quest_start_tracker_and_capturable() {
    psprecomp::GuestMemory mem;
    setup_scene(mem, 0x01u /* Rathian */, 1000, 1000, 3u);

    mhf::mhfu::MonsterTracker tracker({kGameSysPtr, kPlayerMgrPtr, kEnemyMgrPtr, kSpeciesTable, kQuestMgrPtr});
    tracker.poll(mem, true, true);
    MHF_CHECK(tracker.in_active_quest());
    MHF_CHECK(tracker.large_monsters().size() == 1u);
    MHF_CHECK(mem.load8(kEnemy + 0x3D0u) == 1u);
    MHF_CHECK(mem.load16(kEnemy + 0x3D2u) == mhf::mhfu::kQuestStartTrackFrames);
    MHF_CHECK(!tracker.capturable_in_area());

    // Simulate timer expiring to 0 -> must NOT be re-applied during the same quest!
    mem.store8(kEnemy + 0x3D0u, 0u);
    mem.store16(kEnemy + 0x3D2u, 0u);
    // Drop HP to 20% -> now capturable!
    mem.store16(kEnemy + 0x2E4u, 200u);
    tracker.poll(mem, true, true);
    MHF_CHECK(mem.load8(kEnemy + 0x3D0u) == 0u);
    MHF_CHECK(mem.load16(kEnemy + 0x3D2u) == 0u);
    MHF_CHECK(tracker.capturable_in_area());

    // Entity species IDs, independent of the order of the monster list in the UI.
    constexpr std::uint8_t capturable[] = {6, 11, 17, 21, 22, 38, 44, 45, 49, 52, 75};
    for (auto species : capturable) {
        setup_scene(mem, species, 251, 1000, 3u);
        tracker.poll(mem, false, true);
        MHF_CHECK(!tracker.is_enemy_capturable(kEnemy));
        mem.store16(kEnemy + 0x2E4u, 250u);
        tracker.poll(mem, false, true);
        MHF_CHECK(tracker.is_enemy_capturable(kEnemy));
        MHF_CHECK(!tracker.is_enemy_capturable(kEnemy + 4u));
    }
    constexpr std::uint8_t excluded[] = {2, 7, 33, 36, 50, 54, 55, 58, 59, 60, 64, 65, 71, 76, 88};
    for (auto species : excluded) {
        setup_scene(mem, species, 100, 1000, 3u);
        tracker.poll(mem, false, true);
        MHF_CHECK(!tracker.capturable_in_area());
        MHF_CHECK(!tracker.is_enemy_capturable(kEnemy));
    }
}

} // namespace

int main() {
    test_quest_start_tracker_and_capturable();
    return mhf::test::finish("mhfu_monster_tracker");
}
