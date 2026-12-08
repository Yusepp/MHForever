#pragma once

// The game's master text (the names of items, weapons and armor in the player's language): read live from the archive
// the ResourceManager keeps loaded, or from a copy of it read from disk.

#include "psprecomp/guest_memory.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace mhf::mhfu {

inline constexpr std::uint32_t kGroupItems = 1u;
inline constexpr std::uint32_t kGroupBlademaster = 3u;
inline constexpr std::uint32_t kGroupGunner = 5u;
inline constexpr std::uint32_t kGroupHead = 7u;
inline constexpr std::uint32_t kGroupChest = 9u;
inline constexpr std::uint32_t kGroupArms = 11u;
inline constexpr std::uint32_t kGroupWaist = 13u;
inline constexpr std::uint32_t kGroupLegs = 15u;

// The loaded archive's address, or 0 when it isn't loaded.
[[nodiscard]] std::uint32_t find_master_text_resource(const psprecomp::GuestMemory &memory,
                                                      std::optional<std::uint32_t> resource_manager) noexcept;
[[nodiscard]] std::optional<std::string> read_text_entry(const psprecomp::GuestMemory &memory, std::uint32_t res,
                                                         std::uint32_t group_idx, std::uint32_t entry_id);
[[nodiscard]] std::optional<std::string> read_text_entry_from_bytes(const std::vector<std::uint8_t> &buf,
                                                                    std::uint32_t group_idx, std::uint32_t entry_id);

} // namespace mhf::mhfu
