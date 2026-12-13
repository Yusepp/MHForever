#pragma once

#include <algorithm>
#include <cstdint>

namespace mhf::psp::adhoc {

// Per TCP connection, sampled every 250 ms. RTT variation here is the
// smoothed change in the kernel RTT estimate, not game packet arrival jitter.
struct RelayHealth {
    int rtt_us = -1;
    int variation_us = 0;
    std::uint32_t retrans = 0;
    std::uint32_t outstanding = 0;
    unsigned pressure = 0;
    bool congested = false;
    bool warning = false;

    void sample(int rtt, std::uint32_t retries, std::uint32_t bytes) {
        if (rtt < 0) {
            *this = {};
            return;
        }
        if (rtt_us >= 0) {
            const int delta = std::max(rtt, rtt_us) - std::min(rtt, rtt_us);
            variation_us += (delta - variation_us) / 4;
        }
        // Avoid reacting to an isolated transfer burst. While the TCP queue
        // is not draining, accept no more than one additional guest frame.
        congested = bytes >= 8192 && bytes >= outstanding && outstanding >= 8192;
        const bool bad = congested || rtt >= 300000 || variation_us >= 60000 ||
                         (rtt_us >= 0 && retries > retrans);
        if (bad) pressure = std::min(pressure + 1, 5u);
        else if (pressure) --pressure;
        if (pressure >= 3) warning = true;
        if (!pressure) warning = false;
        rtt_us = rtt;
        retrans = retries;
        outstanding = bytes;
    }
};

} // namespace mhf::psp::adhoc
