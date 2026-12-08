#pragma once

// Private room codes (docs/14-rooms-and-friends.md section 3): 8 characters of Crockford base32. One rule for the
// launcher, the in-game menu and the PSP's ad hoc server link. Friend codes follow the same rule.

#include <cctype>
#include <string>
#include <string_view>

namespace mhf::net {

inline constexpr std::string_view kRoomCodeAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ";

namespace detail {
// `length` characters of the alphabet: dashes and spaces ignored, O reads as 0, I and L as 1; empty otherwise.
[[nodiscard]] inline std::string normalize_code(std::string_view text, std::size_t length) {
    std::string code;
    for (const char raw : text) {
        if (raw == '-' || raw == ' ') continue;
        char c = static_cast<char>(std::toupper(static_cast<unsigned char>(raw)));
        if (c == 'O') c = '0';
        if (c == 'I' || c == 'L') c = '1';
        if (kRoomCodeAlphabet.find(c) == std::string_view::npos) return {};
        code.push_back(c);
    }
    return code.size() == length ? code : std::string();
}
} // namespace detail

// "k7qf-29xm" -> "K7QF29XM". Empty when it is not 8 such characters.
[[nodiscard]] inline std::string normalize_room_code(std::string_view text) { return detail::normalize_code(text, 8); }

// Friend codes (section 4.3) are the same characters, 16 of them: "0v0a-xkba-sjz1-vv98" -> "0V0AXKBASJZ1VV98".
[[nodiscard]] inline std::string normalize_friend_code(std::string_view text) { return detail::normalize_code(text, 16); }
// "0V0AXKBASJZ1VV98" -> "0V0A-XKBA-SJZ1-VV98".
[[nodiscard]] inline std::string format_friend_code(std::string_view code) {
    if (code.size() != 16) return std::string(code);
    std::string out;
    for (std::size_t i = 0; i < 16; i += 4) out += (i > 0 ? "-" : "") + std::string(code.substr(i, 4));
    return out;
}

} // namespace mhf::net
