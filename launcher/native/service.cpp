#include "service.hpp"

#include "cloud/sync.hpp"
#include "cpu_sensor.hpp"
#include "crash_report.hpp"
#include "platform.hpp"
#include "probe.hpp"
#include "updater.hpp"

#include "crash/crash_handler.hpp"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <mutex>
#include <thread>
#include <utility>
#include <vector>

#if defined(_WIN32)
#include <windows.h>
#endif

namespace mhf::launcher {

namespace fs = std::filesystem;

// The state the UI's requests and the threads behind them share.
struct Service::Shared {
    Launcher launcher;
    std::atomic<bool> busy{false}; // a verification, a game session or an update is running

    std::mutex ui_mutex; // guards events and quit, which the destructor clears
    Events events;
    std::function<void()> quit;

    // Saves found in a folder the player chose, waiting for the player to confirm the import.
    std::mutex saves_mutex;
    std::string pending_disc;
    std::vector<Launcher::SaveCandidate> pending_saves;

    // Cloud Save conflicts waiting for player resolution (KeepLocal / KeepCloud).
    std::mutex cloud_mutex;
    std::string cloud_disc;
    std::vector<cloud::SyncConflict> pending_conflicts;

    // Texture packs: the folder the last review was of and the copy it was for; a copy running, and asked to stop.
    std::mutex pack_mutex;
    fs::path pack_reviewed;
    std::string pack_disc;
    std::atomic<bool> pack_cancel{false};
    std::atomic<bool> pack_copying{false};

    // HelixSR's install script while it runs.
    std::mutex helixsr_mutex;
    std::optional<platform::Process> helixsr;
    bool helixsr_cancelled = false;

    std::atomic<bool> cpu_sensor_running{false};

    // A newer release, once a check found one.
    std::mutex update_mutex;
    std::optional<update::Release> update;

    Shared(fs::path base_dir, const std::optional<fs::path> &data_dir, Events e, std::function<void()> q)
        : launcher(data_dir ? Launcher(std::move(base_dir), *data_dir) : Launcher(std::move(base_dir))),
          events(std::move(e)), quit(std::move(q)) {
        // The games this launcher starts write their crash files where its reports look for them.
        platform::set_env(crash::kFolderVariable, crash_report::crash_folder(launcher.data_dir()));
    }

    // The event that tells the UI: {type: crashed, what, report, earlier}.
    static Json crashed_event(const crash_report::Report &r, bool earlier) {
        Json e;
        e["type"] = "crashed";
        e["what"] = r.what;
        e["report"] = platform::to_utf8(r.zip);
        e["earlier"] = earlier;
        return e;
    }

    void emit(const Json &event) {
        std::lock_guard lock(ui_mutex);
        if (events) events(event);
    }
    void emit_state() {
        Json e;
        e["type"] = "state";
        e["state"] = launcher.state();
        emit(e);
    }
    void request_quit() {
        std::lock_guard lock(ui_mutex);
        if (quit) quit();
    }
    Json record_update(const update::Release &release);
};

namespace {

Json update_info_of(const update::Release &release) {
    Json e;
    e["version"] = release.version;
    e["page"] = release.page;
    e["size"] = static_cast<double>(release.archive_size);
    return e;
}

fs::path launcher_program() {
#if defined(_WIN32)
    return platform::executable_dir() / "MHForever.exe";
#else
    return platform::executable_dir() / "MHForever";
#endif
}

std::string tail_of_log(const fs::path &log, std::size_t lines) {
    std::ifstream in(log);
    std::vector<std::string> all;
    for (std::string line; std::getline(in, line);) {
        if (!line.empty()) all.push_back(line);
    }
    std::string out;
    for (std::size_t i = all.size() > lines ? all.size() - lines : 0; i < all.size(); ++i) out += all[i] + "\n";
    return out;
}

} // namespace

Json Service::Shared::record_update(const update::Release &release) {
    {
        std::lock_guard lock(update_mutex);
        update = release;
    }
    Json info = update_info_of(release);
    Json e = info;
    e["type"] = "update";
    emit(e);
    return info;
}

Service::Service(fs::path base_dir, Events events, std::function<void()> quit)
    : shared_(std::make_shared<Shared>(std::move(base_dir), std::nullopt, std::move(events), std::move(quit))) {}

Service::Service(fs::path base_dir, fs::path data_dir, Events events, std::function<void()> quit)
    : shared_(std::make_shared<Shared>(std::move(base_dir), std::move(data_dir), std::move(events), std::move(quit))) {}

Service::~Service() {
    shared_->pack_cancel.store(true);
    {
        std::lock_guard lock(shared_->helixsr_mutex);
        if (shared_->helixsr) shared_->helixsr->stop();
    }
    std::lock_guard lock(shared_->ui_mutex);
    shared_->events = nullptr;
    shared_->quit = nullptr;
}

void Service::start() {
    update::remove_old(platform::executable_dir()); // what the last update replaced, now that it is not running
    // Crash files an earlier run left (the launcher's own, or a game's while the launcher was closed): a report of them.
    if (crash_report::pending(shared_->launcher.data_dir())) {
        std::thread([s = shared_] {
            const auto report = crash_report::build_for(s->launcher, "", fs::path(), s->launcher.base_dir() / "game.log", std::nullopt, -1);
            if (!report.zip.empty()) s->emit(Shared::crashed_event(report, true));
        }).detach();
    }
    if (!shared_->launcher.state()["settings"]["checkUpdates"].as_bool()) return;
    // Any failure (offline, GitHub's rate limit) just means no update this time.
    std::thread([s = shared_] {
        std::string error;
        if (const auto release = update::check(s->launcher.data_dir() / "update", MHF_VERSION_STRING, error)) {
            s->record_update(*release);
        }
    }).detach();
}

Json Service::state() { return shared_->launcher.state(); }

Json Service::set_settings(const Json &partial) {
    shared_->launcher.set_settings(partial);
    return state();
}

Json Service::set_pseudonym(const std::string &name) {
    shared_->launcher.set_pseudonym(name);
    return state();
}

Json Service::remove_game(const std::string &id) {
    shared_->launcher.remove_game(id);
    return state();
}

Json Service::select_game(const std::string &disc_id) {
    shared_->launcher.select_game(disc_id);
    return state();
}

Json Service::set_friends(const Json &friends, const Json &blocked) {
    shared_->launcher.set_friends(friends, blocked);
    return state();
}

bool Service::set_game_friends(const Json &entries) { return shared_->launcher.write_game_friends(entries); }

std::string Service::disc_id_for(const std::string &game_id) { return shared_->launcher.disc_id_for(game_id); }

bool Service::busy() const noexcept { return shared_->busy; }

bool Service::add_game(const fs::path &iso) {
    if (shared_->busy.exchange(true)) return false;
    std::thread([s = shared_, iso] {
        const std::string name = platform::to_utf8(iso.filename());
        auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        Progress progress{[&](const char *phase, double fraction) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(60) && fraction < 1) return;
            last = now;
            Json e;
            e["type"] = "verify";
            e["phase"] = phase;
            e["progress"] = fraction;
            e["file"] = name;
            s->emit(e);
        }};
        auto result = s->launcher.add_game(iso, progress);
        Json e;
        if (result.game) {
            e["type"] = "verified";
            e["game"] = *result.game;
        } else {
            e["type"] = "verifyFailed";
            e["message"] = result.error;
        }
        s->emit(e);
        s->emit_state();
        s->busy = false;
    }).detach();
    return true;
}

static Json conflicts_to_json(const std::vector<cloud::SyncConflict> &list) {
    Json::Array arr;
    for (const auto &c : list) {
        Json item;
        item["slotKey"] = c.slot_key;
        item["localSize"] = static_cast<std::int64_t>(c.local_size);
        item["localTitle"] = c.local_sfo.title;
        item["localDetail"] = c.local_sfo.detail;
        item["remote"] = c.remote.to_json();
        arr.push_back(std::move(item));
    }
    return arr;
}

static bool start_play_impl(const std::shared_ptr<Service::Shared> &shared, const std::string &game, bool skip_cloud) {
    if (game.empty() || shared->busy.exchange(true)) return false;
    // A running game keeps going after the launcher closes; this thread then ends with it.
    std::thread([s = shared, game, skip_cloud] {
        const auto phase = [&](const char *p) {
            Json e;
            e["type"] = "launch";
            e["phase"] = p;
            s->emit(e);
        };
        const auto fail = [&](const std::string &message) {
            Json e;
            e["type"] = "launchFailed";
            e["message"] = message;
            s->emit(e);
            s->busy = false;
        };
        const cloud::CloudConfig ccfg = s->launcher.cloud_config();
        const std::string cloud_disc = s->launcher.disc_id_for(game);
        const std::string cloud_sfo = s->launcher.sfo_disc_id_for(game);
        if (ccfg.enabled && !skip_cloud && !cloud_disc.empty() && !ccfg.server_url.empty()) {
            phase("cloudSync");
            cloud::CloudClient client(ccfg);
            const cloud::SyncReport rep = client.sync_before_play(s->launcher.saves_dir(), cloud_disc, cloud_sfo);
            if (rep.offline) {
                Json e;
                e["type"] = "cloudOffline";
                e["game"] = game;
                e["message"] = rep.error.empty() ? "Could not reach the Cloud Save server." : rep.error;
                s->emit(e);
                s->busy = false;
                return;
            }
            if (rep.auth_error) return fail(rep.error);
            if (!rep.conflicts.empty()) {
                {
                    std::lock_guard lock(s->cloud_mutex);
                    s->cloud_disc = cloud_disc;
                    s->pending_conflicts = rep.conflicts;
                }
                Json e;
                e["type"] = "cloudConflict";
                e["game"] = game;
                e["conflicts"] = conflicts_to_json(rep.conflicts);
                s->emit(e);
                s->busy = false;
                return;
            }
            if (!rep.ok && !rep.error.empty()) {
                Json e;
                e["type"] = "cloudOffline";
                e["game"] = game;
                e["message"] = rep.error;
                s->emit(e);
                s->busy = false;
                return;
            }
        }
        phase("checking");
        auto plan = s->launcher.plan_launch(game);
        if (!plan.error.empty()) return fail(plan.error);
        std::this_thread::sleep_for(std::chrono::milliseconds(350)); // let the step animate
        std::string error;
        auto process = platform::Process::start(plan.program, plan.args, plan.cwd, plan.log, error);
        if (!process) return fail(error);
        phase("starting");
        const auto started = std::chrono::steady_clock::now();
        auto looked = started;
        cloud::LiveSaveWatcher cloud_watcher(ccfg, s->launcher.saves_dir(), cloud_disc, cloud_sfo, 3000,
                                             s->launcher.data_dir() / "cloud_toast.txt");
        bool running = false;
        int code = 0;
        while (true) {
            if (auto exited = process->poll()) {
                code = *exited;
                break;
            }
            // What the player changes in the game's menu (the room, the server) reaches the UI while they play: friends
            // see where they are.
            if (std::chrono::steady_clock::now() - looked > std::chrono::seconds(2)) {
                looked = std::chrono::steady_clock::now();
                std::error_code ec;
                if (fs::exists(s->launcher.controls_file(), ec)) {
                    s->launcher.import_game_controls();
                    s->emit_state();
                }
                for (const auto &[action, key] : s->launcher.take_friend_actions()) { // what the player did in the game's Online and Friends tabs
                    Json e;
                    e["type"] = "gameFriend";
                    e["action"] = action;
                    e["key"] = key;
                    s->emit(e);
                }
                cloud_watcher.poll();
            }
            if (!running && std::chrono::steady_clock::now() - started > std::chrono::milliseconds(1500)) {
                running = true;
                phase("running");
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }
        const auto seconds = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::steady_clock::now() - started).count();
        // A crash (its exit code, or the crash files it wrote) leaves a report.
        std::optional<crash_report::Report> report;
        if (code != 0 && (crash_report::is_crash_exit(code) || crash_report::pending(s->launcher.data_dir()))) {
            report = crash_report::build_for(s->launcher, game, plan.program, plan.log, code, static_cast<std::int64_t>(seconds));
            if (report->zip.empty()) report.reset();
        }
        if (code != 0 && seconds < 10) {
            Json e;
            e["type"] = "launchFailed";
            e["message"] = "The game closed right away (" + crash_report::describe_exit(code) + "). Its log is in " +
                           platform::to_utf8(plan.log) + ".\n\n" + tail_of_log(plan.log, 4);
            if (report) e["report"] = platform::to_utf8(report->zip);
            s->emit(e);
            s->busy = false;
            return;
        }
        s->launcher.import_game_controls();
        if (seconds >= 5) s->launcher.record_session(seconds);
        if (ccfg.enabled && !cloud_disc.empty() && !ccfg.server_url.empty()) {
            cloud::CloudClient client(ccfg);
            const cloud::SyncReport rep = client.sync_after_exit(s->launcher.saves_dir(), cloud_disc, cloud_sfo);
            Json ce;
            ce["type"] = "cloudSynced";
            ce["uploaded"] = rep.uploaded;
            ce["offline"] = rep.offline;
            ce["conflicts"] = static_cast<int>(rep.conflicts.size());
            ce["error"] = rep.error;
            s->emit(ce);
        }
        Json e;
        if (report) {
            e = Service::Shared::crashed_event(*report, false);
        } else {
            e["type"] = "exited";
            e["code"] = code;
        }
        e["seconds"] = static_cast<std::int64_t>(seconds);
        s->emit(e);
        s->emit_state();
        s->busy = false;
    }).detach();
    return true;
}

bool Service::play(const std::string &game, bool skip_cloud) { return start_play_impl(shared_, game, skip_cloud); }

void Service::cloud_ping(Reply done) {
    std::thread([s = shared_, done = std::move(done)] {
        const cloud::CloudConfig cfg = s->launcher.cloud_config();
        cloud::CloudClient client(cfg);
        const cloud::PingResult pr = client.ping(2500);
        Json r;
        r["ok"] = pr.ok;
        r["latencyMs"] = pr.latency_ms;
        r["error"] = pr.error;
        done(r);
    }).detach();
}

void Service::cloud_sync_now(const std::string &game, Reply done) {
    std::thread([s = shared_, game, done = std::move(done)] {
        const cloud::CloudConfig cfg = s->launcher.cloud_config();
        const std::string disc = s->launcher.disc_id_for(game);
        const std::string sfo = s->launcher.sfo_disc_id_for(game);
        Json r;
        if (!cfg.enabled || cfg.server_url.empty()) {
            r["ok"] = false;
            r["error"] = "Enable Cloud Save and enter a server URL first.";
            done(r);
            return;
        }
        if (disc.empty()) {
            r["ok"] = false;
            r["error"] = "Add a game first.";
            done(r);
            return;
        }
        cloud::CloudClient client(cfg);
        const cloud::SyncReport rep = client.sync_before_play(s->launcher.saves_dir(), disc, sfo);
        if (!rep.conflicts.empty()) {
            std::lock_guard lock(s->cloud_mutex);
            s->cloud_disc = disc;
            s->pending_conflicts = rep.conflicts;
        }
        r["ok"] = rep.ok;
        r["offline"] = rep.offline;
        r["downloaded"] = rep.downloaded;
        r["uploaded"] = rep.uploaded;
        r["conflicts"] = conflicts_to_json(rep.conflicts);
        r["error"] = rep.error;
        done(r);
    }).detach();
}

void Service::cloud_resolve(const std::string &game, const std::string &slot_key, const std::string &choice,
                            bool launch_after, Reply done) {
    std::thread([s = shared_, game, slot_key, choice, launch_after, done = std::move(done)] {
        std::string disc;
        std::optional<cloud::SyncConflict> found;
        {
            std::lock_guard lock(s->cloud_mutex);
            disc = s->cloud_disc;
            for (const auto &c : s->pending_conflicts) {
                if (c.slot_key == slot_key) {
                    found = c;
                    break;
                }
            }
        }
        Json r;
        if (!found) {
            r["ok"] = false;
            r["error"] = "Conflict no longer pending.";
            done(r);
            return;
        }
        cloud::CloudClient client(s->launcher.cloud_config());
        const auto ch = choice == "local" ? cloud::ConflictChoice::KeepLocal : cloud::ConflictChoice::KeepCloud;
        const cloud::SyncReport rep = client.resolve_conflict(s->launcher.saves_dir(), disc, *found, ch);
        r["ok"] = rep.ok;
        r["error"] = rep.error;
        r["uploaded"] = rep.uploaded;
        r["downloaded"] = rep.downloaded;
        if (rep.ok) {
            std::vector<cloud::SyncConflict> remaining;
            {
                std::lock_guard lock(s->cloud_mutex);
                for (const auto &c : s->pending_conflicts) {
                    if (c.slot_key != slot_key) remaining.push_back(c);
                }
                s->pending_conflicts = remaining;
            }
            r["remaining"] = conflicts_to_json(remaining);
            if (launch_after && remaining.empty()) start_play_impl(s, game, true);
        }
        done(r);
    }).detach();
}

Json Service::set_executable(const fs::path &file) {
    shared_->launcher.set_executable(file);
    return state();
}

Json Service::scan_saves(const std::string &game, const std::optional<fs::path> &folder) {
    Json r;
    r["picked"] = false;
    std::lock_guard lock(shared_->saves_mutex);
    shared_->pending_disc.clear();
    shared_->pending_saves.clear();
    const std::string disc = shared_->launcher.disc_id_for(game);
    if (disc.empty()) {
        r["error"] = "Add your copy of the game first.";
        return r;
    }
    if (!folder) return r;
    auto scan = shared_->launcher.scan_saves(disc, *folder);
    r["picked"] = true;
    r["note"] = scan.note;
    Json::Array found;
    for (const auto &c : scan.found) {
        Json j;
        j["folder"] = c.folder;
        j["title"] = c.title;
        j["exists"] = c.exists;
        found.push_back(j);
    }
    r["found"] = Json(found);
    shared_->pending_disc = disc;
    shared_->pending_saves = std::move(scan.found);
    return r;
}

Json Service::import_saves() {
    std::string disc;
    std::vector<Launcher::SaveCandidate> chosen;
    {
        std::lock_guard lock(shared_->saves_mutex);
        disc = std::exchange(shared_->pending_disc, {});
        chosen = std::exchange(shared_->pending_saves, {});
    }
    const auto result = shared_->launcher.import_saves(disc, chosen);
    Json r;
    r["imported"] = result.imported;
    r["backup"] = result.backup.empty() ? std::string() : platform::to_utf8(result.backup);
    r["error"] = result.error;
    return r;
}

Json Service::saves_folder(const std::optional<fs::path> &folder, bool reset) {
    Json r;
    const std::optional<fs::path> chosen = reset ? std::optional<fs::path>(fs::path()) : folder;
    r["picked"] = chosen.has_value();
    if (chosen) {
        const auto change = shared_->launcher.set_saves_folder(*chosen);
        r["copied"] = change.copied;
        r["error"] = change.error;
    }
    r["state"] = state();
    return r;
}

// "review" reviews the pack in the folder chosen (nothing changes), "use" uses the reviewed pack where it is, "copy"
// copies it into the data folder on a thread of its own (texturePackProgress events, then texturePackDone or
// texturePackFailed), "cancel" stops a copy, "on" / "off" switch the pack, "none" forgets it (deleting the copy in the
// data folder). For the copy Game settings shows.
Json Service::texture_pack(const std::string &mode, const std::optional<fs::path> &folder) {
    Shared &s = *shared_;
    Json r;
    const std::string disc = s.launcher.disc_id_for("");
    r["error"] = std::string();
    if (disc.empty() && mode != "cancel") {
        r["error"] = std::string("Add your copy of the game first.");
    } else if (mode == "on" || mode == "off") {
        s.launcher.set_texture_pack_enabled(disc, mode == "on");
    } else if (mode == "none") {
        if (!s.pack_copying) s.launcher.set_texture_pack(disc, fs::path());
    } else if (mode == "review") {
        r["picked"] = folder.has_value();
        if (folder) {
            r["review"] = s.launcher.review_texture_pack(disc, *folder);
            std::lock_guard lock(s.pack_mutex);
            s.pack_reviewed = platform::from_utf8(r["review"]["folder"].as_string());
            s.pack_disc = disc;
        }
    } else if (mode == "use") {
        std::lock_guard lock(s.pack_mutex);
        if (s.pack_reviewed.empty() || s.pack_disc != disc || !s.launcher.set_texture_pack(disc, s.pack_reviewed)) {
            r["error"] = std::string("That folder holds no usable pack.");
        }
    } else if (mode == "copy") {
        fs::path from;
        {
            std::lock_guard lock(s.pack_mutex);
            if (s.pack_disc == disc) from = s.pack_reviewed;
        }
        if (from.empty() || s.pack_copying.exchange(true)) {
            r["error"] = std::string(from.empty() ? "Choose a pack first." : "A pack is being copied already.");
        } else {
            s.pack_cancel = false;
            std::thread([sp = shared_, from, disc] {
                std::string error;
                auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
                const bool ok = sp->launcher.install_texture_pack(disc, from, [&](double share, const std::string &file) {
                    const auto now = std::chrono::steady_clock::now();
                    if (now - last >= std::chrono::milliseconds(100) || share >= 1.0) {
                        last = now;
                        Json e;
                        e["type"] = "texturePackProgress";
                        e["progress"] = share;
                        e["file"] = file;
                        sp->emit(e);
                    }
                    return !sp->pack_cancel.load();
                }, error);
                sp->pack_copying = false;
                Json e;
                e["type"] = ok ? "texturePackDone" : "texturePackFailed";
                e["message"] = error;
                sp->emit(e);
                sp->emit_state();
            }).detach();
        }
    } else if (mode == "cancel") {
        s.pack_cancel = true;
    }
    r["state"] = state();
    return r;
}

// HelixSR's FSR4 (Launcher::helixsr_script): "install" downloads the release and keeps HLX FSR 4, "cancel" stops an
// install. Installing means the player accepted the license the UI showed. Events: helixsrProgress (percent, text)
// while it runs, then helixsrDone or helixsrFailed (message).
Json Service::helixsr(const std::string &mode) {
    Shared &s = *shared_;
    Json r;
    r["error"] = std::string();
    std::lock_guard lock(s.helixsr_mutex);
    if (mode == "cancel") {
        if (s.helixsr) s.helixsr->stop(), s.helixsr_cancelled = true;
    } else if (mode == "install") {
        const fs::path script = s.launcher.helixsr_script();
        const fs::path dir = s.launcher.helixsr_dir();
        const fs::path log = dir.parent_path() / "helixsr-progress.log";
        std::error_code ec;
        fs::create_directories(dir.parent_path(), ec);
        std::string error;
        if (s.helixsr) {
            r["error"] = std::string("HelixSR is being installed already.");
        } else if (script.empty()) {
            r["error"] = std::string("This MHForever has no HelixSR installer.");
        } else {
            std::vector<std::string> a{platform::to_utf8(script), "--accept-licenses", "--dest", platform::to_utf8(dir)};
#if defined(_WIN32)
            // (Windows PowerShell, which every Windows 10 and 11 has, from the system folder)
            wchar_t windir[MAX_PATH]{};
            const UINT n = GetSystemWindowsDirectoryW(windir, MAX_PATH);
            const fs::path shell = fs::path(n > 0 && n < MAX_PATH ? windir : L"C:\\Windows") / "System32" /
                                   "WindowsPowerShell" / "v1.0" / "powershell.exe";
            a.insert(a.begin(), {"-NoLogo", "-NoProfile", "-NonInteractive", "-ExecutionPolicy", "Bypass", "-File"});
            s.helixsr = platform::Process::start(shell, a, dir.parent_path(), log, error, true);
#else
            a.insert(a.begin(), "bash");
            s.helixsr = platform::Process::start("/usr/bin/env", a, dir.parent_path(), log, error, true);
#endif
            s.helixsr_cancelled = false;
            if (!s.helixsr) r["error"] = error;
        }
        if (s.helixsr && r["error"].as_string().empty()) {
            std::thread([sp = shared_, log] {
                // The script's "@@" lines from its output, read as they come: "@@stage <percent> <text>", "@@error <text>".
                std::ifstream in;
                std::string pending, failure;
                std::optional<int> code;
                for (;;) {
                    {
                        std::lock_guard held(sp->helixsr_mutex);
                        code = sp->helixsr->poll();
                    }
                    if (!in.is_open()) in.open(log, std::ios::binary);
                    if (in.is_open()) {
                        char buf[4096];
                        for (;;) {
                            in.read(buf, sizeof buf);
                            if (in.gcount() <= 0) break;
                            pending.append(buf, static_cast<std::size_t>(in.gcount()));
                        }
                        in.clear();
                    }
                    for (std::size_t nl; (nl = pending.find('\n')) != std::string::npos; pending.erase(0, nl + 1)) {
                        const std::string line = pending.substr(0, nl);
                        if (line.starts_with("@@stage ")) {
                            Json e;
                            e["type"] = "helixsrProgress";
                            e["percent"] = std::atof(line.c_str() + 8);
                            const auto space = line.find(' ', 8);
                            e["text"] = space == std::string::npos ? std::string() : line.substr(space + 1);
                            sp->emit(e);
                        } else if (line.starts_with("@@error ")) {
                            failure = line.substr(8);
                        }
                    }
                    if (code) break;
                    std::this_thread::sleep_for(std::chrono::milliseconds(250));
                }
                bool cancelled = false;
                {
                    std::lock_guard held(sp->helixsr_mutex);
                    sp->helixsr.reset();
                    cancelled = sp->helixsr_cancelled;
                }
                std::error_code gone;
                fs::remove(log, gone);
                Json e;
                e["type"] = *code == 0 ? "helixsrDone" : "helixsrFailed";
                e["message"] = *code == 0         ? std::string()
                               : cancelled        ? std::string("Cancelled.")
                               : !failure.empty() ? failure
                                                  : "The installer stopped (exit " + std::to_string(*code) + ").";
                sp->emit(e);
                sp->emit_state();
            }).detach();
        }
    }
    r["running"] = s.helixsr.has_value();
    r["state"] = state();
    return r;
}

// Windows' CPU temperature (cpu_sensor.hpp): "install" downloads PawnIO and installs the sensor service, "uninstall"
// removes them; both ask Windows for administrator rights. Installing means the player said yes in the UI. Events:
// cpuSensorProgress (text) while it runs, then cpuSensorDone (mode) or cpuSensorFailed (message).
Json Service::cpu_sensor(const std::string &mode) {
    Shared &s = *shared_;
    Json r;
    r["error"] = std::string();
    if (mode != "install" && mode != "uninstall") {
        r["error"] = std::string("Unknown request.");
    } else if (s.cpu_sensor_running.exchange(true)) {
        r["error"] = std::string("The sensor service is being changed already.");
    } else {
        const fs::path base = s.launcher.base_dir(), downloads = s.launcher.data_dir() / "plugins" / "pawnio";
        std::thread([sp = shared_, mode, base, downloads] {
            const std::string error = mode == "install"
                                          ? cpu_sensor::install(base, downloads, downloads.parent_path(), [&](const std::string &text) {
                                                Json e;
                                                e["type"] = "cpuSensorProgress";
                                                e["text"] = text;
                                                sp->emit(e);
                                            })
                                          : cpu_sensor::uninstall(base);
            sp->cpu_sensor_running = false;
            Json e;
            e["type"] = error.empty() ? "cpuSensorDone" : "cpuSensorFailed";
            e["mode"] = mode;
            e["message"] = error;
            sp->emit(e);
            sp->emit_state();
        }).detach();
    }
    r["running"] = s.cpu_sensor_running.load();
    r["state"] = state();
    return r;
}

Json Service::fdx_data(const std::optional<fs::path> &folder) {
    Json r(Json::Object{});
    if (folder) {
        r["picked"] = true;
        const std::string disc_id = shared_->launcher.disc_id_for("");
        if (const std::string error = shared_->launcher.set_fdx_data(disc_id, *folder); !error.empty()) r["error"] = error;
    }
    r["state"] = state();
    return r;
}

Json Service::text_font(const std::string &mode, const std::optional<fs::path> &file) {
    Json r(Json::Object{});
    const std::string disc_id = shared_->launcher.disc_id_for("");
    if (mode == "choose") {
        if (file) {
            r["picked"] = true;
            if (const std::string error = shared_->launcher.set_text_font(disc_id, *file); !error.empty()) r["error"] = error;
        }
    } else if (mode == "default") {
        shared_->launcher.set_text_font(disc_id, {});
    }
    r["state"] = state();
    return r;
}

bool Service::export_identity(const fs::path &file) {
    std::ofstream out(file, std::ios::binary | std::ios::trunc);
    out << shared_->launcher.identity_backup().dump(true) << '\n';
    return static_cast<bool>(out);
}

// On a thread of its own: a slow server must not hold the window.
void Service::probe_server(const std::string &server, Reply done) {
    std::thread([server, done = std::move(done)] {
        const auto ms = server.empty() || server.size() > 253 ? std::nullopt : mhf::launcher::probe_server(server, 3000);
        done(ms ? Json(*ms) : Json(nullptr));
    }).detach();
}

Json Service::update_info() {
    std::lock_guard lock(shared_->update_mutex);
    return shared_->update ? update_info_of(*shared_->update) : Json(nullptr);
}

void Service::check_update(Reply done) {
    std::thread([s = shared_, done = std::move(done)] {
        std::string error;
        const auto release = update::check(s->launcher.data_dir() / "update", MHF_VERSION_STRING, error);
        Json result;
        if (release) {
            result["status"] = "available";
            result["update"] = s->record_update(*release);
        } else if (!error.empty()) {
            result["status"] = "error";
            result["message"] = error;
        } else {
            result["status"] = "upToDate";
            result["current"] = MHF_VERSION_STRING;
        }
        done(result);
    }).detach();
}

// Downloads the new release, checks it against the SHA-256 GitHub gives for it, puts its files in place (the replaced
// ones are kept as <name>.old until the next start) and restarts the launcher. Nothing is changed unless all of that
// works.
Json Service::install_update() {
    Json r;
    std::optional<update::Release> release;
    {
        std::lock_guard lock(shared_->update_mutex);
        release = shared_->update;
    }
    r["started"] = release.has_value() && !shared_->busy.exchange(true);
    if (!r["started"].as_bool()) return r;
    std::thread([s = shared_, release = *release] {
        const fs::path work = s->launcher.data_dir() / "update";
        auto last = std::chrono::steady_clock::now() - std::chrono::seconds(1);
        const auto phase = [&](const char *name, double progress) {
            const auto now = std::chrono::steady_clock::now();
            if (now - last < std::chrono::milliseconds(100) && progress < 1.0) return;
            last = now;
            Json e;
            e["type"] = "updateProgress";
            e["phase"] = name;
            e["progress"] = progress;
            s->emit(e);
        };
        const auto fail = [&](const std::string &message) {
            Json e;
            e["type"] = "updateFailed";
            e["message"] = message;
            s->emit(e);
            s->busy = false;
        };
        if (const std::string error = update::apply(release, work, platform::executable_dir(), phase); !error.empty()) {
            return fail(error);
        }
        Json e;
        e["type"] = "updateReady";
        e["version"] = release.version;
        s->emit(e);
        std::this_thread::sleep_for(std::chrono::milliseconds(1500)); // the UI says it restarts
        std::string error;
        if (!platform::Process::start(launcher_program(), {}, platform::executable_dir(), work / "restart.log", error)) {
            return fail("The update is installed: start MHForever again. (" + error + ")");
        }
        s->request_quit();
    }).detach();
    return r;
}

} // namespace mhf::launcher
