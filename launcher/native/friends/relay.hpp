#pragma once

// Nostr relays (NIP-01) over WebSocket (RFC 6455), with TLS for wss:// (Mbed TLS, the system's root certificates). A
// Pool keeps one connection per relay, reconnects with a growing pause, pings, and sends its subscriptions again on each
// new connection (nostr-tools' SimplePool with enablePing and enableReconnect).
//
// Not thread-safe: one thread owns the Pool and calls run(); only wake() may be called from other threads. Every socket
// is non-blocking and driven by run(), so a slow relay never holds up the others.

#include "json.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mhf::launcher::friends {

struct Timing {
    std::chrono::milliseconds connect_timeout{15000}; // TCP, TLS and the upgrade together
    std::chrono::milliseconds ping_every{30000};      // a WebSocket ping when nothing was heard for this long
    std::chrono::milliseconds dead_after{75000};      // nothing heard (not even a pong): reconnect
    std::chrono::milliseconds retry_first{1000};      // the pause before reconnecting, doubled each failure
    std::chrono::milliseconds retry_most{60000};
    std::chrono::milliseconds keep_unsent{60000};     // events waiting for a connection are dropped after this
};

class Pool {
public:
    // An event from a subscription, as the relay sent it (not verified: the caller checks the id and signature).
    using OnEvent = std::function<void(const std::string &subscription, const Json &event)>;

    explicit Pool(OnEvent on_event, Timing timing = {});
    ~Pool();
    Pool(const Pool &) = delete;
    Pool &operator=(const Pool &) = delete;

    // ws:// or wss:// addresses; relays no longer listed are closed, new ones connected.
    void set_relays(const std::vector<std::string> &urls);
    // REQ with this id on every relay, now and after each reconnection; again with the same id replaces it.
    void subscribe(const std::string &id, const Json &filter);
    void unsubscribe(const std::string &id);
    // ["EVENT", event] to every relay (those not connected get it when they are, within keep_unsent).
    void publish(const std::string &event_json);
    // Relays with an open WebSocket.
    [[nodiscard]] int connected() const;
    // Nothing left to write on any open connection (the goodbyes went out).
    [[nodiscard]] bool flushed() const;
    // A relay's state for the UI and tests: "connecting", "open", "waiting" (to reconnect), or "no certificates".
    [[nodiscard]] std::string state(const std::string &url) const;

    // Waits for the sockets (at most `timeout`, less when wake() is called) and does what they are ready for.
    void run(std::chrono::milliseconds timeout);
    // From any thread: makes run() return early.
    void wake();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace mhf::launcher::friends
