// The relay pool against a local relay (relay_server.hpp): connecting, subscriptions, publishing before and after the
// connection, reconnecting after the relay drops everyone, and a relay that is not there.
// MHF_LIVE_RELAYS=1 also connects to the public relays over TLS (subscribes only; publishes nothing).

#include "check.hpp"
#include "friends/crypto.hpp"
#include "friends/relay.hpp"
#include "relay_server.hpp"

#include <cstdio>
#include <cstdlib>
#include <functional>
#include <string>
#include <vector>

using namespace mhf::launcher;
using namespace mhf::launcher::friends;
using namespace std::chrono_literals;

namespace {

Timing fast() {
    Timing t;
    t.connect_timeout = 2s;
    t.retry_first = 50ms;
    t.retry_most = 200ms;
    return t;
}

struct Inbox {
    std::vector<std::pair<std::string, Json>> got;
    Pool::OnEvent sink() {
        return [this](const std::string &sub, const Json &e) { got.emplace_back(sub, e); };
    }
};

// Runs the pools until `done` or five seconds.
bool until(std::vector<Pool *> pools, const std::function<bool()> &done, std::chrono::milliseconds most = 5000ms) {
    const auto end = std::chrono::steady_clock::now() + most;
    while (std::chrono::steady_clock::now() < end) {
        if (done()) return true;
        for (Pool *p : pools) p->run(10ms);
    }
    return done();
}

Json filter(int kind) {
    Json f;
    f["kinds"] = Json(Json::Array{Json(kind)});
    return f;
}

void test_local() {
    mhf::test::RelayServer relay;
    Crypto crypto;
    const Key secret = crypto.random();
    Inbox a_in, b_in;
    Pool a(a_in.sink(), fast()), b(b_in.sink(), fast());

    // Published before the connection: sent once it is open.
    a.set_relays({relay.url()});
    b.set_relays({relay.url()});
    b.subscribe("announce", filter(21470));
    MHF_CHECK(until({&a, &b}, [&] { return a.connected() == 1 && b.connected() == 1; }));
    MHF_CHECK(b.state(relay.url()) == "open");
    a.publish(crypto.finalize(21470, 1765000000, {{"t", "abc"}}, "", secret).json());
    MHF_CHECK(until({&a, &b}, [&] { return !b_in.got.empty(); }));
    MHF_CHECK(b_in.got.size() == 1 && b_in.got[0].first == "announce" && b_in.got[0].second["kind"].as_number() == 21470);
    MHF_CHECK(a_in.got.empty()); // a subscribed to nothing

    // A long event goes in a 16-bit length frame, and arrives whole and verified.
    const Event big = crypto.finalize(21470, 1765000001, {}, std::string(3000, 'x'), secret);
    a.publish(big.json());
    MHF_CHECK(until({&a, &b}, [&] { return b_in.got.size() == 2; }));
    if (b_in.got.size() == 2) MHF_CHECK(b_in.got[1].second["content"].as_string().size() == 3000);

    // The relay drops everyone: both reconnect, and b's subscription comes back with it.
    relay.drop_all();
    MHF_CHECK(until({&a, &b}, [&] { return a.connected() == 0 || b.connected() == 0; }, 2000ms));
    MHF_CHECK(until({&a, &b}, [&] { return a.connected() == 1 && b.connected() == 1 && relay.subscriptions() == 1; }));
    a.publish(crypto.finalize(21470, 1765000002, {}, "again", secret).json());
    MHF_CHECK(until({&a, &b}, [&] { return b_in.got.size() == 3; }));

    // Unsubscribed: nothing more arrives.
    b.unsubscribe("announce");
    MHF_CHECK(until({&a, &b}, [&] { return relay.subscriptions() == 0; }));
    a.publish(crypto.finalize(21470, 1765000003, {}, "unheard", secret).json());
    const int sent = relay.events();
    MHF_CHECK(until({&a, &b}, [&] { return relay.events() > sent; }));
    until({&a, &b}, [] { return false; }, 200ms);
    MHF_CHECK(b_in.got.size() == 3);

    // Removed from the list: closed.
    a.set_relays({});
    MHF_CHECK(a.connected() == 0 && a.state(relay.url()).empty());
}

void test_missing() {
    std::string url;
    {
        mhf::test::RelayServer gone; // a port nobody listens on once it is closed
        url = gone.url();
    }
    Inbox in;
    Pool p(in.sink(), fast());
    p.set_relays({url, "https://not-a-relay", "wss://"});
    // Windows retries a refused connect for about two seconds before it reports it.
    until({&p}, [&] { return p.state(url) == "waiting"; });
    MHF_CHECK(p.connected() == 0 && p.state(url) == "waiting");
    MHF_CHECK(p.state("https://not-a-relay").empty()); // not ws:// or wss://: never added
}

// wake() from another thread makes run() return before its timeout.
void test_wake() {
    Inbox in;
    Pool p(in.sink(), fast());
    const auto start = std::chrono::steady_clock::now();
    std::thread waker([&] {
        std::this_thread::sleep_for(50ms);
        p.wake();
    });
    p.run(3000ms);
    waker.join();
    MHF_CHECK(std::chrono::steady_clock::now() - start < 1500ms);
}

void test_live() {
    Inbox in;
    Pool p(in.sink());
    const std::vector<std::string> relays{"wss://nos.lol", "wss://relay.primal.net", "wss://nostr.mom", "wss://offchain.pub",
                                          "wss://relay.nostr.net"};
    p.set_relays(relays);
    p.subscribe("live", filter(21470));
    until({&p}, [&] { return p.connected() == static_cast<int>(relays.size()); }, 15000ms);
    for (const auto &r : relays) std::printf("  %s: %s\n", r.c_str(), p.state(r).c_str());
    MHF_CHECK(p.connected() >= 3);
}

} // namespace

int main() {
    test_local();
    test_missing();
    test_wake();
    if (const char *live = std::getenv("MHF_LIVE_RELAYS"); live != nullptr && *live == '1') test_live();
    return mhf::test::finish("friends_relay");
}
