#include "adhoc_link_aemu.hpp"

#include "adhocctl.h"
#include "postoffice_client.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <netdb.h>
#include <sys/socket.h>
#include <sys/types.h>
#endif

namespace mhf::psp::adhoc {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::uint16_t kDefaultPort = 27312;
constexpr auto kPollActiveInterval = std::chrono::milliseconds(2);
constexpr auto kPollIdleInterval = std::chrono::milliseconds(10);
constexpr auto kPingInterval = std::chrono::seconds(2); // the server drops a client silent for 30 s
constexpr auto kRetryInterval = std::chrono::seconds(2);
// Leave time for a TCP connect inside the game's 15 second Netconf wait.
constexpr auto kMaxRetryInterval = std::chrono::seconds(8);
constexpr auto kDnsCacheTtl = std::chrono::minutes(5);
constexpr auto kMaxDnsStaleAge = std::chrono::minutes(30);
constexpr std::size_t kMaxDnsCacheEntries = 64;

struct DnsCacheEntry {
    std::uint32_t address = 0;
    Clock::time_point expires{};
    Clock::time_point stale_until{};
};

struct AddrInfoDeleter {
    void operator()(addrinfo *p) const noexcept {
        if (p != nullptr) freeaddrinfo(p);
    }
};

std::mutex dns_cache_mutex;
std::unordered_map<std::string, DnsCacheEntry> dns_cache;

std::chrono::milliseconds jittered_retry(std::chrono::seconds base) {
    // Deterministic-free ±20% jitter so multiple dropped hunters don't reconnect in lockstep.
    static thread_local std::uint64_t seed =
        static_cast<std::uint64_t>(Clock::now().time_since_epoch().count()) ^
        reinterpret_cast<std::uintptr_t>(&seed);
    seed = seed * 6364136223846793005ull + 1442695040888963407ull;
    const std::int64_t base_ms = std::chrono::duration_cast<std::chrono::milliseconds>(base).count();
    const std::int64_t spread = base_ms / 5; // ±20%
    const std::int64_t offset = static_cast<std::int64_t>((seed >> 32u) % static_cast<std::uint64_t>(spread * 2 + 1)) - spread;
    return std::chrono::milliseconds(std::max<std::int64_t>(250, base_ms + offset));
}

} // namespace

bool AemuLink::resolve_ipv4(const std::string &host, std::uint32_t &address) {
#if defined(_WIN32)
    static const int startup = [] {
        WSADATA data{};
        return WSAStartup(MAKEWORD(2, 2), &data);
    }();
    if (startup != 0) return false;
#endif
    const auto now = Clock::now();
    std::uint32_t stale_ip = 0;
    bool have_stale = false;
    {
        std::lock_guard lock(dns_cache_mutex);
        if (const auto it = dns_cache.find(host); it != dns_cache.end()) {
            if (now < it->second.expires) {
                address = it->second.address;
                return true;
            }
            if (now < it->second.stale_until) {
                stale_ip = it->second.address;
                have_stale = true;
            }
        }
    }
    addrinfo hints{};
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo *found = nullptr;
    if (getaddrinfo(host.c_str(), nullptr, &hints, &found) != 0 || found == nullptr) {
        if (have_stale) {
            address = stale_ip;
            return true;
        }
        return false;
    }
    const std::unique_ptr<addrinfo, AddrInfoDeleter> addresses(found);
    address = reinterpret_cast<const sockaddr_in *>(addresses->ai_addr)->sin_addr.s_addr;
    {
        std::lock_guard lock(dns_cache_mutex);
        if (dns_cache.size() >= kMaxDnsCacheEntries) {
            std::erase_if(dns_cache, [&](const auto &kv) { return now >= kv.second.stale_until; });
            if (dns_cache.size() >= kMaxDnsCacheEntries) dns_cache.clear();
        }
        dns_cache[host] = {address, now + kDnsCacheTtl, now + kMaxDnsStaleAge};
    }
    return true;
}

bool AemuLink::split_address(const std::string &address, std::string &host, std::uint16_t &port) {
    if (address.empty()) return false;
    const auto colon = address.rfind(':');
    host = address;
    port = kDefaultPort;
    if (colon == std::string::npos) return true;
    host = address.substr(0, colon);
    if (host.empty() || colon + 1 >= address.size()) return false;
    unsigned long value = 0;
    for (std::size_t i = colon + 1; i < address.size(); ++i) {
        if (address[i] < '0' || address[i] > '9') return false;
        value = value * 10 + static_cast<unsigned long>(address[i] - '0');
        if (value > 65535) return false;
    }
    if (value == 0) return false;
    port = static_cast<std::uint16_t>(value);
    return true;
}

AemuLink::AemuLink(Config config) : config_(std::move(config)) { thread_ = std::thread([this] { run(); }); }

AemuLink::~AemuLink() {
    stop_ = true;
    if (thread_.joinable()) thread_.join();
}

void AemuLink::request_connect(const GroupName &group) {
    std::lock_guard lock(mutex_);
    Command c;
    c.kind = Command::Kind::Connect;
    c.group = group;
    commands_.push_back(c);
}

void AemuLink::request_disconnect() {
    std::lock_guard lock(mutex_);
    Command c;
    c.kind = Command::Kind::Disconnect;
    commands_.push_back(c);
}

void AemuLink::request_scan() {
    std::lock_guard lock(mutex_);
    Command c;
    c.kind = Command::Kind::Scan;
    commands_.push_back(c);
}

std::vector<LinkEvent> AemuLink::take_events() {
    std::lock_guard lock(mutex_);
    std::vector<LinkEvent> out;
    out.swap(events_);
    return out;
}

void AemuLink::SessionCloser::operator()(void *session) const noexcept {
    destroy_adhocctl_session(session);
}

AemuLink::Session AemuLink::open_session() {
    std::string host;
    std::uint16_t port = kDefaultPort;
    std::uint32_t ip = 0;
    if (!split_address(config_.host, host, port) || !resolve_ipv4(host, ip)) {
        std::fprintf(stderr, "[net] cannot find the ad hoc server \"%s\"\n", config_.host.c_str());
        return {};
    }
    adhocctl_addr_v4 address{};
    address.ip = ip;
    address.port = htons(port);
    char product[9] = {}; // nine characters and no terminator: the field of the protocol
    char nickname[128] = {};
    char mac[6];
    std::memcpy(product, config_.product_code.c_str(), std::min<std::size_t>(config_.product_code.size(), sizeof(product)));
    std::memcpy(nickname, config_.nickname.c_str(), std::min<std::size_t>(config_.nickname.size(), 127));
    std::memcpy(mac, config_.mac.data(), 6);
    Session session(create_adhocctl_v1_session_v4(
        &address, nullptr, product, nickname, mac, false, [](void *flag) { return static_cast<std::atomic<bool> *>(flag)->load(); },
        &stop_));
    if (session == nullptr) {
        std::fprintf(stderr, "[net] cannot log in to the ad hoc server %s:%u\n", host.c_str(), port);
        return {};
    }
    std::fprintf(stderr, "[net] logged in to the ad hoc server %s:%u as \"%s\"\n", host.c_str(), port, config_.nickname.c_str());
    return session;
}

void AemuLink::run() {
    Session session;
    auto next_attempt = Clock::now();
    auto last_ping = Clock::now();
    auto retry = kRetryInterval;
    const auto push = [this](LinkEvent e) {
        std::lock_guard lock(mutex_);
        events_.push_back(std::move(e));
    };
    while (!stop_) {
        if (session == nullptr) {
            if (Clock::now() < next_attempt) {
                std::this_thread::sleep_for(kPollIdleInterval);
                continue;
            }
            session = open_session();
            if (!session) {
                next_attempt = Clock::now() + jittered_retry(retry);
                retry = std::min(retry * 2, kMaxRetryInterval);
                continue;
            }
            online_ = true;
            retry = kRetryInterval;
            last_ping = Clock::now();
        }

        // What the game asked for.
        std::deque<Command> commands;
        {
            std::lock_guard lock(mutex_);
            commands.swap(commands_);
        }
        bool lost = false;
        while (!commands.empty()) {
            const Command &c = commands.front();
            adhocctl_call_status status = ADHOCCTL_CALL_SUCCESS;
            switch (c.kind) {
            case Command::Kind::Connect: status = adhocctl_connect(session.get(), c.group.data()); break;
            case Command::Kind::Disconnect: status = adhocctl_disconnect(session.get()); break;
            case Command::Kind::Scan: status = adhocctl_scan(session.get()); break;
            }
            if (status == ADHOCCTL_CALL_WOULDBLOCK) {
                std::lock_guard lock(mutex_);
                commands_.insert(commands_.begin(), commands.begin(), commands.end());
                break;
            }
            if (status == ADHOCCTL_CALL_ERROR) {
                lost = true;
                break;
            }
            commands.pop_front();
        }

        // What the server says.
        bool had_activity = !commands.empty();
        for (int budget = 0; budget < 64 && !lost; ++budget) {
            adhocctl_event event{};
            adhocctl_get_event(session.get(), &event);
            if (event.type == ADHOCCTL_CLIENT_EVENT_WOULD_BLOCK) break;
            had_activity = true;
            LinkEvent e;
            switch (event.type) {
            case ADHOCCTL_CLIENT_EVENT_SCAN:
                e.kind = LinkEvent::Kind::Scan;
                std::memcpy(e.group.data(), event.scan.group_name, 8);
                std::memcpy(e.mac.data(), event.scan.leader_mac, 6);
                break;
            case ADHOCCTL_CLIENT_EVENT_SCAN_COMPLETE: e.kind = LinkEvent::Kind::ScanComplete; break;
            case ADHOCCTL_CLIENT_EVENT_CONNECT:
                e.kind = LinkEvent::Kind::Connect;
                std::memcpy(e.mac.data(), event.connect.mac, 6);
                e.id = event.connect.id;
                e.nickname.assign(event.connect.nickname, strnlen(event.connect.nickname, sizeof(event.connect.nickname)));
                break;
            case ADHOCCTL_CLIENT_EVENT_LEADER_MAC:
                e.kind = LinkEvent::Kind::LeaderMac;
                std::memcpy(e.mac.data(), event.leader_mac.mac, 6);
                break;
            case ADHOCCTL_CLIENT_EVENT_DISCONNECT:
                e.kind = LinkEvent::Kind::Disconnect;
                e.id = event.disconnect.id;
                break;
            case ADHOCCTL_CLIENT_EVENT_CHAT: e.kind = LinkEvent::Kind::Chat; break;
            default: lost = true; continue;
            }
            push(std::move(e));
        }

        if (!lost && Clock::now() - last_ping >= kPingInterval) {
            last_ping = Clock::now();
            const auto result = adhocctl_ping(session.get());
            if (result == ADHOCCTL_CALL_ERROR) lost = true;
            if (result == ADHOCCTL_CALL_SUCCESS) retry = kRetryInterval;
        }
        if (lost) {
            if (!commands.empty()) {
                std::fprintf(stderr, "[net] lost the ad hoc server (%zu pending command(s) dropped)\n",
                             commands.size());
            } else {
                std::fprintf(stderr, "[net] lost the ad hoc server\n");
            }
            session.reset();
            online_ = false;
            LinkEvent e;
            e.kind = LinkEvent::Kind::Error;
            push(std::move(e));
            next_attempt = Clock::now() + jittered_retry(retry);
            retry = std::min(retry * 2, kMaxRetryInterval);
            continue;
        }
        std::this_thread::sleep_for(had_activity ? kPollActiveInterval : kPollIdleInterval);
    }
    online_ = false;
}

} // namespace mhf::psp::adhoc

namespace mhf::psp {

int check_adhoc_relay(const std::string &host, std::stop_token stop) {
    using Clock = std::chrono::steady_clock;
    std::string address;
    std::uint16_t port = 0;
    aemu_postoffice_sock_addr relay{};
    if (!adhoc::AemuLink::split_address(host, address, port) || port == 65535 ||
        !adhoc::AemuLink::resolve_ipv4(address, relay.addr) || stop.stop_requested()) return -1;
    relay.port = htons(static_cast<std::uint16_t>(port + 1));
    struct Probe {
        std::stop_token stop;
        Clock::time_point start;
    } probe{stop, Clock::now()};
    const auto cancel = [](void *arg) {
        const auto &p = *static_cast<Probe *>(arg);
        return p.stop.stop_requested() || Clock::now() - p.start >= std::chrono::seconds(2);
    };
    if (postoffice_check_relay(&relay, cancel, &probe) != 0) return -1;
    return static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - probe.start).count());
}

} // namespace mhf::psp
