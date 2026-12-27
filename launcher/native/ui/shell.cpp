#include "shell.hpp"

#include "format.hpp"
#include "platform.hpp"
#include "rows.hpp"
#include "theme.hpp"
#include "widgets.hpp"

#include <algorithm>
#include <cmath>
#include <memory>
#include <utility>

namespace mhf::launcher::ui {

using namespace theme;

namespace {

// Navigation scopes (data-nav-scope): the topmost one present takes the pad.
constexpr int kMenuScope = 1, kVerifyScope = 3, kLaunchScope = 4, kUpdateScope = 5; // 2: the Friends drawer
// Layers (z-index).
constexpr int kMenuLayer = 40, kOverlayLayer = 50, kToastLayer = 60;
// Transition slots of the frame's own ids.
constexpr int kSlotA = 0, kSlotB = 1, kSlotC = 2, kSlotD = 3;
// motion's spring for the frame (stiffness 420, damping 32).
constexpr float kStiffness = 420, kDamping = 32;

const char *title_of(Screen s) {
    switch (s) {
    case Screen::Home: return "Home";
    case Screen::Library: return "Library";
    case Screen::Settings: return "Settings";
    case Screen::Game: return "Game settings";
    }
    return "";
}

std::string verify_label(const std::string &phase, float progress) {
    const std::string percent = std::to_string(static_cast<int>(std::lround(progress * 100))) + "%";
    if (phase == "reading") return "Reading the disc";
    if (phase == "preparing") return "Preparing the game from your disc";
    if (phase == "copying") return "Copying the disc image · " + percent;
    return "Comparing with known good dumps · " + percent;
}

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

// .overlay h2
int overlay_title(Ui &ui, Layout &l, int parent, std::string s) {
    return text(ui, l, parent, std::move(s), display(800, 30, -0.02f), kInk, 0, TextAlign::Center);
}

// .overlay p.muted, up to `max_width` wide.
int overlay_line(Ui &ui, Layout &l, int parent, std::string s, float max_width) {
    const int p = paragraph(ui, l, parent, std::move(s), body(400, 16), kMute, 1.55f, TextAlign::Center);
    l[p].max_w = max_width;
    return p;
}

} // namespace

Shell::Shell(Backend &backend) : backend_(backend), state_(backend.state()), update_(backend.update_info()) {}

void Shell::set_logo(std::vector<std::uint32_t> pixels, int width, int height) {
    logo_ = std::move(pixels);
    logo_w_ = width;
    logo_h_ = height;
}

float Shell::timed(double since, double duration, const CubicBezier &curve, double delay) const {
    const double t = (now_ - since - delay) / duration;
    if (t < 1.0 && ui_ != nullptr) ui_->keep_animating();
    return curve(static_cast<float>(std::clamp(t, 0.0, 1.0)));
}

void Shell::rise(Layout &l, int box, double delay) const {
    const float t = timed(page_mounted_, 0.6, kEase, delay);
    l[box].opacity = t;
    l[box].dy = 18 * (1 - t);
}

const Json *Shell::selected_game() const {
    const Json &games = state_["games"];
    if (!games.is_array()) return nullptr;
    const std::string selected = state_["selectedDisc"].as_string();
    const Json *first = nullptr;
    for (const Json &g : games.as_array()) {
        if (!g["supported"].as_bool()) continue;
        if (g["discId"].as_string() == selected) return &g;
        if (first == nullptr) first = &g;
    }
    return first;
}

// ------------------------------------------------------------------ state

void Shell::event(const Json &e) {
    const std::string type = e["type"].as_string();
    if (type == "state") {
        state_ = e["state"];
    } else if (type == "verify") {
        Verify v;
        v.phase = e["phase"].as_string();
        v.progress = static_cast<float>(e["progress"].as_number());
        v.file = e["file"].as_string();
        verify_.set(std::move(v));
    } else if (type == "verified" || type == "verifyFailed") {
        Verify v;
        v.file = verify_.live ? verify_.live->file : "";
        v.phase = type == "verified" ? "done" : "failed";
        v.progress = type == "verified" ? 1.0f : 0.0f;
        v.game = e["game"];
        v.message = e["message"].as_string();
        verify_.set(std::move(v));
    } else if (type == "launch") {
        Launch l;
        l.phase = e["phase"].as_string();
        l.started = l.phase == "running" || !launch_.live ? now_ : launch_.live->started;
        launch_.set(std::move(l));
    } else if (type == "cloudConflict") {
        Launch l;
        l.phase = "cloudConflict";
        l.game = e["game"].as_string();
        l.conflicts = e["conflicts"];
        launch_.set(std::move(l));
    } else if (type == "cloudOffline") {
        Launch l;
        l.phase = "cloudOffline";
        l.game = e["game"].as_string();
        l.message = e["message"].as_string();
        launch_.set(std::move(l));
    } else if (type == "cloudSynced") {
        const int up = static_cast<int>(e["uploaded"].as_number(0));
        const int conflicts = static_cast<int>(e["conflicts"].as_number(0));
        if (conflicts > 0) say("Cloud Save conflict — open Settings to resolve");
        else if (e["offline"].as_bool(false)) say("Cloud Save offline — changes saved locally");
        else if (up > 0) say("Cloud Save uploaded");
    } else if (type == "exited") {
        if (launch_.live) {
            Launch l = *launch_.live;
            l.phase = "exited";
            l.seconds = e["seconds"].as_number();
            launch_.set(std::move(l));
            launch_closes_at_ = now_ + 2.6;
        }
    } else if (type == "crashed") {
        Launch l;
        l.phase = "crashed";
        l.started = launch_.live ? launch_.live->started : now_;
        l.seconds = e["seconds"].as_number();
        l.report = e["report"].as_string();
        l.what = e["what"].as_string();
        l.earlier = e["earlier"].as_bool();
        launch_.set(std::move(l));
        launch_closes_at_ = -1;
    } else if (type == "launchFailed") {
        Launch l;
        l.phase = "failed";
        l.started = launch_.live ? launch_.live->started : now_;
        l.message = e["message"].as_string();
        l.report = e["report"].as_string();
        launch_.set(std::move(l));
    } else if (type == "update") {
        Json u;
        u["version"] = e["version"];
        u["page"] = e["page"];
        u["size"] = e["size"];
        update_ = std::move(u);
    } else if (type == "updateProgress") {
        updating_.set(Updating{e["phase"].as_string(), static_cast<float>(e["progress"].as_number()), ""});
    } else if (type == "updateReady") {
        updating_.set(Updating{"ready", 1.0f, ""});
    } else if (type == "updateFailed") {
        updating_.set(Updating{"failed", 0.0f, e["message"].as_string()});
    } else if (type == "helixsrProgress") {
        helixsr_ = Progress{static_cast<float>(e["percent"].as_number() / 100), e["text"].as_string()};
    } else if (type == "helixsrDone" || type == "helixsrFailed") {
        helixsr_.reset();
        say(type == "helixsrDone" ? "HelixSR installed" : e["message"].as_string());
    } else if (type == "texturePackProgress") {
        pack_copy_ = Progress{static_cast<float>(e["progress"].as_number()), e["file"].as_string()};
    } else if (type == "texturePackDone") {
        pack_copy_.reset();
        pack_review_ = nullptr;
        say("Texture pack copied and enabled");
    } else if (type == "texturePackFailed") {
        pack_copy_.reset();
        if (e["message"].as_string() != "Cancelled") say(e["message"].as_string());
    } else if (type == "cpuSensorProgress") {
        sensor_busy_ = e["text"].as_string();
    } else if (type == "cpuSensorDone") {
        sensor_busy_.reset();
        if (e["mode"].as_string() == "install") {
            set_setting("perfOverlayKernelMetrics", true);
            say("CPU temperature sensor installed");
        } else {
            say("Sensor service and PawnIO removed");
        }
    } else if (type == "friends") {
        hub_.event(e["event"]);
    } else if (type == "gameFriend") {
        // The game's Online and Friends tabs (Launcher::take_friend_actions).
        hub_.game_action(e["action"].as_string(), e["key"].as_string());
    } else if (type == "cpuSensorFailed") {
        sensor_busy_.reset();
        if (e["message"].as_string() != "Cancelled.") say(e["message"].as_string());
    }
}

void Shell::say(std::string text) {
    toast_.text = std::move(text);
    ++toast_.serial;
    toast_.until = now_ + 2.4;
    toast_.leaving = false;
}

void Shell::go(Screen screen) {
    screen_ = screen;
    profile_open_ = false;
}

void Shell::start_at(Screen screen, GameTab tab) {
    go(screen);
    page_.shown = page_.target = static_cast<int>(screen);
    game_tab_ = first_tab_ = tab;
}

void Shell::back() {
    if (verify_.live && (verify_.live->phase == "done" || verify_.live->phase == "failed")) verify_.set(std::nullopt);
    else if (launch_.live && (launch_.live->phase == "failed" || launch_.live->phase == "exited" ||
                              launch_.live->phase == "crashed" || launch_.live->phase == "cloudConflict" ||
                              launch_.live->phase == "cloudOffline"))
        launch_.set(std::nullopt);
    else if (profile_open_) profile_open_ = false;
    else if (friends_open_) friends_open_ = false;
    else if (joining_ && screen_ == Screen::Home) joining_ = false; // the room code field's Escape
    else if (screen_ != Screen::Home) screen_ = Screen::Home;
}

void Shell::set_settings(const Json &partial) {
    // Shown at once, then what the launcher kept.
    for (const auto &[key, value] : partial.as_object()) state_["settings"][key] = value;
    state_ = backend_.set_settings(partial);
}

void Shell::set_setting(const std::string &key, Json value) {
    Json partial;
    partial[key] = std::move(value);
    set_settings(partial);
}

void Shell::add_copy() {
    profile_open_ = false;
    backend_.add_game();
}

void Shell::locate_executable() {
    backend_.pick_executable([this](Json state) {
        state_ = std::move(state);
        if (state_["executable"]["found"].as_bool()) say("Executable found");
    });
}

void Shell::play() {
    const Json *game = selected_game();
    if (game == nullptr) return;
    Launch checking;
    checking.phase = "checking";
    checking.started = now_;
    launch_.set(checking);
    const std::string id = (*game)["id"].as_string();
    if (!backend_.play(id)) {
        Launch busy;
        busy.phase = "failed";
        busy.started = now_;
        busy.message = "A game or a copy being added is already running.";
        launch_.set(std::move(busy));
    }
}

void Shell::install_update() {
    updating_.set(Updating{"downloading", 0, ""});
    if (!backend_.install_update()["started"].as_bool()) {
        updating_.set(Updating{"failed", 0,
                               "The update cannot start while a game is running or a copy is being added."});
    }
}

void Shell::copy_code() {
    backend_.copy_text(backend_.friend_code());
    say("Friend code copied");
}

// ------------------------------------------------------------------ the frame

void Shell::build(Ui &ui, Layout &l, int root) {
    ui_ = &ui;
    ui.capture({}); // Game settings > Controls sets it again while it records
    now_ = ui.now();
    width_ = l[root].width;
    height_ = l[root].height;
    if (launch_closes_at_ >= 0 && now_ >= launch_closes_at_) {
        launch_closes_at_ = -1;
        if (launch_.live && launch_.live->phase == "exited") launch_.set(std::nullopt);
    }
    if (toast_.serial > 0 && !toast_.leaving && now_ >= toast_.until) toast_.leaving = true;
    ui.on_back([this] { back(); });
    hub_.frame(launch_.live && (launch_.live->phase == "starting" || launch_.live->phase == "running"), selected_game());

    Box app = row_box(0, Align::Stretch);
    app.grow = 1;
    const int frame = l.add(root, app);
    rail(ui, l, frame);

    // .main: the scrolling column of the top bar, the update bar and the page.
    const float pad = std::clamp(width_ * 0.032f, 20.0f, 44.0f);
    Box main = column_box(26);
    main.grow = 1;
    main.basis = 0;
    main.min_w = 0;
    main.padding = pad;
    main.scroll = true;
    main.track = Ui::id_of("main");
    const int body_box = l.add(frame, std::move(main));
    // The wheel scrolls the page unless an overlay is over it; the pad's focus brings what it lands on into view.
    const float wheel = ui.take_wheel();
    const Rect area = ui.rect_of(Ui::id_of("main"));
    const float most = std::max(0.0f, ui.content_height(Ui::id_of("main")) - (area.h - 2 * pad));
    if (friends_open_) drawer_scroll_ += wheel;
    else if (!verify_.shown && !launch_.shown && !updating_.shown && ui.pointer_in(Ui::id_of("main"))) scroll_ += wheel;
    if (!friends_open_ && ui.focused() >= 0 && ui.state(ui.focused()).focus_visible && area.h > 0) {
        const Rect f = ui.rect_of(ui.focused());
        if (f.h > 0 && f.bottom() > area.bottom() - pad) scroll_ += f.bottom() - (area.bottom() - pad);
        else if (f.h > 0 && f.y < area.y + pad && f.y >= 0) scroll_ -= area.y + pad - f.y;
    }
    scroll_ = std::clamp(scroll_, 0.0f, most);
    l[body_box].scroll_y = scroll_;

    top_bar(ui, l, body_box);
    update_bar(ui, l, body_box);
    page(ui, l, body_box);
    if (!friends_open_) scrollbar(ui, l, body_box, "main.scrollbar", scroll_, area, most);

    friends_drawer(ui, l, frame);
    overlays(ui, l, frame);
    toast_layer(ui, l, frame);
    if (ui.pad_used()) pad_hint(ui, l, frame);
    ui_ = nullptr;
}

void Shell::rail(Ui &ui, Layout &l, int parent) {
    struct Item {
        const char *key;
        Icon icon;
        const char *label;
        Screen screen;
        bool friends;
    };
    static constexpr Item kItems[] = {
        {"rail.home", Icon::Home, "Home", Screen::Home, false},
        {"rail.library", Icon::Library, "Library", Screen::Library, false},
        {"rail.friends", Icon::Friends, "Friends", Screen::Home, true},
        {"rail.settings", Icon::Sliders, "Settings", Screen::Settings, false},
    };
    // The accent pill springs to the active button (motion's layoutId); "Game settings" has none. It is drawn where the
    // button is this frame, offset by how far the spring still has to go from where it was.
    const char *active = nullptr;
    for (const Item &it : kItems)
        if (friends_open_ ? it.friends : !it.friends && it.screen == screen_) active = it.key;
    const Rect at = active != nullptr ? ui.rect_of(Ui::id_of(active)) : Rect{};
    const float lag = at.w > 0 ? ui.spring(Ui::id_of("rail.pill"), kSlotA, at.y, kStiffness, kDamping, at.y) - at.y : 0.0f;
    auto pill_box = std::make_shared<int>(-1); // the active button's box, known once it is added

    Box rail = column_box(10);
    rail.align = Align::Center;
    rail.padding = Insets(24, 0);
    rail.width = narrow() ? 72 : 88;
    rail.shrink = 0;
    rail.paint = [&l, pill_box, lag](Canvas &c, const Rect &r) {
        c.fill(r, 0, hex(0x0a0a0c, 0.45f));
        c.fill({r.right() - 1, r.y, 1, r.h}, 0, warm(0.07f));
        if (*pill_box < 0) return;
        const Rect p = l[*pill_box].rect.moved(0, lag);
        c.shadow(p, 16, {0, 10, 30, -8, kAccent});
        c.fill(p, 16, kAccent);
    };
    const int r = l.add(parent, std::move(rail));

    Box logo;
    logo.width = logo.height = 46;
    logo.shrink = 0;
    logo.paint = [this](Canvas &c, const Rect &rr) {
        c.shadow(rr, 15, {0, 10, 30, -12, kAccent});
        if (logo_.empty()) return c.fill(rr, 15, Paint::linear(145, {{kAccent, 0}, {kAccent2, 1}}));
        c.push_clip(rr, 15);
        c.image(rr, logo_.data(), logo_w_, logo_h_);
        c.pop_clip();
    };
    l.add(r, std::move(logo));
    Box gap;
    gap.height = 8; // the logo's margin-bottom: 18px, with the rail's gap
    l.add(r, std::move(gap));

    for (const Item &it : kItems) {
        const bool on = active == it.key;
        const int button = rail_button(ui, l, r, it.key, it.icon, it.label, on,
                                       it.friends ? Action([this] { open_friends(); })
                                                  : Action([this, s = it.screen] { go(s); }),
                                       0, false);
        if (on) *pill_box = button;
    }
}

void Shell::top_bar(Ui &ui, Layout &l, int parent) {
    Box bar = row_box(16);
    bar.justify = Justify::SpaceBetween;
    bar.wrap = true;
    bar.shrink = 0;
    const int b = l.add(parent, std::move(bar));

    // .brand, with the screen's title changing places (AnimatePresence mode="wait", y 6 in and -6 out, 0.2 s).
    const int brand = l.add(b, row_box(14, Align::Baseline));
    text(ui, l, brand, "MHForever", display(800, 22, -0.01f), kInk);
    title_.target = static_cast<int>(screen_);
    float opacity = 1, dy = 0;
    if (title_.target != title_.shown && title_.leaving_since < 0) title_.leaving_since = now_;
    if (title_.leaving_since >= 0) {
        const float t = timed(title_.leaving_since, 0.2, kEaseInOut);
        opacity = 1 - t;
        dy = -6 * t;
        if (t >= 1) {
            title_.shown = title_.target;
            title_.leaving_since = -1;
            title_.entered = now_;
            opacity = 0;
            dy = 6;
        }
    } else {
        const float t = timed(title_.entered, 0.2, kEaseInOut);
        opacity = t;
        dy = 6 * (1 - t);
    }
    if (!narrow()) {
        const int title = text(ui, l, brand, title_of(static_cast<Screen>(title_.shown)), body(600, 14), kMute);
        l[title].opacity = opacity;
        l[title].dy = dy;
    }

    const int actions = l.add(b, row_box(10));
    const int fb = ghost_button(ui, l, actions, "top.friends", "Friends", [this] { open_friends(); },
                                {.icon = Icon::Friends, .icon_size = 18}, GhostSize::Top);
    // .friends-btn .badge: what waits for the player (.hot), else who is online (.live).
    const std::size_t waiting = hub_.requests().size() + hub_.invites().size();
    int online = 0;
    for (const Json &f : state_["friends"].as_array()) online += hub_.friend_online(f["key"].as_string()) ? 1 : 0;
    if (waiting > 0 || online > 0) {
        const bool hot = waiting > 0;
        Box badge = row_box(6);
        badge.height = 24;
        badge.padding = Insets(0, 9);
        badge.shrink = 0;
        badge.paint = [hot](Canvas &c, const Rect &r) { c.fill(r, r.h / 2, hot ? kAccent : hex(0x6fd18b, 0.16f)); };
        const int bb = l.add(fb, std::move(badge));
        text(ui, l, bb, hot ? std::to_string(waiting) : std::to_string(online) + " online", body(800, 11, hot ? 0.06f : 0),
             hot ? kOnAccent : kOk);
    }

    // .profile and its menu.
    Box holder;
    holder.shrink = 0;
    const int h = l.add(actions, std::move(holder));
    const int id = ui.target("profile", [this] { profile_open_ = !profile_open_; }, {.name = "Your profile"});
    const Ui::State s = ui.state(id);
    const float hover = ui.tween(id, kSlotA, s.hover ? 1 : 0, 0.25, kCssEase);
    const float open = ui.tween(id, kSlotB, profile_open_ ? 1 : 0, 0.25, kCssEase);
    const float lift = ui.tween(id, kSlotC, s.hover ? -2 : 0, 0.4, kSpring);
    const float press = ui.tween(id, kSlotD, s.active ? 0.97f : 1, 0.4, kSpring);
    const float turn = ui.tween(id, 4, profile_open_ ? 180 : 0, 0.4, kSpring);
    Box p = row_box(12);
    p.height = 52;
    p.padding = Insets(0, 14, 0, 6);
    p.target = id;
    p.dy = lift;
    p.scale = press;
    p.paint = [hover, open](Canvas &c, const Rect &r) {
        c.fill(r, 16, mix(mix(warm(0.04f), warm(0.09f), hover), hex(0xf2a541, 0.08f), open));
        c.stroke(r, 16, 1, mix(mix(kLine, kLine2, hover), kAccent, open));
    };
    focus_ring(p, s, 16);
    const int pb = l.add(h, std::move(p));
    const std::string name = state_["pseudonym"].as_string();
    const std::string initial = name.empty() ? "" : std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(name[0]))));
    avatar(ui, l, pb, initial, true);
    if (!narrow()) {
        Box n = column_box(1);
        n.align = Align::Start;
        const int nb = l.add(pb, std::move(n));
        text(ui, l, nb, name, body(700, 15), kInk);
        text(ui, l, nb, "Online", body(600, 12), kOk);
    }
    Box chev;
    chev.width = chev.height = icon_default(Icon::Chevron).size;
    chev.shrink = 0;
    chev.paint = [turn](Canvas &c, const Rect &r) {
        draw_icon(c, Icon::Chevron, r.x, r.y, r.w, kMute, -1, 1, turn);
    };
    l.add(pb, std::move(chev));
    profile_menu(ui, l, h);
}

void Shell::profile_menu(Ui &ui, Layout &l, int parent) {
    const int id = Ui::id_of("pmenu");
    // initial {opacity 0, y -8, scale .96}, exit {opacity 0, y -6, scale .97}, the frame's spring.
    const float opacity = std::clamp(ui.spring(id, kSlotA, profile_open_ ? 1 : 0, kStiffness, kDamping, 0), 0.0f, 1.0f);
    const float y = ui.spring(id, kSlotB, profile_open_ ? 0 : -6, kStiffness, kDamping, -8);
    const float scale = ui.spring(id, kSlotC, profile_open_ ? 1 : 0.97f, kStiffness, kDamping, 0.96f);
    if (!profile_open_ && opacity < 0.01f) return;
    const Rect was = ui.rect_of(id);

    Box m = column_box(14);
    m.absolute = true;
    m.right = 0;
    m.top = 52 + 10;
    m.width = std::min(372.0f, width_ - 32);
    m.padding = 20;
    m.layer = kMenuLayer;
    m.scope = kMenuScope;
    m.track = id;
    m.blocks = true;
    m.opacity = opacity;
    m.scale = scale;
    // transform-origin: top right (the box scales about its centre here).
    m.dx = m.width / 2 * (1 - scale);
    m.dy = y - was.h / 2 * (1 - scale);
    m.paint = [](Canvas &c, const Rect &r) {
        c.shadow(r, 22, {0, 30, 80, -20, black(0.8f)});
        c.fill(r, 22, hex(0x161411, 0.96f));
        c.stroke(r, 22, 1, kLine);
    };
    const int menu = l.add(parent, std::move(m));

    const std::string name = state_["pseudonym"].as_string();
    const int who = l.add(menu, row_box(14));
    Box big;
    big.width = big.height = 52;
    big.shrink = 0;
    big.align = Align::Center;
    big.justify = Justify::Center;
    big.paint = [](Canvas &c, const Rect &r) { c.fill(r, 16, Paint::linear(145, {{kAccent, 0}, {kAccent2, 1}})); };
    const int av = l.add(who, std::move(big));
    text(ui, l, av, name.empty() ? "" : std::string(1, static_cast<char>(std::toupper(static_cast<unsigned char>(name[0])))),
         display(700, 20), kOnAccent);
    const int names = l.add(who, column_box(3));
    text(ui, l, names, name, display(700, 19), kInk);
    text(ui, l, names, "Local identity · no account", body(400, 13), kMute);

    text(ui, l, menu, "YOUR FRIEND CODE", body(700, 12, 0.08f), kMute);
    code_box(ui, l, menu, "pmenu.copy", backend_.friend_code(), [this] { copy_code(); }, true);

    Box items = column_box(2);
    items.padding = Insets(8, 0, 0, 0);
    items.paint = [](Canvas &c, const Rect &r) { c.fill({r.x, r.y, r.w, 1}, 0, kLine); };
    const int list = l.add(menu, std::move(items));
    menu_item(ui, l, list, "pmenu.settings", "Settings", [this] { go(Screen::Settings); });
    menu_item(ui, l, list, "pmenu.backup", "Back up my identity", [this] {
        profile_open_ = false;
        backend_.export_identity([this](bool saved) {
            if (saved) say("Identity backup saved");
        });
    });
}

void Shell::update_bar(Ui &ui, Layout &l, int parent) {
    const bool shown = !update_.is_null() && !updating_.live;
    const int id = Ui::id_of("update.bar");
    // initial {opacity 0, y -8}: motion's tween for the opacity, its spring for y.
    const float opacity = ui.tween(id, kSlotA, shown ? 1 : 0, 0.3, kEaseInOut);
    const float y = ui.spring(id, kSlotB, shown ? 0 : -8, 500, 25, -8);
    if (!shown) return;
    Box bar = row_box(16);
    bar.justify = Justify::SpaceBetween;
    bar.padding = Insets(12, 18);
    bar.shrink = 0;
    bar.opacity = opacity;
    bar.dy = y;
    bar.paint = [](Canvas &c, const Rect &r) {
        c.fill(r, 16, hex(0xf2a541, 0.1f));
        c.stroke(r, 16, 1, hex(0xf2a541, 0.45f));
    };
    const int b = l.add(parent, std::move(bar));
    Box line = row_box(0, Align::Baseline);
    line.wrap = true;
    line.shrink = 1;
    line.min_w = 0;
    const int t = l.add(b, std::move(line));
    const double size = update_["size"].as_number();
    text(ui, l, t, "MHForever " + update_["version"].as_string(), body(700, 16), kAccent);
    text(ui, l, t,
         " is available" + (size > 0 ? " (" + std::to_string(static_cast<long long>(std::lround(size / 1048576))) + " MB)" : std::string()) + ".",
         body(400, 16), kInk);
    ghost_button(ui, l, b, "update.now", "Update now", [this] { install_update(); }, {}, GhostSize::Mid);
}

void Shell::page(Ui &ui, Layout &l, int parent) {
    // AnimatePresence mode="wait": the page leaves (0.18 s, y -10) before the next one fades in (0.3 s).
    page_.target = static_cast<int>(screen_);
    float opacity = 1, dy = 0;
    if (page_.target != page_.shown && page_.leaving_since < 0) page_.leaving_since = now_;
    if (page_.leaving_since >= 0) {
        const float t = timed(page_.leaving_since, 0.18, kEaseInOut);
        opacity = 1 - t;
        dy = -10 * t;
        if (t >= 1) {
            page_.shown = page_.target;
            page_.leaving_since = -1;
            page_.entered = now_;
            page_mounted_ = now_;
            joining_ = false;
            typed_.clear();
            opacity = 0;
            dy = 0;
        }
    } else {
        opacity = timed(page_.entered, 0.3, kEaseInOut);
    }
    Box p = column_box(26);
    p.opacity = opacity;
    p.dy = dy;
    p.shrink = 0;
    const int box = l.add(parent, std::move(p));
    switch (static_cast<Screen>(page_.shown)) {
    case Screen::Home: home(ui, l, box); break;
    case Screen::Library: library(ui, l, box); break;
    case Screen::Settings: settings(ui, l, box); break;
    case Screen::Game: game_settings(ui, l, box); break;
    }
}

// ------------------------------------------------------------------ overlays

void Shell::overlays(Ui &ui, Layout &l, int parent) {
    const auto layer = [&](const char *key, bool live, int scope, auto &fading, auto draw) {
        const float opacity = ui.tween(Ui::id_of(key), kSlotA, live ? 1 : 0, 0.3, kEaseInOut);
        if (!live && opacity <= 0.0f) fading.shown.reset();
        if (!fading.shown) return;
        Box o = column_box(26);
        o.absolute = true;
        o.left = o.top = o.right = o.bottom = 0;
        o.align = Align::Center;
        o.justify = Justify::Center;
        o.padding = 24;
        o.layer = kOverlayLayer;
        o.scope = scope;
        o.blocks = true;
        o.opacity = opacity;
        o.paint = [](Canvas &c, const Rect &r) {
            c.fill(r, 0, Paint::radial(0.5f, 0.45f, 0.6f, 0.6f, {{hex(0xf2a541, 0.18f), 0}, {hex(0x08080a, 0.96f), 0.7f}}));
        };
        draw(l.add(parent, std::move(o)), *fading.shown);
    };
    layer("overlay.verify", verify_.live.has_value(), kVerifyScope, verify_,
          [&](int o, const Verify &v) { verify_overlay(ui, l, o, v); });
    layer("overlay.launch", launch_.live.has_value(), kLaunchScope, launch_,
          [&](int o, const Launch &v) { launch_overlay(ui, l, o, v); });
    layer("overlay.update", updating_.live.has_value(), kUpdateScope, updating_,
          [&](int o, const Updating &v) { update_overlay(ui, l, o, v); });
}

void Shell::verify_overlay(Ui &ui, Layout &l, int o, const Verify &v) {
    const bool live = verify_.live.has_value();
    const auto close = [this] { verify_.set(std::nullopt); };
    if (v.phase == "done" && v.game.is_object()) {
        const bool verified = v.game["verification"].as_string() == "verified";
        const bool supported = v.game["supported"].as_bool();
        const bool good = verified && supported;
        const int id = Ui::id_of("verify.badge." + v.game["discId"].as_string());
        const int badge = badge_big(l, o, !good);
        l[badge].scale = ui.spring(id, kSlotA, 1, 260, 16, 0.4f);
        l[badge].opacity = std::clamp(ui.spring(id, kSlotB, 1, 260, 16, 0), 0.0f, 1.0f);
        if (good) icon(l, badge, Icon::Check, 52, kOnAccent, 2.6f);
        else icon(l, badge, Icon::Alert, 50, kOnAccent);
        overlay_title(ui, l, o, verified ? (supported ? "Copy verified" : "Recognised, not supported yet") : "Unverified dump");
        std::string line = v.game["title"].as_string() + " · " + v.game["region"].as_string() + " · " +
                           v.game["discId"].as_string() + " v" + v.game["version"].as_string();
        const int lines = l.add(o, column_box(0));
        l[lines].align = Align::Center;
        overlay_line(ui, l, lines, line, 460);
        if (!verified && supported) {
            overlay_line(ui, l, lines,
                         "This image does not match a known good dump. It may still work; if something looks wrong, make a "
                         "fresh dump of your disc.",
                         460);
        }
        if (!supported) overlay_line(ui, l, lines, "This region is planned but not playable yet.", 460);
        const int buttons = l.add(o, row_box(12));
        if (supported && live) {
            play_button(ui, l, buttons, "verify.done", "Done", [this, close] { close(); go(Screen::Home); },
                        {.nav_default = true});
        } else if (live) {
            ghost_button(ui, l, buttons, "verify.close", "Close", close, {.nav_default = true});
        }
    } else if (v.phase == "failed") {
        const int badge = badge_big(l, o, true);
        icon(l, badge, Icon::Alert, 50, kOnAccent);
        overlay_title(ui, l, o, "That file can't be used");
        overlay_line(ui, l, o, v.message, 460);
        if (live) {
            const int buttons = l.add(o, row_box(12));
            play_button(ui, l, buttons, "verify.again", "Choose another file", [this, close] { close(); add_copy(); },
                        {.nav_default = true});
            ghost_button(ui, l, buttons, "verify.cancel", "Cancel", close);
        }
    } else {
        ring(ui, l, o);
        overlay_title(ui, l, o, "Checking your copy");
        progress(ui, l, o, "verify.progress", v.progress, std::min(420.0f, width_ * 0.8f));
        text(ui, l, o, v.file + " · " + verify_label(v.phase, v.progress), body(400, 14), kMute, 0, TextAlign::Center);
    }
}

void Shell::launch_overlay(Ui &ui, Layout &l, int o, const Launch &v) {
    const bool live = launch_.live.has_value();
    if (v.phase == "cloudOffline") {
        const int badge = badge_big(l, o, true);
        icon(l, badge, Icon::Alert, 50, kOnAccent);
        overlay_title(ui, l, o, "Cloud Save unreachable");
        overlay_line(ui, l, o, v.message.empty() ? "Could not reach your Cloud Save server." : v.message, 520);
        if (live) {
            const int buttons = l.add(o, row_box(12));
            play_button(ui, l, buttons, "cloud.offline", "Play offline", [this, game = v.game] {
                backend_.play(game, true);
            }, {.nav_default = true});
            ghost_button(ui, l, buttons, "cloud.retry", "Retry", [this, game = v.game] { backend_.play(game, false); });
            ghost_button(ui, l, buttons, "cloud.cancel", "Cancel", [this] { launch_.set(std::nullopt); });
        }
    } else if (v.phase == "cloudConflict") {
        const int badge = badge_big(l, o, true);
        icon(l, badge, Icon::Alert, 50, kOnAccent);
        overlay_title(ui, l, o, "Cloud Save conflict");
        overlay_line(ui, l, o, "Both this device and the cloud changed since the last sync. The one you replace is backed up locally first.", 580);
        const auto &arr = v.conflicts.as_array();
        if (!arr.empty()) {
            const Json &c = arr.front();
            const std::string slot = c["slotKey"].as_string();
            const Json &rem = c["remote"];
            const auto fmt_kb = [](double b) {
                const long kb = std::max(1L, static_cast<long>(b / 1024.0));
                return std::to_string(kb) + " KB";
            };
            const int cards = l.add(o, row_box(16));
            const auto make_card = [&](std::string heading, std::string sub, std::string detail, std::string meta) {
                Box card = column_box(6);
                card.width = std::min(270.0f, width_ * 0.42f);
                card.padding = Insets(16, 18);
                card.paint = [](Canvas &cv, const Rect &r) {
                    cv.fill(r, 16, hex(0x1b1815, 0.94f));
                    cv.stroke(r, 16, 1, kLine);
                };
                const int box = l.add(cards, std::move(card));
                text(ui, l, box, std::move(heading), body(700, 14), kAccent);
                if (!sub.empty()) text(ui, l, box, std::move(sub), body(700, 15), kInk);
                if (!detail.empty()) paragraph(ui, l, box, std::move(detail), body(400, 13), kInk, 1.35f);
                paragraph(ui, l, box, std::move(meta), body(400, 12), kMute, 1.35f);
            };
            make_card("THIS DEVICE", c["localTitle"].as_string(slot), c["localDetail"].as_string(),
                      fmt_kb(c["localSize"].as_number(0)));
            make_card("CLOUD · v" + std::to_string(static_cast<long long>(rem["version"].as_number(0))),
                      rem["sfoTitle"].as_string(slot), rem["sfoDetail"].as_string(),
                      rem["deviceName"].as_string() + " · " + rem["updatedAt"].as_string() + " · " +
                          fmt_kb(rem["sizeBytes"].as_number(0)));
            if (live) {
                const int buttons = l.add(o, row_box(12));
                const auto resolve = [this, game = v.game, slot](const char *choice) {
                    backend_.cloud_resolve(game, slot, choice, true, [this](Json r) {
                        if (!r["ok"].as_bool(false)) say(r["error"].as_string("Could not resolve conflict"));
                    });
                };
                play_button(ui, l, buttons, "cloud.keepCloud", "Keep Cloud", [resolve] { resolve("cloud"); },
                            {.nav_default = true});
                ghost_button(ui, l, buttons, "cloud.keepLocal", "Keep This Device", [resolve] { resolve("local"); });
                ghost_button(ui, l, buttons, "cloud.cancel", "Cancel", [this] { launch_.set(std::nullopt); });
            }
        }
    } else if (v.phase == "failed") {
        const int badge = badge_big(l, o, true);
        icon(l, badge, Icon::Alert, 50, kOnAccent);
        overlay_title(ui, l, o, "The game couldn't start");
        // white-space: pre-line: each line of the message on its own.
        const int lines = l.add(o, column_box(0));
        l[lines].align = Align::Center;
        std::size_t from = 0;
        while (from <= v.message.size()) {
            const std::size_t end = std::min(v.message.find('\n', from), v.message.size());
            overlay_line(ui, l, lines, v.message.substr(from, end - from), 560);
            from = end + 1;
        }
        if (live && !v.report.empty()) {
            const int buttons = l.add(o, row_box(12));
            play_button(ui, l, buttons, "launch.report", "Show crash report", [this, file = v.report] { backend_.show_file(file); },
                        {.icon = Icon::Folder, .nav_default = true});
            ghost_button(ui, l, buttons, "launch.close", "Close", [this] { launch_.set(std::nullopt); });
        } else if (live) {
            ghost_button(ui, l, o, "launch.close", "Close", [this] { launch_.set(std::nullopt); }, {.nav_default = true});
        }
    } else if (v.phase == "crashed") {
        const int badge = badge_big(l, o, true);
        icon(l, badge, Icon::Alert, 50, kOnAccent);
        overlay_title(ui, l, o, v.earlier ? "MHForever crashed last time" : "The game crashed");
        const int lines = l.add(o, column_box(0));
        l[lines].align = Align::Center;
        if (!v.what.empty()) overlay_line(ui, l, lines, "What happened: " + v.what + ".", 560);
        if (!v.earlier && v.seconds > 0) overlay_line(ui, l, lines, "Session: " + hours(v.seconds), 560);
        const std::string file = platform::to_utf8(platform::from_utf8(v.report).filename());
        overlay_line(ui, l, lines,
                     "A crash report was saved as " + file +
                         ". It holds the game's log, your settings and where it crashed, without your folders, name or "
                         "online room. Nothing was sent: share it with the developers to help fix the crash.",
                     560);
        if (live) {
            const int buttons = l.add(o, row_box(12));
            play_button(ui, l, buttons, "launch.report", "Show crash report", [this, file = v.report] { backend_.show_file(file); },
                        {.icon = Icon::Folder, .nav_default = true});
            ghost_button(ui, l, buttons, "launch.close", "Close", [this] { launch_.set(std::nullopt); });
        }
    } else if (v.phase == "running" || v.phase == "exited") {
        const int id = Ui::id_of(v.phase == "running" ? "launch.badge.running" : "launch.badge.exited");
        const int badge = badge_big(l, o, false);
        l[badge].scale = ui.spring(id, kSlotA, 1, 260, 15, 0.4f);
        icon(l, badge, Icon::Check, 52, kOnAccent, 2.6f);
        if (v.phase == "running") {
            overlay_title(ui, l, o, "The game is running");
            text(ui, l, o, clock(now_ - v.started), display(700, 44), kInk, 0, TextAlign::Center);
            overlay_line(ui, l, o, "Close the game window to come back here.", 560);
        } else {
            overlay_title(ui, l, o, "Good hunt");
            overlay_line(ui, l, o, "Session: " + hours(v.seconds), 560);
        }
    } else {
        ring(ui, l, o);
        overlay_title(ui, l, o, "Getting ready");
        const int current = v.phase == "cloudSync" ? 0 : v.phase == "checking" ? 1 : 2;
        Box steps = column_box(12);
        steps.align = Align::Start;
        const int s = l.add(o, std::move(steps));
        static constexpr const char *kSteps[] = {"Syncing cloud saves", "Checking your files", "Starting the game",
                                                 "Opening the window"};
        for (int i = 0; i < 4; ++i) {
            step(ui, l, s, std::string("launch.step.") + std::to_string(i), kSteps[i],
                 i < current ? StepState::Done : i == current ? StepState::Now : StepState::Todo);
        }
    }
}

void Shell::update_overlay(Ui &ui, Layout &l, int o, const Updating &v) {
    Box box = column_box(14);
    box.padding = Insets(28, 32);
    box.width = std::min(520.0f, width_ * 0.9f);
    box.align = Align::Stretch;
    const int g = glass(l, o, std::move(box));
    const std::string version = update_["version"].as_string();
    std::string title = v.phase == "failed" ? "The update did not work"
                        : v.phase == "ready" ? "Restarting MHForever"
                                             : "Updating to " + (version.empty() ? std::string("the new version") : version);
    const int h = text(ui, l, g, title, display(800, 30, -0.02f), kInk);
    (void)h;
    std::string line;
    if (v.phase == "downloading") line = "Downloading from GitHub.";
    else if (v.phase == "verifying") line = "Checking that the download matches the release.";
    else if (v.phase == "installing") line = "Putting the new files in place. Your saves and settings are not touched.";
    else if (v.phase == "ready") line = "The new version is installed and opens in a moment.";
    else line = v.message;
    paragraph(ui, l, g, line, body(400, 16), kMute, 1.5f);
    if (v.phase != "failed") {
        const float f = ui.tween(Ui::id_of("update.progress"), kSlotA, v.phase == "downloading" ? v.progress : 1.0f, 0.2,
                                 kCssEase);
        Box bar;
        bar.height = 8;
        bar.paint = [f](Canvas &c, const Rect &r) {
            c.fill(r, 999, warm(0.1f));
            c.push_clip(r, 999);
            c.fill({r.x, r.y, r.w * std::clamp(f, 0.0f, 1.0f), r.h}, 0, kAccent);
            c.pop_clip();
        };
        l.add(g, std::move(bar));
    } else if (updating_.live) {
        const int row = l.add(g, row_box(0));
        ghost_button(ui, l, row, "update.close", "Close", [this] { updating_.set(std::nullopt); }, {.nav_default = true},
                     GhostSize::Mid);
    }
}

void Shell::toast_layer(Ui &ui, Layout &l, int parent) {
    if (toast_.serial == 0) return;
    const int id = Ui::id_of("toast." + std::to_string(toast_.serial));
    // initial {opacity 0, y 30}, exit {opacity 0, y 20}, the frame's spring.
    const float opacity = std::clamp(ui.spring(id, kSlotA, toast_.leaving ? 0 : 1, kStiffness, kDamping, 0), 0.0f, 1.0f);
    const float y = ui.spring(id, kSlotB, toast_.leaving ? 20 : 0, kStiffness, kDamping, 30);
    if (toast_.leaving && opacity <= 0.005f) {
        toast_ = {};
        return;
    }
    if (!toast_.leaving) ui.keep_animating(); // its timer
    Box line = row_box(0);
    line.justify = Justify::Center;
    line.absolute = true;
    line.left = line.right = 0;
    line.bottom = 32;
    line.layer = kToastLayer;
    const int row = l.add(parent, std::move(line));
    const int t = ui::toast(ui, l, row, toast_.text, true);
    l[t].opacity = opacity;
    l[t].dy = y;
}

void Shell::pad_hint(Ui &ui, Layout &l, int parent) {
    Box hint = row_box(14);
    hint.absolute = true;
    hint.right = 20;
    hint.bottom = 16;
    hint.layer = 4;
    const int h = l.add(parent, std::move(hint));
    for (const auto &[key, label] : {std::pair{"A", "Select"}, std::pair{"B", "Back"}}) {
        const int item = l.add(h, row_box(5));
        Box kbd;
        kbd.min_w = 22;
        kbd.height = 22;
        kbd.padding = Insets(0, 6);
        kbd.align = Align::Center;
        kbd.justify = Justify::Center;
        kbd.paint = [](Canvas &c, const Rect &r) { c.fill(r, 6, warm(0.1f)); };
        const int k = l.add(item, std::move(kbd));
        text(ui, l, k, key, body(700, 12), kInk);
        text(ui, l, item, label, body(700, 12), kMute);
    }
}

} // namespace mhf::launcher::ui
