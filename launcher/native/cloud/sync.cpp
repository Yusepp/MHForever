#include "sync.hpp"

#include "hash.hpp"
#include "http.hpp"

#include <algorithm>
#include <array>
#include <ctime>
#include <fstream>
#include <set>
#include <sstream>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif

namespace mhf::launcher::cloud {

namespace {

constexpr const char *kStateFile = ".cloud_state.json";
constexpr const char *kB64 = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string read_text_file(const std::filesystem::path &p) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return {};
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool write_file_atomic(const std::filesystem::path &p, const std::string &content) {
    std::error_code ec;
    std::filesystem::create_directories(p.parent_path(), ec);
    const std::filesystem::path tmp = p.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out) return false;
        out.write(content.data(), static_cast<std::streamsize>(content.size()));
        out.flush();
        if (!out) return false;
    }
    const std::filesystem::path old = p.string() + ".old";
    std::filesystem::remove(old, ec);
    if (std::filesystem::exists(p, ec)) std::filesystem::rename(p, old, ec);
    std::filesystem::rename(tmp, p, ec);
    if (ec) {
        if (std::filesystem::exists(old, ec)) std::filesystem::rename(old, p, ec);
        return false;
    }
    std::filesystem::remove(old, ec);
    return true;
}

std::string sha256_hex(const std::vector<std::uint8_t> &bytes) {
    Sha256 h;
    h.update(bytes.data(), bytes.size());
    const auto d = h.finish();
    return to_hex(d.data(), d.size());
}

std::vector<std::pair<std::string, std::string>> auth_headers(const CloudConfig &cfg) {
    std::vector<std::pair<std::string, std::string>> h;
    if (!cfg.token.empty()) h.emplace_back("Authorization", "Bearer " + cfg.token);
    return h;
}

void backup_folder_if_exists(const std::filesystem::path &saves_dir, const std::string &disc_id,
                             const std::string &folder_name, const std::filesystem::path &local_folder) {
    std::error_code ec;
    if (!std::filesystem::exists(local_folder, ec)) return;
    const std::filesystem::path backup_dir =
        saves_dir / disc_id / "backups" / (backup_timestamp() + "-pre-cloud") / folder_name;
    std::filesystem::create_directories(backup_dir.parent_path(), ec);
    std::filesystem::copy(local_folder, backup_dir,
                          std::filesystem::copy_options::recursive | std::filesystem::copy_options::overwrite_existing,
                          ec);
}

std::string folder_from_slot_key(const std::string &slot_key) {
    const auto slash = slot_key.find('/');
    return slash == std::string::npos ? slot_key : slot_key.substr(slash + 1);
}

} // namespace

std::string b64_encode(const std::string &in) {
    std::string out;
    out.reserve(((in.size() + 2) / 3) * 4);
    int val = 0;
    int valb = -6;
    for (unsigned char c : in) {
        val = (val << 8) + c;
        valb += 8;
        while (valb >= 0) {
            out.push_back(kB64[(val >> valb) & 0x3F]);
            valb -= 6;
        }
    }
    if (valb > -6) out.push_back(kB64[((val << 8) >> (valb + 8)) & 0x3F]);
    while (out.size() % 4 != 0) out.push_back('=');
    return out;
}

std::string b64_decode(const std::string &in) {
    static const std::array<int, 256> table = [] {
        std::array<int, 256> t{};
        t.fill(-1);
        for (int i = 0; i < 64; ++i) t[static_cast<unsigned char>(kB64[i])] = i;
        return t;
    }();
    std::string out;
    int val = 0;
    int valb = -8;
    for (unsigned char c : in) {
        if (table[c] == -1) break;
        val = (val << 6) + table[c];
        valb += 6;
        if (valb >= 0) {
            out.push_back(static_cast<char>((val >> valb) & 0xFF));
            valb -= 8;
        }
    }
    return out;
}

std::string utc_now_iso() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    gmtime_s(&tm, &now);
#else
    gmtime_r(&now, &tm);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y-%m-%dT%H:%M:%SZ", &tm);
    return buf;
}

std::string backup_timestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
#if defined(_WIN32)
    localtime_s(&tm, &now);
#else
    localtime_r(&now, &tm);
#endif
    char buf[32]{};
    std::strftime(buf, sizeof(buf), "%Y%m%d-%H%M%S", &tm);
    return buf;
}

std::string default_device_name() {
    char buf[128]{};
#if defined(_WIN32)
    DWORD sz = sizeof(buf);
    if (GetComputerNameA(buf, &sz) && sz > 0) return std::string(buf, sz);
#else
    if (gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0') return std::string(buf);
#endif
    return "mhforever-device";
}

Json SlotManifest::to_json() const {
    Json j;
    j["slotKey"] = slot_key;
    j["version"] = static_cast<std::int64_t>(version);
    j["sha256"] = sha256;
    j["parentSha256"] = parent_sha256;
    j["sizeBytes"] = static_cast<std::int64_t>(size_bytes);
    j["updatedAt"] = updated_at_utc;
    j["deviceName"] = device_name;
    j["sfoTitle"] = sfo_title;
    j["sfoDetail"] = sfo_detail;
    return j;
}

std::optional<SlotManifest> SlotManifest::from_json(const Json &j) {
    if (!j.is_object()) return std::nullopt;
    SlotManifest m;
    m.slot_key = j["slotKey"].as_string();
    m.version = static_cast<std::uint64_t>(std::max(0.0, j["version"].as_number(0)));
    m.sha256 = j["sha256"].as_string();
    m.parent_sha256 = j["parentSha256"].as_string();
    m.size_bytes = static_cast<std::uint64_t>(std::max(0.0, j["sizeBytes"].as_number(0)));
    m.updated_at_utc = j["updatedAt"].as_string();
    m.device_name = j["deviceName"].as_string();
    m.sfo_title = j["sfoTitle"].as_string();
    m.sfo_detail = j["sfoDetail"].as_string();
    if (m.slot_key.empty() || m.sha256.empty() || m.version == 0) return std::nullopt;
    return m;
}

LocalState LocalState::load(const std::filesystem::path &saves_dir) {
    LocalState st;
    const std::string text = read_text_file(saves_dir / kStateFile);
    if (text.empty()) return st;
    const auto parsed = Json::parse(text);
    if (!parsed || !parsed->is_object()) return st;
    const Json &slots = (*parsed)["slots"];
    if (!slots.is_object()) return st;
    for (const auto &[key, val] : slots.as_object()) {
        if (!val.is_object()) continue;
        LocalSlotState ss;
        ss.base_version = static_cast<std::uint64_t>(std::max(0.0, val["baseVersion"].as_number(0)));
        ss.base_sha256 = val["baseSha256"].as_string();
        ss.dirty = val["dirty"].as_bool(false);
        st.slots[key] = std::move(ss);
    }
    return st;
}

bool LocalState::save(const std::filesystem::path &saves_dir) const {
    Json root;
    Json slots_json;
    for (const auto &[key, val] : slots) {
        Json s;
        s["baseVersion"] = static_cast<std::int64_t>(val.base_version);
        s["baseSha256"] = val.base_sha256;
        s["dirty"] = val.dirty;
        slots_json[key] = std::move(s);
    }
    root["slots"] = std::move(slots_json);
    return write_file_atomic(saves_dir / kStateFile, root.dump(true));
}

SyncDecision decide_sync(bool local_exists, const std::string &local_sha, const std::string &base_sha,
                         const std::optional<SlotManifest> &remote) {
    if (!remote) return local_exists ? SyncDecision::Upload : SyncDecision::UpToDate;
    if (!local_exists) return SyncDecision::Download;
    if (local_sha == remote->sha256) return SyncDecision::UpToDate;
    if (!base_sha.empty() && local_sha == base_sha) return SyncDecision::Download;
    if (!base_sha.empty() && remote->sha256 == base_sha) return SyncDecision::Upload;
    return SyncDecision::Conflict;
}

CloudClient::CloudClient(CloudConfig config) : config_(std::move(config)) {
    if (config_.device_name.empty()) config_.device_name = default_device_name();
}

PingResult CloudClient::ping(int timeout_ms) const {
    PingResult res;
    const ParsedUrl url = parse_url(config_.server_url);
    if (!url.ok) {
        res.error = url.error;
        return res;
    }
    HttpRequest req;
    req.method = "GET";
    req.path = "/v1/health";
    req.connect_timeout_ms = timeout_ms;
    req.io_timeout_ms = timeout_ms;
    const HttpResponse hr = http_request(url, req);
    res.latency_ms = hr.latency_ms;
    if (!hr.connected || hr.status == 0) {
        res.error = hr.error.empty() ? "Unreachable" : hr.error;
        return res;
    }
    if (hr.status != 200) {
        res.error = "Server returned HTTP " + std::to_string(hr.status);
        return res;
    }
    // Verify auth token too if one is configured
    if (!config_.token.empty()) {
        HttpRequest areq;
        areq.method = "GET";
        areq.path = "/v1/slots";
        areq.headers = auth_headers(config_);
        areq.connect_timeout_ms = timeout_ms;
        areq.io_timeout_ms = timeout_ms;
        const HttpResponse ahr = http_request(url, areq);
        if (ahr.status == 401 || ahr.status == 403) {
            res.error = "Invalid cloud access token";
            return res;
        }
        if (ahr.status != 200) {
            res.error = "Auth check returned HTTP " + std::to_string(ahr.status);
            return res;
        }
        res.latency_ms = ahr.latency_ms;
    }
    res.ok = true;
    return res;
}

std::optional<std::vector<SlotManifest>> CloudClient::list_slots(const std::string &disc_prefix, std::string &error,
                                                                 bool *offline, bool *auth_error) const {
    if (offline) *offline = false;
    if (auth_error) *auth_error = false;
    const ParsedUrl url = parse_url(config_.server_url);
    if (!url.ok) {
        error = url.error;
        return std::nullopt;
    }
    HttpRequest req;
    req.method = "GET";
    req.path = disc_prefix.empty() ? "/v1/slots" : ("/v1/slots?prefix=" + disc_prefix);
    req.headers = auth_headers(config_);
    req.connect_timeout_ms = 2500;
    const HttpResponse hr = http_request(url, req);
    if (!hr.connected) {
        if (offline) *offline = true;
        error = hr.error;
        return std::nullopt;
    }
    if (hr.status == 401 || hr.status == 403) {
        if (auth_error) *auth_error = true;
        error = "Cloud authentication failed (check access token)";
        return std::nullopt;
    }
    if (hr.status != 200) {
        error = "Cloud server returned HTTP " + std::to_string(hr.status);
        return std::nullopt;
    }
    const auto parsed = Json::parse(hr.body_string());
    if (!parsed || !parsed->is_object()) {
        error = "Malformed slot list from cloud server";
        return std::nullopt;
    }
    std::vector<SlotManifest> out;
    for (const Json &item : (*parsed)["slots"].as_array()) {
        if (auto m = SlotManifest::from_json(item)) out.push_back(std::move(*m));
    }
    return out;
}

std::optional<std::vector<SlotManifest>> CloudClient::get_history(const std::string &slot_key,
                                                                  std::string &error) const {
    const ParsedUrl url = parse_url(config_.server_url);
    if (!url.ok) {
        error = url.error;
        return std::nullopt;
    }
    if (!is_valid_slot_key(slot_key)) {
        error = "Invalid slot key";
        return std::nullopt;
    }
    HttpRequest req;
    req.method = "GET";
    req.path = "/v1/slots/" + slot_key + "/history";
    req.headers = auth_headers(config_);
    const HttpResponse hr = http_request(url, req);
    if (hr.status != 200) {
        error = hr.connected ? ("HTTP " + std::to_string(hr.status)) : hr.error;
        return std::nullopt;
    }
    const auto parsed = Json::parse(hr.body_string());
    if (!parsed || !parsed->is_object()) {
        error = "Malformed history response";
        return std::nullopt;
    }
    std::vector<SlotManifest> out;
    for (const Json &item : (*parsed)["snapshots"].as_array()) {
        if (auto m = SlotManifest::from_json(item)) out.push_back(std::move(*m));
    }
    return out;
}

std::optional<std::vector<std::uint8_t>> CloudClient::download_blob(const std::string &slot_key,
                                                                    const std::string &sha256,
                                                                    std::string &error) const {
    const ParsedUrl url = parse_url(config_.server_url);
    if (!url.ok) {
        error = url.error;
        return std::nullopt;
    }
    HttpRequest req;
    req.method = "GET";
    req.path = "/v1/slots/" + slot_key + "/blob?sha256=" + sha256;
    req.headers = auth_headers(config_);
    req.io_timeout_ms = 30000;
    const HttpResponse hr = http_request(url, req);
    if (!hr.connected) {
        error = hr.error;
        return std::nullopt;
    }
    if (hr.status != 200) {
        error = "Download failed: HTTP " + std::to_string(hr.status);
        return std::nullopt;
    }
    if (sha256_hex(hr.body) != sha256) {
        error = "Downloaded save bundle failed SHA-256 verification";
        return std::nullopt;
    }
    return hr.body;
}

CloudClient::UploadResult CloudClient::upload_slot(const std::string &slot_key, const BundleResult &bundle,
                                                   std::uint64_t expected_version,
                                                   const std::string &parent_sha256) const {
    UploadResult res;
    if (!bundle.ok) {
        res.error = bundle.error;
        return res;
    }
    const ParsedUrl url = parse_url(config_.server_url);
    if (!url.ok) {
        res.error = url.error;
        return res;
    }
    HttpRequest req;
    req.method = "PUT";
    req.path = "/v1/slots/" + slot_key;
    req.headers = auth_headers(config_);
    req.headers.emplace_back("Content-Type", "application/octet-stream");
    req.headers.emplace_back("If-Match", std::to_string(expected_version));
    req.headers.emplace_back("X-MHF-Sha256", bundle.sha256);
    req.headers.emplace_back("X-MHF-Parent-Sha256", parent_sha256);
    req.headers.emplace_back("X-MHF-Device", b64_encode(config_.device_name));
    req.headers.emplace_back("X-MHF-Sfo-Title", b64_encode(bundle.sfo.title));
    req.headers.emplace_back("X-MHF-Sfo-Detail", b64_encode(bundle.sfo.detail));
    req.body = bundle.bytes;
    req.io_timeout_ms = 30000;

    const HttpResponse hr = http_request(url, req);
    if (!hr.connected) {
        res.offline = true;
        res.error = hr.error;
        return res;
    }
    if (hr.status == 401 || hr.status == 403) {
        res.auth_error = true;
        res.error = "Cloud authentication failed";
        return res;
    }
    if (hr.status == 409) {
        res.conflict = true;
        if (const auto parsed = Json::parse(hr.body_string())) res.manifest = SlotManifest::from_json(*parsed);
        res.error = "Cloud save changed on another device";
        return res;
    }
    if (hr.status != 200 && hr.status != 201) {
        res.error = "Upload failed: HTTP " + std::to_string(hr.status);
        return res;
    }
    const auto parsed = Json::parse(hr.body_string());
    if (!parsed) {
        res.error = "Malformed upload response";
        return res;
    }
    res.manifest = SlotManifest::from_json(*parsed);
    if (!res.manifest) {
        res.error = "Incomplete manifest in upload response";
        return res;
    }
    res.ok = true;
    return res;
}

bool CloudClient::apply_download_atomic(const std::filesystem::path &saves_dir, const std::string &disc_id,
                                        const SlotManifest &remote, std::string &error) const {
    const auto blob = download_blob(remote.slot_key, remote.sha256, error);
    if (!blob) return false;

    const std::string folder_name = folder_from_slot_key(remote.slot_key);
    const std::filesystem::path savedata_root = saves_dir / disc_id / "PSP" / "SAVEDATA";
    const std::filesystem::path target = savedata_root / folder_name;
    const std::filesystem::path staging = savedata_root / (folder_name + ".cloud-staging");
    const std::filesystem::path old = savedata_root / (folder_name + ".cloud-old");

    std::error_code ec;
    std::filesystem::remove_all(staging, ec);
    const UnpackResult unpacked = unpack_bundle(blob->data(), blob->size(), staging);
    if (!unpacked.ok) {
        std::filesystem::remove_all(staging, ec);
        error = unpacked.error;
        return false;
    }

    backup_folder_if_exists(saves_dir, disc_id, folder_name, target);

    std::filesystem::remove_all(old, ec);
    const bool had_target = std::filesystem::exists(target, ec);
    if (had_target) {
        std::filesystem::rename(target, old, ec);
        if (ec) {
            std::filesystem::remove_all(staging, ec);
            error = "Failed to rotate existing save folder: " + ec.message();
            return false;
        }
    }
    std::filesystem::rename(staging, target, ec);
    if (ec) {
        if (had_target) std::filesystem::rename(old, target, ec);
        std::filesystem::remove_all(staging, ec);
        error = "Failed to move synced save folder in place: " + ec.message();
        return false;
    }
    std::filesystem::remove_all(old, ec);
    return true;
}

SyncReport CloudClient::sync_before_play(const std::filesystem::path &saves_dir, const std::string &disc_id,
                                         const std::string &sfo_disc_id) const {
    const std::string cloud_disc = sfo_disc_id.empty() ? disc_id : sfo_disc_id;
    SyncReport report;
    auto remote_list = list_slots(cloud_disc, report.error, &report.offline, &report.auth_error);
    if (!remote_list) return report;

    std::map<std::string, SlotManifest, std::less<>> remote_map;
    for (auto &m : *remote_list) remote_map[m.slot_key] = std::move(m);

    std::set<std::string> slot_keys;
    for (const auto &[k, _] : remote_map) slot_keys.insert(k);

    const std::filesystem::path savedata_root = saves_dir / disc_id / "PSP" / "SAVEDATA";
    std::error_code ec;
    if (std::filesystem::exists(savedata_root, ec) && std::filesystem::is_directory(savedata_root, ec)) {
        for (const auto &it : std::filesystem::directory_iterator(savedata_root, ec)) {
            if (!it.is_directory(ec)) continue;
            const std::string fname = it.path().filename().string();
            if (fname.find(".cloud-") != std::string::npos) continue;
            if (folder_matches_disc(fname, disc_id, sfo_disc_id)) slot_keys.insert(cloud_disc + "/" + fname);
        }
    }

    LocalState state = LocalState::load(saves_dir);
    for (const std::string &slot_key : slot_keys) {
        const std::string folder_name = folder_from_slot_key(slot_key);
        const std::filesystem::path local_folder = savedata_root / folder_name;
        const bool local_exists =
            std::filesystem::exists(local_folder, ec) && std::filesystem::is_directory(local_folder, ec);

        BundleResult local_bundle;
        if (local_exists) {
            local_bundle = pack_folder(local_folder);
            if (!local_bundle.ok) {
                report.error = local_bundle.error;
                return report;
            }
        }

        const auto rem_it = remote_map.find(slot_key);
        const std::optional<SlotManifest> remote =
            rem_it == remote_map.end() ? std::nullopt : std::optional<SlotManifest>(rem_it->second);
        const LocalSlotState &ls = state.slots[slot_key];
        const SyncDecision decision = decide_sync(local_exists, local_bundle.sha256, ls.base_sha256, remote);

        if (decision == SyncDecision::UpToDate) {
            if (remote) {
                state.slots[slot_key] = {remote->version, remote->sha256, false};
            }
        } else if (decision == SyncDecision::Download) {
            if (!apply_download_atomic(saves_dir, disc_id, *remote, report.error)) return report;
            state.slots[slot_key] = {remote->version, remote->sha256, false};
            ++report.downloaded;
        } else if (decision == SyncDecision::Upload) {
            const std::uint64_t expected = remote ? remote->version : 0;
            const auto up = upload_slot(slot_key, local_bundle, expected, ls.base_sha256);
            if (up.conflict && up.manifest) {
                report.conflicts.push_back(
                    {slot_key, local_folder, local_bundle.sha256, local_bundle.total_size, local_bundle.sfo,
                     *up.manifest});
            } else if (!up.ok) {
                report.offline = up.offline;
                report.auth_error = up.auth_error;
                report.error = up.error;
                return report;
            } else {
                state.slots[slot_key] = {up.manifest->version, up.manifest->sha256, false};
                ++report.uploaded;
            }
        } else {
            report.conflicts.push_back(
                {slot_key, local_folder, local_bundle.sha256, local_bundle.total_size, local_bundle.sfo, *remote});
        }
    }

    state.save(saves_dir);
    report.ok = report.conflicts.empty();
    return report;
}

SyncReport CloudClient::resolve_conflict(const std::filesystem::path &saves_dir, const std::string &disc_id,
                                         const SyncConflict &conflict, ConflictChoice choice) const {
    SyncReport report;
    LocalState state = LocalState::load(saves_dir);
    if (choice == ConflictChoice::KeepCloud) {
        if (!apply_download_atomic(saves_dir, disc_id, conflict.remote, report.error)) return report;
        state.slots[conflict.slot_key] = {conflict.remote.version, conflict.remote.sha256, false};
        state.save(saves_dir);
        report.downloaded = 1;
        report.ok = true;
        return report;
    }

    // KeepLocal: upload with expected_version = remote.version (so server accepts the intentional overwrite).
    const BundleResult local_bundle = pack_folder(conflict.local_folder);
    if (!local_bundle.ok) {
        report.error = local_bundle.error;
        return report;
    }
    const auto up = upload_slot(conflict.slot_key, local_bundle, conflict.remote.version, conflict.remote.sha256);
    if (up.conflict && up.manifest) {
        report.conflicts.push_back(
            {conflict.slot_key, conflict.local_folder, local_bundle.sha256, local_bundle.total_size, local_bundle.sfo,
             *up.manifest});
        report.error = up.error;
        return report;
    }
    if (!up.ok) {
        report.offline = up.offline;
        report.auth_error = up.auth_error;
        report.error = up.error;
        return report;
    }
    state.slots[conflict.slot_key] = {up.manifest->version, up.manifest->sha256, false};
    state.save(saves_dir);
    report.uploaded = 1;
    report.ok = true;
    return report;
}

SyncReport CloudClient::sync_after_exit(const std::filesystem::path &saves_dir, const std::string &disc_id,
                                        const std::string &sfo_disc_id) const {
    const std::string cloud_disc = sfo_disc_id.empty() ? disc_id : sfo_disc_id;
    SyncReport report;
    const std::filesystem::path savedata_root = saves_dir / disc_id / "PSP" / "SAVEDATA";
    std::error_code ec;
    if (!std::filesystem::exists(savedata_root, ec) || !std::filesystem::is_directory(savedata_root, ec)) {
        report.ok = true;
        return report;
    }

    LocalState state = LocalState::load(saves_dir);
    for (const auto &it : std::filesystem::directory_iterator(savedata_root, ec)) {
        if (!it.is_directory(ec)) continue;
        const std::string fname = it.path().filename().string();
        if (fname.find(".cloud-") != std::string::npos) continue;
        if (!folder_matches_disc(fname, disc_id, sfo_disc_id)) continue;

        const std::string slot_key = cloud_disc + "/" + fname;
        const BundleResult bundle = pack_folder(it.path());
        if (!bundle.ok) continue;

        LocalSlotState &ls = state.slots[slot_key];
        if (!ls.dirty && !ls.base_sha256.empty() && ls.base_sha256 == bundle.sha256) continue;

        const auto up = upload_slot(slot_key, bundle, ls.base_version, ls.base_sha256);
        if (up.ok && up.manifest) {
            ls.base_version = up.manifest->version;
            ls.base_sha256 = up.manifest->sha256;
            ls.dirty = false;
            ++report.uploaded;
        } else if (up.conflict && up.manifest) {
            ls.dirty = true;
            report.conflicts.push_back(
                {slot_key, it.path(), bundle.sha256, bundle.total_size, bundle.sfo, *up.manifest});
        } else {
            ls.dirty = true;
            report.offline = up.offline;
            report.auth_error = up.auth_error;
            report.error = up.error;
        }
    }

    state.save(saves_dir);
    report.ok = report.error.empty() && report.conflicts.empty();
    return report;
}

bool CloudClient::restore_snapshot(const std::filesystem::path &saves_dir, const std::string &disc_id,
                                   const SlotManifest &snapshot, std::string &error) const {
    if (!apply_download_atomic(saves_dir, disc_id, snapshot, error)) return false;
    LocalState state = LocalState::load(saves_dir);
    // Keep base_sha256 as snapshot so next Play knows this matches what we restored (or marks dirty if older version).
    LocalSlotState &ls = state.slots[snapshot.slot_key];
    ls.dirty = true;
    state.save(saves_dir);
    return true;
}

LiveSaveWatcher::LiveSaveWatcher(CloudConfig config, std::filesystem::path saves_dir, std::string disc_id,
                                 std::string sfo_disc_id, int debounce_ms, std::filesystem::path toast_file)
    : config_(std::move(config)),
      saves_dir_(std::move(saves_dir)),
      disc_id_(std::move(disc_id)),
      sfo_disc_id_(std::move(sfo_disc_id)),
      toast_file_(std::move(toast_file)),
      debounce_(std::max(500, debounce_ms)) {
    if (config_.enabled && !disc_id_.empty() && !config_.server_url.empty()) {
        last_sig_ = snapshot_signature();
    }
}

LiveSaveWatcher::~LiveSaveWatcher() {
    if (worker_.joinable()) worker_.join();
}

std::string LiveSaveWatcher::snapshot_signature() const {
    const std::filesystem::path savedata_root = saves_dir_ / disc_id_ / "PSP" / "SAVEDATA";
    std::error_code ec;
    if (!std::filesystem::exists(savedata_root, ec) || !std::filesystem::is_directory(savedata_root, ec)) return {};
    std::vector<std::string> parts;
    for (const auto &dir : std::filesystem::directory_iterator(savedata_root, ec)) {
        if (!dir.is_directory(ec)) continue;
        const std::string fname = dir.path().filename().string();
        if (fname.find(".cloud-") != std::string::npos) continue;
        if (!folder_matches_disc(fname, disc_id_, sfo_disc_id_)) continue;
        for (const auto &f : std::filesystem::recursive_directory_iterator(
                 dir.path(), std::filesystem::directory_options::skip_permission_denied, ec)) {
            if (!f.is_regular_file(ec)) continue;
            const auto sz = f.file_size(ec);
            const auto mt = f.last_write_time(ec).time_since_epoch().count();
            parts.push_back(fname + "/" + f.path().filename().string() + ":" + std::to_string(sz) + ":" +
                            std::to_string(mt));
        }
    }
    std::sort(parts.begin(), parts.end());
    std::string out;
    for (const auto &p : parts) {
        out += p;
        out.push_back('|');
    }
    return out;
}

void LiveSaveWatcher::poll() {
    if (!config_.enabled || disc_id_.empty() || config_.server_url.empty()) return;
    if (uploading_.load()) return;
    if (worker_.joinable()) worker_.join();

    const std::string cur = snapshot_signature();
    const auto now = std::chrono::steady_clock::now();
    if (cur == last_sig_) {
        has_pending_ = false;
        return;
    }
    if (!has_pending_ || cur != pending_sig_) {
        has_pending_ = true;
        pending_sig_ = cur;
        pending_since_ = now;
        return;
    }
    if (now - pending_since_ < debounce_) return;

    last_sig_ = cur;
    has_pending_ = false;
    uploading_.store(true);
    worker_ = std::thread([this] {
        CloudClient client(config_);
        const SyncReport rep = client.sync_after_exit(saves_dir_, disc_id_, sfo_disc_id_);
        if (rep.uploaded > 0) {
            std::fprintf(stderr, "[cloud] auto-uploaded %d save(s) in-game\n", rep.uploaded);
            if (!toast_file_.empty()) write_file_atomic(toast_file_, "Cloud Save\nSynced to server\n");
        } else if (rep.offline) {
            std::fprintf(stderr, "[cloud] auto-upload deferred (offline)\n");
            if (!toast_file_.empty()) write_file_atomic(toast_file_, "Cloud Save\nOffline — saved locally\n");
        } else if (!rep.conflicts.empty()) {
            std::fprintf(stderr, "[cloud] auto-upload hit conflict\n");
            if (!toast_file_.empty()) write_file_atomic(toast_file_, "Cloud Save\nConflict — check launcher\n");
        }
        uploading_.store(false);
    });
}

} // namespace mhf::launcher::cloud
