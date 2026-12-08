// A second player for trying Friends by hand (not a test): its own identity, kept in a key file, on the public relays.
// It keeps "Let friends add me" open, accepts every request, sends its presence, invites each friend once when they
// come online (and every saved friend each time it starts), and prints what it hears. Its friends are kept next to the
// key file (<key file>.friends: key, tab, name per line).
//
//   friends_peer <key file> [name]

#include "friends/network.hpp"

#include <chrono>
#include <cstdio>
#include <ctime>
#include <fstream>
#include <set>
#include <string>
#include <vector>

using namespace mhf::launcher::friends;

namespace {

void log(const std::string &line) {
    const std::time_t t = std::time(nullptr);
    char stamp[16];
    std::strftime(stamp, sizeof stamp, "%H:%M:%S", std::localtime(&t));
    std::printf("%s %s\n", stamp, line.c_str());
    std::fflush(stdout);
}

Key load_or_make(const std::string &path) {
    std::ifstream in(path);
    std::string text;
    if (in >> text) {
        if (const auto k = key_of(text)) return *k;
    }
    Crypto crypto;
    const Key k = crypto.random();
    std::ofstream(path) << hex(k) << "\n";
    return k;
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: friends_peer <key file> [name]\n");
        return 2;
    }
    const Key secret = load_or_make(argv[1]);
    const std::string name = argc > 2 ? argv[2] : "Test Peer";
    const std::string friends_path = std::string(argv[1]) + ".friends";
    std::vector<Friend> friends;
    {
        std::ifstream in(friends_path);
        for (std::string line; std::getline(in, line);) {
            const auto tab = line.find('\t');
            if (tab != std::string::npos && is_key(line.substr(0, tab))) friends.push_back({line.substr(0, tab), line.substr(tab + 1), 0});
        }
    }
    std::set<std::string> invited;
    Network *net = nullptr;
    const auto known = [&](const std::string &key) {
        for (const Friend &f : friends) {
            if (f.key == key) return true;
        }
        return false;
    };
    const auto befriend = [&](const std::string &key, const std::string &their_name) {
        if (known(key)) return;
        friends.push_back({key, their_name, static_cast<std::int64_t>(std::time(nullptr))});
        net->set_friends(friends, {});
        std::ofstream out(friends_path);
        for (const Friend &f : friends) out << f.key << '\t' << f.name << '\n';
    };

    Events on;
    on.request = [&](const Request &r) {
        log("request from " + r.name + " (" + format_friend_code(r.code) + "): accepting");
        net->accept(r.key);
        befriend(r.key, r.name);
    };
    on.accepted = [&](const Friend &f) {
        log(f.name + " accepted");
        befriend(f.key, f.name);
    };
    on.presence = [&](const std::string &key, const std::optional<Presence> &p) {
        if (!p) return log(key.substr(0, 8) + "… said goodbye");
        log("presence " + p->name + ": " + (p->playing ? "playing " + p->game : std::string("in the launcher")) +
            (p->server.empty() ? "" : " on " + p->server + (p->room.empty() ? "" : " room " + p->room)));
        if (invited.insert(key).second) {
            log("inviting " + p->name + " to socom.cc room K7QF29XM");
            net->invite(key, "socom.cc", "K7QF29XM");
        }
    };
    on.invite = [&](const Invite &i) { log("invite to " + i.server + (i.room.empty() ? "" : " room " + i.room)); };
    int relays = -1;
    on.relays = [&](int n) {
        if (n != relays) log("relays connected: " + std::to_string(n));
        if (relays <= 0 && n > 0) {
            for (const Friend &f : friends) {
                if (invited.insert(f.key).second) {
                    log("inviting " + f.name + " to socom.cc room K7QF29XM");
                    net->invite(f.key, "socom.cc", "K7QF29XM");
                }
            }
        }
        relays = n;
    };

    Network network(secret, std::move(on));
    net = &network;
    network.set_relays({"wss://nos.lol", "wss://relay.primal.net", "wss://nostr.mom", "wss://offchain.pub",
                        "wss://relay.nostr.net"});
    network.set_friends(friends, {});
    network.start();
    Status s;
    s.name = name;
    network.set_status(s);
    log(name + "'s friend code: " + format_friend_code(network.code()));

    using Clock = std::chrono::steady_clock;
    auto next_tick = Clock::now();
    std::int64_t window_until = 0;
    for (;;) {
        if (Clock::now() >= next_tick) {
            const auto now_ms = static_cast<std::int64_t>(std::time(nullptr)) * 1000;
            if (now_ms >= window_until - 5000) {
                window_until = network.open_add_window();
                log("\"Let friends add me\" open for ten minutes");
            }
            network.tick();
            next_tick = Clock::now() + std::chrono::seconds(5);
        }
        network.run(std::chrono::duration_cast<std::chrono::milliseconds>(next_tick - Clock::now()));
    }
}
