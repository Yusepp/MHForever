// Home (launcher/ui/src/Home.tsx): the hero with the selected copy and Play, the room card and the activity card.

#include "shell.hpp"

#include "format.hpp"
#include "net/room_code.hpp"
#include "path.hpp"
#include "theme.hpp"
#include "widgets.hpp"

#include <algorithm>
#include <cmath>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

// The hero's landscape: three layers of a 1200 x 500 SVG (preserveAspectRatio xMidYMax slice), each with its parallax
// depth and scale.
struct Shape {
    Path path;
    Rgba color;
    float opacity;
};
struct Scenery {
    std::vector<Shape> shapes;
    float depth, scale;
};

const std::vector<Scenery> &scenery() {
    static const std::vector<Scenery> layers = [] {
        const auto circle = [](float cx, float cy, float r) {
            Path p;
            p.add_circle(cx, cy, r);
            return p;
        };
        std::vector<Scenery> out;
        out.push_back({{{circle(880, 150, 70), hex(0xffd9a0), 0.9f},
                        {circle(880, 150, 130), hex(0xffd9a0), 0.12f},
                        {Path::parse("M0 330 L160 210 L280 290 L420 150 L560 280 L700 190 L860 300 L1000 170 L1200 280 "
                                     "L1200 500 L0 500 Z"),
                         hex(0x3b2a3a), 0.85f}},
                       12, 1.04f});
        out.push_back({{{Path::parse("M0 390 L140 300 L250 360 L390 250 L520 350 L640 290 L780 380 L930 280 L1080 360 "
                                     "L1200 320 L1200 500 L0 500 Z"),
                         hex(0x26192a), 1.0f},
                        {Path::parse("M390 250 L420 272 L405 270 L390 262 L372 270 Z"), hex(0xf4efe6), 0.7f},
                        {Path::parse("M930 280 L955 300 L940 297 L930 290 L914 298 Z"), hex(0xf4efe6), 0.6f}},
                       26, 1.06f});
        out.push_back({{{Path::parse("M0 440 L120 400 L230 430 L360 380 L470 425 L610 395 L760 440 L900 410 L1050 445 "
                                     "L1200 415 L1200 500 L0 500 Z"),
                         hex(0x140e16), 1.0f}},
                       44, 1.08f});
        return out;
    }();
    return layers;
}

constexpr int kSlotX = 0, kSlotY = 1, kSlotLift = 2, kSlotLine = 3;

// .glass.lift.card: lifts 4 px and lightens its border under the pointer.
int lift_card(Ui &ui, Layout &l, int parent, const char *key, float gap) {
    const int id = Ui::id_of(key);
    const bool over = ui.pointer_in(id);
    const float lift = ui.tween(id, kSlotLift, over ? -4 : 0, 0.45, kSpring);
    const float line = ui.tween(id, kSlotLine, over ? 1 : 0, 0.3, kCssEase);
    Box b;
    b.padding = 24;
    b.gap = gap;
    b.track = id;
    b.dy = lift;
    b.paint = [line](Canvas &c, const Rect &r) {
        c.fill(r, 24, kGlass);
        c.stroke(r, 24, 1, mix(kLine, warm(0.18f), line));
    };
    return l.add(parent, std::move(b));
}

int eyebrow(Ui &ui, Layout &l, int parent, std::string s) {
    for (char &c : s) c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    return text(ui, l, parent, std::move(s), body(700, 13, 0.08f), kMute);
}

int card_text(Ui &ui, Layout &l, int parent, std::string s) {
    return paragraph(ui, l, parent, std::move(s), body(400, 15), kInk2, 1.55f);
}

// The buttons at the bottom of a card (margin-top: auto).
int card_buttons(Layout &l, int parent) {
    Box spring;
    spring.grow = 1;
    l.add(parent, std::move(spring));
    Box row;
    row.axis = Axis::Row;
    row.align = Align::Center;
    row.gap = 10;
    row.wrap = true;
    return l.add(parent, std::move(row));
}

std::string format_room_code(const std::string &code) {
    return code.size() == 8 ? code.substr(0, 4) + "-" + code.substr(4) : code;
}

} // namespace

void Shell::home(Ui &ui, Layout &l, int parent) {
    // rise(delay): opacity 0 and y 18 to their place in 0.6 s (the blur is not drawn).
    const auto rise = [&](int box, double delay) {
        const float t = timed(page_mounted_, 0.6, kEase, delay);
        l[box].opacity = t;
        l[box].dy = 18 * (1 - t);
    };
    const int h = l.add(parent, Box{});
    hero(ui, l, h, selected_game());
    rise(h, 0);

    Box cards;
    cards.grid_min = 280;
    cards.gap = 20;
    const int c = l.add(parent, std::move(cards));
    rise(c, 0.16);
    room_card(ui, l, c);
    activity_card(ui, l, c);
}

void Shell::hero(Ui &ui, Layout &l, int parent, const Json *game) {
    const int id = Ui::id_of("hero");
    // The layers follow the pointer (transition: transform 0.8s var(--ease)).
    const Rect was = ui.rect_of(id);
    float mx = 0, my = 0;
    if (ui.pointer_in(id) && was.w > 0) {
        mx = (ui.pointer_x() - was.x) / was.w - 0.5f;
        my = (ui.pointer_y() - was.y) / was.h - 0.5f;
    }
    hero_mx_ = ui.tween(id, kSlotX, mx, 0.8, kEase);
    hero_my_ = ui.tween(id, kSlotY, my, 0.8, kEase);

    Box hero;
    hero.justify = Justify::End;
    hero.min_h = narrow() ? 380 : 440;
    hero.shrink = 0;
    hero.padding = std::clamp(width_ * 0.04f, 24.0f, 52.0f);
    hero.clip = true;
    hero.clip_radius = 32;
    hero.track = id;
    hero.paint = [x = hero_mx_, y = hero_my_](Canvas &c, const Rect &r) {
        c.fill(r, 32, Paint::linear(180, {{hex(0x2a2230), 0}, {hex(0x4a2f2a), 0.45f}, {hex(0xb0613c), 1}}));
        c.push_clip(r, 32);
        const float k = std::max(r.w / 1200.0f, r.h / 500.0f);
        const float ox = r.x + (r.w - 1200 * k) / 2, oy = r.y + r.h - 500 * k;
        for (const Scenery &layer : scenery()) {
            c.push_transform(x * -layer.depth, y * -layer.depth * 0.45f, layer.scale, r.x + r.w / 2, r.y + r.h / 2);
            for (const Shape &s : layer.shapes) c.fill_path(s.path, ox, oy, k, s.color, s.opacity);
            c.pop_transform();
        }
        c.fill(r, 32, Paint::linear(90, {{hex(0x0b0c10, 0.85f), 0}, {hex(0x0b0c10, 0.35f), 0.55f}, {hex(0x0b0c10, 0), 1}}));
        c.pop_clip();
    };
    hero.paint_over = [](Canvas &c, const Rect &r) { c.stroke(r, 32, 1, warm(0.09f)); };
    const int hb = l.add(parent, std::move(hero));

    Box body_box;
    body_box.gap = 18;
    body_box.max_w = 640;
    const int b = l.add(hb, std::move(body_box));
    {
        const float t = timed(page_mounted_, 0.6, kEase, 0.08);
        l[b].opacity = t;
        l[b].dy = 18 * (1 - t);
    }
    const float h1 = std::clamp(width_ * 0.06f, 40.0f, 76.0f);
    const auto lead = [&](const char *s) {
        const int p = paragraph(ui, l, b, s, body(400, 17), kInk2, 1.55f);
        l[p].max_w = 500;
    };
    Box buttons;
    buttons.axis = Axis::Row;
    buttons.align = Align::Center;
    buttons.gap = 12;
    buttons.wrap = true;
    buttons.padding = Insets(6, 0, 0, 0);

    if (game != nullptr) {
        const Json &g = *game;
        Box chips;
        chips.axis = Axis::Row;
        chips.gap = 8;
        chips.wrap = true;
        const int cr = l.add(b, std::move(chips));
        if (g["verification"].as_string() == "verified") chip(ui, l, cr, "Copy verified", false, Icon::Check, kOk);
        else chip(ui, l, cr, "Unverified dump", true, Icon::Alert);
        chip(ui, l, cr, g["region"].as_string() + " · " + g["discId"].as_string() + " · v" + g["version"].as_string());
        chip(ui, l, cr, "Native · " + resolution(std::clamp(static_cast<int>(state_["settings"]["scale"].as_number(1)), 1, 10)));
        paragraph(ui, l, b, g["title"].as_string(), display(800, h1, -0.035f), kInk, 0.95f);
        lead("Your own copy, running natively on PC. No emulator.");
        const bool found = state_["executable"]["found"].as_bool(true);
        if (!found) {
            const int n = notice(l, b, Box{});
            icon(l, n, Icon::Alert, icon_default(Icon::Alert).size, kWarn);
            paragraph(ui, l, n, "Developer build: the game's decrypted executable was not found.", body(400, 14), kInk2, 1.4f);
        }
        const int row = l.add(b, std::move(buttons));
        if (found) {
            play_button(ui, l, row, "home.play", "Play", [this] { play(); }, {.icon = Icon::Play, .nav_default = true});
        } else {
            play_button(ui, l, row, "home.locate", "Locate executable", [this] { locate_executable(); },
                        {.icon = Icon::Folder, .nav_default = true});
        }
        ghost_button(ui, l, row, "home.settings", "Game settings", [this] { go(Screen::Game); },
                     {.icon = Icon::Sliders, .icon_size = 18});
    } else {
        Box start;
        start.axis = Axis::Row;
        const int sr = l.add(b, std::move(start));
        chip(ui, l, sr, "Welcome");
        paragraph(ui, l, b, "Bring your game.", display(800, h1, -0.035f), kInk, 0.95f);
        lead("Add your own copy of Freedom Unite and play it natively on PC. Nothing is downloaded and nothing leaves your "
             "computer.");
        const int row = l.add(b, std::move(buttons));
        play_button(ui, l, row, "home.add", "Add my copy", [this] { add_copy(); },
                    {.icon = Icon::Plus, .icon_size = 22, .nav_default = true});
    }
}

// Private rooms (docs/14-rooms-and-friends.md section 3): the Gathering Hall for the players who share a code, on the
// server chosen in Settings > Online.
void Shell::room_card(Ui &ui, Layout &l, int parent) {
    const int c = lift_card(ui, l, parent, "card.room", 16);
    eyebrow(ui, l, c, "Play with friends");
    const Json &settings = state_["settings"];
    const std::string server = settings["adhocServer"].as_string();
    const std::string room = settings["adhocRoom"].as_string();
    if (server.empty()) {
        card_text(ui, l, c, "Online play is off. Choose a server first; then create a room and share its code, or join a "
                            "friend's.");
        const int row = card_buttons(l, c);
        ghost_button(ui, l, row, "room.server", "Choose a server", [this] { go(Screen::Settings); }, {}, GhostSize::Mid);
    } else if (!room.empty()) {
        text(ui, l, c, format_room_code(room), display(700, 28, 0.08f), kInk);
        card_text(ui, l, c, "Your private room on " + server +
                                ". Friends who play with this code meet you in the Gathering Hall's halls; nobody else "
                                "sees them. Only MHForever players can join.");
        const int row = card_buttons(l, c);
        ghost_button(ui, l, row, "room.copy", "Copy code", [this, room] {
            backend_.copy_text(format_room_code(room));
            say("Room code copied");
        }, {}, GhostSize::Mid);
        ghost_button(ui, l, row, "room.public", "Back to public halls", [this] {
            Json partial;
            partial["adhocRoom"] = "";
            set_settings(partial);
        }, {}, GhostSize::Mid);
    } else if (joining_) {
        card_text(ui, l, c, "Type or paste the code your friend sent you.");
        const std::string code = net::normalize_room_code(typed_);
        const auto join = [this] {
            const std::string typed_code = net::normalize_room_code(typed_);
            if (typed_code.empty()) return;
            Json partial;
            partial["adhocRoom"] = typed_code;
            set_settings(partial);
            joining_ = false;
            typed_.clear();
        };
        text_input(ui, l, c, "room.code", typed_, [this](std::string v) { typed_ = std::move(v); }, [] {},
                   {.placeholder = "K7QF-29XM", .submit = join});
        const int row = card_buttons(l, c);
        ghost_button(ui, l, row, "room.join", "Join room", join, {.disabled = code.empty()}, GhostSize::Mid);
        ghost_button(ui, l, row, "room.cancel", "Cancel", [this] { joining_ = false; }, {}, GhostSize::Mid);
    } else {
        card_text(ui, l, c, "Public halls on " + server +
                                ", shared with PSP and PPSSPP players. Create a room to play only with friends.");
        const int row = card_buttons(l, c);
        ghost_button(ui, l, row, "room.create", "Create room", [this] {
            Json partial;
            partial["adhocRoom"] = backend_.new_room_code();
            set_settings(partial);
        }, {}, GhostSize::Mid);
        ghost_button(ui, l, row, "room.joinwith", "Join with code", [this, &ui] {
            joining_ = true;
            ui.focus_key("room.code"); // autoFocus
        }, {}, GhostSize::Mid);
    }
}

void Shell::activity_card(Ui &ui, Layout &l, int parent) {
    const int c = lift_card(ui, l, parent, "card.activity", 14);
    eyebrow(ui, l, c, "Activity");
    const Json &stats = state_["stats"];
    Box grid;
    grid.axis = Axis::Row;
    grid.gap = 14;
    const int g = l.add(c, std::move(grid));
    const auto stat = [&](std::string value, std::string label) {
        Box col;
        col.gap = 2;
        col.grow = 1;
        col.basis = 0;
        col.min_w = 0;
        const int s = l.add(g, std::move(col));
        text(ui, l, s, std::move(value), display(700, 28), kInk);
        text(ui, l, s, std::move(label), body(400, 13), kMute);
    };
    const auto sessions = static_cast<long long>(stats["sessions"].as_number());
    stat(hours(stats["secondsPlayed"].as_number()), "played");
    stat(std::to_string(sessions), sessions == 1 ? "session" : "sessions");
    const Json &last = stats["lastPlayed"];
    text(ui, l, c, "Last played: " + last_played(last.is_number() ? last.as_number() : -1, backend_.unix_now()),
         body(400, 13), kMute);
}

} // namespace mhf::launcher::ui
