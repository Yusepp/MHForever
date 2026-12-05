#pragma once

// Private room codes (docs/14-rooms-and-friends.md section 3): 8 characters of Crockford base32. One rule for the
// launcher, the in-game menu and the PSP's ad hoc server link.

#include <cctype>
#include <string>
#include <string_view>

namespace mhf::net {

inline constexpr std::string_view kRoomCodeAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

// "k7qf-29xm" -> "K7QF29XM": dashes and spaces ignored, O reads as 0, I and L as 1. Empty when it is not 8 such characters.
[[nodiscard]] inline std::string normalize_room_code(std::string_view text) {
    std::string code;
    for (const char raw : text) {
        if (raw == '-' || raw == ' ') continue;
        char c = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (kRoomCodeAlphabet.find(c) == std::string_view::npos) return {};
        code.push_back(c);
    }
    return code.size() == 8 ? code : std::string();
}

} // namespace mhf::net
