#include "http.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using SocketFd = SOCKET;
constexpr SocketFd kBadSocket = INVALID_SOCKET;
#else
#include <arpa/inet.h>
#include <cerrno>
#include <fcntl.h>
#include <netdb.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
using SocketFd = int;
constexpr SocketFd kBadSocket = -1;
#endif

namespace mhf::launcher::cloud {

namespace {

constexpr std::size_t kMaxResponseBytes = 80ULL * 1024 * 1024;

void ensure_wsa() {
#if defined(_WIN32)
    static bool done = [] {
        WSADATA wsa{};
        return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
    }();
    (void)done;
#endif
}

void close_sock(SocketFd s) {
    if (s == kBadSocket) return;
#if defined(_WIN32)
    closesocket(s);
#else
    close(s);
#endif
}

struct SockGuard {
    SocketFd fd = kBadSocket;
    explicit SockGuard(SocketFd f) : fd(f) {}
    ~SockGuard() { close_sock(fd); }
    SockGuard(const SockGuard &) = delete;
    SockGuard &operator=(const SockGuard &) = delete;
};

void set_nonblocking(SocketFd s, bool nb) {
#if defined(_WIN32)
    u_long mode = nb ? 1UL : 0UL;
    ioctlsocket(s, FIONBIO, &mode);
#else
    const int flags = fcntl(s, F_GETFL, 0);
    if (flags >= 0) fcntl(s, F_SETFL, nb ? (flags | O_NONBLOCK) : (flags & ~O_NONBLOCK));
#endif
}

void set_io_timeouts(SocketFd s, int ms) {
#if defined(_WIN32)
    DWORD tv = static_cast<DWORD>(std::max(ms, 100));
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char *>(&tv), sizeof(tv));
#else
    struct timeval tv{};
    tv.tv_sec = std::max(ms, 100) / 1000;
    tv.tv_usec = (std::max(ms, 100) % 1000) * 1000;
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
#endif
}

bool connect_with_timeout(SocketFd s, const struct sockaddr *addr, socklen_t len, int timeout_ms) {
    set_nonblocking(s, true);
    const int rc = connect(s, addr, len);
    if (rc == 0) {
        set_nonblocking(s, false);
        return true;
    }
#if defined(_WIN32)
    const int err = WSAGetLastError();
    if (err != WSAEWOULDBLOCK && err != WSAEINPROGRESS) return false;
#else
    if (errno != EINPROGRESS) return false;
#endif
    struct pollfd pfd{};
    pfd.fd = s;
    pfd.events = POLLOUT;
#if defined(_WIN32)
    const int pr = WSAPoll(&pfd, 1, timeout_ms);
#else
    const int pr = poll(&pfd, 1, timeout_ms);
#endif
    if (pr <= 0) return false;
    int so_err = 0;
    socklen_t slen = sizeof(so_err);
    if (getsockopt(s, SOL_SOCKET, SO_ERROR, reinterpret_cast<char *>(&so_err), &slen) != 0 || so_err != 0) return false;
    set_nonblocking(s, false);
    return true;
}

bool send_all(SocketFd s, const char *data, std::size_t len) {
    std::size_t sent = 0;
    while (sent < len) {
        const auto chunk = static_cast<int>(std::min<std::size_t>(len - sent, 65536));
        const auto n = send(s, data + sent, chunk, 0);
        if (n <= 0) return false;
        sent += static_cast<std::size_t>(n);
    }
    return true;
}

std::string to_lower(std::string s) {
    for (char &c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(std::string s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string::npos) return {};
    const auto b = s.find_last_not_of(" \t\r\n");
    return s.substr(a, b - a + 1);
}

} // namespace

ParsedUrl parse_url(const std::string &url) {
    ParsedUrl out;
    std::string s = trim(url);
    if (s.empty()) {
        out.error = "Server URL is empty";
        return out;
    }
    const auto scheme_end = s.find("://");
    if (scheme_end == std::string::npos) {
        out.scheme = "http";
    } else {
        out.scheme = to_lower(s.substr(0, scheme_end));
        s = s.substr(scheme_end + 3);
    }
    if (out.scheme != "http") {
        out.error = "Only http:// URLs are supported right now (use Tailscale or a local HTTP proxy for TLS)";
        return out;
    }
    const auto path_pos = s.find('/');
    std::string authority = path_pos == std::string::npos ? s : s.substr(0, path_pos);
    out.base_path = path_pos == std::string::npos ? "" : s.substr(path_pos);
    while (!out.base_path.empty() && out.base_path.back() == '/') out.base_path.pop_back();
    if (authority.empty()) {
        out.error = "Missing host in server URL";
        return out;
    }

    std::string host = authority;
    std::string port_str;
    if (authority.front() == '[') {
        const auto close_b = authority.find(']');
        if (close_b == std::string::npos) {
            out.error = "Invalid IPv6 address in server URL";
            return out;
        }
        host = authority.substr(1, close_b - 1);
        if (close_b + 1 < authority.size() && authority[close_b + 1] == ':') port_str = authority.substr(close_b + 2);
    } else {
        const auto colon = authority.rfind(':');
        if (colon != std::string::npos) {
            host = authority.substr(0, colon);
            port_str = authority.substr(colon + 1);
        }
    }
    if (host.empty()) {
        out.error = "Empty host in server URL";
        return out;
    }
    out.host = host;
    if (port_str.empty()) {
        out.port = 80;
    } else {
        int port = 0;
        for (char c : port_str) {
            if (!std::isdigit(static_cast<unsigned char>(c))) {
                out.error = "Invalid port in server URL";
                return out;
            }
            port = port * 10 + (c - '0');
            if (port > 65535) break;
        }
        if (port <= 0 || port > 65535) {
            out.error = "Port out of range in server URL";
            return out;
        }
        out.port = static_cast<std::uint16_t>(port);
    }
    out.ok = true;
    return out;
}

HttpResponse http_request(const ParsedUrl &base, const HttpRequest &req) {
    HttpResponse res;
    if (!base.ok) {
        res.error = base.error.empty() ? "Invalid URL" : base.error;
        return res;
    }
    ensure_wsa();
    const auto t0 = std::chrono::steady_clock::now();

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    struct addrinfo *list = nullptr;
    const std::string port_str = std::to_string(base.port);
    if (getaddrinfo(base.host.c_str(), port_str.c_str(), &hints, &list) != 0 || list == nullptr) {
        res.error = "Could not resolve host: " + base.host;
        return res;
    }

    SocketFd fd = kBadSocket;
    for (struct addrinfo *p = list; p != nullptr; p = p->ai_next) {
        SocketFd cand = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (cand == kBadSocket) continue;
        if (connect_with_timeout(cand, p->ai_addr, static_cast<socklen_t>(p->ai_addrlen), req.connect_timeout_ms)) {
            fd = cand;
            break;
        }
        close_sock(cand);
    }
    freeaddrinfo(list);
    if (fd == kBadSocket) {
        res.error = "Could not connect to " + base.host + ":" + port_str;
        return res;
    }

    SockGuard guard(fd);
    res.connected = true;
    set_io_timeouts(fd, req.io_timeout_ms);

    std::string head;
    head += req.method + " " + base.base_path + req.path + " HTTP/1.1\r\n";
    head += "Host: " + base.host + ":" + port_str + "\r\n";
    head += "Connection: close\r\n";
    head += "Content-Length: " + std::to_string(req.body.size()) + "\r\n";
    for (const auto &[k, v] : req.headers) head += k + ": " + v + "\r\n";
    head += "\r\n";

    if (!send_all(fd, head.data(), head.size()) ||
        (!req.body.empty() && !send_all(fd, reinterpret_cast<const char *>(req.body.data()), req.body.size()))) {
        res.error = "Failed sending request";
        return res;
    }

    std::vector<std::uint8_t> raw;
    std::uint8_t buf[16384];
    std::size_t header_end = std::string::npos;
    std::size_t content_length = std::string::npos;
    while (true) {
        const auto n = recv(fd, reinterpret_cast<char *>(buf), sizeof(buf), 0);
        if (n < 0) {
            res.error = "Error reading response";
            return res;
        }
        if (n == 0) break;
        if (raw.size() + static_cast<std::size_t>(n) > kMaxResponseBytes) {
            res.error = "Response too large";
            return res;
        }
        raw.insert(raw.end(), buf, buf + n);
        if (header_end == std::string::npos) {
            const std::string_view sv(reinterpret_cast<const char *>(raw.data()), raw.size());
            const auto pos = sv.find("\r\n\r\n");
            if (pos != std::string_view::npos) {
                header_end = pos + 4;
                const std::string_view header_block = sv.substr(0, pos);
                std::size_t line_start = 0;
                bool first = true;
                while (line_start < header_block.size()) {
                    const auto le = header_block.find("\r\n", line_start);
                    const std::string_view line = le == std::string_view::npos
                                                      ? header_block.substr(line_start)
                                                      : header_block.substr(line_start, le - line_start);
                    if (first) {
                        first = false;
                        const auto sp1 = line.find(' ');
                        if (sp1 != std::string_view::npos && sp1 + 4 <= line.size()) {
                            res.status = std::atoi(std::string(line.substr(sp1 + 1, 3)).c_str());
                        }
                    } else if (const auto colon = line.find(':'); colon != std::string_view::npos) {
                        const std::string k = to_lower(trim(std::string(line.substr(0, colon))));
                        const std::string v = trim(std::string(line.substr(colon + 1)));
                        res.headers[k] = v;
                        if (k == "content-length") {
                            content_length = static_cast<std::size_t>(std::strtoull(v.c_str(), nullptr, 10));
                        }
                    }
                    if (le == std::string_view::npos) break;
                    line_start = le + 2;
                }
            }
        }
        if (header_end != std::string::npos && content_length != std::string::npos &&
            raw.size() - header_end >= content_length) {
            break;
        }
    }

    res.latency_ms =
        static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0).count());

    if (header_end == std::string::npos || res.status == 0) {
        res.error = "Malformed HTTP response";
        return res;
    }
    if (content_length != std::string::npos && raw.size() - header_end < content_length) {
        res.error = "Truncated HTTP body";
        return res;
    }
    const std::size_t body_len = content_length != std::string::npos ? content_length : (raw.size() - header_end);
    res.body.assign(raw.begin() + static_cast<std::ptrdiff_t>(header_end),
                    raw.begin() + static_cast<std::ptrdiff_t>(header_end + body_len));
    return res;
}

} // namespace mhf::launcher::cloud
