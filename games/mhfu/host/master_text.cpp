#include "master_text.hpp"

#include "quest_player.hpp"

#include <string_view>

namespace mhf::mhfu {
namespace {

// Master localized text archive layout in ResourceManager (same format across EU, US, JP, FUComplete):
// header: u32 num_groups (~23), u32 table_offset (8), u32 group_offsets[num_groups].
// Each group starts with an array of (possibly unaligned) u32 offsets from the group base to UTF-8 strings.
constexpr std::uint32_t kResourceTable = 0x83C030u;
constexpr std::uint32_t kResourceEntry = 12u;
constexpr std::uint32_t kResources = 512u;

std::uint32_t load_u32_unaligned(const psprecomp::GuestMemory &memory, std::uint32_t addr) noexcept {
    return static_cast<std::uint32_t>(memory.load8(addr)) |
           (static_cast<std::uint32_t>(memory.load8(addr + 1u)) << 8u) |
           (static_cast<std::uint32_t>(memory.load8(addr + 2u)) << 16u) |
           (static_cast<std::uint32_t>(memory.load8(addr + 3u)) << 24u);
}

bool printable_utf8(std::string_view text) noexcept {
    if (text.empty()) return false;
    for (std::size_t i = 0; i < text.size();) {
        const auto c = static_cast<unsigned char>(text[i]);
        const std::size_t len = c < 0x80 ? 1 : (c >> 5) == 0x6 ? 2 : (c >> 4) == 0xE ? 3 : (c >> 3) == 0x1E ? 4 : 0;
        if (len == 0 || i + len > text.size() || (len == 1 && c < 0x20)) return false;
        for (std::size_t k = 1; k < len; ++k) {
            if ((static_cast<unsigned char>(text[i + k]) & 0xC0) != 0x80) return false;
        }
        i += len;
    }
    return true;
}

} // namespace

std::optional<std::string> read_text_entry(const psprecomp::GuestMemory &memory, std::uint32_t res,
                                           std::uint32_t group_idx, std::uint32_t entry_id) {
    if (res == 0u || !memory.contains(res, 16u)) return std::nullopt;
    const std::uint32_t num_groups = load_u32_unaligned(memory, res);
    if (group_idx >= num_groups || !memory.contains(res + (group_idx + 2u) * 4u, 4u)) return std::nullopt;
    const std::uint32_t group_off = load_u32_unaligned(memory, res + (group_idx + 2u) * 4u);
    if (group_off == 0u) return std::nullopt;
    const std::uint32_t group = res + group_off;
    if (!memory.contains(group + entry_id * 4u, 4u)) return std::nullopt;
    const std::uint32_t str_off = load_u32_unaligned(memory, group + entry_id * 4u);
    if (str_off == 0xFFFFFFFFu || str_off == 0u || str_off > 0x200000u) return std::nullopt;
    const std::uint32_t str_addr = group + str_off;
    if (!memory.contains(str_addr, 2u)) return std::nullopt;

    std::string out;
    out.reserve(32);
    for (std::uint32_t i = 0; i < 64u && memory.contains(str_addr + i, 1u); ++i) {
        const char ch = static_cast<char>(memory.load8(str_addr + i));
        if (ch == '\0' || ch == '\n' || ch == '\r') break;
        out.push_back(ch);
    }
    return printable_utf8(out) ? std::optional(std::move(out)) : std::nullopt;
}

// Finds the resident master text archive (Items, Weapons, Armor) in ResourceManager.
std::uint32_t find_master_text_resource(const psprecomp::GuestMemory &memory,
                                        std::optional<std::uint32_t> resource_manager) noexcept {
    if (!resource_manager || !readable_word_address(memory, *resource_manager)) return 0u;
    const std::uint32_t mgr = memory.load32(*resource_manager);
    if (mgr == 0u || !memory.contains(mgr + kResourceTable, kResources * kResourceEntry)) return 0u;
    for (std::uint32_t i = 0; i < kResources; ++i) {
        const std::uint32_t id = memory.load32(mgr + kResourceTable + i * kResourceEntry);
        if (id == 0xFFFFFFFFu) continue;
        const std::uint32_t data = memory.load32(mgr + kResourceTable + i * kResourceEntry + 4u);
        if (data == 0u || !memory.contains(data, 72u)) continue;
        const std::uint32_t num_groups = load_u32_unaligned(memory, data);
        const std::uint32_t table_off = load_u32_unaligned(memory, data + 4u);
        if (num_groups >= 16u && num_groups <= 40u && table_off == 8u) {
            if (read_text_entry(memory, data, kGroupItems, 1u).has_value() &&
                read_text_entry(memory, data, kGroupBlademaster, 1u).has_value()) {
                return data;
            }
        }
    }
    return 0u;
}

std::optional<std::string> read_text_entry_from_bytes(const std::vector<std::uint8_t> &buf,
                                                      std::uint32_t group_idx, std::uint32_t entry_id) {
    if (buf.size() < 16u) return std::nullopt;
    auto u32 = [&](std::size_t off) -> std::uint32_t {
        return static_cast<std::uint32_t>(buf[off]) | (static_cast<std::uint32_t>(buf[off + 1u]) << 8u) |
               (static_cast<std::uint32_t>(buf[off + 2u]) << 16u) | (static_cast<std::uint32_t>(buf[off + 3u]) << 24u);
    };
    const std::uint32_t num_groups = u32(0u);
    if (group_idx >= num_groups || (group_idx + 3u) * 4u > buf.size()) return std::nullopt;
    const std::uint32_t group_off = u32((group_idx + 2u) * 4u);
    if (group_off == 0u || static_cast<std::size_t>(group_off) + static_cast<std::size_t>(entry_id) * 4u + 4u > buf.size()) {
        return std::nullopt;
    }
    const std::uint32_t str_off = u32(static_cast<std::size_t>(group_off) + static_cast<std::size_t>(entry_id) * 4u);
    if (str_off == 0xFFFFFFFFu || str_off == 0u) return std::nullopt;
    const std::size_t str_pos = static_cast<std::size_t>(group_off) + static_cast<std::size_t>(str_off);
    if (str_pos >= buf.size()) return std::nullopt;

    std::string out;
    out.reserve(32);
    for (std::size_t i = 0; i < 64u && str_pos + i < buf.size(); ++i) {
        const char ch = static_cast<char>(buf[str_pos + i]);
        if (ch == '\0' || ch == '\n' || ch == '\r') break;
        out.push_back(ch);
    }
    return printable_utf8(out) ? std::optional(std::move(out)) : std::nullopt;
}

} // namespace mhf::mhfu
