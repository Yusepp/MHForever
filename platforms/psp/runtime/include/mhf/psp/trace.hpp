#pragma once
// Diagnostic categories for the native render clock, chosen with one variable:
//   MHF_TRACE=lock,admission,cpu,passes,lighting,motion,contact,fallback,menu
// The per-second pace summary (MHF_PACE_TRACE=1, per-frame lines =2) and MHF_VK_PROFILE stay separate.
#include <cstdlib>
#include <string_view>

namespace mhf::psp {

inline bool trace_enabled(std::string_view category) {
    static const std::string_view list = [] {
        const char *value = std::getenv("MHF_TRACE");
        return std::string_view(value ? value : "");
    }();
    for (std::string_view rest = list; !rest.empty();) {
        const auto comma = rest.find(',');
        if (rest.substr(0, comma) == category) return true;
        if (comma == std::string_view::npos) break;
        rest.remove_prefix(comma + 1u);
    }
    return false;
}

} // namespace mhf::psp
