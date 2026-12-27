// The launcher's Settings: the profile, the
// ad hoc server, storage and updates. Each game's own settings are Game settings (phase 5).

#include "shell.hpp"

#include "rows.hpp"
#include "servers.hpp"
#include "theme.hpp"
#include "widgets.hpp"

#include <algorithm>
#include <cctype>
#include <string_view>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

constexpr int kMeasuring = -2, kNoAnswer = -1;
constexpr int kSlotHover = 0, kSlotOn = 1;

bool preset(std::string_view server) {
    return std::any_of(std::begin(kServers), std::end(kServers), [&](const Server &s) { return server == s.host; });
}

// "host" or "host:port", the native side's rule (launcher.cpp, valid_server).
bool valid_server(std::string_view text) {
    const auto colon = text.find(':');
    const std::string_view host = text.substr(0, colon);
    if (host.empty()) return false;
    for (const char c : host) {
        if (!std::isalnum(static_cast<unsigned char>(c)) && c != '.' && c != '_' && c != '-') return false;
    }
    if (colon == std::string_view::npos) return true;
    const std::string_view port = text.substr(colon + 1);
    if (port.empty() || port.size() > 5 || port[0] == '0') return false;
    int n = 0;
    for (const char c : port) {
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
        n = n * 10 + (c - '0');
    }
    return n <= 65535;
}

std::string trim(std::string_view s) {
    const auto a = s.find_first_not_of(" \t\r\n");
    if (a == std::string_view::npos) return {};
    const auto b = s.find_last_not_of(" \t\r\n");
    return std::string(s.substr(a, b - a + 1));
}

// The first `n` characters (code points) of `s`.
std::string first_chars(const std::string &s, std::size_t n) {
    std::size_t i = 0;
    for (std::size_t count = 0; i < s.size() && count < n; ++count) {
        ++i;
        while (i < s.size() && (static_cast<unsigned char>(s[i]) & 0xC0) == 0x80) ++i;
    }
    return s.substr(0, i);
}

// .server: one choice of the server list, a radio button with its ping (`ping` absent: none shown).
void choice(Ui &ui, Layout &l, int parent, std::string_view key, bool on, std::string title, std::string detail,
            std::optional<int> ping, std::function<void()> pick) {
    const int id = ui.target(key, std::move(pick), {.role = Role::Radio, .name = title, .description = detail,
                                                    .checked = static_cast<std::int8_t>(on)});
    const Ui::State s = ui.state(id);
    const float hover = ui.tween(id, kSlotHover, s.hover ? 1 : 0, 0.2, kCssEase);
    const float lit = ui.tween(id, kSlotOn, on ? 1 : 0, 0.2, kCssEase);
    Box b;
    b.axis = Axis::Row;
    b.align = Align::Center;
    b.gap = 14;
    b.padding = Insets(12, 16);
    b.target = id;
    b.paint = [hover, lit](Canvas &c, const Rect &r) {
        const Rgba base = mix(hex(0x000000, 0.25f), warm(0.05f), hover);
        c.fill(r, 14, mix(base, hex(0xf2a541, 0.08f), lit));
        c.stroke(r, 14, 1, mix(kLine, kAccent, lit));
    };
    focus_ring(b, s, 14);
    const int row = l.add(parent, std::move(b));
    Box dot;
    dot.width = dot.height = 16;
    dot.shrink = 0;
    dot.paint = [lit](Canvas &c, const Rect &r) { c.stroke(r, 8, 2 + 3 * lit, mix(kMute, kAccent, lit)); };
    l.add(row, std::move(dot));
    Box t;
    t.gap = 2;
    t.grow = 1;
    t.basis = 0;
    t.min_w = 0;
    const int tb = l.add(row, std::move(t));
    text(ui, l, tb, std::move(title), body(700, 16), kInk);
    paragraph(ui, l, tb, std::move(detail), body(400, 13), kMute, 1.36f);
    if (!ping) return;
    std::string label;
    Rgba color = kMute;
    if (*ping == kMeasuring) {
        label = "…";
    } else if (*ping == kNoAnswer) {
        label = "No answer";
    } else {
        label = std::to_string(*ping) + " ms";
        color = *ping < 120 ? kOk : *ping < 250 ? kWarn : kMute;
    }
    const int p = text(ui, l, row, std::move(label), body(700, 13), color);
    l[p].shrink = 0;
}

} // namespace

void Shell::settings(Ui &ui, Layout &l, int page) {
    // .settings: a column of the sections, at most 900 px wide.
    Box column;
    column.gap = 22;
    column.max_w = 900;
    const int parent = l.add(page, std::move(column));
    const Json &s = state_["settings"];
    const std::string server = s["adhocServer"].as_string();
    // What the page starts from each time it opens, and follows while open.
    if (settings_mounted_ != page_mounted_) {
        settings_mounted_ = page_mounted_;
        name_seen_.clear();
        checking_update_ = false;
        update_note_.reset();
        custom_open_ = !server.empty() && !preset(server);
        custom_ = preset(server) ? "" : server;
        custom_measured_.clear();
        measured_ = false;
        pings_.clear();
        cloud_url_ = s["cloudSaveUrl"].as_string();
        cloud_token_ = s["cloudSaveToken"].as_string();
        cloud_device_ = s["cloudSaveDevice"].as_string();
        cloud_status_.clear();
        cloud_busy_ = false;
        cloud_ok_ = false;
    }
    if (const std::string &p = state_["pseudonym"].as_string(); p != name_seen_) name_ = name_seen_ = p;

    rise(l,
         page_title(ui, l, parent, "Settings",
                    "These apply to MHForever and to all your games. Each game has its own video, audio and controls "
                    "under Game settings."),
         0);

    // Profile.
    {
        const int sec = section(ui, l, parent, "Profile");
        rise(l, sec, 0.18);
        const Row name = setting_row(ui, l, sec, "Name", "Shown to friends and entered when the game asks for a name.");
        const auto commit = [this] {
            const std::string clean = first_chars(trim(name_), 16);
            if (!clean.empty() && clean != state_["pseudonym"].as_string()) {
                state_ = backend_.set_pseudonym(clean);
                say("Name saved");
            } else {
                name_ = state_["pseudonym"].as_string();
            }
        };
        text_input(ui, l, name.row, "settings.name", name_, [this](std::string v) { name_ = std::move(v); }, commit,
                   {.max_length = 16, .width = 240});
        const Row code = setting_row(ui, l, sec, "Friend code", "Stored on this computer only. Back it up from the profile menu.");
        l[code_box(ui, l, code.row, "settings.copy", backend_.friend_code(), [this] { copy_code(); })].min_w = 300;
        end_section(l, sec);
    }

    // Online (experimental).
    {
        const int sec = section(ui, l, parent, "Online (experimental)");
        rise(l, sec, 0.2);
        online_section(ui, l, sec);
    }

    // Cloud Save.
    {
        const int sec = section(ui, l, parent, "Cloud Save");
        rise(l, sec, 0.22);
        cloud_section(ui, l, sec);
        end_section(l, sec);
    }

    // Storage.
    {
        const int sec = section(ui, l, parent, "Storage");
        rise(l, sec, 0.1);
        const Row copy = setting_row(ui, l, sec, "Keep a copy of my disc image",
                                     "Stores a copy of the disc image in MHForever's folder when a game is added. "
                                     "Requires about 1 GB.");
        const bool keep = s["copyImage"].as_bool();
        toggle(ui, l, copy.row, "settings.copyImage", keep, [this, keep] {
            Json partial;
            partial["copyImage"] = !keep;
            set_settings(partial);
        });
        const Row saves = setting_row(ui, l, sec, "Saves folder",
                                      "Location of your saves. Each copy of the game saves in its own folder inside it "
                                      "(for example ULUS10391\\PSP\\SAVEDATA), shown in its Game settings. Changing it "
                                      "copies your saves to the new folder; existing saves there are kept.");
        // ponytail: .path is a monospace face; Manrope until the launcher ships one.
        paragraph(ui, l, saves.label, state_["savesFolder"].as_string(), body(400, 12), kInk, 1.36f);
        const int actions = row_actions(l, saves.row);
        const auto change = [this](bool reset) {
            backend_.saves_folder(reset, [this](Json r) {
                state_ = r["state"];
                if (!r["error"].as_string().empty()) {
                    say(r["error"].as_string());
                } else if (r["picked"].as_bool()) {
                    const int copied = static_cast<int>(r["copied"].as_number(0));
                    say(copied > 0 ? "Saves folder changed, saves of " + std::to_string(copied) + " game" +
                                         (copied == 1 ? "" : "s") + " copied"
                                   : "Saves folder changed");
                }
            });
        };
        ghost_button(ui, l, actions, "settings.saves", "Change…", [change] { change(false); }, {}, GhostSize::Mid);
        if (state_["savesFolderCustom"].as_bool()) {
            ghost_button(ui, l, actions, "settings.savesDefault", "Use default", [change] { change(true); }, {},
                         GhostSize::Mid);
        }
        end_section(l, sec);
    }

    // About.
    {
        const int sec = section(ui, l, parent, "About");
        rise(l, sec, 0.3);
        std::string line;
        if (!update_.is_null()) {
            line = "Version " + update_["version"].as_string() +
                   " is ready to install. Your saves, paths and settings are kept.";
        } else {
            line = update_note_.value_or("Free software under GPL-3.0 or later. Contains no game data and requires your "
                                         "own copy of the game.");
        }
        const Row about = setting_row(ui, l, sec, "MHForever " + state_["version"].as_string(), line);
        const int actions = row_actions(l, about.row);
        if (!update_.is_null()) {
            ghost_button(ui, l, actions, "settings.update", "Update to " + update_["version"].as_string(),
                         [this] { install_update(); }, {}, GhostSize::Mid);
        } else {
            ghost_button(ui, l, actions, "settings.check", checking_update_ ? "Checking…" : "Check now", [this] {
                if (checking_update_) return;
                checking_update_ = true;
                update_note_.reset();
                backend_.check_update([this](Json r) {
                    checking_update_ = false;
                    const std::string status = r["status"].as_string();
                    if (status == "available") {
                        // The Service's update event brings the update bar and this row's Update button too.
                        update_note_ = "Version " + r["update"]["version"].as_string() + " is available.";
                    } else if (status == "upToDate") {
                        update_note_ = "MHForever " + r["current"].as_string() + " is up to date.";
                        say("MHForever is up to date");
                    } else {
                        update_note_ = r["message"].as_string();
                        say("Update check failed");
                    }
                });
            }, {.disabled = checking_update_}, GhostSize::Mid);
        }
        const Row check = setting_row(ui, l, sec, "Check for updates",
                                      "Checks GitHub for a new release at startup. No other data is sent.");
        const bool on = s["checkUpdates"].as_bool(true);
        toggle(ui, l, check.row, "settings.checkUpdates", on, [this, on] {
            Json partial;
            partial["checkUpdates"] = !on;
            set_settings(partial);
        });
        end_section(l, sec);
    }
}

// Settings > Online: Offline, one of the community servers, or another one typed in, each with how
// long it takes to connect to it from here. Measuring contacts every server, so it waits until the player is online or
// asks for it.
void Shell::online_section(Ui &ui, Layout &l, int sec) {
    const std::string server = state_["settings"]["adhocServer"].as_string();
    const bool is_preset = preset(server);
    const auto measure = [this](const std::string &host) {
        pings_[host] = kMeasuring;
        backend_.probe_server(host, [this, host](Json ms) {
            pings_[host] = ms.is_null() ? kNoAnswer : static_cast<int>(ms.as_number(0));
        });
    };
    const auto measure_all = [this, measure] {
        measured_ = true;
        for (const Server &s : kServers) measure(s.host);
    };
    if (!server.empty() && !measured_) measure_all();
    if (!server.empty() && !is_preset && custom_measured_ != server) {
        custom_measured_ = server;
        measure(server);
    } else if (server.empty() || is_preset) {
        custom_measured_.clear();
    }
    const auto ping_of = [this](const std::string &host) -> std::optional<int> {
        const auto it = pings_.find(host);
        return it != pings_.end() ? std::optional<int>(it->second) : std::nullopt;
    };
    const auto pick = [this, server](const std::string &host) {
        custom_open_ = false;
        if (host != server) {
            Json partial;
            partial["adhocServer"] = host;
            set_settings(partial);
        }
    };

    const Row head = setting_row(ui, l, sec, "Server",
                                 "The ad hoc server used for online play. Players on the same server, including PPSSPP "
                                 "users, meet in the Gathering Hall. The server can see your name and game and may list "
                                 "them on its status page. By default, your IP address is not shown to other players.");
    ghost_button(ui, l, head.row, "online.measure", measured_ ? "Measure again" : "Measure ping",
                 [measure_all, measure, server, is_preset] {
                     measure_all();
                     if (!server.empty() && !is_preset) measure(server);
                 },
                 {}, GhostSize::Mid);

    Box list;
    list.gap = 8;
    list.padding = Insets(6, 0, 18, 0);
    const int servers = l.add(sec, std::move(list));
    choice(ui, l, servers, "online.offline", server.empty() && !custom_open_, "Offline", "Nothing is contacted.",
           std::nullopt, [pick] { pick(""); });
    for (const Server &s : kServers) {
        const std::string host = s.host;
        choice(ui, l, servers, "online." + host, server == host && !custom_open_, s.name,
               std::string(s.location) + " · " + host + " · " + s.note, ping_of(host), [pick, host] { pick(host); });
    }
    choice(ui, l, servers, "online.custom", custom_open_, "Another server",
           "A server of your own or a friend's, as host or host:port.",
           !server.empty() && !is_preset ? ping_of(server).value_or(kMeasuring) : std::optional<int>(), [this, &ui] {
               if (!custom_open_) ui.focus_key("online.address");
               custom_open_ = true;
           });
    if (!custom_open_) return;

    Box custom;
    custom.gap = 6;
    custom.padding = Insets(0, 0, 0, 46);
    const int c = l.add(servers, std::move(custom));
    const auto commit = [this, server, is_preset] {
        const std::string typed = trim(custom_);
        if (typed.empty() || !valid_server(typed)) {
            custom_ = is_preset ? "" : server;
        } else if (typed != server) {
            Json partial;
            partial["adhocServer"] = typed;
            set_settings(partial);
        }
    };
    text_input(ui, l, c, "online.address", custom_,
                                 [this](std::string v) { custom_ = trim(v); }, commit,
                                 {.placeholder = "host or host:port", .width = 360, .name = "Server address"});
    const std::string typed = trim(custom_);
    if (!typed.empty() && !valid_server(typed)) {
        text(ui, l, c, "Use a host name or address, optionally followed by :port.", body(400, 13), kWarn);
    }
}

void Shell::cloud_section(Ui &ui, Layout &l, int sec) {
    const Json &s = state_["settings"];
    const bool enabled = s["cloudSaveEnabled"].as_bool(false);
    const Row toggle_row = setting_row(ui, l, sec, "Sync saves before Play",
                                       "Checks your self-hosted Cloud Save server when you press Play and uploads "
                                       "changes when the game exits. Conflicts ask which save to keep.");
    toggle(ui, l, toggle_row.row, "cloud.enabled", enabled, [this, enabled] {
        Json partial;
        partial["cloudSaveEnabled"] = !enabled;
        set_settings(partial);
    });

    const Row url_row = setting_row(ui, l, sec, "Server URL",
                                    "Address of your mhf-cloud-server (for example http://100.124.144.95:8480).");
    text_input(ui, l, url_row.row, "cloud.url", cloud_url_, [this](std::string v) { cloud_url_ = trim(v); },
               [this] {
                   Json partial;
                   partial["cloudSaveUrl"] = trim(cloud_url_);
                   set_settings(partial);
               },
               {.placeholder = "http://100.124.144.95:8480", .width = 320, .name = "Cloud Save server URL"});

    const Row tok_row = setting_row(ui, l, sec, "Access token",
                                    "Generated by mhf-cloud-server --init. Stored locally in launcher.json.");
    text_input(ui, l, tok_row.row, "cloud.token", cloud_token_, [this](std::string v) { cloud_token_ = trim(v); },
               [this] {
                   Json partial;
                   partial["cloudSaveToken"] = trim(cloud_token_);
                   set_settings(partial);
               },
               {.placeholder = "Paste server token", .width = 320, .name = "Cloud Save access token"});

    const Row dev_row = setting_row(ui, l, sec, "Device name",
                                    "Shown in conflict dialogs to identify which machine saved last.");
    text_input(ui, l, dev_row.row, "cloud.device", cloud_device_, [this](std::string v) { cloud_device_ = trim(v); },
               [this] {
                   Json partial;
                   partial["cloudSaveDevice"] = trim(cloud_device_);
                   set_settings(partial);
               },
               {.placeholder = "Auto (hostname)", .width = 240, .name = "Cloud Save device name"});

    const Row test_row = setting_row(ui, l, sec, "Connection",
                                     cloud_status_.empty() ? "Not tested yet." : cloud_status_);
    const int actions = row_actions(l, test_row.row);
    ghost_button(ui, l, actions, "cloud.test", cloud_busy_ ? "Testing…" : "Test connection", [this] {
        if (cloud_busy_) return;
        Json partial;
        partial["cloudSaveUrl"] = trim(cloud_url_);
        partial["cloudSaveToken"] = trim(cloud_token_);
        partial["cloudSaveDevice"] = trim(cloud_device_);
        set_settings(partial);
        cloud_busy_ = true;
        cloud_status_ = "Checking server…";
        backend_.cloud_ping([this](Json r) {
            cloud_busy_ = false;
            cloud_ok_ = r["ok"].as_bool(false);
            if (cloud_ok_) {
                cloud_status_ = "Connected · " + std::to_string(static_cast<int>(r["latencyMs"].as_number(0))) + " ms";
                say("Cloud Save connected");
            } else {
                cloud_status_ = r["error"].as_string("Could not connect");
            }
        });
    }, {.disabled = cloud_busy_}, GhostSize::Mid);

    if (const Json *game = selected_game()) {
        const std::string gid = (*game)["id"].as_string();
        ghost_button(ui, l, actions, "cloud.syncNow", "Sync now", [this, gid] {
            if (cloud_busy_) return;
            cloud_busy_ = true;
            cloud_status_ = "Syncing saves…";
            backend_.cloud_sync_now(gid, [this, gid](Json r) {
                cloud_busy_ = false;
                if (r["ok"].as_bool(false)) {
                    const int up = static_cast<int>(r["uploaded"].as_number(0));
                    const int down = static_cast<int>(r["downloaded"].as_number(0));
                    cloud_status_ = (up == 0 && down == 0)
                                        ? "Up to date."
                                        : "Synced (" + std::to_string(down) + " down, " + std::to_string(up) + " up).";
                    say(cloud_status_);
                } else if (!r["conflicts"].as_array().empty()) {
                    Launch l;
                    l.phase = "cloudConflict";
                    l.game = gid;
                    l.conflicts = r["conflicts"];
                    launch_.set(std::move(l));
                } else {
                    cloud_status_ = r["error"].as_string("Sync failed");
                    say(cloud_status_);
                }
            });
        }, {.disabled = cloud_busy_}, GhostSize::Mid);
    }
}

} // namespace mhf::launcher::ui
