#pragma once

// How the launcher writes times and sizes.

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <string>

#include "base/resolution.hpp"

namespace mhf::launcher::ui {

// A private room's code as players read it: XXXX-XXXX.
[[nodiscard]] inline std::string format_room_code(const std::string &code) {
    return code.size() == 8 ? code.substr(0, 4) + "-" + code.substr(4) : code;
}

// Time played: "0h" under a minute, "42m", "3h 07m".
[[nodiscard]] inline std::string hours(double seconds) {
    if (seconds < 60) return "0h";
    const auto total = static_cast<std::int64_t>(seconds);
    const std::int64_t h = total / 3600, m = (total % 3600) / 60;
    if (h == 0) return std::to_string(m) + "m";
    return std::to_string(h) + "h " + (m < 10 ? "0" : "") + std::to_string(m) + "m";
}

// A running clock: "04:09", "1:04:09".
[[nodiscard]] inline std::string clock(double seconds) {
    const auto total = static_cast<std::int64_t>(std::max(0.0, seconds));
    const std::int64_t h = total / 3600, m = (total % 3600) / 60, s = total % 60;
    const auto two = [](std::int64_t v) { return (v < 10 ? "0" : "") + std::to_string(v); };
    return h > 0 ? std::to_string(h) + ":" + two(m) + ":" + two(s) : two(m) + ":" + two(s);
}

// When the game was last played, from `now` (both unix seconds); a negative `when` is never.
[[nodiscard]] inline std::string last_played(double when, double now) {
    if (when < 0) return "Never";
    const double diff = now - when;
    const auto round = [](double v) { return std::to_string(static_cast<std::int64_t>(std::lround(v))); };
    if (diff < 90) return "Just now";
    if (diff < 3600) return round(diff / 60) + " minutes ago";
    if (diff < 86400) return round(diff / 3600) + " hours ago";
    if (diff < 86400 * 2) return "Yesterday";
    if (diff < 86400 * 14) return round(diff / 86400) + " days ago";
    // toLocaleDateString(undefined, {day: 'numeric', month: 'short', year: 'numeric'}), as en-GB writes it.
    static constexpr const char *kMonths[] = {"Jan", "Feb", "Mar", "Apr", "May", "Jun",
                                              "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"};
    const auto t = static_cast<std::time_t>(when);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return std::to_string(tm.tm_mday) + " " + kMonths[tm.tm_mon] + " " + std::to_string(tm.tm_year + 1900);
}

// Internal resolutions: native PC display tiers (adapting width on widescreen/ultrawide).
[[nodiscard]] inline std::string resolution(int scale) {
    const mhf::Resolution r = mhf::native_resolution(scale);
    return std::to_string(r.width) + " × " + std::to_string(r.height);
}

} // namespace mhf::launcher::ui
