// Self-hostable MHForever Cloud Save HTTP/1.1 server.
// Zero database, zero heavy dependencies: plain filesystem vaults + atomic rename writes + Bearer auth.
//
// Usage:
//   mhf-cloud-server --init --data /var/lib/mhf-cloud
//   mhf-cloud-server --bind 100.124.144.95:8480 --data /var/lib/mhf-cloud --keep 20
//
// Tokens: loaded from --token, MHF_CLOUD_TOKEN env, or <data>/tokens (one per line; each token maps to its own vault).

#include "cloud/bundle.hpp"
#include "cloud/sync.hpp"
#include "hash.hpp"
#include "json.hpp"

#include <algorithm>
#include <arpa/inet.h>
#include <atomic>
#include <cctype>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <mutex>
#include <netdb.h>
#include <set>
#include <sstream>
#include <string>
#include <sys/socket.h>
#include <sys/types.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;
using mhf::launcher::Json;
using mhf::launcher::Sha256;
using mhf::launcher::to_hex;
namespace cloud = mhf::launcher::cloud;

namespace {

constexpr std::size_t kMaxUploadBytes = 64ULL * 1024 * 1024;
constexpr int kMaxConcurrent = 32;

std::atomic<bool> g_stop{false};
std::atomic<int> g_active{0};

void on_signal(int) { g_stop.store(true); }

std::string sha256_str(const std::string &s) {
    Sha256 h;
    h.update(s.data(), s.size());
    const auto d = h.finish();
    return to_hex(d.data(), d.size());
}

std::string sha256_bytes(const std::vector<std::uint8_t> &b) {
    Sha256 h;
    h.update(b.data(), b.size());
    const auto d = h.finish();
    return to_hex(d.data(), d.size());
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

bool is_hex64(const std::string &s) {
    if (s.size() != 64) return false;
    return std::all_of(s.begin(), s.end(), [](unsigned char c) { return std::isxdigit(c) != 0; });
}

std::string random_hex_token() {
    std::uint8_t buf[32]{};
    std::ifstream ur("/dev/urandom", std::ios::binary);
    ur.read(reinterpret_cast<char *>(buf), sizeof(buf));
    return to_hex(buf, sizeof(buf));
}

bool write_atomic(const fs::path &path, const void *data, std::size_t size) {
    std::error_code ec;
    fs::create_directories(path.parent_path(), ec);
    const fs::path tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        if (size > 0) out.write(reinterpret_cast<const char *>(data), static_cast<std::streamsize>(size));
        out.flush();
        if (!out) return false;
    }
    fs::rename(tmp, path, ec);
    if (ec) {
        fs::remove(tmp, ec);
        return false;
    }
    return true;
}

bool read_all_bytes(const fs::path &path, std::vector<std::uint8_t> &out) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) return false;
    const auto sz = in.tellg();
    if (sz < 0) return false;
    out.resize(static_cast<std::size_t>(sz));
    in.seekg(0, std::ios::beg);
    return sz == 0 || static_cast<bool>(in.read(reinterpret_cast<char *>(out.data()), sz));
}

std::string read_text(const fs::path &path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

struct ServerConfig {
    std::string bind_host = "127.0.0.1";
    std::uint16_t port = 8480;
    fs::path data_dir = "./data";
    std::size_t keep_snapshots = 20;
    std::set<std::string> vault_ids; // sha256(token)
};

class VaultStore {
public:
    explicit VaultStore(ServerConfig cfg) : cfg_(std::move(cfg)) {}

    bool authorized(const std::string &auth_header, std::string &vault_id) const {
        if (auth_header.size() <= 7) return false;
        const std::string prefix = to_lower(auth_header.substr(0, 7));
        if (prefix != "bearer ") return false;
        const std::string tok = trim(auth_header.substr(7));
        if (tok.empty()) return false;
        const std::string vid = sha256_str(tok);
        if (cfg_.vault_ids.count(vid) == 0) return false;
        vault_id = vid;
        return true;
    }

    fs::path slot_dir(const std::string &vault_id, const std::string &slot_key) const {
        return cfg_.data_dir / "vaults" / vault_id / "slots" / slot_key;
    }

    std::vector<cloud::SlotManifest> list_slots(const std::string &vault_id, const std::string &prefix) {
        std::lock_guard lock(mu_);
        std::vector<cloud::SlotManifest> out;
        const fs::path root = cfg_.data_dir / "vaults" / vault_id / "slots";
        std::error_code ec;
        if (!fs::exists(root, ec)) return out;
        for (const auto &disc_it : fs::directory_iterator(root, ec)) {
            if (!disc_it.is_directory(ec)) continue;
            const std::string disc = disc_it.path().filename().string();
            if (!prefix.empty() && disc != prefix) continue;
            for (const auto &folder_it : fs::directory_iterator(disc_it.path(), ec)) {
                if (!folder_it.is_directory(ec)) continue;
                const std::string text = read_text(folder_it.path() / "manifest.json");
                if (const auto j = Json::parse(text)) {
                    if (auto m = cloud::SlotManifest::from_json(*j)) out.push_back(std::move(*m));
                }
            }
        }
        std::sort(out.begin(), out.end(),
                  [](const cloud::SlotManifest &a, const cloud::SlotManifest &b) { return a.slot_key < b.slot_key; });
        return out;
    }

    std::optional<cloud::SlotManifest> get_manifest(const std::string &vault_id, const std::string &slot_key) {
        std::lock_guard lock(mu_);
        const std::string text = read_text(slot_dir(vault_id, slot_key) / "manifest.json");
        if (text.empty()) return std::nullopt;
        const auto j = Json::parse(text);
        return j ? cloud::SlotManifest::from_json(*j) : std::nullopt;
    }

    std::vector<cloud::SlotManifest> get_history(const std::string &vault_id, const std::string &slot_key) {
        std::lock_guard lock(mu_);
        std::vector<cloud::SlotManifest> out;
        const std::string text = read_text(slot_dir(vault_id, slot_key) / "history.json");
        if (const auto j = Json::parse(text); j && j->is_object()) {
            for (const Json &item : (*j)["snapshots"].as_array()) {
                if (auto m = cloud::SlotManifest::from_json(item)) out.push_back(std::move(*m));
            }
        }
        return out;
    }

    bool read_blob(const std::string &vault_id, const std::string &slot_key, const std::string &sha256,
                   std::vector<std::uint8_t> &out) {
        if (!is_hex64(sha256)) return false;
        std::lock_guard lock(mu_);
        return read_all_bytes(slot_dir(vault_id, slot_key) / "blobs" / (to_lower(sha256) + ".bin"), out);
    }

    struct PutResult {
        int status = 500;
        Json body;
    };

    PutResult put_slot(const std::string &vault_id, const std::string &slot_key, std::uint64_t expected_version,
                       const std::string &claimed_sha, const std::string &parent_sha, const std::string &device,
                       const std::string &sfo_title, const std::string &sfo_detail,
                       const std::vector<std::uint8_t> &body) {
        if (body.size() > kMaxUploadBytes) {
            Json err;
            err["error"] = "Bundle too large";
            return {413, err};
        }
        const std::string actual_sha = sha256_bytes(body);
        if (!claimed_sha.empty() && to_lower(claimed_sha) != actual_sha) {
            Json err;
            err["error"] = "SHA-256 mismatch";
            return {400, err};
        }

        std::lock_guard lock(mu_);
        const fs::path dir = slot_dir(vault_id, slot_key);
        const fs::path manifest_path = dir / "manifest.json";
        const fs::path history_path = dir / "history.json";
        const fs::path blobs_dir = dir / "blobs";

        std::optional<cloud::SlotManifest> current;
        if (const auto j = Json::parse(read_text(manifest_path))) current = cloud::SlotManifest::from_json(*j);
        const std::uint64_t cur_ver = current ? current->version : 0;

        if (expected_version != cur_ver) {
            // Allow idempotent re-upload of identical content at current version.
            if (current && current->sha256 == actual_sha) return {200, current->to_json()};
            if (current) return {409, current->to_json()};
            Json err;
            err["error"] = "Version mismatch";
            return {409, err};
        }

        const fs::path blob_path = blobs_dir / (actual_sha + ".bin");
        if (!fs::exists(blob_path) && !write_atomic(blob_path, body.data(), body.size())) {
            Json err;
            err["error"] = "Failed storing blob";
            return {500, err};
        }

        cloud::SlotManifest next;
        next.slot_key = slot_key;
        next.version = cur_ver + 1;
        next.sha256 = actual_sha;
        next.parent_sha256 = parent_sha;
        next.size_bytes = static_cast<std::uint64_t>(body.size());
        next.updated_at_utc = cloud::utc_now_iso();
        next.device_name = device;
        next.sfo_title = sfo_title;
        next.sfo_detail = sfo_detail;

        const std::string mj = next.to_json().dump(true);
        if (!write_atomic(manifest_path, mj.data(), mj.size())) {
            Json err;
            err["error"] = "Failed storing manifest";
            return {500, err};
        }

        // Update history ring and prune unreferenced old blobs.
        std::vector<cloud::SlotManifest> history;
        if (const auto hj = Json::parse(read_text(history_path)); hj && hj->is_object()) {
            for (const Json &item : (*hj)["snapshots"].as_array()) {
                if (auto m = cloud::SlotManifest::from_json(item)) history.push_back(std::move(*m));
            }
        }
        history.insert(history.begin(), next);
        if (history.size() > cfg_.keep_snapshots) history.resize(cfg_.keep_snapshots);

        Json hroot;
        Json::Array arr;
        std::set<std::string> keep_shas;
        for (const auto &m : history) {
            arr.push_back(m.to_json());
            keep_shas.insert(m.sha256);
        }
        hroot["snapshots"] = std::move(arr);
        const std::string hs = hroot.dump(true);
        write_atomic(history_path, hs.data(), hs.size());

        std::error_code ec;
        if (fs::exists(blobs_dir, ec)) {
            for (const auto &it : fs::directory_iterator(blobs_dir, ec)) {
                if (!it.is_regular_file(ec)) continue;
                const std::string stem = it.path().stem().string();
                if (it.path().extension() == ".bin" && keep_shas.count(stem) == 0) fs::remove(it.path(), ec);
            }
        }
        return {current ? 200 : 201, next.to_json()};
    }

private:
    ServerConfig cfg_;
    std::mutex mu_;
};

void send_all(int fd, const void *data, std::size_t len) {
    std::size_t sent = 0;
    const auto *p = static_cast<const char *>(data);
    while (sent < len) {
        const ssize_t n = send(fd, p + sent, std::min<std::size_t>(len - sent, 65536), MSG_NOSIGNAL);
        if (n <= 0) return;
        sent += static_cast<std::size_t>(n);
    }
}

void send_response(int fd, int status, const char *reason, const std::string &content_type, const void *body,
                   std::size_t len) {
    std::ostringstream head;
    head << "HTTP/1.1 " << status << " " << reason << "\r\n"
         << "Content-Type: " << content_type << "\r\n"
         << "Content-Length: " << len << "\r\n"
         << "Connection: close\r\n\r\n";
    const std::string h = head.str();
    send_all(fd, h.data(), h.size());
    if (len > 0) send_all(fd, body, len);
}

void send_json(int fd, int status, const char *reason, const Json &j) {
    const std::string s = j.dump();
    send_response(fd, status, reason, "application/json", s.data(), s.size());
}

const char *status_reason(int status) {
    switch (status) {
        case 200: return "OK";
        case 201: return "Created";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 409: return "Conflict";
        case 413: return "Payload Too Large";
        default: return "Internal Server Error";
    }
}

std::string query_param(const std::string &query, const std::string &key) {
    std::size_t pos = 0;
    const std::string needle = key + "=";
    while (pos < query.size()) {
        const auto amp = query.find('&', pos);
        const std::string part = amp == std::string::npos ? query.substr(pos) : query.substr(pos, amp - pos);
        if (part.rfind(needle, 0) == 0) return part.substr(needle.size());
        if (amp == std::string::npos) break;
        pos = amp + 1;
    }
    return {};
}

void handle_client(int fd, VaultStore &store) {
    struct Guard {
        int fd;
        ~Guard() {
            close(fd);
            --g_active;
        }
    } guard{fd};

    struct timeval tv{};
    tv.tv_sec = 30;
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

    std::vector<std::uint8_t> raw;
    std::uint8_t buf[16384];
    std::size_t header_end = std::string::npos;
    std::size_t content_length = 0;
    std::string method, target;
    std::map<std::string, std::string> headers;

    while (true) {
        const ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        if (raw.size() + static_cast<std::size_t>(n) > kMaxUploadBytes + 65536) {
            Json err;
            err["error"] = "Request too large";
            return send_json(fd, 413, "Payload Too Large", err);
        }
        raw.insert(raw.end(), buf, buf + n);
        if (header_end == std::string::npos) {
            const std::string_view sv(reinterpret_cast<const char *>(raw.data()), raw.size());
            const auto pos = sv.find("\r\n\r\n");
            if (pos != std::string_view::npos) {
                header_end = pos + 4;
                const std::string_view hb = sv.substr(0, pos);
                std::size_t ls = 0;
                bool first = true;
                while (ls < hb.size()) {
                    const auto le = hb.find("\r\n", ls);
                    const std::string_view line =
                        le == std::string_view::npos ? hb.substr(ls) : hb.substr(ls, le - ls);
                    if (first) {
                        first = false;
                        std::istringstream iss{std::string(line)};
                        iss >> method >> target;
                    } else if (const auto c = line.find(':'); c != std::string_view::npos) {
                        const std::string k = to_lower(trim(std::string(line.substr(0, c))));
                        const std::string v = trim(std::string(line.substr(c + 1)));
                        headers[k] = v;
                        if (k == "content-length") {
                            content_length = static_cast<std::size_t>(std::strtoull(v.c_str(), nullptr, 10));
                        }
                    }
                    if (le == std::string_view::npos) break;
                    ls = le + 2;
                }
            }
        }
        if (header_end != std::string::npos && raw.size() - header_end >= content_length) break;
    }
    if (header_end == std::string::npos || method.empty() || target.empty()) {
        Json err;
        err["error"] = "Malformed HTTP request";
        return send_json(fd, 400, "Bad Request", err);
    }

    const auto qpos = target.find('?');
    const std::string path = qpos == std::string::npos ? target : target.substr(0, qpos);
    const std::string query = qpos == std::string::npos ? "" : target.substr(qpos + 1);

    if (path == "/v1/health" && method == "GET") {
        Json ok;
        ok["ok"] = true;
        ok["service"] = "mhf-cloud";
        ok["version"] = 1;
        return send_json(fd, 200, "OK", ok);
    }

    std::string vault_id;
    const auto auth_it = headers.find("authorization");
    if (auth_it == headers.end() || !store.authorized(auth_it->second, vault_id)) {
        Json err;
        err["error"] = "Unauthorized";
        return send_json(fd, 401, "Unauthorized", err);
    }

    if (path == "/v1/slots" && method == "GET") {
        const std::string prefix = query_param(query, "prefix");
        const auto slots = store.list_slots(vault_id, prefix);
        Json root;
        Json::Array arr;
        for (const auto &m : slots) arr.push_back(m.to_json());
        root["slots"] = std::move(arr);
        return send_json(fd, 200, "OK", root);
    }

    const std::string slot_prefix = "/v1/slots/";
    if (path.rfind(slot_prefix, 0) == 0) {
        std::string rest = path.substr(slot_prefix.size());
        const bool is_history = rest.size() > 8 && rest.compare(rest.size() - 8, 8, "/history") == 0;
        const bool is_blob = rest.size() > 5 && rest.compare(rest.size() - 5, 5, "/blob") == 0;
        if (is_history) rest.resize(rest.size() - 8);
        else if (is_blob) rest.resize(rest.size() - 5);

        if (!cloud::is_valid_slot_key(rest)) {
            Json err;
            err["error"] = "Invalid slot key";
            return send_json(fd, 400, "Bad Request", err);
        }

        if (is_history && method == "GET") {
            Json root;
            Json::Array arr;
            for (const auto &m : store.get_history(vault_id, rest)) arr.push_back(m.to_json());
            root["snapshots"] = std::move(arr);
            return send_json(fd, 200, "OK", root);
        }

        if (is_blob && method == "GET") {
            const std::string sha = query_param(query, "sha256");
            std::vector<std::uint8_t> blob;
            if (!store.read_blob(vault_id, rest, sha, blob)) {
                Json err;
                err["error"] = "Blob not found";
                return send_json(fd, 404, "Not Found", err);
            }
            return send_response(fd, 200, "OK", "application/octet-stream", blob.data(), blob.size());
        }

        if (!is_history && !is_blob && method == "GET") {
            const auto m = store.get_manifest(vault_id, rest);
            if (!m) {
                Json err;
                err["error"] = "Slot not found";
                return send_json(fd, 404, "Not Found", err);
            }
            return send_json(fd, 200, "OK", m->to_json());
        }

        if (!is_history && !is_blob && method == "PUT") {
            if (raw.size() - header_end < content_length) {
                Json err;
                err["error"] = "Truncated body";
                return send_json(fd, 400, "Bad Request", err);
            }
            std::vector<std::uint8_t> body(raw.begin() + static_cast<std::ptrdiff_t>(header_end),
                                           raw.begin() + static_cast<std::ptrdiff_t>(header_end + content_length));
            const auto hdr = [&](const char *k) -> std::string {
                const auto it = headers.find(k);
                return it == headers.end() ? std::string{} : it->second;
            };
            const std::uint64_t expected =
                static_cast<std::uint64_t>(std::strtoull(hdr("if-match").c_str(), nullptr, 10));
            const auto res = store.put_slot(vault_id, rest, expected, hdr("x-mhf-sha256"), hdr("x-mhf-parent-sha256"),
                                            cloud::b64_decode(hdr("x-mhf-device")),
                                            cloud::b64_decode(hdr("x-mhf-sfo-title")),
                                            cloud::b64_decode(hdr("x-mhf-sfo-detail")), body);
            return send_json(fd, res.status, status_reason(res.status), res.body);
        }

        Json err;
        err["error"] = "Method not allowed";
        return send_json(fd, 405, "Method Not Allowed", err);
    }

    Json err;
    err["error"] = "Not found";
    send_json(fd, 404, "Not Found", err);
}

bool parse_bind(const std::string &bind, std::string &host, std::uint16_t &port) {
    const auto colon = bind.rfind(':');
    if (colon == std::string::npos) return false;
    host = bind.substr(0, colon);
    if (!host.empty() && host.front() == '[' && host.back() == ']') host = host.substr(1, host.size() - 2);
    const int p = std::atoi(bind.substr(colon + 1).c_str());
    if (p <= 0 || p > 65535) return false;
    port = static_cast<std::uint16_t>(p);
    return true;
}

void load_tokens_file(const fs::path &p, std::set<std::string> &vault_ids) {
    std::ifstream in(p);
    if (!in) return;
    std::string line;
    while (std::getline(in, line)) {
        line = trim(line);
        if (line.empty() || line[0] == '#') continue;
        vault_ids.insert(sha256_str(line));
    }
}

} // namespace

int main(int argc, char **argv) {
    ServerConfig cfg;
    bool init_mode = false;
    std::string cli_token;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--init") {
            init_mode = true;
        } else if (arg == "--bind" && i + 1 < argc) {
            if (!parse_bind(argv[++i], cfg.bind_host, cfg.port)) {
                std::cerr << "Invalid --bind value (expected host:port)\n";
                return 1;
            }
        } else if (arg == "--data" && i + 1 < argc) {
            cfg.data_dir = argv[++i];
        } else if (arg == "--token" && i + 1 < argc) {
            cli_token = argv[++i];
        } else if (arg == "--keep" && i + 1 < argc) {
            cfg.keep_snapshots = static_cast<std::size_t>(std::max(1, std::atoi(argv[++i])));
        } else if (arg == "--help" || arg == "-h") {
            std::cout << "Usage: mhf-cloud-server [--init] [--bind host:port] [--data dir] [--token secret] [--keep N]\n";
            return 0;
        }
    }

    if (init_mode) {
        std::error_code ec;
        fs::create_directories(cfg.data_dir, ec);
        const fs::path tok_file = cfg.data_dir / "tokens";
        if (fs::exists(tok_file, ec)) {
            std::cout << "Already initialized at " << cfg.data_dir.string() << " (" << tok_file.string() << " exists)\n";
            return 0;
        }
        const std::string tok = random_hex_token();
        if (!write_atomic(tok_file, tok.data(), tok.size())) {
            std::cerr << "Failed writing " << tok_file.string() << "\n";
            return 1;
        }
        std::cout << "Initialized MHForever Cloud Save data dir: " << cfg.data_dir.string() << "\n"
                  << "Access token (saved in " << tok_file.string() << "):\n  " << tok << "\n\n"
                  << "Paste into MHForever -> Settings -> Cloud Save.\n";
        return 0;
    }

    if (!cli_token.empty()) cfg.vault_ids.insert(sha256_str(cli_token));
    if (const char *env = std::getenv("MHF_CLOUD_TOKEN"); env != nullptr && env[0] != '\0') {
        cfg.vault_ids.insert(sha256_str(env));
    }
    load_tokens_file(cfg.data_dir / "tokens", cfg.vault_ids);
    if (cfg.vault_ids.empty()) {
        std::cerr << "No access tokens configured. Run --init --data " << cfg.data_dir.string()
                  << " or pass --token / MHF_CLOUD_TOKEN.\n";
        return 1;
    }

    std::signal(SIGINT, on_signal);
    std::signal(SIGTERM, on_signal);
    std::signal(SIGPIPE, SIG_IGN);

    struct addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_PASSIVE;
    struct addrinfo *res = nullptr;
    const std::string port_str = std::to_string(cfg.port);
    if (getaddrinfo(cfg.bind_host.c_str(), port_str.c_str(), &hints, &res) != 0 || res == nullptr) {
        std::cerr << "Failed resolving bind address " << cfg.bind_host << ":" << port_str << "\n";
        return 1;
    }

    int listen_fd = -1;
    for (struct addrinfo *p = res; p != nullptr; p = p->ai_next) {
        int fd = socket(p->ai_family, p->ai_socktype, p->ai_protocol);
        if (fd < 0) continue;
        int opt = 1;
        setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt));
        if (bind(fd, p->ai_addr, p->ai_addrlen) == 0 && listen(fd, 32) == 0) {
            listen_fd = fd;
            break;
        }
        close(fd);
    }
    freeaddrinfo(res);
    if (listen_fd < 0) {
        std::cerr << "Failed binding " << cfg.bind_host << ":" << port_str << "\n";
        return 1;
    }

    std::cout << "mhf-cloud-server listening on http://" << cfg.bind_host << ":" << port_str
              << " (data: " << cfg.data_dir.string() << ", vaults: " << cfg.vault_ids.size()
              << ", keep: " << cfg.keep_snapshots << ")\n";

    VaultStore store(cfg);
    while (!g_stop.load()) {
        struct timeval tv{};
        tv.tv_sec = 1;
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(listen_fd, &fds);
        const int sr = select(listen_fd + 1, &fds, nullptr, nullptr, &tv);
        if (sr <= 0) continue;
        const int client_fd = accept(listen_fd, nullptr, nullptr);
        if (client_fd < 0) continue;
        if (g_active.fetch_add(1) >= kMaxConcurrent) {
            --g_active;
            close(client_fd);
            continue;
        }
        std::thread([client_fd, &store] { handle_client(client_fd, store); }).detach();
    }

    close(listen_fd);
    return 0;
}
