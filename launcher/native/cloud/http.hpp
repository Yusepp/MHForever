#pragma once

// Minimal HTTP/1.1 client over TCP sockets (POSIX + Winsock2) for Cloud Save.
// Designed for Tailscale/LAN HTTP first; keeps a clean seam for adding TLS later.

#include <cstdint>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace mhf::launcher::cloud {

struct ParsedUrl {
    bool ok = false;
    std::string scheme; // "http"
    std::string host;
    std::uint16_t port = 80;
    std::string base_path; // "" or "/subpath" without trailing slash
    std::string error;
};

struct HttpRequest {
    std::string method = "GET";
    std::string path; // starts with '/'
    std::vector<std::pair<std::string, std::string>> headers;
    std::vector<std::uint8_t> body;
    int connect_timeout_ms = 2500;
    int io_timeout_ms = 15000;
};

struct HttpResponse {
    bool connected = false;
    int status = 0;
    std::map<std::string, std::string, std::less<>> headers; // lower-cased keys
    std::vector<std::uint8_t> body;
    int latency_ms = 0;
    std::string error;

    std::string header(const std::string &lower_key) const {
        const auto it = headers.find(lower_key);
        return it == headers.end() ? std::string{} : it->second;
    }
    std::string body_string() const {
        return std::string(reinterpret_cast<const char *>(body.data()), body.size());
    }
};

ParsedUrl parse_url(const std::string &url);
HttpResponse http_request(const ParsedUrl &base, const HttpRequest &req);

} // namespace mhf::launcher::cloud
