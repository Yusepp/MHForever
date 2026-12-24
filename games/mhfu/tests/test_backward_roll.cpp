#include "backward_roll.hpp"

#include "psprecomp/guest_memory.hpp"
#include "check.hpp"

#include <cstdint>

namespace {

constexpr std::uint32_t kPlayer = 0x08900000u;

} // namespace

int main() {
    using namespace mhf::mhfu;

    // Angle classification: forward is 0x8000, backward is 0x0000, half-cone is 0x2000 (45 deg).
    MHF_CHECK(is_backward_roll_angle(0x0000u));
    MHF_CHECK(is_backward_roll_angle(0x1FFFu));
    MHF_CHECK(is_backward_roll_angle(0xE000u));
    MHF_CHECK(is_backward_roll_angle(0xFFFFu));
    MHF_CHECK(!is_backward_roll_angle(0x2000u));
    MHF_CHECK(!is_backward_roll_angle(0x4000u));
    MHF_CHECK(!is_backward_roll_angle(0x5C72u));
    MHF_CHECK(!is_backward_roll_angle(0x8000u));
    MHF_CHECK(!is_backward_roll_angle(0xA38Eu));
    MHF_CHECK(!is_backward_roll_angle(0xDFFFu));

    psprecomp::GuestMemory memory;

    // Disabled: never modifies player facing or turn.
    memory.store32(kPlayer + kBackwardRollPlayerFacing, 0x1234u);
    memory.store16(kPlayer + kBackwardRollPlayerTurn, 0x1234u);
    MHF_CHECK(!apply_backward_roll_redirect(memory, kPlayer, 0x0000u, false));
    MHF_CHECK(memory.load32(kPlayer + kBackwardRollPlayerFacing) == 0x1234u);
    MHF_CHECK(memory.load16(kPlayer + kBackwardRollPlayerTurn) == 0x1234u);

    // Null or out-of-range player pointer: safe no-op.
    MHF_CHECK(!apply_backward_roll_redirect(memory, 0u, 0x0000u, true));
    MHF_CHECK(!apply_backward_roll_redirect(memory, 0x0FFFFFF0u, 0x0000u, true));

    // Straight forward / side roll angles: untouched.
    for (std::uint32_t rel : {0x2000u, 0x4000u, 0x8000u, 0xC000u, 0xDFFFu}) {
        memory.store32(kPlayer + kBackwardRollPlayerFacing, 0x3000u);
        memory.store16(kPlayer + kBackwardRollPlayerTurn, 0x3000u);
        MHF_CHECK(!apply_backward_roll_redirect(memory, kPlayer, rel, true));
        MHF_CHECK(memory.load32(kPlayer + kBackwardRollPlayerFacing) == 0x3000u);
        MHF_CHECK(memory.load16(kPlayer + kBackwardRollPlayerTurn) == 0x3000u);
    }

    // Straight back (rel = 0x0000): turns 180 deg.
    memory.store32(kPlayer + kBackwardRollPlayerFacing, 0x3000u);
    memory.store16(kPlayer + kBackwardRollPlayerTurn, 0x3000u);
    MHF_CHECK(apply_backward_roll_redirect(memory, kPlayer, 0x0000u, true));
    MHF_CHECK(memory.load32(kPlayer + kBackwardRollPlayerFacing) == 0xB000u);
    MHF_CHECK(memory.load16(kPlayer + kBackwardRollPlayerTurn) == 0xB000u);

    // Diagonal back-right (rel = 0x1000 = +22.5 deg from straight back): facing + 0x1000 - 0x8000 = facing - 0x7000.
    memory.store32(kPlayer + kBackwardRollPlayerFacing, 0x8000u);
    memory.store16(kPlayer + kBackwardRollPlayerTurn, 0x8000u);
    MHF_CHECK(apply_backward_roll_redirect(memory, kPlayer, 0x1000u, true));
    MHF_CHECK(memory.load32(kPlayer + kBackwardRollPlayerFacing) == 0x1000u);
    MHF_CHECK(memory.load16(kPlayer + kBackwardRollPlayerTurn) == 0x1000u);

    // Wrap-around diagonal back-left (rel = 0xF000 = -22.5 deg from straight back).
    memory.store32(kPlayer + kBackwardRollPlayerFacing, 0x1000u);
    memory.store16(kPlayer + kBackwardRollPlayerTurn, 0x1000u);
    MHF_CHECK(apply_backward_roll_redirect(memory, kPlayer, 0xF000u, true));
    MHF_CHECK(memory.load32(kPlayer + kBackwardRollPlayerFacing) == 0x8000u);
    MHF_CHECK(memory.load16(kPlayer + kBackwardRollPlayerTurn) == 0x8000u);

    return mhf::test::finish("mhfu_backward_roll");
}
