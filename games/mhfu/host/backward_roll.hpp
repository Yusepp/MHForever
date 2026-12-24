#pragma once

// Modern backward post-attack roll (--backward-roll): in MHFU, the shared post-attack roll handler in game_task.ovl
// splits the relative stick angle (0x0000..0xFFFF, where 0x8000 is forward and 0x0000 is backward) into three cones:
// right/side (< 0x5C72), forward ([0x5C72, 0xA38E)), and left/side (>= 0xA38E). Pulling back snaps into a side roll.
//
// When enabled and the relative angle falls inside the backward cone (within 45 degrees of straight back), this turns
// the hunter toward the exact stick direction and forces rel = 0x8000 so the stock handler executes its normal forward
// roll (action 0x1C) with original animation, root motion, iframes, and stamina cost. Lance/Gunlance hops and Bow
// back-steps use separate handlers and are unaffected.

#include "psprecomp/guest_memory.hpp"

#include <cstdint>

namespace mhf::mhfu {

constexpr std::uint32_t kBackwardRollPlayerFacing = 0x1F4u;
constexpr std::uint32_t kBackwardRollPlayerTurn = 0x320u;
constexpr std::uint32_t kBackwardRollMinPlayerSize = kBackwardRollPlayerTurn + 2u;

// 16-bit angle units (0x10000 = 360 deg). Forward is 0x8000, backward is 0x0000.
constexpr std::uint32_t kBackwardRollForward = 0x8000u;
constexpr std::uint32_t kBackwardRollHalfCone = 0x2000u; // +/- 45 deg around straight back

[[nodiscard]] inline bool is_backward_roll_angle(std::uint32_t rel_angle) noexcept {
    const std::uint32_t rel = rel_angle & 0xFFFFu;
    return rel < kBackwardRollHalfCone || rel >= (0x10000u - kBackwardRollHalfCone);
}

// Rewrites player facing/turn toward the stick direction when `rel_angle` is in the backward cone.
// Returns true if redirected (caller must set both rel registers to kBackwardRollForward).
inline bool apply_backward_roll_redirect(psprecomp::GuestMemory &memory,
                                         std::uint32_t player,
                                         std::uint32_t rel_angle,
                                         bool enabled) noexcept {
    if (!enabled || player == 0u || !is_backward_roll_angle(rel_angle)) return false;
    if (!memory.contains(player, kBackwardRollMinPlayerSize)) return false;
    const std::uint32_t rel = rel_angle & 0xFFFFu;
    const std::uint32_t facing = memory.load32(player + kBackwardRollPlayerFacing);
    const std::uint32_t new_yaw = (facing + rel - kBackwardRollForward) & 0xFFFFu;
    memory.store32(player + kBackwardRollPlayerFacing, new_yaw);
    memory.store16(player + kBackwardRollPlayerTurn, static_cast<std::uint16_t>(new_yaw));
    return true;
}

} // namespace mhf::mhfu
