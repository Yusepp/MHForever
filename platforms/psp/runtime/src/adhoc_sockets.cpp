#include "adhoc_sockets.hpp"
#include "relay_health.hpp"

#include "adhoc_link_aemu.hpp"

#include "postoffice_client.h"
#include "aemu_postoffice_packets.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <random>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#else
#include <arpa/inet.h>
#endif

namespace mhf::psp::adhoc {

namespace {

constexpr auto kLoginRetry = std::chrono::seconds(1);

// AEMU owns one process-wide session pool, even when two local clients run.
std::mutex library_mutex;
unsigned library_users = 0;

struct Handshake {
    std::atomic<bool> &stop;
    std::chrono::steady_clock::time_point start = std::chrono::steady_clock::now();
};

bool aborted(void *flag) {
    const auto &job = *static_cast<Handshake *>(flag);
    return job.stop || std::chrono::steady_clock::now() - job.start >= std::chrono::seconds(15);
}

// A port as the other players see it: the game's number plus the offset PPSSPP uses (0 stays 0).
std::uint16_t to_wire(std::uint16_t port) {
    if (port == 0) return 0;
    const auto wire = static_cast<std::uint16_t>(port + kWirePortOffset);
    return wire == 0 ? 65535 : wire;
}
std::uint16_t from_wire(int port) { return static_cast<std::uint16_t>(static_cast<std::uint16_t>(port) - kWirePortOffset); }

bool is_zero(const Mac &mac) {
    return std::all_of(mac.begin(), mac.end(), [](std::uint8_t b) { return b == 0; });
}

} // namespace

struct Sockets::Socket {
    enum class Kind { Pdp, PtpClient, PtpListen, PtpAccepted } kind = Kind::Pdp;
    int id = 0;
    Mac local{};
    std::uint16_t local_port = 0; // the game's numbering
    Mac peer{};
    std::uint16_t peer_port = 0;
    std::atomic<void *> handle{nullptr}; // the aemu client's socket, once the relay has it
    std::atomic<bool> abort{false};
    PtpState state = PtpState::Closed;

    // The login (PDP, listening) or the pairing (connecting) in progress, on a thread of its own.
    std::thread worker;
    std::atomic<int> job{0}; // 0 none, 1 running, 2 finished
    Clock::time_point retry_at{};
    std::chrono::seconds retry = kLoginRetry;

    std::vector<char> frame;
    std::size_t offset = 0;
    Clock::time_point queued{}, drain_until{};
    bool warned = false, failed = false, monitored = false;
    RelayHealth health;
    Clock::time_point last_poll{};

    void backoff() {
        retry_at = Clock::now() + retry;
        retry = std::min(retry * 2, std::chrono::seconds(8));
    }

    // The pairing of an incoming connection (listening sockets).
    std::thread accept_worker;
    std::atomic<int> accept_job{0};
    struct StreamCloser {
        void operator()(void *stream) const noexcept { ::ptp_close(stream); }
    };
    std::unique_ptr<void, StreamCloser> accepted_handle;

    // Workers publish the handle atomically. The socket owns it until reset,
    // including when a newly accepted connection cannot enter the table.
    void close_handle() noexcept {
        void *owned = handle.exchange(nullptr);
        if (owned) {
            switch (kind) {
            case Kind::Pdp: ::pdp_delete(owned); break;
            case Kind::PtpListen: ::ptp_listen_close(owned); break;
            default: ::ptp_close(owned); break;
            }
        }
        state = PtpState::Closed;
    }

    ~Socket() {
        abort = true;
        if (worker.joinable()) worker.join();
        if (accept_worker.joinable()) accept_worker.join();
        close_handle();
    }

    Mac accepted_mac{};
    int accepted_port = 0;
};

Sockets::Sockets(Config config) : config_(std::move(config)) {
    std::lock_guard lock(library_mutex);
    library_up_ = library_users != 0 || init_aemu_postoffice(false) == 0;
    if (library_up_) ++library_users;
}

Sockets::~Sockets() {
    {
        std::lock_guard lock(io_);
        stopping_ = true;
    }
    wake_.notify_one();
    if (sender_.joinable()) sender_.join();
    close_all();
    std::lock_guard lock(library_mutex);
    if (library_up_ && --library_users == 0) deinit_aemu_postoffice();
}

std::shared_ptr<Sockets::Socket> Sockets::find(int id) const {
    if (id < 1 || id > kMaxSockets) return nullptr;
    std::lock_guard lock(mutex_);
    return table_[static_cast<std::size_t>(id - 1)];
}

int Sockets::allocate(std::shared_ptr<Socket> socket) {
    std::lock_guard lock(mutex_);
    for (int i = 0; i < kMaxSockets; ++i) {
        if (!table_[static_cast<std::size_t>(i)]) {
            socket->id = i + 1;
            table_[static_cast<std::size_t>(i)] = std::move(socket);
            return i + 1;
        }
    }
    return 0;
}

void Sockets::release(int id) {
    std::lock_guard lock(mutex_);
    if (id >= 1 && id <= kMaxSockets) table_[static_cast<std::size_t>(id - 1)].reset();
}

bool Sockets::pdp_port_in_use(std::uint16_t port) const {
    std::lock_guard lock(mutex_);
    return std::any_of(table_.begin(), table_.end(), [port](const std::shared_ptr<Socket> &s) {
        return s && s->kind == Socket::Kind::Pdp && s->local_port == port;
    });
}

std::uint16_t Sockets::ephemeral_port() const {
    static std::mt19937 rng{std::random_device{}()};
    for (int attempt = 0; attempt < 100; ++attempt) {
        const auto port = static_cast<std::uint16_t>(40000 + rng() % 10000);
        if (!pdp_port_in_use(port)) return port;
    }
    return 40000;
}

// One complete relay frame per socket. Backpressure stays visible to the PSP
// instead of building up seconds of stale game traffic in another large FIFO.
std::uint32_t Sockets::transmit(const std::shared_ptr<Socket> &socket, const void *header, std::size_t size, const std::uint8_t *data, std::uint32_t length) {
    monitor(socket);
    Socket &s = *socket;
    if (s.failed) return sockerr::kDisconnected;
    if (!s.frame.empty()) return sockerr::kWouldBlock;
    s.frame.resize(size + length);
    std::memcpy(s.frame.data(), header, size);
    if (length) std::memcpy(s.frame.data() + size, data, length);
    s.offset = 0;
    if (!write_once(s)) return sockerr::kDisconnected;
    if (!s.frame.empty()) {
        s.queued = Clock::now();
        s.warned = false;
        pending_.push_back(socket);
        wake_.notify_one();
    }
    return 0;
}

bool Sockets::write_once(Socket &s) {
    if (!s.offset && s.health.congested) {
        std::uint32_t retries = 0, bytes = 0;
        if (postoffice_tcp_stats(s.handle, s.kind == Socket::Kind::Pdp, &retries, &bytes) >= 0 && bytes >= 8192)
            return true;
        s.health.congested = false;
    }
    const int n = postoffice_tcp_write(s.handle, s.kind == Socket::Kind::Pdp, s.frame.data() + s.offset,
                                       static_cast<int>(s.frame.size() - s.offset));
    if (n == AEMU_POSTOFFICE_CLIENT_SESSION_WOULD_BLOCK) return true;
    if (n <= 0) s.failed = true;
    else s.offset += static_cast<std::size_t>(n);
    if (s.failed || s.offset == s.frame.size()) s.frame.clear();
    return !s.failed;
}

void Sockets::discard(Socket &s) {
    std::erase_if(active_, [&](const auto &entry) { return entry.get() == &s; });
    s.monitored = false;
    s.health = {};
    std::erase_if(pending_, [&](const auto &entry) { return entry.get() == &s; });
    s.frame.clear();
    s.failed = false;
}

// The guest and worker share the vendor's bounded receive ring. During
// normal frames the guest reads directly. A late frame lets the worker
// prefetch complete data without advancing PSP time or touching guest RAM.
void Sockets::monitor(const std::shared_ptr<Socket> &s) {
    if (s->monitored) return;
    s->monitored = true;
    active_.push_back(s);
    if (!sender_.joinable()) sender_ = std::jthread(&Sockets::service, this);
    wake_.notify_one();
}

void Sockets::service() {
    using namespace std::chrono_literals;
    std::unique_lock lock(io_);
    auto interval = 1ms;
    auto next_sample = Clock::now();
    auto next_read = next_sample;
    while (!stopping_) {
        wake_.wait(lock, [this] { return stopping_ || !pending_.empty() || !active_.empty(); });
        if (stopping_) break;
        const auto now = Clock::now();
        if (now >= next_read) {
            bool streams = false;
            for (auto &s : active_) {
                const bool pdp = s->kind == Socket::Kind::Pdp;
                if (now >= next_sample) {
                    std::uint32_t retries = 0, bytes = 0;
                    const int rtt = postoffice_tcp_stats(s->handle, pdp, &retries, &bytes);
                    s->health.sample(rtt, retries, bytes);
                }
                if (!pdp && s->last_poll != Clock::time_point{}) {
                    streams = true;
                    if (now - s->last_poll > 40ms && now - s->last_poll < 2s)
                        (void)::ptp_peek_next_size(s->handle);
                }
            }
            if (now >= next_sample) next_sample = now + 250ms;
            next_read = std::min(next_sample, now + (streams ? 16ms : 100ms));
        }
        bool progress = false;
        std::erase_if(pending_, [&](const auto &s) {
            const auto before = s->offset;
            write_once(*s);
            if (before != s->offset) progress = true;
            if (!s->frame.empty() && !s->warned && now - s->queued >= 500ms) {
                ++stalls_;
                s->warned = true;
                std::fprintf(stderr, "[net] relay socket %d stalled with %zu bytes pending\n", s->id, s->frame.size() - s->offset);
            }
            if (s->drain_until != Clock::time_point{} && (s->frame.empty() || now >= s->drain_until)) {
                if (!s->frame.empty()) std::fprintf(stderr, "[net] relay close timed out with %zu unsent bytes\n", s->frame.size() - s->offset);
                s->close_handle();
                return true;
            }
            return s->frame.empty();
        });
        if (pending_.empty()) {
            interval = 1ms;
            wake_.wait_until(lock, next_read);
        } else {
            wake_.wait_for(lock, interval);
            interval = progress ? 1ms : std::min(interval * 2, 8ms);
        }
    }
}

bool Sockets::warning() {
    std::lock_guard lock(io_);
    return std::any_of(active_.begin(), active_.end(), [](const auto &s) {
        return s->health.warning || (s->warned && !s->frame.empty());
    });
}

std::string Sockets::diagnostics() {
    std::lock_guard lock(io_);
    const auto now = Clock::now();
    const auto age = [&](Clock::time_point t) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(now - t).count();
    };
    int rtt = -1, variation = 0;
    std::uint64_t retries = 0;
    for (const auto &s : active_) {
        rtt = std::max(rtt, s->health.rtt_us);
        variation = std::max(variation, s->health.variation_us);
        retries += s->health.retrans;
    }
    const int setup = setup_ms_;
    std::string text = setup < 0 ? "Relay setup pending" : "Last relay setup " + std::to_string(setup) + " ms";
    if (rtt >= 0) {
        text = "Relay RTT " + std::to_string((rtt + 500LL) / 1000) + " ms   Variation " + std::to_string((variation + 500LL) / 1000) + " ms";
        text += "   Retransmits " + std::to_string(retries);
#if defined(_WIN32)
        text += " bytes";
#else
        text += " segments";
#endif
    }
    if (last_rx_ != Clock::time_point{}) text += "   Last receive " + std::to_string(age(last_rx_)) + " ms ago";
    text += "   Queue " + std::to_string(pending_.empty() ? 0 : age(pending_.front()->queued)) + " ms";
    return text + "   Stalls " + std::to_string(stalls_) + "   Socket resets " + std::to_string(reconnects_);
}

// ---------------------------------------------------------------- jobs

namespace {

// Joins a finished job's thread; false while it still runs.
bool reap(std::thread &thread, std::atomic<int> &job) {
    if (job == 1) return false;
    if (thread.joinable()) thread.join();
    job = 0;
    return true;
}

} // namespace

void Sockets::start_relay_login(Socket &s) {
    if (!reap(s.worker, s.job) || s.handle != nullptr || Clock::now() < s.retry_at) return;
    s.job = 1;
    s.worker = std::thread([this, &s] {
        void *handle = nullptr;
        std::uint32_t ip = 0;
        if (AemuLink::resolve_ipv4(config_.host, ip)) {
            aemu_postoffice_sock_addr address{};
            address.addr = ip;
            address.port = htons(config_.relay_port);
            Handshake job{s.abort};
            int state = 0;
            const char *mac = reinterpret_cast<const char *>(s.local.data());
            if (s.kind == Socket::Kind::Pdp) {
                handle = ::pdp_create_v4(&address, mac, to_wire(s.local_port), false, false, &aborted, &job, &state);
            } else {
                handle = ::ptp_listen_v4(&address, mac, to_wire(s.local_port), false, &aborted, &job, &state);
            }
            if (handle != nullptr) {
                setup_ms_ = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - job.start).count());
            }
        }
        if (!handle) s.backoff();
        s.handle = handle;
        s.job = 2;
    });
}

void Sockets::start_ptp_connect(Socket &s) {
    s.job = 1;
    s.worker = std::thread([this, &s] {
        std::uint32_t ip = 0;
        if (AemuLink::resolve_ipv4(config_.host, ip)) {
            aemu_postoffice_sock_addr address{};
            address.addr = ip;
            address.port = htons(config_.relay_port);
            Handshake job{s.abort};
            int state = 0;
            s.handle = ::ptp_connect_v4(&address, reinterpret_cast<const char *>(s.local.data()), to_wire(s.local_port),
                                      reinterpret_cast<const char *>(s.peer.data()), to_wire(s.peer_port), false, &aborted, &job, &state);
        }
        s.job = 2;
    });
}

void Sockets::shut(Socket &s, bool drain) {
    s.abort = true;
    if (s.worker.joinable()) s.worker.join();
    if (s.accept_worker.joinable()) s.accept_worker.join();
    s.accepted_handle.reset();
    std::lock_guard lock(io_);
    // Keep an accepted final frame alive after the guest releases its id.
    // Library teardown cancels all remaining traffic immediately.
    if (drain && !s.frame.empty()) {
        std::erase_if(active_, [&](const auto &entry) { return entry.get() == &s; });
        s.drain_until = Clock::now() + std::chrono::seconds(2);
        return;
    }
    discard(s);
    s.close_handle();
}

bool Sockets::empty() const {
    std::lock_guard lock(mutex_);
    return std::all_of(table_.begin(), table_.end(), [](const std::shared_ptr<Socket> &s) { return s == nullptr; });
}

void Sockets::close_all() {
    for (int id = 1; id <= kMaxSockets; ++id) {
        if (auto s = find(id)) {
            shut(*s);
            release(id);
        }
    }
    std::lock_guard lock(io_);
    for (const auto &s : pending_) s->close_handle();
    pending_.clear();
}

// ---------------------------------------------------------------- PDP

std::int64_t Sockets::pdp_create(std::uint16_t port) {
    if (!library_up_) return as_status(sockerr::kNoSpace);
    if (port != 0 && pdp_port_in_use(port)) return as_status(sockerr::kPortInUse);
    auto s = std::make_shared<Socket>();
    s->kind = Socket::Kind::Pdp;
    s->local = config_.mac;
    s->local_port = port != 0 ? port : ephemeral_port();
    const int id = allocate(s);
    if (id == 0) return as_status(sockerr::kNoSpace);
    start_relay_login(*s);
    return id;
}

std::uint32_t Sockets::pdp_delete(int id) {
    const auto s = find(id);
    if (!s || s->kind != Socket::Kind::Pdp) return sockerr::kInvalidSocketId;
    shut(*s, true);
    release(id);
    return 0;
}

std::uint32_t Sockets::pdp_send(int id, const Mac &destination, std::uint16_t port, const std::uint8_t *data, std::uint32_t length) {
    const auto s = find(id);
    if (!s || s->kind != Socket::Kind::Pdp) return sockerr::kInvalidSocketId;
    if (port == 0) return sockerr::kInvalidPort;
    if (is_zero(destination)) return sockerr::kInvalidAddr;
    if (length > AEMU_POSTOFFICE_PDP_BLOCK_MAX) return sockerr::kInvalidArg;
    aemu_postoffice_pdp header{};
    std::memcpy(header.addr, destination.data(), 6);
    header.port = to_wire(port);
    header.size = length;
    std::uint32_t status = 0;
    bool need_login = false;
    {
        std::lock_guard lock(io_);
        if (s->handle.load() == nullptr) {
            need_login = true;
        } else {
            status = transmit(s, &header, sizeof(header), data, length);
            if (status == sockerr::kDisconnected) {
                discard(*s);
                ++reconnects_;
                s->close_handle();
                s->backoff();
                return sockerr::kWouldBlock;
            }
        }
    }
    if (need_login) {
        start_relay_login(*s);
        return sockerr::kWouldBlock;
    }
    return status;
}

std::uint32_t Sockets::pdp_recv(int id, Mac &source, std::uint16_t &port, std::uint8_t *buffer, std::uint32_t &length) {
    const auto s = find(id);
    if (!s || s->kind != Socket::Kind::Pdp) return sockerr::kInvalidSocketId;
    std::unique_lock lock(io_);
    void *handle = s->handle.load();
    if (handle == nullptr) {
        lock.unlock();
        start_relay_login(*s);
        return sockerr::kWouldBlock;
    }
    monitor(s);
    const int next = ::pdp_peek_next_size(handle);
    if (next == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD) {
        discard(*s);
        ++reconnects_;
        s->close_handle();
        s->backoff();
        return sockerr::kWouldBlock;
    }
    if (next <= 0) return sockerr::kWouldBlock;
    if (static_cast<std::uint32_t>(next) > length) {
        length = static_cast<std::uint32_t>(next);
        return sockerr::kNotEnoughSpace;
    }
    int received = static_cast<int>(length);
    int from_port = 0;
    char mac[6] = {};
    const int result = ::pdp_recv(handle, mac, &from_port, reinterpret_cast<char *>(buffer), &received, true);
    if (result != AEMU_POSTOFFICE_CLIENT_OK) return sockerr::kWouldBlock;
    last_rx_ = Clock::now();
    s->retry = kLoginRetry;
    std::memcpy(source.data(), mac, 6);
    port = from_wire(from_port);
    length = static_cast<std::uint32_t>(received);
    return 0;
}

// ---------------------------------------------------------------- PTP

std::int64_t Sockets::ptp_open(std::uint16_t source_port, const Mac &destination, std::uint16_t destination_port) {
    if (!library_up_) return as_status(sockerr::kNoSpace);
    auto s = std::make_shared<Socket>();
    s->kind = Socket::Kind::PtpClient;
    s->local = config_.mac;
    s->local_port = source_port != 0 ? source_port : ephemeral_port();
    s->peer = destination;
    s->peer_port = destination_port;
    const int id = allocate(s);
    return id != 0 ? id : as_status(sockerr::kNoSpace);
}

std::int64_t Sockets::ptp_listen(std::uint16_t source_port) {
    if (!library_up_) return as_status(sockerr::kNoSpace);
    {
        std::lock_guard lock(mutex_);
        for (const auto &other : table_) {
            if (other && other->kind == Socket::Kind::PtpListen && other->local_port == source_port && source_port != 0) return as_status(sockerr::kPortInUse);
        }
    }
    auto s = std::make_shared<Socket>();
    s->kind = Socket::Kind::PtpListen;
    s->local = config_.mac;
    s->local_port = source_port != 0 ? source_port : ephemeral_port();
    s->state = PtpState::Listen;
    const int id = allocate(s);
    if (id == 0) return as_status(sockerr::kNoSpace);
    start_relay_login(*s);
    return id;
}

std::uint32_t Sockets::ptp_connect(int id) {
    const auto s = find(id);
    if (!s || s->kind != Socket::Kind::PtpClient) return s ? sockerr::kNotOpened : sockerr::kInvalidSocketId;
    if (s->state == PtpState::Established) return 0;
    // Only the guest can request a new connection. Retire a broken stream
    // before publishing another handle under this id. Never replay its bytes.
    if (s->state == PtpState::Closed && s->handle != nullptr) {
        if (!reap(s->worker, s->job)) return sockerr::kWouldBlock;
        std::lock_guard lock(io_);
        discard(*s);
        s->close_handle();
        s->last_poll = {};
    }
    if (s->job == 1) return sockerr::kWouldBlock;
    if (s->job == 2) {
        (void)reap(s->worker, s->job);
        if (s->handle != nullptr) {
            s->state = PtpState::Established;
            return 0;
        }
        s->state = PtpState::Closed; // nobody was listening there (yet): the game decides whether to try again
        return sockerr::kConnectionRefused;
    }
    s->state = PtpState::SynSent;
    start_ptp_connect(*s);
    return sockerr::kWouldBlock;
}

std::int64_t Sockets::ptp_accept(int id, Mac &peer, std::uint16_t &port) {
    const auto s = find(id);
    if (!s || s->kind != Socket::Kind::PtpListen) return as_status(s ? sockerr::kNotListened : sockerr::kInvalidSocketId);
    void *listener = s->handle;
    if (listener == nullptr) {
        start_relay_login(*s);
        return as_status(sockerr::kWouldBlock);
    }
    if (s->accept_job == 2) {
        (void)reap(s->accept_worker, s->accept_job);
        auto accepted = std::move(s->accepted_handle);
        if (accepted == nullptr) return as_status(sockerr::kWouldBlock);
        s->retry = kLoginRetry;
        auto connection = std::make_shared<Socket>();
        connection->kind = Socket::Kind::PtpAccepted;
        connection->local = s->local;
        connection->local_port = s->local_port;
        connection->peer = s->accepted_mac;
        connection->peer_port = from_wire(s->accepted_port);
        connection->handle = accepted.release();
        connection->state = PtpState::Established;
        const int new_id = allocate(connection);
        if (new_id == 0) return as_status(sockerr::kNoSpace);
        peer = connection->peer;
        port = connection->peer_port;
        return new_id;
    }
    if (s->accept_job == 1) return as_status(sockerr::kWouldBlock);
    int request = 0;
    {
        std::lock_guard lock(io_);
        if (s->handle.load() != listener) return as_status(sockerr::kWouldBlock);
        request = ::ptp_listen_has_request(listener);
        if (request < 0) {
            s->close_handle();
            ++reconnects_;
            s->backoff();
        }
    }
    if (request > 0) {
        s->accept_job = 1;
        s->accept_worker = std::thread([&socket = *s, listener] {
            Handshake job{socket.abort};
            int state = 0;
            int from_port = 0;
            char mac[6] = {};
            socket.accepted_handle.reset(::ptp_accept(listener, mac, &from_port, true, &aborted, &job, &state));
            std::memcpy(socket.accepted_mac.data(), mac, 6);
            socket.accepted_port = from_port;
            socket.accept_job = 2;
        });
    }
    return as_status(sockerr::kWouldBlock);
}

std::uint32_t Sockets::ptp_send(int id, const std::uint8_t *data, std::uint32_t &length) {
    const auto s = find(id);
    if (!s || s->kind == Socket::Kind::Pdp || s->kind == Socket::Kind::PtpListen) return s ? sockerr::kNotConnected : sockerr::kInvalidSocketId;
    if (s->state != PtpState::Established && s->state != PtpState::SynSent) return sockerr::kNotConnected;
    const std::uint32_t chunk = std::min<std::uint32_t>(length, AEMU_POSTOFFICE_PTP_BLOCK_MAX);
    const aemu_postoffice_ptp_data header{chunk};
    std::lock_guard lock(io_);
    if (s->handle.load() == nullptr) return sockerr::kWouldBlock; // the pairing is still going on
    const auto status = transmit(s, &header, sizeof(header), data, chunk);
    if (status == 0) length = chunk;
    if (status == sockerr::kDisconnected) {
        discard(*s);
        s->state = PtpState::Closed;
    }
    return status;
}

std::uint32_t Sockets::ptp_recv(int id, std::uint8_t *buffer, std::uint32_t &length) {
    const auto s = find(id);
    if (!s || s->kind == Socket::Kind::Pdp || s->kind == Socket::Kind::PtpListen) return s ? sockerr::kNotConnected : sockerr::kInvalidSocketId;
    if (s->state != PtpState::Established && s->state != PtpState::SynSent) return sockerr::kNotConnected;
    int received = static_cast<int>(length);
    std::lock_guard lock(io_);
    void *handle = s->handle.load();
    if (handle == nullptr) return sockerr::kWouldBlock;
    monitor(s);
    s->last_poll = Clock::now();
    const int result = ::ptp_recv(handle, reinterpret_cast<char *>(buffer), &received, true);
    if (result == AEMU_POSTOFFICE_CLIENT_OK) {
        last_rx_ = Clock::now();
        s->retry = kLoginRetry;
        length = static_cast<std::uint32_t>(received);
        return 0;
    }
    if (result == AEMU_POSTOFFICE_CLIENT_SESSION_WOULD_BLOCK) return sockerr::kWouldBlock;
    s->state = PtpState::Closed;
    return sockerr::kDisconnected;
}

std::uint32_t Sockets::ptp_flush(int id) {
    const auto s = find(id);
    if (!s || s->kind == Socket::Kind::Pdp || s->kind == Socket::Kind::PtpListen) return s ? sockerr::kNotConnected : sockerr::kInvalidSocketId;
    if (s->state != PtpState::Established) {
        return (s->state == PtpState::Closed && s->handle.load() != nullptr) ? sockerr::kDisconnected : 0u;
    }
    std::lock_guard lock(io_);
    void *handle = s->handle.load();
    if (handle == nullptr) return 0;
    if (s->failed) return sockerr::kDisconnected;
    if (!s->frame.empty()) return sockerr::kWouldBlock;
    const int room = ::ptp_send_buf_not_full(handle);
    if (room == 1) return 0;
    return room == 0 ? sockerr::kWouldBlock : sockerr::kDisconnected;
}

std::uint32_t Sockets::ptp_close(int id) {
    const auto s = find(id);
    if (!s || s->kind == Socket::Kind::Pdp) return sockerr::kInvalidSocketId;
    shut(*s, true);
    release(id);
    return 0;
}

std::vector<PtpStat> Sockets::ptp_stats() {
    std::vector<PtpStat> out;
    for (int id = 1; id <= kMaxSockets; ++id) {
        const auto s = find(id);
        if (!s || s->kind == Socket::Kind::Pdp) continue;
        PtpStat stat;
        stat.id = id;
        stat.local = s->local;
        stat.peer = s->peer;
        stat.local_port = s->local_port;
        stat.peer_port = s->peer_port;
        stat.state = s->state;
        void *handle = s->handle;
        if (handle != nullptr && s->kind != Socket::Kind::PtpListen) {
            std::lock_guard lock(io_);
            if (!s->frame.empty()) {
                stat.send_pending = static_cast<std::uint32_t>(s->frame.size() - std::max(s->offset, sizeof(aemu_postoffice_ptp_data)));
            }
            const int available = ::ptp_peek_next_size(handle);
            stat.recv_available = available > 0 ? static_cast<std::uint32_t>(available) : 0;
            if (available == AEMU_POSTOFFICE_CLIENT_SESSION_DEAD || s->failed) s->state = stat.state = PtpState::Closed;
            else if (s->state == PtpState::SynSent) s->state = stat.state = PtpState::Established;
        }
        out.push_back(stat);
    }
    return out;
}

} // namespace mhf::psp::adhoc
