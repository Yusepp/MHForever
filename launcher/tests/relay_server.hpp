#pragma once

// A small Nostr relay for the tests: ws:// on the loopback, ephemeral (forwards events to the subscriptions they match
// and keeps nothing), on its own thread. Enough of NIP-01 for the launcher's Friends: REQ with kinds, authors, #p, #t
// and since; CLOSE; EVENT answered with OK.

#include "json.hpp"

#include <mbedtls/base64.h>
#include <mbedtls/sha1.h>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX // windows.h min/max macros break std::max
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mhf::test {

class RelayServer {
public:
    RelayServer() {
#ifdef _WIN32
        WSADATA data;
        WSAStartup(MAKEWORD(2, 2), &data);
#endif
        listener_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t size = sizeof at;
        ::bind(listener_, reinterpret_cast<sockaddr *>(&at), sizeof at);
        ::listen(listener_, 16);
        ::getsockname(listener_, reinterpret_cast<sockaddr *>(&at), &size);
        port_ = ntohs(at.sin_port);
        thread_ = std::thread([this] { loop(); });
    }
    ~RelayServer() {
        stop_ = true;
        thread_.join();
        for (auto &c : clients_) close_socket(c->fd);
        close_socket(listener_);
#ifdef _WIN32
        WSACleanup();
#endif
    }
    RelayServer(const RelayServer &) = delete;
    RelayServer &operator=(const RelayServer &) = delete;

    [[nodiscard]] std::string url() const { return "ws://127.0.0.1:" + std::to_string(port_); }
    [[nodiscard]] int events() const { return events_; }
    [[nodiscard]] int clients() {
        const std::lock_guard lock(mutex_);
        return static_cast<int>(std::count_if(clients_.begin(), clients_.end(), [](const auto &c) { return c->open; }));
    }
    // Subscriptions open on all connections.
    [[nodiscard]] int subscriptions() {
        const std::lock_guard lock(mutex_);
        int n = 0;
        for (const auto &c : clients_) n += static_cast<int>(c->subs.size());
        return n;
    }
    // Closes every connection, as a relay restarting does.
    void drop_all() { drop_ = true; }

private:
#ifdef _WIN32
    using Fd = SOCKET;
    static void close_socket(Fd s) { closesocket(s); }
#else
    using Fd = int;
    static void close_socket(Fd s) { ::close(s); }
#endif

    struct Client {
        Fd fd{};
        bool open = false; // upgraded
        std::string in;
        std::map<std::string, mhf::launcher::Json> subs;
    };

    static bool matches(const mhf::launcher::Json &f, const mhf::launcher::Json &e) {
        const auto has = [](const mhf::launcher::Json &list, const mhf::launcher::Json &v) {
            for (const auto &x : list.as_array()) {
                if (x.is_number() ? x.as_number() == v.as_number(-1) : x.as_string() == v.as_string("\x01")) return true;
            }
            return false;
        };
        if (f["kinds"].is_array() && !has(f["kinds"], e["kind"])) return false;
        if (f["authors"].is_array() && !has(f["authors"], e["pubkey"])) return false;
        if (f["since"].is_number() && e["created_at"].as_number() < f["since"].as_number()) return false;
        for (const char *tag : {"p", "t"}) {
            const auto &want = f[std::string("#") + tag];
            if (!want.is_array()) continue;
            bool found = false;
            for (const auto &t : e["tags"].as_array()) {
                if (t.as_array().size() >= 2 && t.as_array()[0].as_string() == tag && has(want, t.as_array()[1])) found = true;
            }
            if (!found) return false;
        }
        return true;
    }

    static void send_text(Client &c, const std::string &text) {
        std::string f;
        f += static_cast<char>(0x81);
        if (text.size() < 126) {
            f += static_cast<char>(text.size());
        } else {
            f += static_cast<char>(126);
            f += static_cast<char>(text.size() >> 8);
            f += static_cast<char>(text.size() & 0xff);
        }
        f += text;
        ::send(c.fd, f.data(), static_cast<int>(f.size()), 0);
    }

    void on_text(Client &from, const std::string &text) {
        using mhf::launcher::Json;
        const auto m = Json::parse(text);
        if (!m || !m->is_array() || m->as_array().empty()) return;
        const auto &a = m->as_array();
        const std::string type = a[0].as_string();
        if (type == "REQ" && a.size() >= 3) {
            from.subs[a[1].as_string()] = a[2];
            send_text(from, Json(Json::Array{Json("EOSE"), a[1]}).dump());
        } else if (type == "CLOSE" && a.size() >= 2) {
            from.subs.erase(a[1].as_string());
        } else if (type == "EVENT" && a.size() >= 2) {
            ++events_;
            const Json &e = a[1];
            send_text(from, Json(Json::Array{Json("OK"), e["id"], Json(true), Json("")}).dump());
            for (auto &c : clients_) {
                for (const auto &[id, filter] : c->subs) {
                    if (matches(filter, e)) send_text(*c, Json(Json::Array{Json("EVENT"), Json(id), e}).dump());
                }
            }
        }
    }

    // False when the client is gone.
    bool serve(Client &c) {
        char buf[8192];
        const auto n = ::recv(c.fd, buf, sizeof buf, 0);
        if (n <= 0) return false;
        c.in.append(buf, static_cast<std::size_t>(n));
        if (!c.open) {
            const std::size_t end = c.in.find("\r\n\r\n");
            if (end == std::string::npos) return true;
            const std::string head = c.in.substr(0, end);
            c.in.erase(0, end + 4);
            const std::size_t k = head.find("Sec-WebSocket-Key: ");
            if (k == std::string::npos) return false;
            const std::string key = head.substr(k + 19, head.find("\r\n", k) - k - 19) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
            unsigned char digest[20], accept[32];
            std::size_t len = 0;
            mbedtls_sha1(reinterpret_cast<const unsigned char *>(key.data()), key.size(), digest);
            mbedtls_base64_encode(accept, sizeof accept, &len, digest, sizeof digest);
            const std::string reply = "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n"
                                      "Sec-WebSocket-Accept: " + std::string(reinterpret_cast<char *>(accept), len) + "\r\n\r\n";
            ::send(c.fd, reply.data(), static_cast<int>(reply.size()), 0);
            c.open = true;
        }
        for (;;) { // client frames: masked, unfragmented (as the launcher sends them)
            if (c.in.size() < 2) return true;
            const auto b0 = static_cast<unsigned char>(c.in[0]), b1 = static_cast<unsigned char>(c.in[1]);
            std::size_t header = 2, size = b1 & 0x7f;
            if (size == 126) {
                if (c.in.size() < 4) return true;
                size = static_cast<std::size_t>(static_cast<unsigned char>(c.in[2])) << 8 | static_cast<unsigned char>(c.in[3]);
                header = 4;
            }
            if (c.in.size() < header + 4 + size) return true;
            std::string payload = c.in.substr(header + 4, size);
            for (std::size_t i = 0; i < size; ++i) payload[i] = static_cast<char>(payload[i] ^ c.in[header + i % 4]);
            c.in.erase(0, header + 4 + size);
            if ((b0 & 0x0f) == 0x8) return false;
            if ((b0 & 0x0f) == 0x9) {
                const char pong[2] = {static_cast<char>(0x8A), 0};
                ::send(c.fd, pong, 2, 0);
            }
            if ((b0 & 0x0f) == 0x1) on_text(c, payload);
        }
    }

    void loop() {
        while (!stop_) {
            fd_set reads;
            FD_ZERO(&reads);
            FD_SET(listener_, &reads);
            Fd top = listener_;
            {
                const std::lock_guard lock(mutex_);
                if (drop_.exchange(false)) {
                    for (auto &c : clients_) close_socket(c->fd);
                    clients_.clear();
                }
                for (auto &c : clients_) {
                    FD_SET(c->fd, &reads);
                    top = std::max(top, c->fd);
                }
            }
            timeval tv{0, 20000};
            if (::select(static_cast<int>(top + 1), &reads, nullptr, nullptr, &tv) <= 0) continue;
            const std::lock_guard lock(mutex_);
            if (FD_ISSET(listener_, &reads)) {
                const Fd fd = ::accept(listener_, nullptr, nullptr);
                auto c = std::make_unique<Client>();
                c->fd = fd;
                clients_.push_back(std::move(c));
            }
            std::vector<Fd> gone; // served first, removed after: serving forwards to every client
            for (auto &c : clients_) {
                if (FD_ISSET(c->fd, &reads) && !serve(*c)) gone.push_back(c->fd);
            }
            std::erase_if(clients_, [&](auto &c) {
                if (std::find(gone.begin(), gone.end(), c->fd) == gone.end()) return false;
                close_socket(c->fd);
                return true;
            });
        }
    }

    Fd listener_;
    int port_ = 0;
    std::thread thread_;
    std::mutex mutex_;
    std::vector<std::unique_ptr<Client>> clients_;
    std::atomic<bool> stop_{false}, drop_{false};
    std::atomic<int> events_{0};
};

} // namespace mhf::test
