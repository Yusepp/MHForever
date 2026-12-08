#pragma once

// What the player's launcher knows about their friends, without a window: who is online and where, the requests,
// invites and searches, "Let friends add me", and what the network and the game's menu are told. The window's Friends
// drawer draws it; `MHForever --play` runs it without one, so the game's Friends tab works from the command line too.
//
// The friends list itself is the launcher's (launcher.json): the hub reads it from the state it is given and saves it
// whole through the Port. The network runs behind the Port too (Client); its events come back to event().

#include "json.hpp"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace mhf::launcher::friends {

class Client;
class Network;

constexpr double kHubOfflineAfterMs = 3 * 60 * 1000; // network.hpp, kOfflineAfterMs
constexpr double kHubAddWindowMs = 10 * 60 * 1000;   // network.hpp, kAddWindowMs

// What the hub needs from the launcher and the network.
class Port {
public:
    virtual ~Port() = default;
    // Saves the friends list and the blocked keys whole; the state after.
    virtual Json set_friends(const Json &friends, const Json &blocked) = 0;
    // While the game runs: the friends and invites its menu shows (launcher.hpp, write_game_friends).
    virtual bool set_game_friends(const Json &entries) = 0; // false: not written, try again
    // What the network works with: the relays, the friends and blocked keys, and the player's status (a presence
    // message's fields: name, playing, game, region, server, room).
    virtual void friends_sync(const Json &relays, const Json &friends, const Json &blocked, const Json &status) = 0;
    virtual void friends_add_window(bool open) = 0; // "Let friends add me", for ten minutes
    virtual void friends_add(const std::string &code) = 0;
    virtual void friends_cancel_search(const std::string &code) = 0;
    virtual void friends_accept(const std::string &key) = 0;
    virtual void friends_invite(const std::string &key, const std::string &server, const std::string &room) = 0;
    // The player's friend code, XXXX-XXXX-XXXX-XXXX ('' until the friends identity is there).
    [[nodiscard]] virtual std::string friend_code() = 0;
    // Unix seconds now.
    [[nodiscard]] virtual double unix_now() = 0;
};

// Port::friends_sync as a command for the network's thread (Client::post): the lists and the status as Network takes
// them.
std::function<void(Network &)> sync_command(const Json &relays, const Json &friends, const Json &blocked, const Json &status);

// The player's friend code from the launcher's state, XXXX-XXXX-XXXX-XXXX ('' without a friends identity).
std::string own_code(const Json &state);

// The network half of a Port: a Client started from the launcher's state (its identity and relays), and the Port's
// friends_* calls as commands for it. Without an identity there is no network and the commands are dropped.
class Link {
public:
    // `notify` is called, from the network's thread, when there are events to take().
    Link(const Json &state, std::function<void()> notify);
    ~Link(); // says goodbye to the friends (up to 1.5 s)
    Link(const Link &) = delete;
    Link &operator=(const Link &) = delete;

    [[nodiscard]] bool running() const { return client_ != nullptr; }
    [[nodiscard]] const std::string &code() const { return code_; }
    [[nodiscard]] std::vector<Json> take();

    void sync(const Json &relays, const Json &friends, const Json &blocked, const Json &status);
    void add_window(bool open);
    void add(const std::string &code);
    void cancel_search(const std::string &code);
    void accept(const std::string &key);
    void invite(const std::string &key, const std::string &server, const std::string &room);

private:
    void post(std::function<void(Network &)> command);

    std::string code_;
    std::unique_ptr<Client> client_;
};

class Hub {
public:
    struct Search {
        std::string code, state; // searching, sent, expired
    };

    // `state` is the launcher's state (friends, blocked, pseudonym, settings), owned by the caller and replaced when
    // the list is saved; `say` tells the player something (a toast, a line on the terminal).
    Hub(Port &port, Json &state, std::function<void(std::string)> say);

    // An event of the network (Client: ready, presence, request, accepted, invite, search, relays).
    void event(const Json &e);
    // Often (every frame, every 100 ms): the network gets the player's status; while `playing`, the game gets the
    // friends. `game` is the copy played (title, region), or null.
    void frame(bool playing, const Json *game);
    // What the player did in the game's Online and Friends tabs (Launcher::take_friend_actions).
    void game_action(const std::string &action, const std::string &key);

    void accept_request(const std::string &key);
    void decline_request(const std::string &key);
    void block_request(const std::string &key);
    void remove_friend(const std::string &key);
    void add_friend(const std::string &code); // a friend code, with or without its dashes
    void cancel_search(const std::string &code);
    void set_add_window(bool open);
    void dismiss_invite(const std::string &from);
    // Sends the friend the player's place (their ad hoc server and room); nothing when they play offline.
    void invite(const std::string &key);
    void save(const Json &friends, const Json &blocked);

    [[nodiscard]] double now_ms() const { return port_.unix_now() * 1000; }
    [[nodiscard]] std::string friend_name(const std::string &key) const; // '' when not a friend
    [[nodiscard]] bool friend_online(const std::string &key) const;
    [[nodiscard]] const Json *presence(const std::string &key) const; // name, playing, game, region, server, room, seen
    [[nodiscard]] const std::vector<Json> &requests() const { return requests_; } // {key, name, code}
    [[nodiscard]] const std::vector<Json> &invites() const { return invites_; }   // {from, server, room, seen}
    [[nodiscard]] const std::vector<Search> &searches() const { return searches_; }
    [[nodiscard]] int relays() const { return relays_; }        // relays that answer
    [[nodiscard]] double add_until() const { return add_until_; } // ms, 0 closed
    [[nodiscard]] bool ready() const { return ready_; }

private:
    Port &port_;
    Json &state_;
    std::function<void(std::string)> say_;
    bool ready_ = false;
    std::map<std::string, Json> presence_;
    std::vector<Json> requests_, invites_;
    std::vector<Search> searches_; // in the order they started
    int relays_ = 0;
    double add_until_ = 0;
    std::vector<std::string> together_; // friends in the player's private room (one coming in is said)
    std::string synced_, game_friends_; // what the network and the game were last given
    bool changed_ = true, was_playing_ = false; // frame() rebuilds at once
    double next_frame_ms_ = 0;
};

} // namespace mhf::launcher::friends
