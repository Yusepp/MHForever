#pragma once

// Friends over Nostr (docs/14-rooms-and-friends.md section 4.3; the web launcher's friendNetwork.ts ported, whose
// wire format it keeps to the byte): no accounts and no servers of ours. Each launcher has a key pair derived from its
// identity seed; the friend code is a hash of the public key. Public relays carry small signed events that they forward
// and never store (ephemeral kinds), so a friend's presence and invites live only while both launchers are open, and
// nobody sees the other's IP address.
//
// - Adding: the player who is added opens "Let friends add me"; for ten minutes their launcher announces its key under
//   a hash of its friend code. The other player's launcher finds it, checks that the key hashes to the code, and sends
//   a request encrypted to that key; accepting answers the same way.
// - Between friends: every message is signed with a pair key both friends can derive (from the NIP-44 conversation
//   key, per direction and per day) and encrypted with the conversation key. A relay sees random keys that change
//   every day, not who is friends with whom; nobody else can read or forge them.
//
// Network is single-threaded (its owner calls run() and tick()); Client runs one on a thread of its own for the UI.

#include "friends/crypto.hpp"
#include "friends/relay.hpp"

#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <thread>
#include <unordered_set>

namespace mhf::launcher::friends {

// Ephemeral kinds (20000-29999): relays forward them to subscribers and keep nothing.
constexpr int kKindAnnounce = 21470; // "Let friends add me": a key under the hash of its friend code
constexpr int kKindRequest = 21471;  // a friend request and its answer, between the players' own keys
constexpr int kKindPair = 21472;     // presence, invites, goodbye: between two friends, signed with their pair key

constexpr std::int64_t kAddWindowMs = 10 * 60 * 1000; // "Let friends add me", and a search for a code
constexpr std::int64_t kOfflineAfterMs = 3 * 60 * 1000;

struct Friend {
    std::string key; // their public key (hex)
    std::string name;
    std::int64_t added = 0; // unix seconds
};

// What the player is doing, as their friends see it.
struct Status {
    std::string name;
    bool playing = false; // the game is running (else: in the launcher)
    std::string game;     // e.g. "Freedom Unite"
    std::string region;   // e.g. "Europe"
    std::string server;   // the ad hoc server ("" offline)
    std::string room;     // the private room's code ("" the public halls)
    bool operator==(const Status &) const = default;
};

struct Presence : Status {
    std::int64_t seen = 0; // when it arrived (ms)
};

struct Invite {
    std::string from; // the friend's key
    std::string server, room;
    std::int64_t seen = 0;
};

struct Request {
    std::string key, name;
    std::string code; // their friend code
};

enum class Search : std::uint8_t { Searching, Sent, Expired };

struct Events {
    std::function<void(const std::string &key, const std::optional<Presence> &)> presence; // nothing: they said goodbye
    std::function<void(const Request &)> request; // someone asks to be the player's friend
    std::function<void(const Friend &)> accepted; // a request the player sent was accepted
    std::function<void(const Invite &)> invite;
    std::function<void(const std::string &code, Search)> search; // a friend code being looked for
    std::function<void(int connected)> relays;                   // how many relays answer
};

class Network {
public:
    using Now = std::function<std::int64_t()>; // milliseconds since 1970

    Network(const Key &secret, Events on, Timing timing = {}, Now now = {});
    Network(const Network &) = delete;
    Network &operator=(const Network &) = delete;

    [[nodiscard]] const std::string &public_key() const { return public_hex_; }
    [[nodiscard]] const std::string &code() const { return code_; }

    void start();
    // Friends see the player offline at once instead of after three minutes (the launcher closes).
    void say_goodbye() { say_to_all(message("bye")); }
    void set_relays(const std::vector<std::string> &relays);
    void set_friends(const std::vector<Friend> &friends, const std::vector<std::string> &blocked);
    void set_status(const Status &status);
    // "Let friends add me": announces the player's key under their code for ten minutes; until when.
    std::int64_t open_add_window();
    void close_add_window() { announcing_ = 0; }
    // Looks for the player with this friend code (they have "Let friends add me" open) and sends them a request.
    void add(std::string_view text);
    void cancel_search(const std::string &code);
    // Answers a request: they become a friend (the caller adds them to the list).
    void accept(const std::string &key);
    void invite(const std::string &key, const std::string &server, const std::string &room);

    // The timers (every 5 seconds in the web launcher).
    void tick();
    // Waits for the relays at most `timeout` (Pool::run).
    void run(std::chrono::milliseconds timeout) { pool_.run(timeout); }
    void wake() { pool_.wake(); }
    [[nodiscard]] bool flushed() const { return pool_.flushed(); }
    [[nodiscard]] int connected() const { return pool_.connected(); }

private:
    struct Searching {
        std::int64_t until;
    };

    std::int64_t now_ms() const { return now_(); }
    std::int64_t now_s() const { return now_() / 1000; }
    std::int64_t day() const { return now_() / 86400000; }
    static Json message(const char *type);
    Json status_message() const;

    void announce();
    // The NIP-44 key shared with `key` (cached); null when `key` is not a point on the curve.
    const Key *conversation(const std::string &key);
    std::optional<Key> pair_secret(const std::string &friend_key, const std::string &from, const std::string &to, std::int64_t day);
    void subscribe();
    void on_event(const std::string &sub, const Json &e);
    bool fresh(const Event &e);
    bool allowed(const std::string &sender);
    std::optional<Json> open(const Event &e, const std::string &key);
    void on_request_event(const Event &e);
    void on_pair_event(const Event &e);
    void on_announce(const std::string &code, const Event &e);
    void request(const std::string &key, const Json &message);
    void say(const std::string &key, const Json &message);
    void say_to_all(const Json &message);
    void send_presence(bool force);
    void publish(const Event &e) { pool_.publish(e.json()); }

    Crypto crypto_;
    Key secret_;
    std::string public_hex_, code_;
    Events on_;
    Now now_;
    Pool pool_;
    std::vector<std::string> relays_;
    std::map<std::string, Friend> friends_;
    std::set<std::string> blocked_;
    std::map<std::string, Key> conversations_;
    std::optional<Status> status_;
    std::map<std::string, std::string> pair_authors_; // a pair key a friend signs with -> that friend
    std::int64_t day_ = -1;
    std::unordered_set<std::string> seen_;
    std::deque<std::string> seen_order_;
    std::map<std::string, std::deque<std::int64_t>> rate_;
    std::int64_t announcing_ = 0; // until when (ms)
    std::int64_t last_announce_ = 0;
    std::map<std::string, Searching> searches_;
    std::set<std::string> outgoing_; // keys the player asked to be friends with
    std::int64_t last_presence_ = 0;
    std::map<std::string, std::int64_t> heard_; // when each friend's presence last arrived
};

// A Network on a thread of its own, for the UI: commands go in from any thread, the network's news comes out as
// events the UI takes when `notify` tells it there are some. The destructor says goodbye to the friends, lets the
// goodbyes go out (1.5 seconds at most), and joins the thread.
class Client {
public:
    // The news, as JSON for the UI (the shapes of the web launcher's FriendsEvents):
    //   {"type":"presence","key":…,"presence":{name,playing,game,region,server,room,seen}|null}
    //   {"type":"request","key","name","code"}  {"type":"accepted","key","name","added"}
    //   {"type":"invite","from","server","room","seen"}  {"type":"search","code","state":"searching"|"sent"|"expired"}
    //   {"type":"relays","connected":n}  {"type":"ready","key","code"}
    Client(const Key &secret, std::vector<std::string> relays, std::function<void()> notify, Timing timing = {});
    ~Client();
    Client(const Client &) = delete;
    Client &operator=(const Client &) = delete;

    // Runs `command` on the network's thread.
    void post(std::function<void(Network &)> command);
    std::vector<Json> take();

private:
    void loop(Key secret, std::vector<std::string> relays, Timing timing);
    void emit(Json event);

    std::function<void()> notify_;
    std::mutex mutex_;
    std::vector<std::function<void(Network &)>> commands_;
    std::vector<Json> events_;
    Network *network_ = nullptr; // set while the loop runs; wake() only, under mutex_
    bool stopping_ = false;
    std::jthread thread_; // last: joined before the rest goes
};

} // namespace mhf::launcher::friends
