// The Friends drawer and what it keeps from the friends network (the network itself is friends/network.hpp, run
// behind the Backend): the friend code, adding by code, requests, who is online and where,
// invites and joining, and the game's Online tab while it runs.

#include "shell.hpp"

#include "format.hpp"
#include "friends/crypto.hpp"
#include "rows.hpp"
#include "servers.hpp"
#include "theme.hpp"
#include "widgets.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

constexpr int kFriendsScope = 2;
constexpr int kScrimLayer = 25, kDrawerLayer = 30;
constexpr int kSlotA = 0, kSlotB = 1;

Box row_box(float gap, Align align = Align::Center) {
    Box b;
    b.axis = Axis::Row;
    b.align = align;
    b.gap = gap;
    return b;
}

Box column_box(float gap) {
    Box b;
    b.gap = gap;
    return b;
}

std::string initial(const std::string &name) {
    return std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(name.empty() ? '?' : name[0]))));
}

std::string countdown(double ms) {
    const auto left = static_cast<long long>(std::max(0.0, std::round(ms / 1000)));
    return std::to_string(left / 60) + ":" + (left % 60 < 10 ? "0" : "") + std::to_string(left % 60);
}

// The player's own place: the server and the private room ('' for the public halls).
struct Place {
    std::string server, room;
};

// The friend plays in the player's private room (the same code on the same server).
bool together(const Json *p, const Place &mine) {
    return p != nullptr && (*p)["playing"].as_bool() && !(*p)["room"].as_string().empty() &&
           (*p)["room"].as_string() == mine.room && (*p)["server"].as_string() == mine.server;
}

// Where a friend is: what they do, and where (a second line while they play).
struct Where {
    bool online = false;
    std::string text, place;
    bool together = false;
};
Where where(const Json *p, double now, const Place &mine) {
    if (p == nullptr || now - (*p)["seen"].as_number() > friends::kHubOfflineAfterMs) return {false, "Offline", "", false};
    if (!(*p)["playing"].as_bool()) return {true, "In the launcher", "", false};
    const std::string game = (*p)["game"].as_string();
    const std::string text = "Playing " + (game.empty() ? std::string("Freedom Unite") : game);
    const std::string server = (*p)["server"].as_string();
    if (server.empty()) return {true, text, "Offline, on their own", false};
    if (together(p, mine)) return {true, text, "In your room · " + server_name(server), true};
    return {true, text, ((*p)["room"].as_string().empty() ? "Public halls" : "Private room") + std::string(" · ") + server_name(server),
            false};
}

// One line that never grows its box: cut with an ellipsis (.f-text b), or, as a marquee (.f-text .marquee), gliding
// slowly to its end and back when it does not fit, like a sign board.
int line(Ui &ui, Layout &l, int parent, const std::string &key, std::string s, Font font, Rgba color, bool marquee) {
    Canvas *canvas = &ui.canvas();
    const LineMetrics m = canvas->metrics(font);
    const float lh = m.normal_line_height();
    const float w = canvas->measure(s, font);
    const int id = Ui::id_of(key);
    const float room = ui.rect_of(id).w;
    float offset = 0;
    if (marquee && room > 0 && w > room + 0.5f) {
        // sign-board: still for the first and last 18% of each way, linear between; 4 s plus 1 s per 18 px.
        const float shift = w - room;
        const double each = 4 + shift / 18.0;
        double p = std::fmod(ui.now(), 2 * each) / each;
        if (p > 1) p = 2 - p;
        offset = shift * std::clamp(static_cast<float>((p - 0.18) / 0.64), 0.0f, 1.0f);
        ui.keep_animating();
    }
    Box b;
    b.track = id;
    b.min_w = 0;
    b.measure = [w, lh, base = m.baseline(0, lh)](float max_w) { return Extent{std::min(w, max_w), lh, base}; };
    b.paint = [canvas, s = std::move(s), font, color, w, lh, m, offset, marquee](Canvas &, const Rect &r) {
        std::string shown = s;
        if (!marquee && w > r.w + 0.5f) {
            while (!shown.empty() && canvas->measure(shown + "…", font) > r.w) {
                shown.pop_back();
                while (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0x80) shown.pop_back();
                if (!shown.empty() && (static_cast<unsigned char>(shown.back()) & 0xC0) == 0xC0) shown.pop_back();
            }
            shown += "…";
        }
        canvas->push_clip(r);
        canvas->text(r.x - offset, m.baseline(r.y, lh), shown, font, color);
        canvas->pop_clip();
    };
    return l.add(parent, std::move(b));
}

// .f-text: a bold line over what follows.
int f_text(Layout &l, int parent) {
    Box t = column_box(3);
    t.grow = 1;
    t.basis = 0;
    t.min_w = 0;
    return l.add(parent, std::move(t));
}

// .f-card (.invite): a request or an invite at the drawer's top, coming in from 8 px above.
int f_card(Ui &ui, Layout &l, int parent, const std::string &key, bool invite) {
    const int id = Ui::id_of(key);
    Box c = column_box(12);
    c.padding = Insets(14, 16);
    c.opacity = std::clamp(ui.spring(id, kSlotA, 1, 300, 34, 0), 0.0f, 1.0f);
    c.dy = ui.spring(id, kSlotB, 0, 300, 34, -8);
    c.paint = [invite](Canvas &cv, const Rect &r) {
        cv.fill(r, 16, invite ? hex(0xf2a541, 0.1f) : warm(0.05f));
        cv.stroke(r, 16, 1, invite ? hex(0xf2a541, 0.45f) : kLine2);
    };
    return l.add(parent, std::move(c));
}

// .f-note (.on): a line of text and its button.
int f_note(Layout &l, int parent, bool on) {
    Box n = row_box(10);
    n.justify = Justify::SpaceBetween;
    n.padding = Insets(10, 12);
    n.paint = [on](Canvas &c, const Rect &r) {
        c.fill(r, 14, on ? hex(0x6fd18b, 0.08f) : black(0.3f));
        c.stroke(r, 14, 1, on ? hex(0x6fd18b, 0.4f) : kLine);
    };
    return l.add(parent, std::move(n));
}

int eyebrow(Ui &ui, Layout &l, int parent, std::string s) {
    for (char &ch : s) ch = static_cast<char>(std::toupper(static_cast<unsigned char>(ch)));
    return text(ui, l, parent, std::move(s), body(700, 13, 0.08f), kMute);
}

int hint(Ui &ui, Layout &l, int parent, std::string s) { return paragraph(ui, l, parent, std::move(s), body(400, 12.5f), kMute, 1.5f); }

int actions_row(Layout &l, int parent) {
    Box a = row_box(8);
    a.shrink = 0;
    return l.add(parent, std::move(a));
}

} // namespace

void Shell::open_friends() {
    friends_open_ = true;
    profile_open_ = false;
}

// ------------------------------------------------------------------ the model (useFriends)

// A friend's room (or their server's public halls): the game starts there.
void Shell::join(const std::string &server, const std::string &room) {
    if (selected_game() == nullptr) {
        say("Add your copy of the game first");
        return;
    }
    friends_open_ = false;
    Json partial;
    partial["adhocServer"] = server;
    partial["adhocRoom"] = room;
    set_settings(partial);
    play();
}

// ------------------------------------------------------------------ the drawer (FriendsDrawer)

void Shell::friends_drawer(Ui &ui, Layout &l, int parent) {
    const int sid = Ui::id_of("friends.scrim");
    const float shade = ui.tween(sid, kSlotA, friends_open_ ? 1 : 0, 0.3, kEaseInOut);
    // initial and exit x: 105%, the spring stiffness 300, damping 34.
    const int id = Ui::id_of("friends.drawer");
    const float out = ui.spring(id, kSlotA, friends_open_ ? 0 : 1.05f, 300, 34, 1.05f);
    if (!friends_open_ && shade <= 0 && out >= 1.04f) {
        drawer_scroll_ = 0;
        friend_menu_.clear();
        return;
    }

    Box scrim;
    scrim.absolute = true;
    scrim.left = scrim.top = scrim.right = scrim.bottom = 0;
    scrim.layer = kScrimLayer;
    scrim.blocks = friends_open_;
    scrim.opacity = shade;
    scrim.target = friends_open_ ? ui.target("friends.scrim", [this] { friends_open_ = false; }, Access{.name = "Close friends"}) : -1;
    scrim.paint = [](Canvas &c, const Rect &r) { c.fill(r, 0, hex(0x050507, 0.55f)); };
    l.add(parent, std::move(scrim));

    const float w = std::min(480.0f, width_);
    Box d = column_box(20);
    d.absolute = true;
    d.top = d.right = d.bottom = 0;
    d.width = w;
    d.padding = 28;
    d.layer = kDrawerLayer;
    d.scope = friends_open_ ? kFriendsScope : 0;
    d.blocks = true;
    d.scroll = true;
    d.track = id;
    d.dx = out * w;
    // The wheel and the pad's focus scroll the drawer (overflow-y: auto).
    const Rect area = ui.rect_of(id);
    if (ui.focused() >= 0 && ui.state(ui.focused()).focus_visible && area.h > 0) {
        const Rect f = ui.rect_of(ui.focused());
        if (f.h > 0 && f.x >= area.x && f.bottom() > area.bottom() - 28) drawer_scroll_ += f.bottom() - (area.bottom() - 28);
        else if (f.h > 0 && f.x >= area.x && f.y < area.y + 28 && f.y >= 0) drawer_scroll_ -= area.y + 28 - f.y;
    }
    drawer_scroll_ = std::clamp(drawer_scroll_, 0.0f, std::max(0.0f, ui.content_height(id) - (area.h - 56)));
    d.scroll_y = drawer_scroll_;
    d.paint = [](Canvas &c, const Rect &r) {
        // ponytail: the web drawer blurs what is under it (backdrop-filter); the Canvas has no backdrop blur, so the
        // drawer is nearly opaque instead and the page under it does not show through as sharp text.
        c.fill(r, 0, hex(0x12100e, 0.985f));
        c.fill({r.x, r.y, 1, r.h}, 0, kLine);
    };
    const int drawer = l.add(parent, std::move(d));

    Box head = row_box(0);
    head.justify = Justify::SpaceBetween;
    const int h = l.add(drawer, std::move(head));
    text(ui, l, h, "Friends", display(700, 26), kInk);
    {
        // .rail-btn, 44 px.
        const int cid = ui.target("friends.close", [this] { friends_open_ = false; }, {.name = "Close"});
        const Ui::State s = ui.state(cid);
        const float hover = ui.tween(cid, kSlotA, s.hover ? 1 : 0, 0.25, kEase);
        Box c;
        c.width = c.height = 44;
        c.shrink = 0;
        c.align = Align::Center;
        c.justify = Justify::Center;
        c.target = cid;
        c.dy = ui.tween(cid, kSlotB, s.hover ? -2 : 0, 0.35, kSpring);
        c.scale = ui.tween(cid, 2, s.active ? 0.92f : 1, 0.35, kSpring);
        c.paint = [hover](Canvas &cv, const Rect &r) {
            cv.fill(r, 16, warm(0.06f), hover);
            draw_icon(cv, Icon::Close, r.x + (r.w - 22) / 2, r.y + (r.h - 22) / 2, 22, mix(kMute, kInk, hover));
        };
        focus_ring(c, s, 16);
        l.add(h, std::move(c));
    }

    friend_cards(ui, l, drawer);
    friend_code_section(ui, l, drawer);
    add_by_code(ui, l, drawer);
    friend_list(ui, l, drawer);

    const int relay_count = static_cast<int>(state_["settings"]["friendRelays"].as_array().size());
    Box foot;
    foot.grow = 1;
    foot.justify = Justify::End; // margin-top: auto
    const int f = l.add(drawer, std::move(foot));
    hint(ui, l, f,
         (hub_.relays() > 0 ? "Connected to " + std::to_string(hub_.relays()) + " of " + std::to_string(relay_count) + " relays."
                      : std::string("Connecting to the relays…")) +
             " Friends meet through public relays: no account, and your friends never see your IP address. The relays "
             "do, and when you are online, as game servers do.");
    if (friends_open_) scrollbar(ui, l, drawer, "friends.scrollbar", drawer_scroll_, area, std::max(0.0f, ui.content_height(id) - (area.h - 56)));
}

void Shell::friend_cards(Ui &ui, Layout &l, int parent) {
    const bool playing = launch_.live && launch_.live->phase != "exited" && launch_.live->phase != "failed";
    for (const Json &i : std::vector<Json>(hub_.invites())) {
        const std::string from = i["from"].as_string(), server = i["server"].as_string(), room = i["room"].as_string();
        const std::string key = "friends.invite." + from + std::to_string(i["seen"].as_number());
        const int c = f_card(ui, l, parent, key, true);
        const int t = f_text(l, c);
        const std::string name = hub_.friend_name(from);
        line(ui, l, t, key + ".b", (name.empty() ? "A friend" : name) + " invites you", display(700, 15), kInk, false);
        line(ui, l, t, key + ".s", (room.empty() ? std::string("Public halls") : "Private room " + format_room_code(room)) + " on " + server_name(server),
             body(400, 13), kMute, false);
        const int a = actions_row(l, c);
        const auto dismiss = [this, from] { hub_.dismiss_invite(from); }; // one invite a friend
        play_button(ui, l, a, key + ".join", "Join", [this, dismiss, server, room] {
            dismiss();
            join(server, room);
        }, {.disabled = playing}, PlaySize::Row);
        ghost_button(ui, l, a, key + ".later", "Not now", dismiss, {}, GhostSize::Row);
    }
    for (const Json &r : std::vector<Json>(hub_.requests())) {
        const std::string rkey = r["key"].as_string(), name = r["name"].as_string();
        const std::string key = "friends.request." + rkey;
        const int c = f_card(ui, l, parent, key, false);
        const int t = f_text(l, c);
        line(ui, l, t, key + ".b", (name.empty() ? "Someone" : name) + " wants to be your friend", display(700, 15), kInk, false);
        text(ui, l, t, friends::format_friend_code(r["code"].as_string()), display(700, 13, 0.06f), kMute);
        const int a = actions_row(l, c);
        play_button(ui, l, a, key + ".accept", "Accept", [this, rkey] { hub_.accept_request(rkey); }, {}, PlaySize::Row);
        ghost_button(ui, l, a, key + ".decline", "Decline", [this, rkey] { hub_.decline_request(rkey); }, {}, GhostSize::Row);
        ghost_button(ui, l, a, key + ".block", "Block", [this, rkey] { hub_.block_request(rkey); }, {}, GhostSize::Row, true);
    }
}

void Shell::friend_code_section(Ui &ui, Layout &l, int parent) {
    const int s = l.add(parent, column_box(8));
    eyebrow(ui, l, s, "Your friend code");
    const std::string code = backend_.friend_code();
    code_box(ui, l, s, "friends.copy", code.empty() ? "…" : code, [this, code] {
        backend_.copy_text(code);
        say("Friend code copied");
    }, true);
    if (hub_.add_until() != 0) {
        const int n = f_note(l, s, true);
        Box words = row_box(0, Align::Baseline);
        words.wrap = true;
        words.shrink = 1;
        words.min_w = 0;
        const int wb = l.add(n, std::move(words));
        text(ui, l, wb, "Friends can add you with your code for ", body(400, 13), kInk2, 13 * 1.45f);
        text(ui, l, wb, countdown(hub_.add_until() - hub_.now_ms()), body(700, 13), kInk2, 13 * 1.45f);
        text(ui, l, wb, ".", body(400, 13), kInk2, 13 * 1.45f);
        ghost_button(ui, l, n, "friends.stop", "Stop", [this] { hub_.set_add_window(false); }, {}, GhostSize::Row);
    } else {
        ghost_button(ui, l, s, "friends.open", "Let friends add me", [this] { hub_.set_add_window(true); },
                     {.disabled = !hub_.ready()}, GhostSize::Mid);
    }
}

void Shell::add_by_code(Ui &ui, Layout &l, int parent) {
    const int s = l.add(parent, column_box(8));
    eyebrow(ui, l, s, "Add by code");
    const std::string valid = friends::friend_code(add_typed_);
    const bool own = !valid.empty() && friends::format_friend_code(valid) == backend_.friend_code();
    const auto submit = [this] {
        const std::string code = friends::friend_code(add_typed_);
        if (code.empty() || friends::format_friend_code(code) == backend_.friend_code()) return;
        hub_.add_friend(code);
        add_typed_.clear();
    };
    const int form = l.add(s, row_box(8));
    text_input(ui, l, form, "friends.code", add_typed_, [this](std::string v) { add_typed_ = std::move(v); }, {},
               {.placeholder = "XXXX-XXXX-XXXX-XXXX", .max_length = 24, .grow = 1, .submit = submit, .name = "Friend code"});
    play_button(ui, l, form, "friends.add", "Add", submit, {.disabled = valid.empty() || own}, PlaySize::Small);
    hint(ui, l, s, own ? "That is your own code." : "Your friend presses \"Let friends add me\" first, then you add their code.");
    for (const friends::Hub::Search &search : std::vector<friends::Hub::Search>(hub_.searches())) {
        const int n = f_note(l, s, false);
        Box words = row_box(0, Align::Baseline);
        words.wrap = true;
        words.shrink = 1;
        words.min_w = 0;
        const int wb = l.add(n, std::move(words));
        text(ui, l, wb, friends::format_friend_code(search.code), display(700, 13, 0.06f), kInk2, 13 * 1.45f);
        paragraph(ui, l, wb,
                  " · " + std::string(search.state == "searching" ? "Looking for them…"
                                      : search.state == "sent"    ? "Request sent, waiting for them to accept"
                                                                  : "Not found: ask them to press \"Let friends add me\""),
                  body(400, 13), kInk2, 1.45f);
        ghost_button(ui, l, n, "friends.search." + search.code, search.state == "searching" ? "Cancel" : "OK",
                     [this, code = search.code] { hub_.cancel_search(code); }, {}, GhostSize::Row);
    }
}

void Shell::friend_list(Ui &ui, Layout &l, int parent) {
    const int s = l.add(parent, column_box(10));
    const Json::Array &friends = state_["friends"].as_array();
    eyebrow(ui, l, s, friends.empty() ? "Friends" : "Friends · " + std::to_string(friends.size()));
    if (friends.empty()) {
        Box e = column_box(12);
        e.align = Align::Center;
        e.padding = Insets(28, 18);
        // ponytail: the border is dashed in the web UI; the Canvas has no dashes, so it is solid and fainter.
        e.paint = [](Canvas &c, const Rect &r) { c.stroke(r, 20, 1, warm(0.08f)); };
        const int eb = l.add(s, std::move(e));
        icon(l, eb, Icon::Friends, 34, kAccent);
        text(ui, l, eb, "No friends yet", display(700, 17), kInk, 0, TextAlign::Center);
        paragraph(ui, l, eb,
                  "Add a friend by their code. You see when they play and where, and you can join them or invite them to "
                  "your room.",
                  body(400, 14), kMute, 1.55f, TextAlign::Center);
        return;
    }
    // Online first, then by name.
    std::vector<const Json *> sorted;
    for (const Json &f : friends) sorted.push_back(&f);
    std::stable_sort(sorted.begin(), sorted.end(), [this](const Json *a, const Json *b) {
        const bool oa = hub_.friend_online((*a)["key"].as_string()), ob = hub_.friend_online((*b)["key"].as_string());
        if (oa != ob) return oa;
        return (*a)["name"].as_string() < (*b)["name"].as_string();
    });
    for (const Json *f : sorted) friend_row(ui, l, s, *f);
}

void Shell::friend_row(Ui &ui, Layout &l, int parent, const Json &f) {
    const bool playing = launch_.live && launch_.live->phase != "exited" && launch_.live->phase != "failed";
    const std::string fkey = f["key"].as_string(), name = f["name"].as_string();
    const std::string key = "friends.row." + fkey;
    const Json &settings = state_["settings"];
    const std::string server = settings["adhocServer"].as_string();
    const Json *p = hub_.presence(fkey);
    const Where w = where(p, hub_.now_ms(), {server, server.empty() ? "" : settings["adhocRoom"].as_string()});
    const bool can_join = w.online && p != nullptr && (*p)["playing"].as_bool() && !(*p)["server"].as_string().empty() && !w.together;

    Box r = row_box(12);
    r.padding = Insets(10, 12);
    r.paint = [together = w.together](Canvas &c, const Rect &rr) {
        c.fill(rr, 16, together ? hex(0x6fd18b, 0.06f) : warm(0.03f));
        c.stroke(rr, 16, 1, together ? hex(0x6fd18b, 0.45f) : kLine);
    };
    const int row = l.add(parent, std::move(r));
    avatar(ui, l, row, initial(name), w.online);
    const int t = f_text(l, row);
    line(ui, l, t, key + ".b", name.empty() ? "Friend" : name, display(700, 15), kInk, false);
    line(ui, l, t, key + ".w", w.text, body(400, 13), w.online ? kOk : kMute, true);
    if (!w.place.empty()) line(ui, l, t, key + ".p", w.place, body(400, 13), w.together ? kOk : kInk2, true);

    const int a = actions_row(l, row);
    if (friend_menu_ == fkey) {
        ghost_button(ui, l, a, key + ".remove", "Remove", [this, fkey] {
            hub_.remove_friend(fkey);
            friend_menu_.clear();
        }, {}, GhostSize::Row, true);
        ghost_button(ui, l, a, key + ".keep", "Keep", [this] { friend_menu_.clear(); }, {}, GhostSize::Row);
        return;
    }
    if (can_join) {
        play_button(ui, l, a, key + ".join", "Join", [this, s = (*p)["server"].as_string(), rm = (*p)["room"].as_string()] {
            join(s, rm);
        }, {.disabled = playing}, PlaySize::Row);
    }
    if (w.online && !server.empty() && !w.together) {
        ghost_button(ui, l, a, key + ".invite", "Invite", [this, fkey] { hub_.invite(fkey); }, {}, GhostSize::Row);
    }
    ghost_button(ui, l, a, key + ".more", "···", [this, fkey] { friend_menu_ = fkey; }, {.name = "More for " + name},
                 GhostSize::More);
}

} // namespace mhf::launcher::ui
