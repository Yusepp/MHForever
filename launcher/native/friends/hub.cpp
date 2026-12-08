#include "friends/hub.hpp"

#include "friends/crypto.hpp"
#include "friends/network.hpp"

#include <algorithm>
#include <cmath>

namespace mhf::launcher::friends {
namespace {

// The friend is in the player's private room.
bool together(const Json *p, const std::string &server, const std::string &room) {
    return p != nullptr && (*p)["playing"].as_bool() && !(*p)["room"].as_string().empty() && (*p)["room"].as_string() == room &&
           (*p)["server"].as_string() == server;
}

bool has_key(const Json &list, const std::string &key) {
    return std::any_of(list.as_array().begin(), list.as_array().end(), [&](const Json &f) { return f["key"].as_string() == key; });
}

} // namespace

std::function<void(Network &)> sync_command(const Json &relays, const Json &friends, const Json &blocked, const Json &status) {
    std::vector<std::string> urls, keys;
    for (const Json &r : relays.as_array()) urls.push_back(r.as_string());
    for (const Json &b : blocked.as_array()) keys.push_back(b.as_string());
    std::vector<Friend> list;
    for (const Json &f : friends.as_array()) {
        list.push_back({f["key"].as_string(), f["name"].as_string(), static_cast<std::int64_t>(f["added"].as_number())});
    }
    Status s;
    s.name = status["name"].as_string();
    s.playing = status["playing"].as_bool();
    s.game = status["game"].as_string();
    s.region = status["region"].as_string();
    s.server = status["server"].as_string();
    s.room = status["room"].as_string();
    return [urls = std::move(urls), keys = std::move(keys), list = std::move(list), s = std::move(s)](Network &n) {
        n.set_relays(urls);
        n.set_friends(list, keys);
        n.set_status(s);
    };
}

std::string own_code(const Json &state) {
    const auto secret = key_of(state["nostrKey"].as_string());
    if (!secret) return "";
    const Crypto crypto;
    const auto pub = crypto.public_key(*secret);
    return pub ? format_friend_code(friend_code_of(*pub)) : std::string();
}

Link::Link(const Json &state, std::function<void()> notify) : code_(own_code(state)) {
    const auto secret = key_of(state["nostrKey"].as_string());
    if (!secret || code_.empty()) return;
    std::vector<std::string> relays;
    for (const Json &r : state["settings"]["friendRelays"].as_array()) relays.push_back(r.as_string());
    client_ = std::make_unique<Client>(*secret, std::move(relays), std::move(notify));
}

Link::~Link() = default;

std::vector<Json> Link::take() { return client_ ? client_->take() : std::vector<Json>{}; }

void Link::post(std::function<void(Network &)> command) {
    if (client_) client_->post(std::move(command));
}

void Link::sync(const Json &relays, const Json &friends, const Json &blocked, const Json &status) {
    post(sync_command(relays, friends, blocked, status));
}

void Link::add_window(bool open) {
    post([open](Network &n) {
        if (open) n.open_add_window();
        else n.close_add_window();
    });
}

void Link::add(const std::string &code) {
    post([code](Network &n) { n.add(code); });
}

void Link::cancel_search(const std::string &code) {
    post([code](Network &n) { n.cancel_search(code); });
}

void Link::accept(const std::string &key) {
    post([key](Network &n) { n.accept(key); });
}

void Link::invite(const std::string &key, const std::string &server, const std::string &room) {
    post([key, server, room](Network &n) { n.invite(key, server, room); });
}

Hub::Hub(Port &port, Json &state, std::function<void(std::string)> say) : port_(port), state_(state), say_(std::move(say)) {}

std::string Hub::friend_name(const std::string &key) const {
    for (const Json &f : state_["friends"].as_array()) {
        if (f["key"].as_string() == key) return f["name"].as_string();
    }
    return "";
}

const Json *Hub::presence(const std::string &key) const {
    const auto p = presence_.find(key);
    return p == presence_.end() ? nullptr : &p->second;
}

bool Hub::friend_online(const std::string &key) const {
    const Json *p = presence(key);
    return p != nullptr && now_ms() - (*p)["seen"].as_number() <= kHubOfflineAfterMs;
}

void Hub::event(const Json &e) {
    changed_ = true;
    const std::string type = e["type"].as_string();
    if (type == "ready") {
        ready_ = true;
    } else if (type == "presence") {
        const std::string key = e["key"].as_string();
        const Json &p = e["presence"];
        if (p.is_object()) presence_[key] = p;
        else presence_.erase(key);
        const Json &settings = state_["settings"];
        const std::string server = settings["adhocServer"].as_string();
        const bool now = together(p.is_object() ? &p : nullptr, server, server.empty() ? "" : settings["adhocRoom"].as_string());
        const auto was = std::find(together_.begin(), together_.end(), key);
        if (now && was == together_.end()) {
            const std::string name = friend_name(key);
            say_((name.empty() ? "A friend" : name) + " is in your room");
            together_.push_back(key);
        } else if (!now && was != together_.end()) {
            together_.erase(was);
        }
    } else if (type == "request") {
        const std::string key = e["key"].as_string();
        const bool known = std::any_of(requests_.begin(), requests_.end(), [&](const Json &r) { return r["key"].as_string() == key; });
        if (!known && requests_.size() < 20) requests_.push_back(e);
    } else if (type == "accepted") {
        std::erase_if(searches_, [&](const Search &s) { return s.code == e["code"].as_string(); });
        const std::string key = e["key"].as_string();
        const Json &friends = state_["friends"];
        if (!has_key(friends, key)) {
            Json::Array list = friends.as_array();
            Json f;
            f["key"] = key;
            f["name"] = e["name"];
            f["added"] = e["added"];
            list.push_back(std::move(f));
            save(Json(std::move(list)), state_["blocked"]);
        }
        const std::string name = e["name"].as_string();
        say_((name.empty() ? "Your friend" : name) + " accepted your request");
    } else if (type == "invite") {
        const std::string from = e["from"].as_string();
        dismiss_invite(from);
        invites_.push_back(e);
        const std::string name = friend_name(from);
        say_((name.empty() ? "A friend" : name) + " invites you to play");
    } else if (type == "search") {
        const std::string code = e["code"].as_string(), state = e["state"].as_string();
        const auto it = std::find_if(searches_.begin(), searches_.end(), [&](const Search &s) { return s.code == code; });
        if (it != searches_.end()) it->state = state;
        else searches_.push_back({code, state});
    } else if (type == "relays") {
        relays_ = static_cast<int>(e["connected"].as_number());
    }
}

void Hub::save(const Json &friends, const Json &blocked) {
    state_ = port_.set_friends(friends, blocked);
    changed_ = true;
}

void Hub::frame(bool playing, const Json *game) {
    // ponytail: the lists are compared as text, so they are rebuilt when something changed here and otherwise a few
    // times a second (settings, presence going stale, the add window closing), not every frame.
    const double now = now_ms();
    if (!changed_ && playing == was_playing_ && now < next_frame_ms_) return;
    changed_ = false;
    was_playing_ = playing;
    next_frame_ms_ = now + 250;
    if (add_until_ != 0 && now >= add_until_) add_until_ = 0;
    const Json &settings = state_["settings"];
    const std::string server = settings["adhocServer"].as_string();
    Json status;
    status["name"] = state_["pseudonym"];
    status["playing"] = playing;
    status["game"] = game != nullptr ? (*game)["title"].as_string() : std::string("Freedom Unite");
    status["region"] = game != nullptr ? (*game)["region"].as_string() : std::string();
    status["server"] = server;
    status["room"] = server.empty() ? std::string() : settings["adhocRoom"].as_string();
    const Json &relays = settings["friendRelays"], &friends = state_["friends"], &blocked = state_["blocked"];
    std::string sync = relays.dump() + friends.dump() + blocked.dump() + status.dump();
    if (sync != synced_) {
        synced_ = std::move(sync);
        port_.friends_sync(relays, friends, blocked, status);
    }

    if (!playing) {
        game_friends_.clear();
        return;
    }
    Json::Array entries;
    for (const Json &i : invites_) {
        Json e;
        e["kind"] = "invite";
        e["key"] = i["from"];
        e["name"] = friend_name(i["from"].as_string());
        e["state"] = "playing";
        e["server"] = i["server"];
        e["room"] = i["room"];
        entries.push_back(std::move(e));
    }
    for (const Json &f : friends.as_array()) {
        const std::string key = f["key"].as_string();
        const Json *p = presence(key);
        const bool online = friend_online(key);
        Json e;
        e["kind"] = "friend";
        e["key"] = key;
        e["name"] = f["name"];
        e["state"] = !online ? "offline" : (*p)["playing"].as_bool() ? "playing" : "launcher";
        const std::string their = online ? (*p)["server"].as_string() : "";
        e["server"] = their;
        e["room"] = online && !their.empty() ? (*p)["room"].as_string() : "";
        entries.push_back(std::move(e));
    }
    // The Friends tab: the player's code, the requests and the searches.
    const std::string code = port_.friend_code();
    if (!code.empty()) {
        Json me;
        me["kind"] = "me";
        me["code"] = code;
        me["addUntil"] = add_until_ != 0 ? std::floor(add_until_ / 1000) : 0.0;
        me["relays"] = relays_;
        entries.push_back(std::move(me));
    }
    for (const Json &r : requests_) {
        Json e;
        e["kind"] = "request";
        e["key"] = r["key"];
        e["code"] = r["code"];
        e["name"] = r["name"];
        entries.push_back(std::move(e));
    }
    for (const Search &search : searches_) {
        Json e;
        e["kind"] = "search";
        e["code"] = search.code;
        e["state"] = search.state;
        entries.push_back(std::move(e));
    }
    Json list(std::move(entries));
    std::string text = list.dump();
    if (text != game_friends_) {
        if (port_.set_game_friends(list)) game_friends_ = std::move(text); // else again at the next rebuild
    }
}

void Hub::game_action(const std::string &action, const std::string &key) {
    if (action == "invite") invite(key);
    else if (action == "dismiss") dismiss_invite(key);
    else if (action == "accept") accept_request(key);
    else if (action == "decline") decline_request(key);
    else if (action == "block") block_request(key);
    else if (action == "remove") remove_friend(key);
    else if (action == "add") add_friend(key);
    else if (action == "cancel") cancel_search(key);
    else if (action == "open" || action == "close") set_add_window(action == "open");
}

void Hub::accept_request(const std::string &key) {
    const auto it = std::find_if(requests_.begin(), requests_.end(), [&](const Json &x) { return x["key"].as_string() == key; });
    if (it == requests_.end()) return;
    const std::string name = (*it)["name"].as_string();
    requests_.erase(it);
    changed_ = true;
    port_.friends_accept(key);
    const Json &friends = state_["friends"];
    if (has_key(friends, key)) return;
    Json::Array list = friends.as_array();
    Json f;
    f["key"] = key;
    f["name"] = name;
    f["added"] = std::floor(port_.unix_now());
    list.push_back(std::move(f));
    save(Json(std::move(list)), state_["blocked"]);
}

void Hub::decline_request(const std::string &key) {
    changed_ = true;
    std::erase_if(requests_, [&](const Json &x) { return x["key"].as_string() == key; });
}

void Hub::block_request(const std::string &key) {
    decline_request(key);
    Json::Array blocked = state_["blocked"].as_array();
    if (std::none_of(blocked.begin(), blocked.end(), [&](const Json &b) { return b.as_string() == key; })) blocked.emplace_back(key);
    save(state_["friends"], Json(std::move(blocked)));
}

void Hub::remove_friend(const std::string &key) {
    Json::Array list;
    for (const Json &x : state_["friends"].as_array()) {
        if (x["key"].as_string() != key) list.push_back(x);
    }
    save(Json(std::move(list)), state_["blocked"]);
}

void Hub::add_friend(const std::string &text) {
    const std::string code = friend_code(text);
    if (code.empty() || format_friend_code(code) == port_.friend_code()) return; // not a code, or the player's own
    port_.friends_add(code);
}

void Hub::cancel_search(const std::string &code) {
    changed_ = true;
    port_.friends_cancel_search(code);
    std::erase_if(searches_, [&](const Search &x) { return x.code == code; });
}

void Hub::set_add_window(bool open) {
    changed_ = true;
    port_.friends_add_window(open);
    add_until_ = open ? now_ms() + kHubAddWindowMs : 0;
}

void Hub::dismiss_invite(const std::string &from) {
    changed_ = true;
    std::erase_if(invites_, [&](const Json &i) { return i["from"].as_string() == from; });
}

void Hub::invite(const std::string &key) {
    const Json &settings = state_["settings"];
    const std::string server = settings["adhocServer"].as_string();
    if (!server.empty()) port_.friends_invite(key, server, settings["adhocRoom"].as_string());
}

} // namespace mhf::launcher::friends
