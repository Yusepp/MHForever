#pragma once

// The PSP ad hoc servers offered (the game's menu has the same list: psp_frontend.cpp kServers): community servers from PPSSPP's list, all speaking the
// aemu postoffice protocol the game uses.

#include <string>
#include <string_view>

namespace mhf::launcher::ui {

struct Server {
    const char *host, *name, *location, *note;
};
inline constexpr Server kServers[] = {
    {"socom.cc", "Socom", "France", "The busiest server"},
    {"psp.mgn.pub", "Madness Gaming Network", "United States", "Has a Monster Hunter community"},
    {"adhoc.gamesnexus.ovh", "Games Nexus", "Italy", "For any game"},
    {"psi-hate.com", "Psi-Hate", "United States", "For any game"},
    {"cat.wjg.jp", "Neko PSP", "Japan", "For any game"},
};

// A server's name when it is one of these, else its host.
[[nodiscard]] inline std::string server_name(std::string_view host) {
    for (const Server &s : kServers) {
        if (host == s.host) return s.name;
    }
    return std::string(host);
}

} // namespace mhf::launcher::ui
