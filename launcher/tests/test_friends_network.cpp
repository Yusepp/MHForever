// Friends end to end over a local relay (relay_server.hpp): adding by code, accepting, presence, invites, blocking, the
// day's new pair keys, a search that expires, goodbye; and the Client thread the UI uses.

#include "check.hpp"
#include "friends/network.hpp"
#include "relay_server.hpp"

#include <atomic>
#include <chrono>
#include <functional>
#include <string>
#include <vector>

using namespace mhf::launcher;
using namespace mhf::launcher::friends;
using namespace std::chrono_literals;

namespace {

std::atomic<std::int64_t> g_offset{0}; // moves the networks' clock (the same for all, as real clocks roughly are)

std::int64_t clock_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count() +
           g_offset.load();
}

Timing fast() {
    Timing t;
    t.retry_first = 50ms;
    t.retry_most = 200ms;
    return t;
}

// What one network told its player.
struct Seen {
    std::vector<std::pair<std::string, std::optional<Presence>>> presence;
    std::vector<Request> requests;
    std::vector<Friend> accepted;
    std::vector<Invite> invites;
    std::vector<std::pair<std::string, Search>> searches;

    Events events() {
        Events e;
        e.presence = [this](const std::string &k, const std::optional<Presence> &p) { presence.emplace_back(k, p); };
        e.request = [this](const Request &r) { requests.push_back(r); };
        e.accepted = [this](const Friend &f) { accepted.push_back(f); };
        e.invite = [this](const Invite &i) { invites.push_back(i); };
        e.search = [this](const std::string &c, Search s) { searches.emplace_back(c, s); };
        return e;
    }
};

struct Player {
    Crypto crypto;
    Seen seen;
    Network net;
    explicit Player(const std::string &url, const char *name)
        : net(crypto.random(), seen.events(), fast(), clock_ms) {
        net.set_relays({url});
        net.start();
        Status s;
        s.name = name;
        net.set_status(s);
    }
};

bool until(std::vector<Player *> players, const std::function<bool()> &done, std::chrono::milliseconds most = 5000ms) {
    const auto end = std::chrono::steady_clock::now() + most;
    while (std::chrono::steady_clock::now() < end) {
        if (done()) return true;
        for (Player *p : players) p->net.run(5ms);
    }
    return done();
}

void settle(std::vector<Player *> players) { until(std::move(players), [] { return false; }, 150ms); }

Key random_key() {
    Crypto c;
    return c.random();
}

void test_network() {
    mhf::test::RelayServer relay;
    Player a(relay.url(), "Alice"), b(relay.url(), "Bob"), c(relay.url(), "Carol");
    std::vector<Player *> all{&a, &b, &c};
    MHF_CHECK(until(all, [&] { return a.net.connected() + b.net.connected() + c.net.connected() == 3 && relay.subscriptions() == 3; }));

    // Adding: Alice looks for Bob's code (typed loosely); Bob lets friends add him.
    std::string typed = format_friend_code(b.net.code());
    for (char &ch : typed) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
    a.net.add(typed);
    MHF_CHECK(a.seen.searches.size() == 1 && a.seen.searches[0].second == Search::Searching);
    MHF_CHECK(until(all, [&] { return relay.subscriptions() == 4; }));
    b.net.open_add_window();
    MHF_CHECK(until(all, [&] { return !b.seen.requests.empty(); }));
    MHF_CHECK(a.seen.searches.size() == 2 && a.seen.searches[1] == std::pair(b.net.code(), Search::Sent));
    if (b.seen.requests.empty()) return;
    const Request r = b.seen.requests[0];
    MHF_CHECK(r.key == a.net.public_key() && r.name == "Alice" && r.code == a.net.code());

    // Bob accepts; Alice hears it and adds him too.
    b.net.set_friends({{r.key, r.name, 0}}, {});
    b.net.accept(r.key);
    MHF_CHECK(until(all, [&] { return !a.seen.accepted.empty(); }));
    if (a.seen.accepted.empty()) return;
    MHF_CHECK(a.seen.accepted[0].key == b.net.public_key() && a.seen.accepted[0].name == "Bob");
    a.net.set_friends({a.seen.accepted[0]}, {});

    // Presence both ways: Bob answers Alice's at once, as she just came online for him.
    const auto heard = [](const Seen &s, const std::string &name) {
        return std::any_of(s.presence.begin(), s.presence.end(), [&](const auto &p) { return p.second && p.second->name == name; });
    };
    MHF_CHECK(until(all, [&] { return heard(b.seen, "Alice") && heard(a.seen, "Bob"); }));
    MHF_CHECK(c.seen.presence.empty()); // not her friend: Carol hears nothing

    // A new status goes out at once.
    Status playing;
    playing.name = "Alice";
    playing.playing = true;
    playing.game = "Freedom Unite";
    playing.region = "Europe";
    playing.server = "example.org:27312";
    playing.room = "K7Q2M9XA";
    a.net.set_status(playing);
    MHF_CHECK(until(all, [&] {
        return !b.seen.presence.empty() && b.seen.presence.back().second && b.seen.presence.back().second->playing;
    }));
    if (!b.seen.presence.empty() && b.seen.presence.back().second) {
        const Presence &p = *b.seen.presence.back().second;
        MHF_CHECK(p.game == "Freedom Unite" && p.region == "Europe" && p.server == "example.org:27312" && p.room == "K7Q2M9XA");
    }

    // Invites: a good one arrives; one with a bad room or no server does not.
    a.net.invite(b.net.public_key(), "example.org:27312", "K7Q2M9XA");
    MHF_CHECK(until(all, [&] { return b.seen.invites.size() == 1; }));
    a.net.invite(b.net.public_key(), "example.org", "nope");
    a.net.invite(b.net.public_key(), "", "");
    settle(all);
    MHF_CHECK(b.seen.invites.size() == 1);
    if (!b.seen.invites.empty()) MHF_CHECK(b.seen.invites[0].from == a.net.public_key() && b.seen.invites[0].room == "K7Q2M9XA");

    // Blocked: Carol finds Bob (his window is open) but her request never reaches him.
    b.net.set_friends({{r.key, r.name, 0}}, {c.net.public_key()});
    c.net.add(b.net.code());
    MHF_CHECK(until(all, [&] { return relay.subscriptions() == 6; })); // a, b: requests + pairs; c: requests + search
    b.net.open_add_window();
    MHF_CHECK(until(all, [&] { return c.seen.searches.size() == 2; }));
    settle(all);
    MHF_CHECK(b.seen.requests.size() == 1);

    // The next day: new pair keys on both sides, and messages still arrive.
    g_offset += 86400000;
    a.net.tick();
    b.net.tick();
    settle(all);
    a.net.invite(b.net.public_key(), "example.org:27312", "");
    MHF_CHECK(until(all, [&] { return b.seen.invites.size() == 2; }));

    // Goodbye: Bob sees Alice offline at once.
    a.net.say_goodbye();
    MHF_CHECK(until(all, [&] { return !b.seen.presence.empty() && !b.seen.presence.back().second; }));

    // A search nobody answers expires after ten minutes; Carol's own code is never searched.
    Crypto crypto;
    const std::string nobody = friend_code_of(*crypto.public_key(random_key()));
    c.net.add(nobody);
    c.net.add(c.net.code());
    MHF_CHECK(c.seen.searches.size() == 3);
    g_offset += kAddWindowMs;
    c.net.tick();
    MHF_CHECK(c.seen.searches.size() == 4 && c.seen.searches.back() == std::pair(nobody, Search::Expired));
    g_offset = 0;
}

// The UI's side: commands in, JSON events out, goodbye on destruction.
void test_client() {
    mhf::test::RelayServer relay;
    Crypto crypto;
    const Key secret = crypto.random();
    Player b(relay.url(), "Bob");
    std::atomic<int> notified{0};
    std::vector<Json> got;
    const auto wait_for = [&](const std::string &type) {
        return until({&b}, [&] {
            for (Json &e : got) {
                if (e["type"].as_string() == type) return true;
            }
            return false;
        });
    };
    std::string a_key;
    {
        Client a(secret, {relay.url()}, [&] { ++notified; }, fast());
        const auto pump = [&] {
            for (Json &e : a.take()) got.push_back(std::move(e));
        };
        MHF_CHECK(until({&b}, [&] {
            pump();
            return relay.subscriptions() == 2;
        }));
        pump();
        MHF_CHECK(!got.empty() && got[0]["type"].as_string() == "ready" && got[0]["code"].as_string().size() == 16);
        a_key = got.empty() ? "" : got[0]["key"].as_string();
        b.net.set_friends({{a_key, "Alice", 0}}, {});
        a.post([bkey = b.net.public_key()](Network &n) {
            n.set_friends({{bkey, "Bob", 0}}, {});
            Status s;
            s.name = "Alice";
            n.set_status(s);
        });
        MHF_CHECK(until({&b}, [&] {
            pump();
            return std::any_of(got.begin(), got.end(), [](Json &e) { return e["type"].as_string() == "presence"; });
        }));
        MHF_CHECK(wait_for("presence"));
        MHF_CHECK(notified > 0);
        MHF_CHECK(!b.seen.presence.empty() && b.seen.presence.back().second && b.seen.presence.back().second->name == "Alice");
    } // goodbye
    MHF_CHECK(until({&b}, [&] { return !b.seen.presence.empty() && !b.seen.presence.back().second; }));
}

} // namespace

int main() {
    test_network();
    test_client();
    return mhf::test::finish("friends_network");
}
