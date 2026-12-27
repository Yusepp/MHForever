#pragma once

// Deterministic save-folder bundler, SHA-256 hasher, and PSP PARAM.SFO metadata reader for Cloud Save.
// Format: "MHFCSAVE" (8 bytes) | version uint32_le (1) | entry_count uint32_le |
//         repeated: path_len uint32_le | data_len uint64_le | utf8_posix_rel_path | raw_bytes
// Entries are sorted by UTF-8 POSIX relative path and omit timestamps/modes so Linux and Windows match byte-for-byte.

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

namespace mhf::launcher::cloud {

struct SfoSummary {
    std::string title;
    std::string detail;
    std::string savedata_dir;
};

struct BundleResult {
    bool ok = false;
    std::vector<std::uint8_t> bytes;
    std::string sha256;
    std::uint64_t total_size = 0;
    SfoSummary sfo;
    std::string error;
};

struct UnpackResult {
    bool ok = false;
    std::string error;
};

// Reads SAVEDATA_TITLE / SAVEDATA_DETAIL / SAVEDATA_DIRECTORY from a PSP PARAM.SFO buffer.
SfoSummary parse_param_sfo(const std::uint8_t *data, std::size_t size);

// Bundles all regular files under `folder` into a deterministic binary blob and computes its SHA-256.
BundleResult pack_folder(const std::filesystem::path &folder);

// Extracts a bundle into `dest_dir` (must be created or empty). Rejects absolute paths and `..` traversal.
UnpackResult unpack_bundle(const std::uint8_t *data, std::size_t size, const std::filesystem::path &dest_dir);

// Checks that a relative POSIX path inside a bundle is safe (no leading `/`, no `\`, no `..`, no empty segments).
bool is_safe_rel_path(const std::string &path);

// Checks that a cloud slot key ("<DISC_ID>/<FOLDER>") is safe and has exactly two clean segments.
bool is_valid_slot_key(const std::string &slot_key);

// True if `name` looks like a save folder belonging to `disc_id` (or `sfo_disc_id` prefix).
bool folder_matches_disc(const std::string &folder_name, const std::string &disc_id, const std::string &sfo_disc_id);

} // namespace mhf::launcher::cloud
