#include "bundle.hpp"

#include "hash.hpp"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <fstream>

namespace mhf::launcher::cloud {

namespace {

constexpr char kMagic[8] = {'M', 'H', 'F', 'C', 'S', 'A', 'V', 'E'};
constexpr std::uint32_t kFormatVersion = 1;
constexpr std::uint64_t kMaxBundleBytes = 64ULL * 1024 * 1024; // 64 MiB safety ceiling (PSP saves are < 10 MiB)
constexpr std::uint32_t kMaxEntries = 4096;

void append_u32_le(std::vector<std::uint8_t> &out, std::uint32_t v) {
    out.push_back(static_cast<std::uint8_t>(v & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 8) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 16) & 0xFF));
    out.push_back(static_cast<std::uint8_t>((v >> 24) & 0xFF));
}

void append_u64_le(std::vector<std::uint8_t> &out, std::uint64_t v) {
    for (int i = 0; i < 8; ++i) out.push_back(static_cast<std::uint8_t>((v >> (i * 8)) & 0xFF));
}

std::uint16_t read_u16_le(const std::uint8_t *p) {
    return static_cast<std::uint16_t>(p[0]) | (static_cast<std::uint16_t>(p[1]) << 8);
}

std::uint32_t read_u32_le(const std::uint8_t *p) {
    return static_cast<std::uint32_t>(p[0]) | (static_cast<std::uint32_t>(p[1]) << 8) |
           (static_cast<std::uint32_t>(p[2]) << 16) | (static_cast<std::uint32_t>(p[3]) << 24);
}

std::uint64_t read_u64_le(const std::uint8_t *p) {
    std::uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= static_cast<std::uint64_t>(p[i]) << (i * 8);
    return v;
}

bool is_safe_segment(const std::string &seg) {
    if (seg.empty() || seg == "." || seg == "..") return false;
    for (unsigned char c : seg) {
        if (c < 0x20 || c == 0x7F || c == '/' || c == '\\' || c == ':') return false;
    }
    return true;
}

std::string trim_nul(const std::uint8_t *p, std::size_t n) {
    std::size_t len = 0;
    while (len < n && p[len] != '\0') ++len;
    std::string s(reinterpret_cast<const char *>(p), len);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\r' || s.back() == '\n' || s.back() == '\t')) s.pop_back();
    return s;
}

bool should_skip_file(const std::string &name) {
    if (name.empty() || name == ".imported" || name == ".cloud_state.json") return true;
    const auto ends_with = [&](const char *suffix) {
        const std::size_t sn = std::strlen(suffix);
        return name.size() >= sn && name.compare(name.size() - sn, sn, suffix) == 0;
    };
    return ends_with(".tmp") || ends_with(".old");
}

bool read_file_bytes(const std::filesystem::path &path, std::vector<std::uint8_t> &out, std::string &error) {
    std::ifstream in(path, std::ios::binary | std::ios::ate);
    if (!in) {
        error = "Failed to open " + path.string();
        return false;
    }
    const std::streamoff sz = in.tellg();
    if (sz < 0) {
        error = "Failed to stat " + path.string();
        return false;
    }
    if (static_cast<std::uint64_t>(sz) > kMaxBundleBytes) {
        error = "File exceeds max cloud save size: " + path.string();
        return false;
    }
    out.resize(static_cast<std::size_t>(sz));
    in.seekg(0, std::ios::beg);
    if (sz > 0 && !in.read(reinterpret_cast<char *>(out.data()), sz)) {
        error = "Failed to read " + path.string();
        return false;
    }
    return true;
}

} // namespace

bool is_safe_rel_path(const std::string &path) {
    if (path.empty() || path.front() == '/' || path.back() == '/') return false;
    if (path.find('\\') != std::string::npos || path.find('\0') != std::string::npos) return false;
    std::size_t pos = 0;
    while (pos <= path.size()) {
        const std::size_t slash = path.find('/', pos);
        const std::string seg = slash == std::string::npos ? path.substr(pos) : path.substr(pos, slash - pos);
        if (!is_safe_segment(seg)) return false;
        if (slash == std::string::npos) break;
        pos = slash + 1;
    }
    return true;
}

bool is_valid_slot_key(const std::string &slot_key) {
    const std::size_t slash = slot_key.find('/');
    if (slash == std::string::npos) return false;
    if (slot_key.find('/', slash + 1) != std::string::npos) return false;
    const std::string disc = slot_key.substr(0, slash);
    const std::string folder = slot_key.substr(slash + 1);
    return is_safe_segment(disc) && is_safe_segment(folder);
}

bool folder_matches_disc(const std::string &folder_name, const std::string &disc_id, const std::string &sfo_disc_id) {
    const auto matches_prefix = [&](const std::string &prefix) {
        return !prefix.empty() && folder_name.size() >= prefix.size() &&
               folder_name.compare(0, prefix.size(), prefix) == 0;
    };
    return matches_prefix(disc_id) || matches_prefix(sfo_disc_id);
}

SfoSummary parse_param_sfo(const std::uint8_t *data, std::size_t size) {
    SfoSummary out;
    // Header: magic "\0PSF" (4), version (4), key_table_start (4), data_table_start (4), tables_entries (4)
    if (data == nullptr || size < 20) return out;
    if (data[0] != 0x00 || data[1] != 'P' || data[2] != 'S' || data[3] != 'F') return out;
    const std::uint32_t key_table = read_u32_le(data + 8);
    const std::uint32_t data_table = read_u32_le(data + 12);
    const std::uint32_t count = read_u32_le(data + 16);
    if (key_table >= size || data_table >= size || count > 256) return out;
    for (std::uint32_t i = 0; i < count; ++i) {
        const std::size_t off = 20 + static_cast<std::size_t>(i) * 16;
        if (off + 16 > size) break;
        const std::uint16_t key_off = read_u16_le(data + off);
        const std::uint16_t fmt = read_u16_le(data + off + 2);
        const std::uint32_t val_len = read_u32_le(data + off + 4);
        const std::uint32_t val_off = read_u32_le(data + off + 12);
        if (static_cast<std::size_t>(key_table) + key_off >= size) continue;
        const std::size_t max_k = size - (static_cast<std::size_t>(key_table) + key_off);
        const std::string key = trim_nul(data + key_table + key_off, max_k);
        if (fmt != 0x0204 && fmt != 0x0004) continue; // UTF-8 string
        if (static_cast<std::size_t>(data_table) + val_off + val_len > size) continue;
        const std::string val = trim_nul(data + data_table + val_off, val_len);
        if (key == "SAVEDATA_TITLE") out.title = val;
        else if (key == "SAVEDATA_DETAIL") out.detail = val;
        else if (key == "SAVEDATA_DIRECTORY") out.savedata_dir = val;
    }
    return out;
}

BundleResult pack_folder(const std::filesystem::path &folder) {
    BundleResult res;
    std::error_code ec;
    if (!std::filesystem::exists(folder, ec) || !std::filesystem::is_directory(folder, ec)) {
        res.error = "Save folder does not exist: " + folder.string();
        return res;
    }

    struct Entry {
        std::string rel;
        std::filesystem::path abs;
    };
    std::vector<Entry> entries;
    for (const auto &it : std::filesystem::recursive_directory_iterator(
             folder, std::filesystem::directory_options::skip_permission_denied, ec)) {
        if (ec) break;
        if (!it.is_regular_file(ec) || it.is_symlink(ec)) continue;
        const std::string fname = it.path().filename().string();
        if (should_skip_file(fname)) continue;
        const auto rel_path = std::filesystem::relative(it.path(), folder, ec);
        if (ec) continue;
        std::string rel = rel_path.generic_string();
        if (!is_safe_rel_path(rel)) continue;
        entries.push_back({std::move(rel), it.path()});
    }
    if (entries.size() > kMaxEntries) {
        res.error = "Too many files in save folder";
        return res;
    }
    std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) { return a.rel < b.rel; });

    res.bytes.insert(res.bytes.end(), std::begin(kMagic), std::end(kMagic));
    append_u32_le(res.bytes, kFormatVersion);
    append_u32_le(res.bytes, static_cast<std::uint32_t>(entries.size()));

    std::vector<std::uint8_t> fbuf;
    for (const auto &e : entries) {
        fbuf.clear();
        if (!read_file_bytes(e.abs, fbuf, res.error)) return res;
        if (res.bytes.size() + fbuf.size() + e.rel.size() + 12 > kMaxBundleBytes) {
            res.error = "Save folder exceeds max cloud save size";
            res.bytes.clear();
            return res;
        }
        if (e.rel == "PARAM.SFO") res.sfo = parse_param_sfo(fbuf.data(), fbuf.size());
        append_u32_le(res.bytes, static_cast<std::uint32_t>(e.rel.size()));
        append_u64_le(res.bytes, static_cast<std::uint64_t>(fbuf.size()));
        res.bytes.insert(res.bytes.end(), e.rel.begin(), e.rel.end());
        res.bytes.insert(res.bytes.end(), fbuf.begin(), fbuf.end());
        res.total_size += static_cast<std::uint64_t>(fbuf.size());
    }

    Sha256 h;
    h.update(res.bytes.data(), res.bytes.size());
    const auto digest = h.finish();
    res.sha256 = to_hex(digest.data(), digest.size());
    res.ok = true;
    return res;
}

UnpackResult unpack_bundle(const std::uint8_t *data, std::size_t size, const std::filesystem::path &dest_dir) {
    UnpackResult res;
    if (data == nullptr || size < 16) {
        res.error = "Bundle too short";
        return res;
    }
    if (std::memcmp(data, kMagic, sizeof(kMagic)) != 0) {
        res.error = "Invalid bundle magic";
        return res;
    }
    const std::uint32_t ver = read_u32_le(data + 8);
    if (ver != kFormatVersion) {
        res.error = "Unsupported bundle version";
        return res;
    }
    const std::uint32_t count = read_u32_le(data + 12);
    if (count > kMaxEntries) {
        res.error = "Too many entries in bundle";
        return res;
    }

    std::error_code ec;
    std::filesystem::create_directories(dest_dir, ec);
    if (ec) {
        res.error = "Failed to create destination folder: " + ec.message();
        return res;
    }

    std::size_t off = 16;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (off + 12 > size) {
            res.error = "Truncated bundle entry header";
            return res;
        }
        const std::uint32_t path_len = read_u32_le(data + off);
        const std::uint64_t data_len = read_u64_le(data + off + 4);
        off += 12;
        if (path_len == 0 || path_len > 1024 || off + path_len > size) {
            res.error = "Invalid bundle entry path length";
            return res;
        }
        const std::string rel(reinterpret_cast<const char *>(data + off), path_len);
        off += path_len;
        if (!is_safe_rel_path(rel)) {
            res.error = "Unsafe path in bundle: " + rel;
            return res;
        }
        if (data_len > size - off) {
            res.error = "Truncated bundle entry payload";
            return res;
        }
        const std::filesystem::path target = dest_dir / std::filesystem::path(rel);
        std::filesystem::create_directories(target.parent_path(), ec);
        if (ec) {
            res.error = "Failed to create parent folder for " + rel;
            return res;
        }
        std::ofstream out(target, std::ios::binary | std::ios::trunc);
        if (!out) {
            res.error = "Failed to open output file " + rel;
            return res;
        }
        if (data_len > 0 &&
            !out.write(reinterpret_cast<const char *>(data + off), static_cast<std::streamsize>(data_len))) {
            res.error = "Failed to write output file " + rel;
            return res;
        }
        out.close();
        if (!out) {
            res.error = "Failed to flush output file " + rel;
            return res;
        }
        off += static_cast<std::size_t>(data_len);
    }
    if (off != size) {
        res.error = "Trailing bytes in bundle";
        return res;
    }
    res.ok = true;
    return res;
}

} // namespace mhf::launcher::cloud
