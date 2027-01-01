#pragma once

// Cloud Save 3-way sync state machine, local state tracking, and HTTP client operations.

#include "bundle.hpp"
#include "json.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace mhf::launcher::cloud {

struct CloudConfig {
    bool enabled = false;
    std::string server_url;
    std::string token;
    std::string device_name;
};

struct SlotManifest {
    std::string slot_key;
    std::uint64_t version = 0;
    std::string sha256;
    std::string parent_sha256;
    std::uint64_t size_bytes = 0;
    std::string updated_at_utc;
    std::string device_name;
    std::string sfo_title;
    std::string sfo_detail;

    Json to_json() const;
    static std::optional<SlotManifest> from_json(const Json &j);
};

struct LocalSlotState {
    std::uint64_t base_version = 0;
    std::string base_sha256;
    bool dirty = false;
};

struct LocalState {
    std::map<std::string, LocalSlotState, std::less<>> slots;

    static LocalState load(const std::filesystem::path &saves_dir);
    bool save(const std::filesystem::path &saves_dir) const;
};

enum class SyncDecision : std::uint8_t {
    UpToDate,
    Upload,
    Download,
    Conflict,
};

// Pure 3-way decision function (immune to wall-clock skew).
SyncDecision decide_sync(bool local_exists, const std::string &local_sha, const std::string &base_sha,
                         const std::optional<SlotManifest> &remote);

struct PingResult {
    bool ok = false;
    int latency_ms = 0;
    std::string error;
};

struct SyncConflict {
    std::string slot_key;
    std::filesystem::path local_folder;
    std::string local_sha256;
    std::uint64_t local_size = 0;
    SfoSummary local_sfo;
    SlotManifest remote;
};

struct SyncReport {
    bool ok = false;
    bool offline = false;
    bool auth_error = false;
    int downloaded = 0;
    int uploaded = 0;
    std::vector<SyncConflict> conflicts;
    std::string error;
};

enum class ConflictChoice : std::uint8_t {
    KeepLocal,
    KeepCloud,
};

// Base64 helpers for UTF-8 metadata in HTTP headers.
std::string b64_encode(const std::string &in);
std::string b64_decode(const std::string &in);

// Returns a concise ISO-8601 UTC timestamp string ("2026-12-27T15:54:00Z").
std::string utc_now_iso();
// Returns a filesystem-safe timestamp ("20261227-155400").
std::string backup_timestamp();
// Returns this machine's hostname as a default device name.
std::string default_device_name();

class CloudClient {
public:
    explicit CloudClient(CloudConfig config);

    PingResult ping(int timeout_ms = 2500) const;
    std::optional<std::vector<SlotManifest>> list_slots(const std::string &disc_prefix, std::string &error,
                                                        bool *offline = nullptr, bool *auth_error = nullptr) const;
    std::optional<std::vector<SlotManifest>> get_history(const std::string &slot_key, std::string &error) const;
    std::optional<std::vector<std::uint8_t>> download_blob(const std::string &slot_key, const std::string &sha256,
                                                           std::string &error) const;

    struct UploadResult {
        bool ok = false;
        bool conflict = false;
        bool offline = false;
        bool auth_error = false;
        std::optional<SlotManifest> manifest; // updated on ok, latest remote on conflict
        std::string error;
    };
    UploadResult upload_slot(const std::string &slot_key, const BundleResult &bundle, std::uint64_t expected_version,
                             const std::string &parent_sha256) const;

    // Checks all save folders matching `disc_id` / `sfo_disc_id`, fast-forwards clean changes, collects conflicts.
    SyncReport sync_before_play(const std::filesystem::path &saves_dir, const std::string &disc_id,
                                const std::string &sfo_disc_id = {}) const;

    // Resolves a conflict for `conflict.slot_key`, backing up the overwritten local folder first.
    SyncReport resolve_conflict(const std::filesystem::path &saves_dir, const std::string &disc_id,
                                const SyncConflict &conflict, ConflictChoice choice) const;

    // Re-hashes local saves after game exit and uploads any changed folders (marks dirty if offline).
    SyncReport sync_after_exit(const std::filesystem::path &saves_dir, const std::string &disc_id,
                               const std::string &sfo_disc_id = {}) const;

    // Restores a specific historical snapshot locally (backs up current folder first) and records base state.
    bool restore_snapshot(const std::filesystem::path &saves_dir, const std::string &disc_id,
                          const SlotManifest &snapshot, std::string &error) const;

private:
    bool apply_download_atomic(const std::filesystem::path &saves_dir, const std::string &disc_id,
                               const SlotManifest &remote, std::string &error) const;
    CloudConfig config_;
};

// Lightweight watcher for the game loop: detects save folder mtime/size changes without hashing every tick,
// waits `debounce_ms` after the last write so the game finishes flushing, then uploads in the background.
class LiveSaveWatcher {
public:
    LiveSaveWatcher(CloudConfig config, std::filesystem::path saves_dir, std::string disc_id,
                    std::string sfo_disc_id = {}, int debounce_ms = 3000, std::filesystem::path toast_file = {});
    ~LiveSaveWatcher();
    LiveSaveWatcher(const LiveSaveWatcher &) = delete;
    LiveSaveWatcher &operator=(const LiveSaveWatcher &) = delete;

    void poll();

private:
    std::string snapshot_signature() const;
    CloudConfig config_;
    std::filesystem::path saves_dir_;
    std::string disc_id_;
    std::string sfo_disc_id_;
    std::filesystem::path toast_file_;
    std::chrono::milliseconds debounce_;
    std::string last_sig_;
    std::string pending_sig_;
    std::chrono::steady_clock::time_point pending_since_{};
    bool has_pending_ = false;
    std::atomic<bool> uploading_{false};
    std::jthread worker_; // last: joined before config/paths are destroyed
};

} // namespace mhf::launcher::cloud
