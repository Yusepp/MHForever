#include "relay.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/ctr_drbg.h>
#include <mbedtls/entropy.h>
#include <mbedtls/error.h>
#include <mbedtls/net_sockets.h>
#include <mbedtls/sha1.h>
#include <mbedtls/ssl.h>
#include <mbedtls/x509_crt.h>
#include <psa/crypto.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX // std::min and std::max, not windows.h's macros
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <wincrypt.h>
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <optional>
#include <stdexcept>
#include <utility>

namespace mhf::launcher::friends {

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr std::size_t kMaxMessage = 1 << 20; // our events are a few hundred bytes; relays send nothing larger to us
constexpr std::size_t kMaxHeader = 16 << 10;

// ---------------------------------------------------------------- sockets

#ifdef _WIN32
using Native = SOCKET;
constexpr Native kNoSocket = INVALID_SOCKET;
void close_native(Native s) { closesocket(s); }
bool would_block() { return WSAGetLastError() == WSAEWOULDBLOCK; }
bool connect_pending() { return WSAGetLastError() == WSAEWOULDBLOCK; }
bool set_nonblocking(Native s) {
    u_long on = 1;
    return ioctlsocket(s, FIONBIO, &on) == 0;
}
constexpr int kSendFlags = 0;
// Winsock for as long as a Pool lives.
struct Winsock {
    Winsock() {
        WSADATA data;
        if (WSAStartup(MAKEWORD(2, 2), &data) != 0) throw std::runtime_error("friends: Winsock");
    }
    ~Winsock() { WSACleanup(); }
    Winsock(const Winsock &) = delete;
    Winsock &operator=(const Winsock &) = delete;
};
#else
using Native = int;
constexpr Native kNoSocket = -1;
void close_native(Native s) { ::close(s); }
bool would_block() { return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR; }
bool connect_pending() { return errno == EINPROGRESS || errno == EINTR; }
bool set_nonblocking(Native s) {
    const int flags = fcntl(s, F_GETFL, 0);
    return flags >= 0 && fcntl(s, F_SETFL, flags | O_NONBLOCK) == 0;
}
#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL; // a closed connection is an error, not SIGPIPE
#else
constexpr int kSendFlags = 0;
#endif
struct Winsock {};
#endif

class Socket {
public:
    Socket() = default;
    explicit Socket(Native s) : s_(s) {}
    ~Socket() { reset(); }
    Socket(Socket &&o) noexcept : s_(std::exchange(o.s_, kNoSocket)) {}
    Socket &operator=(Socket &&o) noexcept {
        if (this != &o) {
            reset();
            s_ = std::exchange(o.s_, kNoSocket);
        }
        return *this;
    }
    Socket(const Socket &) = delete;
    Socket &operator=(const Socket &) = delete;
    [[nodiscard]] Native get() const { return s_; }
    explicit operator bool() const { return s_ != kNoSocket; }
    void reset() {
        if (s_ != kNoSocket) close_native(s_);
        s_ = kNoSocket;
    }

private:
    Native s_ = kNoSocket;
};

struct AddrinfoFree {
    void operator()(addrinfo *a) const { freeaddrinfo(a); }
};
using Addresses = std::unique_ptr<addrinfo, AddrinfoFree>;

// ---------------------------------------------------------------- TLS

// The system's root certificates: without them no wss:// relay is reached (never without verification).
class Roots {
public:
    Roots() { mbedtls_x509_crt_init(&chain_); }
    ~Roots() { mbedtls_x509_crt_free(&chain_); }
    Roots(const Roots &) = delete;
    Roots &operator=(const Roots &) = delete;

    // Loads them the first time; true when there are some.
    bool ready() {
        if (!loaded_) {
            loaded_ = true;
            load();
        }
        return count_ > 0;
    }
    mbedtls_x509_crt *chain() { return &chain_; }

private:
    void load() {
#ifdef _WIN32
        HCERTSTORE store = CertOpenSystemStoreW(0, L"ROOT");
        if (store == nullptr) return;
        for (PCCERT_CONTEXT c = CertEnumCertificatesInStore(store, nullptr); c != nullptr;
             c = CertEnumCertificatesInStore(store, c)) {
            if (c->dwCertEncodingType == X509_ASN_ENCODING &&
                mbedtls_x509_crt_parse_der(&chain_, c->pbCertEncoded, c->cbCertEncoded) == 0) {
                ++count_;
            }
        }
        CertCloseStore(store, 0);
#else
        // SSL_CERT_FILE first, as OpenSSL reads it; then the bundles of the common distributions (SteamOS included).
        std::vector<std::string> files;
        if (const char *env = std::getenv("SSL_CERT_FILE"); env != nullptr && *env != '\0') files.emplace_back(env);
        for (const char *f : {"/etc/ssl/certs/ca-certificates.crt", "/etc/pki/ca-trust/extracted/pem/tls-ca-bundle.pem",
                              "/etc/pki/tls/certs/ca-bundle.crt", "/etc/ssl/ca-bundle.pem", "/etc/pki/tls/cacert.pem",
                              "/etc/ssl/cert.pem"}) {
            files.emplace_back(f);
        }
        for (const std::string &f : files) {
            if (mbedtls_x509_crt_parse_file(&chain_, f.c_str()) >= 0) break; // > 0: some entries were not certificates
        }
        for (const mbedtls_x509_crt *c = &chain_; c != nullptr && c->raw.len > 0; c = c->next) ++count_;
#endif
    }

    mbedtls_x509_crt chain_{};
    bool loaded_ = false;
    int count_ = 0;
};

int bio_send(void *ctx, const unsigned char *buf, std::size_t len) {
    const Native s = *static_cast<Native *>(ctx);
    const auto n = ::send(s, reinterpret_cast<const char *>(buf), static_cast<int>(std::min<std::size_t>(len, 1 << 20)), kSendFlags);
    if (n >= 0) return static_cast<int>(n);
    return would_block() ? MBEDTLS_ERR_SSL_WANT_WRITE : MBEDTLS_ERR_NET_SEND_FAILED;
}

int bio_recv(void *ctx, unsigned char *buf, std::size_t len) {
    const Native s = *static_cast<Native *>(ctx);
    const auto n = ::recv(s, reinterpret_cast<char *>(buf), static_cast<int>(std::min<std::size_t>(len, 1 << 20)), 0);
    if (n >= 0) return static_cast<int>(n); // 0: the peer closed
    return would_block() ? MBEDTLS_ERR_SSL_WANT_READ : MBEDTLS_ERR_NET_RECV_FAILED;
}

// The client configuration every connection shares, with its randomness.
struct TlsConfig {
    mbedtls_entropy_context entropy{};
    mbedtls_ctr_drbg_context drbg{};
    mbedtls_ssl_config conf{};

    TlsConfig() {
        mbedtls_entropy_init(&entropy);
        mbedtls_ctr_drbg_init(&drbg);
        mbedtls_ssl_config_init(&conf);
    }
    ~TlsConfig() {
        mbedtls_ssl_config_free(&conf);
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    }
    TlsConfig(const TlsConfig &) = delete;
    TlsConfig &operator=(const TlsConfig &) = delete;
};

struct Tls {
    mbedtls_ssl_context ssl{};
    Native fd = kNoSocket; // the bio's context: the Relay's socket

    Tls() { mbedtls_ssl_init(&ssl); }
    ~Tls() { mbedtls_ssl_free(&ssl); }
    Tls(const Tls &) = delete;
    Tls &operator=(const Tls &) = delete;
};

// ---------------------------------------------------------------- one relay

struct Url {
    bool secure = false;
    std::string host, port, path;
};

std::optional<Url> parse_url(const std::string &url) {
    Url u;
    std::string rest;
    if (url.rfind("wss://", 0) == 0) {
        u.secure = true;
        rest = url.substr(6);
    } else if (url.rfind("ws://", 0) == 0) {
        rest = url.substr(5);
    } else {
        return std::nullopt;
    }
    const std::size_t slash = rest.find('/');
    u.path = slash == std::string::npos ? "/" : rest.substr(slash);
    std::string authority = rest.substr(0, slash);
    const std::size_t colon = authority.rfind(':');
    if (colon != std::string::npos && authority.find(']') == std::string::npos) {
        u.port = authority.substr(colon + 1);
        authority.resize(colon);
    }
    if (u.port.empty()) u.port = u.secure ? "443" : "80";
    u.host = authority;
    if (u.host.empty() || u.port.find_first_not_of("0123456789") != std::string::npos) return std::nullopt;
    return u;
}

enum class Stage : std::uint8_t { Waiting, Connecting, Handshake, Upgrade, Open };

struct Relay {
    std::string url;
    Url where;
    Stage stage = Stage::Waiting;
    Clock::time_point next_try{}, deadline{}, last_heard{}, last_ping{};
    milliseconds pause{};
    bool no_roots = false;

    Addresses addresses;
    const addrinfo *trying = nullptr;
    Socket sock;
    std::unique_ptr<Tls> tls;
    bool tls_wants_write = false;
    std::string in, out; // bytes read and still to write, after and before TLS
    std::string ws_key;
    std::string message;
    bool fragmented = false;
    std::deque<std::pair<Clock::time_point, std::string>> unsent;
};

std::string lower(std::string s) {
    for (char &c : s) c = static_cast<char>(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
    return s;
}

} // namespace

// ---------------------------------------------------------------- the pool

struct Pool::Impl {
    OnEvent on_event;
    Timing t;
    Winsock winsock;
    TlsConfig config;
    Roots roots;
    Socket waker;
    sockaddr_in waker_at{};
    std::map<std::string, Json> subs;
    std::vector<std::unique_ptr<Relay>> relays; // last: their TLS contexts use config

    Impl(OnEvent e, Timing timing) : on_event(std::move(e)), t(timing) {
        static constexpr unsigned char kPersonal[] = "mhf-relays";
        if (psa_crypto_init() != PSA_SUCCESS || // TLS 1.3 needs it
            mbedtls_ctr_drbg_seed(&config.drbg, mbedtls_entropy_func, &config.entropy, kPersonal, sizeof kPersonal - 1) != 0 ||
            mbedtls_ssl_config_defaults(&config.conf, MBEDTLS_SSL_IS_CLIENT, MBEDTLS_SSL_TRANSPORT_STREAM, MBEDTLS_SSL_PRESET_DEFAULT) != 0) {
            throw std::runtime_error("friends: TLS setup");
        }
        mbedtls_ssl_conf_authmode(&config.conf, MBEDTLS_SSL_VERIFY_REQUIRED);
        mbedtls_ssl_conf_rng(&config.conf, mbedtls_ctr_drbg_random, &config.drbg);
        open_waker();
    }
    Impl(const Impl &) = delete;
    Impl &operator=(const Impl &) = delete;

    // A UDP socket on the loopback that wake() sends a byte to, so that select() returns.
    void open_waker() {
        waker = Socket(::socket(AF_INET, SOCK_DGRAM, 0));
        if (!waker) throw std::runtime_error("friends: socket");
        waker_at.sin_family = AF_INET;
        waker_at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof waker_at;
        if (::bind(waker.get(), reinterpret_cast<sockaddr *>(&waker_at), sizeof waker_at) != 0 ||
            ::getsockname(waker.get(), reinterpret_cast<sockaddr *>(&waker_at), &size) != 0 || !set_nonblocking(waker.get())) {
            throw std::runtime_error("friends: wake socket");
        }
    }

    std::string random_bytes(std::size_t n) {
        std::string s(n, '\0');
        mbedtls_ctr_drbg_random(&config.drbg, reinterpret_cast<unsigned char *>(s.data()), n);
        return s;
    }

    // ------------------------------------------------ connecting

    void fail(Relay &r, Clock::time_point now) {
        r.tls.reset();
        r.sock.reset();
        r.addresses.reset();
        r.trying = nullptr;
        r.in.clear();
        r.out.clear();
        r.message.clear();
        r.fragmented = false;
        r.stage = Stage::Waiting;
        r.pause = r.pause.count() == 0 ? t.retry_first : std::min(r.pause * 2, t.retry_most);
        r.next_try = now + r.pause;
    }

    void start(Relay &r, Clock::time_point now) {
        if (r.where.secure && !roots.ready()) {
            r.no_roots = true;
            r.next_try = now + t.retry_most;
            return;
        }
        if (r.where.secure) mbedtls_ssl_conf_ca_chain(&config.conf, roots.chain(), nullptr);
        addrinfo hints{};
        hints.ai_family = AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        addrinfo *found = nullptr;
        // ponytail: getaddrinfo blocks this thread while it resolves (milliseconds, at each (re)connection only).
        if (getaddrinfo(r.where.host.c_str(), r.where.port.c_str(), &hints, &found) != 0) {
            fail(r, now);
            return;
        }
        r.addresses.reset(found);
        r.trying = found;
        r.deadline = now + t.connect_timeout;
        try_next_address(r, now);
    }

    void try_next_address(Relay &r, Clock::time_point now) {
        for (; r.trying != nullptr; r.trying = r.trying->ai_next) {
            Socket s(::socket(r.trying->ai_family, r.trying->ai_socktype, r.trying->ai_protocol));
            if (!s || !set_nonblocking(s.get())) continue;
            if (::connect(s.get(), r.trying->ai_addr, static_cast<socklen_t>(r.trying->ai_addrlen)) == 0 || connect_pending()) {
                const int on = 1;
                ::setsockopt(s.get(), IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char *>(&on), sizeof on);
                r.sock = std::move(s);
                r.stage = Stage::Connecting;
                return;
            }
        }
        fail(r, now);
    }

    void connected(Relay &r, Clock::time_point now) {
        int error = 0;
        socklen_t size = sizeof error;
        ::getsockopt(r.sock.get(), SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&error), &size);
        if (error != 0) {
            r.sock.reset();
            r.trying = r.trying->ai_next;
            try_next_address(r, now);
            return;
        }
        if (!r.where.secure) {
            begin_upgrade(r);
            return;
        }
        r.tls = std::make_unique<Tls>();
        r.tls->fd = r.sock.get();
        if (mbedtls_ssl_setup(&r.tls->ssl, &config.conf) != 0 || mbedtls_ssl_set_hostname(&r.tls->ssl, r.where.host.c_str()) != 0) {
            fail(r, now);
            return;
        }
        mbedtls_ssl_set_bio(&r.tls->ssl, &r.tls->fd, bio_send, bio_recv, nullptr);
        r.stage = Stage::Handshake;
        handshake(r, now);
    }

    void handshake(Relay &r, Clock::time_point now) {
        const int ret = mbedtls_ssl_handshake(&r.tls->ssl);
        r.tls_wants_write = ret == MBEDTLS_ERR_SSL_WANT_WRITE;
        if (ret == 0) begin_upgrade(r);
        else if (ret != MBEDTLS_ERR_SSL_WANT_READ && ret != MBEDTLS_ERR_SSL_WANT_WRITE) fail(r, now);
    }

    void begin_upgrade(Relay &r) {
        unsigned char key[32];
        std::size_t n = 0;
        const std::string nonce = random_bytes(16);
        mbedtls_base64_encode(key, sizeof key, &n, reinterpret_cast<const unsigned char *>(nonce.data()), nonce.size());
        r.ws_key.assign(reinterpret_cast<const char *>(key), n);
        const bool usual_port = r.where.port == (r.where.secure ? "443" : "80");
        r.out = "GET " + r.where.path + " HTTP/1.1\r\nHost: " + r.where.host + (usual_port ? "" : ":" + r.where.port) +
                "\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Key: " + r.ws_key +
                "\r\nSec-WebSocket-Version: 13\r\nUser-Agent: MHForever\r\n\r\n";
        r.stage = Stage::Upgrade;
    }

    // The server's answer to the upgrade: 101 and the accept key of ours.
    bool upgraded(Relay &r) {
        const std::size_t end = r.in.find("\r\n\r\n");
        if (end == std::string::npos) return false;
        const std::string head = r.in.substr(0, end + 2);
        r.in.erase(0, end + 4);
        const std::string first = head.substr(0, head.find("\r\n"));
        if (first.size() < 12 || first.compare(0, 5, "HTTP/") != 0 || first.substr(first.find(' ') + 1, 3) != "101") return false;
        unsigned char digest[20];
        const std::string seed = r.ws_key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
        mbedtls_sha1(reinterpret_cast<const unsigned char *>(seed.data()), seed.size(), digest);
        unsigned char expected[32];
        std::size_t n = 0;
        mbedtls_base64_encode(expected, sizeof expected, &n, digest, sizeof digest);
        const std::string accept(reinterpret_cast<const char *>(expected), n);
        for (std::size_t at = head.find("\r\n") + 2; at < head.size();) {
            const std::size_t eol = head.find("\r\n", at);
            const std::string line = head.substr(at, eol - at);
            at = eol + 2;
            const std::size_t colon = line.find(':');
            if (colon == std::string::npos || lower(line.substr(0, colon)) != "sec-websocket-accept") continue;
            std::string value = line.substr(colon + 1);
            value.erase(0, value.find_first_not_of(' '));
            value.erase(value.find_last_not_of(" \t") + 1);
            return value == accept;
        }
        return false;
    }

    void opened(Relay &r, Clock::time_point now) {
        r.stage = Stage::Open;
        r.pause = {};
        r.last_heard = r.last_ping = now;
        for (const auto &[id, filter] : subs) send_text(r, req(id, filter));
        while (!r.unsent.empty()) {
            if (now - r.unsent.front().first <= t.keep_unsent) send_text(r, r.unsent.front().second);
            r.unsent.pop_front();
        }
    }

    // ------------------------------------------------ frames

    static std::string req(const std::string &id, const Json &filter) {
        Json m{Json::Array{Json("REQ"), Json(id), filter}};
        return m.dump();
    }

    void send_frame(Relay &r, int opcode, std::string_view payload) {
        std::string f;
        f += static_cast<char>(0x80 | opcode);
        const std::size_t n = payload.size();
        if (n < 126) {
            f += static_cast<char>(0x80 | n);
        } else if (n < 65536) {
            f += static_cast<char>(0x80 | 126);
            f += static_cast<char>(n >> 8);
            f += static_cast<char>(n & 0xff);
        } else {
            f += static_cast<char>(0x80 | 127);
            for (int i = 7; i >= 0; --i) f += static_cast<char>((static_cast<std::uint64_t>(n) >> (i * 8)) & 0xff);
        }
        const std::string mask = random_bytes(4);
        f += mask;
        for (std::size_t i = 0; i < n; ++i) f += static_cast<char>(payload[i] ^ mask[i % 4]);
        r.out += f;
    }
    void send_text(Relay &r, std::string_view text) { send_frame(r, 0x1, text); }

    // Whole frames from r.in; false when the connection must go.
    bool read_frames(Relay &r) {
        for (;;) {
            if (r.in.size() < 2) return true;
            const auto b0 = static_cast<unsigned char>(r.in[0]), b1 = static_cast<unsigned char>(r.in[1]);
            std::size_t header = 2;
            std::uint64_t size = b1 & 0x7f;
            if (size == 126) {
                if (r.in.size() < 4) return true;
                size = static_cast<std::uint64_t>(static_cast<unsigned char>(r.in[2])) << 8 | static_cast<unsigned char>(r.in[3]);
                header = 4;
            } else if (size == 127) {
                if (r.in.size() < 10) return true;
                size = 0;
                for (int i = 0; i < 8; ++i) size = size << 8 | static_cast<unsigned char>(r.in[2 + static_cast<std::size_t>(i)]);
                header = 10;
            }
            if (size > kMaxMessage) return false;
            const bool masked = (b1 & 0x80) != 0;
            const std::size_t mask_at = header;
            if (masked) header += 4;
            if (r.in.size() < header + size) return true;
            std::string payload = r.in.substr(header, static_cast<std::size_t>(size));
            if (masked) {
                for (std::size_t i = 0; i < payload.size(); ++i) payload[i] = static_cast<char>(payload[i] ^ r.in[mask_at + i % 4]);
            }
            r.in.erase(0, header + static_cast<std::size_t>(size));
            const bool fin = (b0 & 0x80) != 0;
            switch (b0 & 0x0f) {
            case 0x1:
            case 0x2:
                if (r.fragmented) return false;
                r.message = std::move(payload);
                r.fragmented = !fin;
                if (fin) deliver(r.message);
                break;
            case 0x0:
                if (!r.fragmented || r.message.size() + payload.size() > kMaxMessage) return false;
                r.message += payload;
                r.fragmented = !fin;
                if (fin) deliver(r.message);
                break;
            case 0x8: send_frame(r, 0x8, payload.substr(0, std::min<std::size_t>(payload.size(), 2))); return false;
            case 0x9: send_frame(r, 0xA, payload); break;
            case 0xA: break;
            default: return false;
            }
        }
    }

    void deliver(const std::string &text) {
        const auto m = Json::parse(text);
        if (!m || !m->is_array()) return;
        const auto &a = m->as_array();
        if (a.size() >= 3 && a[0].as_string() == "EVENT" && a[1].is_string() && a[2].is_object()) on_event(a[1].as_string(), a[2]);
    }

    // ------------------------------------------------ bytes

    // Reads what there is into r.in; false when the connection closed or broke.
    bool pull(Relay &r) {
        char buf[16384];
        for (;;) {
            long n = 0;
            if (r.tls) {
                const int ret = mbedtls_ssl_read(&r.tls->ssl, reinterpret_cast<unsigned char *>(buf), sizeof buf);
                if (ret == MBEDTLS_ERR_SSL_WANT_WRITE) {
                    r.tls_wants_write = true;
                    return true;
                }
                if (ret == MBEDTLS_ERR_SSL_WANT_READ) {
                    r.tls_wants_write = false;
                    return true;
                }
                r.tls_wants_write = false;
                if (ret == MBEDTLS_ERR_SSL_RECEIVED_NEW_SESSION_TICKET) continue; // TLS 1.3: nothing for us
                if (ret <= 0) return false;
                n = ret;
            } else {
                const auto got = ::recv(r.sock.get(), buf, static_cast<int>(sizeof buf), 0);
                if (got < 0 && would_block()) return true;
                if (got <= 0) return false;
                n = static_cast<long>(got);
            }
            r.in.append(buf, static_cast<std::size_t>(n));
            if (r.in.size() > kMaxMessage + kMaxHeader) return false;
        }
    }

    // Writes what it can of r.out; false when the connection broke.
    bool push(Relay &r) {
        while (!r.out.empty()) {
            long n = 0;
            if (r.tls) {
                const int ret = mbedtls_ssl_write(&r.tls->ssl, reinterpret_cast<const unsigned char *>(r.out.data()), r.out.size());
                if (ret == MBEDTLS_ERR_SSL_WANT_READ || ret == MBEDTLS_ERR_SSL_WANT_WRITE) return true;
                if (ret <= 0) return false;
                n = ret;
            } else {
                const auto sent = ::send(r.sock.get(), r.out.data(), static_cast<int>(r.out.size()), kSendFlags);
                if (sent < 0 && would_block()) return true;
                if (sent <= 0) return false;
                n = static_cast<long>(sent);
            }
            r.out.erase(0, static_cast<std::size_t>(n));
        }
        return true;
    }

    // ------------------------------------------------ one pass

    void step(Relay &r, bool readable, bool writable, Clock::time_point now) {
        if (r.stage == Stage::Waiting) {
            if (now >= r.next_try) start(r, now);
            return;
        }
        if (r.stage != Stage::Open && now >= r.deadline) {
            fail(r, now);
            return;
        }
        if (r.stage == Stage::Connecting) {
            if (writable) connected(r, now);
            return;
        }
        if (r.stage == Stage::Handshake) {
            if (readable || writable) handshake(r, now);
            if (r.stage != Stage::Upgrade) return;
        }
        if (!push(r)) {
            fail(r, now);
            return;
        }
        if (readable) {
            const std::size_t before = r.in.size();
            const bool alive = pull(r);
            if (r.in.size() > before) r.last_heard = now;
            if (r.stage == Stage::Upgrade && r.in.find("\r\n\r\n") != std::string::npos) {
                if (!upgraded(r)) {
                    fail(r, now);
                    return;
                }
                opened(r, now);
            }
            if (r.stage == Stage::Open && !read_frames(r)) {
                push(r); // the close frame, if any
                fail(r, now);
                return;
            }
            if (!alive) {
                fail(r, now);
                return;
            }
        }
        if (r.stage == Stage::Upgrade && r.in.size() > kMaxHeader) {
            fail(r, now);
            return;
        }
        if (r.stage == Stage::Open) {
            if (now - r.last_heard >= t.dead_after) {
                fail(r, now);
                return;
            }
            if (now - r.last_heard >= t.ping_every && now - r.last_ping >= t.ping_every) {
                r.last_ping = now;
                send_frame(r, 0x9, "");
            }
            if (!push(r)) fail(r, now);
        }
    }

    // When the earliest timer of any relay is due.
    Clock::time_point next_due(Clock::time_point now, Clock::time_point limit) const {
        Clock::time_point due = limit;
        for (const auto &r : relays) {
            if (r->stage == Stage::Waiting) due = std::min(due, r->next_try);
            else if (r->stage != Stage::Open) due = std::min(due, r->deadline);
            else due = std::min({due, std::max(r->last_heard, r->last_ping) + t.ping_every, r->last_heard + t.dead_after});
        }
        return std::max(due, now);
    }

    void run(milliseconds timeout) {
        Clock::time_point now = Clock::now();
#ifdef _WIN32
        using PollFd = WSAPOLLFD;
        auto do_poll = [](PollFd *fds, std::size_t n, int ms) {
            return ::WSAPoll(fds, static_cast<ULONG>(n), ms);
        };
#else
        using PollFd = pollfd;
        auto do_poll = [](PollFd *fds, std::size_t n, int ms) {
            return ::poll(fds, static_cast<nfds_t>(n), ms);
        };
#endif
        std::vector<PollFd> fds;
        fds.reserve(1u + relays.size());
        fds.push_back(PollFd{waker.get(), POLLIN, 0});
        std::vector<std::size_t> relay_fd_idx(relays.size(), SIZE_MAX);
        for (std::size_t i = 0; i < relays.size(); ++i) {
            const auto &r = relays[i];
            if (!r->sock) continue;
            short events = 0;
            if (r->stage != Stage::Connecting) events |= POLLIN;
            if (r->stage == Stage::Connecting || !r->out.empty() || r->tls_wants_write) {
                events |= POLLOUT;
            }
            relay_fd_idx[i] = fds.size();
            fds.push_back(PollFd{r->sock.get(), events, 0});
        }
        const auto wait = std::chrono::duration_cast<milliseconds>(next_due(now, now + timeout) - now);
        const int wait_ms = static_cast<int>(std::clamp<long long>(wait.count(), 0, 60'000));
        const int ready = do_poll(fds.data(), fds.size(), wait_ms);
        if (ready > 0 && (fds[0].revents & POLLIN) != 0) {
            char drain[64];
            while (::recv(waker.get(), drain, sizeof drain, 0) > 0) {
            }
        }
        now = Clock::now();
        for (std::size_t i = 0; i < relays.size(); ++i) {
            const std::size_t idx = relay_fd_idx[i];
            const short rev = (ready > 0 && idx != SIZE_MAX) ? fds[idx].revents : 0;
            const bool readable = (rev & (POLLIN | POLLHUP | POLLERR)) != 0;
            const bool writable = (rev & (POLLOUT | POLLERR | POLLHUP)) != 0;
            step(*relays[i], readable, writable, now);
        }
    }
};

Pool::Pool(OnEvent on_event, Timing timing) : impl_(std::make_unique<Impl>(std::move(on_event), timing)) {}
Pool::~Pool() = default;

void Pool::set_relays(const std::vector<std::string> &urls) {
    auto &rs = impl_->relays;
    std::erase_if(rs, [&](const auto &r) { return std::find(urls.begin(), urls.end(), r->url) == urls.end(); });
    for (const std::string &url : urls) {
        if (std::any_of(rs.begin(), rs.end(), [&](const auto &r) { return r->url == url; })) continue;
        const auto where = parse_url(url);
        if (!where) continue;
        auto r = std::make_unique<Relay>();
        r->url = url;
        r->where = *where;
        rs.push_back(std::move(r));
    }
}

void Pool::subscribe(const std::string &id, const Json &filter) {
    impl_->subs[id] = filter;
    for (const auto &r : impl_->relays) {
        if (r->stage == Stage::Open) impl_->send_text(*r, Impl::req(id, filter));
    }
}

void Pool::unsubscribe(const std::string &id) {
    if (impl_->subs.erase(id) == 0) return;
    const std::string close = Json(Json::Array{Json("CLOSE"), Json(id)}).dump();
    for (const auto &r : impl_->relays) {
        if (r->stage == Stage::Open) impl_->send_text(*r, close);
    }
}

void Pool::publish(const std::string &event_json) {
    const std::string text = "[\"EVENT\"," + event_json + "]";
    const auto now = Clock::now();
    for (const auto &r : impl_->relays) {
        if (r->stage == Stage::Open) {
            impl_->send_text(*r, text);
            continue;
        }
        // A relay that stays down (no certificates, no network) keeps only what it could still send.
        while (!r->unsent.empty() && now - r->unsent.front().first > impl_->t.keep_unsent) r->unsent.pop_front();
        r->unsent.emplace_back(now, text);
    }
}

int Pool::connected() const {
    return static_cast<int>(std::count_if(impl_->relays.begin(), impl_->relays.end(), [](const auto &r) { return r->stage == Stage::Open; }));
}

bool Pool::flushed() const {
    return std::all_of(impl_->relays.begin(), impl_->relays.end(), [](const auto &r) { return r->stage != Stage::Open || r->out.empty(); });
}

std::string Pool::state(const std::string &url) const {
    for (const auto &r : impl_->relays) {
        if (r->url != url) continue;
        if (r->no_roots) return "no certificates";
        return r->stage == Stage::Open ? "open" : r->stage == Stage::Waiting ? "waiting" : "connecting";
    }
    return "";
}

void Pool::run(std::chrono::milliseconds timeout) {
    impl_->run(timeout);
    // Sends queued by run()'s callbacks go out before the next wait.
    for (const auto &r : impl_->relays) {
        if (r->stage == Stage::Open && !r->out.empty() && !impl_->push(*r)) impl_->fail(*r, Clock::now());
    }
}

void Pool::wake() {
    const char byte = 1;
    ::sendto(impl_->waker.get(), &byte, 1, 0, reinterpret_cast<const sockaddr *>(&impl_->waker_at), sizeof impl_->waker_at);
}

} // namespace mhf::launcher::friends
