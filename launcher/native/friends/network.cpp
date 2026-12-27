#include "friends/network.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <utility>

namespace mhf::launcher::friends {

namespace {

constexpr std::int64_t kAnnounceEveryMs = 30 * 1000;
constexpr std::int64_t kPresenceEveryMs = 60 * 1000;
constexpr std::int64_t kMaxAgeSeconds = 5 * 60; // events older (or further ahead) than this are replays or a broken clock
constexpr std::size_t kMaxContent = 4096;       // our events are a few hundred bytes
constexpr std::size_t kMaxPerMinute = 30;       // per sender
constexpr std::size_t kSeenMost = 5000, kSeenKept = 2500;

std::int64_t system_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

// An event as a relay sent it; nothing when a field is missing or of the wrong type.
std::optional<Event> event_of(const Json &j) {
    if (!j["id"].is_string() || !j["pubkey"].is_string() || !j["sig"].is_string() || !j["content"].is_string() ||
        !j["created_at"].is_number() || !j["kind"].is_number() || !j["tags"].is_array()) {
        return std::nullopt;
    }
    Event e;
    e.id = j["id"].as_string();
    e.pubkey = j["pubkey"].as_string();
    e.sig = j["sig"].as_string();
    e.content = j["content"].as_string();
    const double raw_created = j["created_at"].as_number();
    const double raw_kind = j["kind"].as_number();
    if (!std::isfinite(raw_created) || !std::isfinite(raw_kind) ||
        std::trunc(raw_created) != raw_created || std::trunc(raw_kind) != raw_kind ||
        raw_created < static_cast<double>(std::numeric_limits<std::int64_t>::min()) || raw_created >= 9223372036854775808.0 ||
        raw_kind < static_cast<double>(std::numeric_limits<int>::min()) ||
        raw_kind > static_cast<double>(std::numeric_limits<int>::max())) {
        return std::nullopt; // out of range or not integers: casting would be UB
    }
    e.created_at = static_cast<std::int64_t>(raw_created);
    e.kind = static_cast<int>(raw_kind);
    for (const Json &tag : j["tags"].as_array()) {
        if (!tag.is_array()) return std::nullopt;
        std::vector<std::string> t;
        for (const Json &v : tag.as_array()) {
            if (!v.is_string()) return std::nullopt;
            t.push_back(v.as_string());
        }
        e.tags.push_back(std::move(t));
    }
    return e;
}

Json strings(const std::vector<std::string> &list) {
    Json::Array a;
    for (const auto &s : list) a.emplace_back(s);
    return Json(std::move(a));
}

// A text field of another player's message, cleaned; empty when it is not a string.
std::string text_of(const Json &m, const char *field, std::size_t max) {
    return m[field].is_string() ? clean_text(m[field].as_string(), max) : "";
}

} // namespace

Network::Network(const Key &secret, Events on, Timing timing, Now now)
    : secret_(secret), on_(std::move(on)), now_(now ? std::move(now) : Now(system_ms)),
      pool_([this](const std::string &sub, const Json &e) { on_event(sub, e); }, timing) {
    const auto pub = crypto_.public_key(secret_);
    if (!pub) throw std::invalid_argument("friends: invalid secret key");
    public_hex_ = hex(*pub);
    code_ = friend_code_of(*pub);
}

Json Network::message(const char *type) {
    Json m;
    m["t"] = type;
    return m;
}

Json Network::status_message() const {
    Json m = message("presence");
    m["name"] = status_->name;
    m["playing"] = status_->playing;
    m["game"] = status_->game;
    m["region"] = status_->region;
    m["server"] = status_->server;
    m["room"] = status_->room;
    return m;
}

void Network::start() { subscribe(); }

void Network::set_relays(const std::vector<std::string> &relays) {
    if (relays == relays_) return;
    relays_ = relays;
    pool_.set_relays(relays);
    subscribe();
}

void Network::set_friends(const std::vector<Friend> &friends, const std::vector<std::string> &blocked) {
    std::set<std::string> before, after;
    for (const auto &[key, f] : friends_) before.insert(key);
    friends_.clear();
    for (const Friend &f : friends) {
        if (is_key(f.key)) friends_[f.key] = f;
    }
    blocked_ = std::set<std::string>(blocked.begin(), blocked.end());
    for (const auto &[key, f] : friends_) after.insert(key);
    if (before != after) {
        subscribe();
        send_presence(true);
    }
}

void Network::set_status(const Status &status) {
    const bool changed = !status_ || !(*status_ == status);
    status_ = status;
    if (changed) send_presence(true);
}

std::int64_t Network::open_add_window() {
    announcing_ = now_ms() + kAddWindowMs;
    announce();
    return announcing_;
}

void Network::add(std::string_view text) {
    const std::string code = friend_code(text);
    if (code.empty() || code == code_ || searches_.contains(code)) return;
    Json filter;
    filter["kinds"] = Json(Json::Array{Json(kKindAnnounce)});
    filter["#t"] = strings({code_tag(code)});
    filter["since"] = now_s() - 60;
    searches_[code] = Searching{now_ms() + kAddWindowMs};
    pool_.subscribe("search:" + code, filter);
    if (on_.search) on_.search(code, Search::Searching);
}

void Network::cancel_search(const std::string &code) {
    pool_.unsubscribe("search:" + code);
    searches_.erase(code);
}

void Network::accept(const std::string &key) {
    Json m = message("accept");
    m["name"] = status_ ? status_->name : "";
    request(key, m);
}

void Network::invite(const std::string &key, const std::string &server, const std::string &room) {
    Json m = message("invite");
    m["server"] = server;
    m["room"] = room;
    say(key, m);
}

// ---------------------------------------------------------------- inside

void Network::tick() {
    const std::int64_t t = now_ms();
    if (announcing_ != 0 && t >= announcing_) announcing_ = 0;
    if (announcing_ != 0 && t - last_announce_ >= kAnnounceEveryMs) announce();
    for (auto it = searches_.begin(); it != searches_.end();) {
        if (t < it->second.until) {
            ++it;
            continue;
        }
        const std::string code = it->first;
        pool_.unsubscribe("search:" + code);
        it = searches_.erase(it);
        if (on_.search) on_.search(code, Search::Expired);
    }
    // Strangers' requests leave entries behind: keep only those of friends and of the requests still answered.
    std::erase_if(rate_, [&](const auto &e) { return e.second.empty() || t - e.second.back() >= 60000; });
    std::erase_if(conversations_, [&](const auto &e) { return !friends_.contains(e.first) && !outgoing_.contains(e.first); });
    if (day() != day_) subscribe(); // the pair keys of the new day
    if (t - last_presence_ >= kPresenceEveryMs) send_presence(false);
    if (on_.relays) on_.relays(pool_.connected());
}

void Network::announce() {
    last_announce_ = now_ms();
    publish(crypto_.finalize(kKindAnnounce, now_s(), {{"t", code_tag(code_)}}, "", secret_));
}

const Key *Network::conversation(const std::string &key) {
    if (const auto it = conversations_.find(key); it != conversations_.end()) return &it->second;
    const auto pub = key_of(key);
    const auto c = pub ? crypto_.conversation_key(secret_, *pub) : std::nullopt;
    if (!c) return nullptr; // not a key on the curve: nobody can sign as it
    return &conversations_.emplace(key, *c).first->second;
}

std::optional<Key> Network::pair_secret(const std::string &friend_key, const std::string &from, const std::string &to,
                                        std::int64_t on_day) {
    const Key *c = conversation(friend_key);
    if (c == nullptr) return std::nullopt;
    return crypto_.pair_secret(*c, on_day, from, to);
}

void Network::subscribe() {
    day_ = day();
    Json requests;
    requests["kinds"] = Json(Json::Array{Json(kKindRequest)});
    requests["#p"] = strings({public_hex_});
    requests["since"] = now_s() - 60;
    pool_.subscribe("requests", requests);
    pair_authors_.clear();
    for (const auto &[key, f] : friends_) {
        for (const std::int64_t d : {day_ - 1, day_, day_ + 1}) { // clocks a little apart around midnight
            const auto secret = pair_secret(key, key, public_hex_, d);
            if (const auto pub = secret ? crypto_.public_key(*secret) : std::nullopt) pair_authors_[hex(*pub)] = key;
        }
    }
    if (pair_authors_.empty()) {
        pool_.unsubscribe("pairs");
        return;
    }
    std::vector<std::string> authors;
    for (const auto &[author, key] : pair_authors_) authors.push_back(author);
    Json pairs;
    pairs["kinds"] = Json(Json::Array{Json(kKindPair)});
    pairs["authors"] = strings(authors);
    pairs["since"] = now_s() - 60;
    pool_.subscribe("pairs", pairs);
}

void Network::on_event(const std::string &sub, const Json &json) {
    const auto e = event_of(json);
    if (!e || !crypto_.verify(*e)) return; // nostr-tools' pool verifies every event the same way
    if (sub == "requests" && e->kind == kKindRequest) on_request_event(*e);
    else if (sub == "pairs" && e->kind == kKindPair) on_pair_event(*e);
    else if (sub.starts_with("search:") && e->kind == kKindAnnounce) on_announce(sub.substr(7), *e);
}

bool Network::fresh(const Event &e) {
    if (!seen_.insert(e.id).second) return false; // the same event from another relay
    seen_order_.push_back(e.id);
    if (seen_.size() > kSeenMost) {
        while (seen_order_.size() > kSeenKept) {
            seen_.erase(seen_order_.front());
            seen_order_.pop_front();
        }
    }
    return std::llabs(e.created_at - now_s()) <= kMaxAgeSeconds && e.content.size() <= kMaxContent;
}

bool Network::allowed(const std::string &sender) {
    const std::int64_t t = now_ms();
    auto &times = rate_[sender];
    while (!times.empty() && t - times.front() >= 60000) times.pop_front();
    times.push_back(t);
    return times.size() <= kMaxPerMinute;
}

std::optional<Json> Network::open(const Event &e, const std::string &key) {
    const Key *c = conversation(key);
    if (c == nullptr) return std::nullopt;
    const auto text = Crypto::decrypt(e.content, *c);
    if (!text) return std::nullopt;
    auto value = Json::parse(*text);
    if (!value || !value->is_object()) return std::nullopt;
    return value;
}

void Network::on_announce(const std::string &code, const Event &e) {
    const auto pub = key_of(e.pubkey);
    if (!fresh(e) || !pub || friend_code_of(*pub) != code || !searches_.contains(code)) return;
    pool_.unsubscribe("search:" + code);
    searches_.erase(code);
    outgoing_.insert(e.pubkey);
    Json m = message("request");
    m["name"] = status_ ? status_->name : "";
    request(e.pubkey, m);
    if (on_.search) on_.search(code, Search::Sent);
}

void Network::on_request_event(const Event &e) {
    if (!fresh(e) || !is_key(e.pubkey) || blocked_.contains(e.pubkey) || !allowed(e.pubkey)) return;
    const auto m = open(e, e.pubkey);
    if (!m) return;
    const std::string name = text_of(*m, "name", 24);
    const std::string type = (*m)["t"].as_string();
    if (type == "request") {
        if (friends_.contains(e.pubkey)) {
            accept(e.pubkey); // they lost us (a new computer): just answer
        } else if (announcing_ != 0 && on_.request) {
            // Only while "Let friends add me" is open: the key was public for those ten minutes, and nobody can pester
            // the player with requests afterwards.
            on_.request(Request{e.pubkey, name, friend_code_of(*key_of(e.pubkey))});
        }
    } else if (type == "accept" && outgoing_.contains(e.pubkey)) {
        outgoing_.erase(e.pubkey);
        if (on_.accepted) on_.accepted(Friend{e.pubkey, name, now_s()});
    }
}

void Network::on_pair_event(const Event &e) {
    const auto author = pair_authors_.find(e.pubkey);
    if (author == pair_authors_.end()) return;
    const std::string key = author->second;
    if (!fresh(e) || !allowed(key)) return;
    const auto m = open(e, key);
    if (!m) return;
    const std::string type = (*m)["t"].as_string();
    const Json &server = (*m)["server"], &room = (*m)["room"];
    const bool place_ok = server.is_string() && is_server(server.as_string()) && room.is_string() && is_room(room.as_string());
    if (type == "presence") {
        if (!place_ok) return;
        // A friend who just came online hears from the player at once, not up to a minute later.
        const auto last = heard_.find(key);
        if (status_ && now_ms() - (last == heard_.end() ? 0 : last->second) > kOfflineAfterMs) say(key, status_message());
        heard_[key] = now_ms();
        Presence p;
        p.name = text_of(*m, "name", 24);
        p.playing = (*m)["playing"].is_bool() && (*m)["playing"].as_bool();
        p.game = text_of(*m, "game", 40);
        p.region = text_of(*m, "region", 24);
        p.server = server.as_string();
        p.room = room.as_string();
        p.seen = now_ms();
        if (on_.presence) on_.presence(key, p);
    } else if (type == "invite") {
        if (!place_ok || server.as_string().empty()) return;
        if (on_.invite) on_.invite(Invite{key, server.as_string(), room.as_string(), now_ms()});
    } else if (type == "bye") {
        heard_.erase(key);
        if (on_.presence) on_.presence(key, std::nullopt);
    }
}

void Network::request(const std::string &key, const Json &m) {
    const Key *c = conversation(key);
    if (c == nullptr) return;
    const auto content = crypto_.encrypt(m.dump(), *c);
    if (!content) return;
    publish(crypto_.finalize(kKindRequest, now_s(), {{"p", key}}, *content, secret_));
}

void Network::say(const std::string &key, const Json &m) {
    const auto secret = pair_secret(key, public_hex_, key, day());
    const Key *c = conversation(key);
    if (!secret || c == nullptr) return;
    const auto content = crypto_.encrypt(m.dump(), *c);
    if (!content) return;
    publish(crypto_.finalize(kKindPair, now_s(), {}, *content, *secret));
}

void Network::say_to_all(const Json &m) {
    for (const auto &[key, f] : friends_) say(key, m);
}

void Network::send_presence(bool force) {
    if (!status_ || (!force && now_ms() - last_presence_ < kPresenceEveryMs)) return;
    last_presence_ = now_ms();
    say_to_all(status_message());
}

// ---------------------------------------------------------------- Client

Client::Client(const Key &secret, std::vector<std::string> relays, std::function<void()> notify, Timing timing)
    : notify_(std::move(notify)), thread_([this, secret, relays = std::move(relays), timing]() mutable {
          loop(secret, std::move(relays), timing);
      }) {}

Client::~Client() {
    {
        const std::lock_guard lock(mutex_);
        stopping_ = true;
        if (network_ != nullptr) network_->wake();
    }
    thread_.join();
}

void Client::post(std::function<void(Network &)> command) {
    const std::lock_guard lock(mutex_);
    commands_.push_back(std::move(command));
    if (network_ != nullptr) network_->wake();
}

std::vector<Json> Client::take() {
    const std::lock_guard lock(mutex_);
    return std::exchange(events_, {});
}

void Client::emit(Json event) {
    {
        const std::lock_guard lock(mutex_);
        events_.push_back(std::move(event));
    }
    if (notify_) notify_();
}

void Client::loop(Key secret, std::vector<std::string> relays, Timing timing) {
    const auto ev = [](const char *type) {
        Json e;
        e["type"] = type;
        return e;
    };
    Events on;
    on.presence = [&](const std::string &key, const std::optional<Presence> &p) {
        Json e = ev("presence");
        e["key"] = key;
        if (p) {
            Json j;
            j["name"] = p->name;
            j["playing"] = p->playing;
            j["game"] = p->game;
            j["region"] = p->region;
            j["server"] = p->server;
            j["room"] = p->room;
            j["seen"] = p->seen;
            e["presence"] = std::move(j);
        }
        emit(std::move(e));
    };
    on.request = [&](const Request &r) {
        Json e = ev("request");
        e["key"] = r.key;
        e["name"] = r.name;
        e["code"] = r.code;
        emit(std::move(e));
    };
    on.accepted = [&](const Friend &f) {
        Json e = ev("accepted");
        e["key"] = f.key;
        e["name"] = f.name;
        e["added"] = f.added;
        e["code"] = friend_code_of(*key_of(f.key)); // the search it answers
        emit(std::move(e));
    };
    on.invite = [&](const Invite &i) {
        Json e = ev("invite");
        e["from"] = i.from;
        e["server"] = i.server;
        e["room"] = i.room;
        e["seen"] = i.seen;
        emit(std::move(e));
    };
    on.search = [&](const std::string &code, Search s) {
        Json e = ev("search");
        e["code"] = code;
        e["state"] = s == Search::Searching ? "searching" : s == Search::Sent ? "sent" : "expired";
        emit(std::move(e));
    };
    int last_connected = -1;
    on.relays = [&](int n) {
        if (n == last_connected) return;
        last_connected = n;
        Json e = ev("relays");
        e["connected"] = n;
        emit(std::move(e));
    };

    try {
    Network net(secret, std::move(on), timing);
    net.set_relays(relays);
    net.start();
    {
        Json e = ev("ready");
        e["key"] = net.public_key();
        e["code"] = net.code();
        emit(std::move(e));
    }
    {
        const std::lock_guard lock(mutex_);
        network_ = &net;
    }
    using Clock = std::chrono::steady_clock;
    auto next_tick = Clock::now();
    for (;;) {
        std::vector<std::function<void(Network &)>> commands;
        bool stopping = false;
        {
            const std::lock_guard lock(mutex_);
            commands.swap(commands_);
            stopping = stopping_;
        }
        for (auto &c : commands) c(net);
        if (stopping) break;
        if (Clock::now() >= next_tick) {
            net.tick();
            next_tick = Clock::now() + std::chrono::seconds(5);
        }
        net.run(std::chrono::duration_cast<std::chrono::milliseconds>(next_tick - Clock::now()));
    }
    // The goodbyes go out first (1.5 seconds at most, as the web launcher waits).
    net.say_goodbye();
    const auto end = Clock::now() + std::chrono::milliseconds(1500);
    do {
        net.run(std::chrono::milliseconds(50));
    } while (!net.flushed() && Clock::now() < end);
    } catch (...) {
    }
    const std::lock_guard lock(mutex_);
    network_ = nullptr;
}

} // namespace mhf::launcher::friends
