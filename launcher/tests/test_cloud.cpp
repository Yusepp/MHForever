#include "cloud/bundle.hpp"
#include "cloud/http.hpp"
#include "cloud/sync.hpp"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <thread>
#include <vector>

#if defined(__unix__)
#include <csignal>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace fs = std::filesystem;
namespace cloud = mhf::launcher::cloud;

namespace {

void write_bytes(const fs::path &p, const std::string &content) {
    fs::create_directories(p.parent_path());
    std::ofstream out(p, std::ios::binary | std::ios::trunc);
    out.write(content.data(), static_cast<std::streamsize>(content.size()));
    assert(out.good());
}

[[maybe_unused]] std::string read_bytes(const fs::path &p) {
    std::ifstream in(p, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

void append_u16(std::vector<std::uint8_t> &v, std::uint16_t x) {
    v.push_back(static_cast<std::uint8_t>(x & 0xFF));
    v.push_back(static_cast<std::uint8_t>((x >> 8) & 0xFF));
}
void append_u32(std::vector<std::uint8_t> &v, std::uint32_t x) {
    for (int i = 0; i < 4; ++i) v.push_back(static_cast<std::uint8_t>((x >> (i * 8)) & 0xFF));
}

std::vector<std::uint8_t> make_fake_sfo(const std::string &title, const std::string &detail) {
    std::string k1 = "SAVEDATA_DETAIL", k2 = "SAVEDATA_TITLE";
    std::vector<std::uint8_t> keys;
    keys.insert(keys.end(), k1.begin(), k1.end());
    keys.push_back(0);
    const std::uint16_t k2_off = static_cast<std::uint16_t>(keys.size());
    keys.insert(keys.end(), k2.begin(), k2.end());
    keys.push_back(0);

    std::vector<std::uint8_t> data;
    data.insert(data.end(), detail.begin(), detail.end());
    data.push_back(0);
    const std::uint32_t d2_off = static_cast<std::uint32_t>(data.size());
    data.insert(data.end(), title.begin(), title.end());
    data.push_back(0);

    const std::uint32_t key_table = 20 + 2 * 16;
    const std::uint32_t data_table = key_table + static_cast<std::uint32_t>(keys.size());

    std::vector<std::uint8_t> sfo;
    sfo.push_back(0x00);
    sfo.push_back('P');
    sfo.push_back('S');
    sfo.push_back('F');
    append_u32(sfo, 0x00000101);
    append_u32(sfo, key_table);
    append_u32(sfo, data_table);
    append_u32(sfo, 2);
    // Entry 0: SAVEDATA_DETAIL
    append_u16(sfo, 0);
    append_u16(sfo, 0x0204);
    append_u32(sfo, static_cast<std::uint32_t>(detail.size() + 1));
    append_u32(sfo, static_cast<std::uint32_t>(detail.size() + 1));
    append_u32(sfo, 0);
    // Entry 1: SAVEDATA_TITLE
    append_u16(sfo, k2_off);
    append_u16(sfo, 0x0204);
    append_u32(sfo, static_cast<std::uint32_t>(title.size() + 1));
    append_u32(sfo, static_cast<std::uint32_t>(title.size() + 1));
    append_u32(sfo, d2_off);

    sfo.insert(sfo.end(), keys.begin(), keys.end());
    sfo.insert(sfo.end(), data.begin(), data.end());
    return sfo;
}

void test_paths_and_bundle(const fs::path &tmp) {
    assert(cloud::is_safe_rel_path("PARAM.SFO"));
    assert(cloud::is_safe_rel_path("sub/data.bin"));
    assert(!cloud::is_safe_rel_path("/abs"));
    assert(!cloud::is_safe_rel_path("../escape"));
    assert(!cloud::is_safe_rel_path("a/../b"));
    assert(!cloud::is_safe_rel_path("a\\b"));
    assert(cloud::is_valid_slot_key("ULES01213/ULES012130000"));
    assert(!cloud::is_valid_slot_key("ULES01213"));
    assert(!cloud::is_valid_slot_key("ULES01213/a/b"));
    assert(!cloud::is_valid_slot_key("../ULES012130000"));
    assert(cloud::folder_matches_disc("ULES012130000", "ULES01213", ""));
    assert(cloud::folder_matches_disc("ULES012130000", "ULUS10391", "ULES01213"));
    assert(!cloud::folder_matches_disc("ULJM055000000", "ULES01213", ""));

    const fs::path src = tmp / "src_save";
    write_bytes(src / "DATA.BIN", "hunter-data-v1");
    write_bytes(src / "skip.tmp", "junk");
    write_bytes(src / ".imported", "marker");
    const auto sfo_bytes = make_fake_sfo("Monster Hunter Freedom Unite", "Yusepp HR9 120:00");
    {
        std::ofstream out(src / "PARAM.SFO", std::ios::binary | std::ios::trunc);
        out.write(reinterpret_cast<const char *>(sfo_bytes.data()), static_cast<std::streamsize>(sfo_bytes.size()));
    }

    const auto b1 = cloud::pack_folder(src);
    assert(b1.ok);
    assert(b1.sfo.title == "Monster Hunter Freedom Unite");
    assert(b1.sfo.detail == "Yusepp HR9 120:00");
    const auto b2 = cloud::pack_folder(src);
    assert(b2.ok && b2.sha256 == b1.sha256);

    const fs::path dst = tmp / "dst_save";
    const auto un = cloud::unpack_bundle(b1.bytes.data(), b1.bytes.size(), dst);
    assert(un.ok);
    assert(read_bytes(dst / "DATA.BIN") == "hunter-data-v1");
    assert(!fs::exists(dst / "skip.tmp"));
    assert(!fs::exists(dst / ".imported"));

    // Corrupt magic must fail
    auto bad = b1.bytes;
    bad[0] = 'X';
    assert(!cloud::unpack_bundle(bad.data(), bad.size(), tmp / "bad").ok);
}

void test_decide_sync() {
    cloud::SlotManifest r;
    r.version = 2;
    r.sha256 = "REMOTE";

    assert(cloud::decide_sync(false, "", "", std::nullopt) == cloud::SyncDecision::UpToDate);
    assert(cloud::decide_sync(true, "LOCAL", "", std::nullopt) == cloud::SyncDecision::Upload);
    assert(cloud::decide_sync(false, "", "", r) == cloud::SyncDecision::Download);
    assert(cloud::decide_sync(true, "REMOTE", "BASE", r) == cloud::SyncDecision::UpToDate);
    assert(cloud::decide_sync(true, "BASE", "BASE", r) == cloud::SyncDecision::Download);
    assert(cloud::decide_sync(true, "LOCAL", "REMOTE", r) == cloud::SyncDecision::Upload);
    assert(cloud::decide_sync(true, "LOCAL", "BASE", r) == cloud::SyncDecision::Conflict);
    assert(cloud::decide_sync(true, "LOCAL", "", r) == cloud::SyncDecision::Conflict);
}

#if defined(__unix__) && defined(MHF_CLOUD_SERVER_BIN)
void test_live_server_roundtrip(const fs::path &tmp) {
    const fs::path srv_data = tmp / "srv";
    const fs::path dev_a = tmp / "dev_a";
    const fs::path dev_b = tmp / "dev_b";
    const std::string token = "test-secret-token-123456";
    const std::string bind = "127.0.0.1:18481";
    const std::string url = "http://" + bind;

    const pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        setenv("MHF_CLOUD_TOKEN", token.c_str(), 1);
        execl(MHF_CLOUD_SERVER_BIN, MHF_CLOUD_SERVER_BIN, "--bind", bind.c_str(), "--data", srv_data.c_str(), "--keep",
              "5", nullptr);
        _exit(127);
    }
    struct Kill {
        pid_t p;
        ~Kill() {
            kill(p, SIGTERM);
            waitpid(p, nullptr, 0);
        }
    } killer{pid};

    cloud::CloudClient a({true, url, token, "bazzite-ally-x"});
    cloud::CloudClient b({true, url, token, "w11-rtx4090"});
    cloud::CloudClient bad_auth({true, url, "wrong-token", "intruder"});

    [[maybe_unused]] bool ready = false;
    for (int i = 0; i < 40; ++i) {
        if (a.ping(250).ok) {
            ready = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    assert(ready);
    assert(!bad_auth.ping(500).ok);

    // 1. Device A creates save & syncs up
    write_bytes(dev_a / "ULES01213/PSP/SAVEDATA/ULES012130000/DATA.BIN", "save-v1");
    auto r1 = a.sync_before_play(dev_a, "ULES01213");
    assert(r1.ok && r1.uploaded == 1 && r1.downloaded == 0 && r1.conflicts.empty());

    // 2. Device B downloads save-v1 automatically
    auto r2 = b.sync_before_play(dev_b, "ULES01213");
    assert(r2.ok && r2.downloaded == 1 && r2.uploaded == 0);
    assert(read_bytes(dev_b / "ULES01213/PSP/SAVEDATA/ULES012130000/DATA.BIN") == "save-v1");

    // 3. Device B plays, updates to save-v2, syncs after exit
    write_bytes(dev_b / "ULES01213/PSP/SAVEDATA/ULES012130000/DATA.BIN", "save-v2");
    auto r3 = b.sync_after_exit(dev_b, "ULES01213");
    assert(r3.ok && r3.uploaded == 1);

    // 4. Device A fast-forwards to save-v2 (and backs up save-v1)
    auto r4 = a.sync_before_play(dev_a, "ULES01213");
    assert(r4.ok && r4.downloaded == 1);
    assert(read_bytes(dev_a / "ULES01213/PSP/SAVEDATA/ULES012130000/DATA.BIN") == "save-v2");

    // 5. Divergent edits on A and B -> conflict detected (no silent overwrite!)
    write_bytes(dev_a / "ULES01213/PSP/SAVEDATA/ULES012130000/DATA.BIN", "save-v3-from-A");
    write_bytes(dev_b / "ULES01213/PSP/SAVEDATA/ULES012130000/DATA.BIN", "save-v3-from-B");
    auto r5 = b.sync_after_exit(dev_b, "ULES01213");
    assert(r5.ok && r5.uploaded == 1);

    auto r6 = a.sync_before_play(dev_a, "ULES01213");
    assert(!r6.ok && r6.conflicts.size() == 1);
    assert(r6.conflicts[0].remote.device_name == "w11-rtx4090");

    // 6. KeepCloud overwrites A after backing up A's edit
    auto r7 = a.resolve_conflict(dev_a, "ULES01213", r6.conflicts[0], cloud::ConflictChoice::KeepCloud);
    assert(r7.ok && r7.downloaded == 1);
    assert(read_bytes(dev_a / "ULES01213/PSP/SAVEDATA/ULES012130000/DATA.BIN") == "save-v3-from-B");

    // 7. History has v3, v2, v1
    std::string err;
    auto hist = a.get_history("ULES01213/ULES012130000", err);
    assert(hist && hist->size() == 3);
    assert((*hist)[0].version == 3);
    assert((*hist)[2].version == 1);

    // 8. Cross-edition sync: FUComplete (ULJM05500-FUC with sfo_disc_id ULES01213) shares slot with ULES01213
    const fs::path dev_fuc = tmp / "dev_fuc";
    write_bytes(dev_fuc / "ULJM05500-FUC/PSP/SAVEDATA/ULES01213/DATA.BIN", "fuc-eu-save");
    auto rf1 = b.sync_before_play(dev_fuc, "ULJM05500-FUC", "ULES01213");
    assert(rf1.ok && rf1.uploaded == 1);
    const fs::path dev_eu = tmp / "dev_eu";
    auto rf2 = a.sync_before_play(dev_eu, "ULES01213", "");
    assert(rf2.ok && rf2.downloaded == 1);
    assert(read_bytes(dev_eu / "ULES01213/PSP/SAVEDATA/ULES01213/DATA.BIN") == "fuc-eu-save");
}
#endif

} // namespace

int main() {
    const fs::path tmp = fs::temp_directory_path() / "mhf_cloud_test";
    std::error_code ec;
    fs::remove_all(tmp, ec);

    test_paths_and_bundle(tmp);
    test_decide_sync();
#if defined(__unix__) && defined(MHF_CLOUD_SERVER_BIN)
    test_live_server_roundtrip(tmp);
#endif

    fs::remove_all(tmp, ec);
    std::cout << "test_cloud: all assertions passed\n";
    return 0;
}
