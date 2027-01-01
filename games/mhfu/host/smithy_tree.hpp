#pragma once

// The smithy's weapon tree: hold SELECT on Create Weapon / Improve Weapon (the game goes into that list) or press it
// on a weapon list to open it. It shows one weapon class as lines of upgrades,
// hides what the hunter hasn't discovered yet, and Circle on a weapon moves the game's own list to it, so forging and
// upgrading stay the game's (its question, sounds and cost). A discovered weapon the forge list leaves out (another
// class, shop or story point) is added to the list as one extra row, built as the game builds its rows. The weapon at
// the cursor shows as a 3D model: the list highlights its row, so the game draws its own smithy model, seen through a
// window left in the overlay; START hands the stick to that model.
//
// On the create armor list the same window shows armor sets instead (smithy_armor.cpp): a row per set of one rarity
// and hunter class, a column per part, and the set's skill points.
//
// Square on either screen puts what is at the cursor on the wishlist (holding it, the whole line or set), which the
// item box lists with the materials it all takes.

#include "gathering_game_art.hpp"
#include "mhf/psp/host.hpp"
#include "overlay/painter.hpp"
#include "psprecomp/guest_memory.hpp"
#include "smithy_catalog.hpp"
#include "smithy_wishlist.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace mhf::mhfu {

class SmithyTree {
public:
    SmithyTree(SmithySymbols symbols, std::optional<std::uint32_t> resource_manager) noexcept
        : symbols_(symbols), resource_manager_(resource_manager) {}

    void set_icons(LoadoutIcons icons) { icons_ = std::move(icons); }
    // The master text read from disk, for when the live one isn't loaded (it isn't in the smithy). A borrow: the item
    // loadouts own the one copy, and both live for the whole run.
    void set_text_archive(const std::vector<std::uint8_t> *archive) noexcept { text_archive_ = archive; }
    // The wishlist's file (next to the loadouts); read now. Square in the tree adds to it.
    void set_wishlist_path(std::string path) { wishlist_.load(std::move(path)); }
    // Frontend thread: the wishlist as the item box shows it, read from the game now (empty without its tables).
    [[nodiscard]] WishView wishlist_view(const psprecomp::GuestMemory &memory);
    void remove_wish(const Wish &wish) { wishlist_.remove(wish); }
    // Frontend thread, every host poll: in a quest or in town, a wish whose materials have just come together gets a
    // moment's notice (checked once a second), and back in town after a quest, every wish that can be made. Elsewhere
    // (loading, menus between) nothing is read.
    enum class WishWatch : std::uint8_t { kElsewhere, kQuest, kTown };
    void watch_wishes(const psprecomp::GuestMemory &memory, WishWatch where, std::uint64_t now_us);
    [[nodiscard]] bool wish_notice_up(std::uint64_t now_us) const noexcept { return now_us < notice_until_us_; }
    void render_wish_notice(mhf::overlay::Painter &painter) const;

    // Game thread, from the smithy list hooks: the List* on screen, and whether it is the improve list.
    void mark_list(std::uint32_t list, bool improve, std::uint64_t now_us) noexcept;
    // Game thread, each frame of the smithy's state machine (its List*). Returns a game pad button mask to press this
    // frame (0 none, 0x2000 decide, 0x4000 cancel): through menus after a SELECT hold, and through cross-list buys.
    [[nodiscard]] std::uint32_t menu_frame(psprecomp::GuestMemory &memory, std::uint32_t list,
                                           std::uint64_t now_us) noexcept;
    // Game thread, from the smithy model's update (Model*), before it reads the game's Pad* (`pad`): while the tree is
    // up, its turn and zoom go to the model, and in model control its stick too.
    void drive_model(psprecomp::GuestMemory &memory, std::uint32_t model, std::uint32_t pad) noexcept;
    // Game thread: the tree is up (the list must not read the stick the model gets).
    [[nodiscard]] bool model_up() const noexcept { return model_open_.load(std::memory_order_acquire); }

    // The forge list's extra row. Game thread, from the create list hook: take() says what the tree wants, then
    // place() writes the row the game's builder would (with `fields` from the game's own functions) and highlights it,
    // or drop() takes it away again.
    struct ExtraRow {
        std::uint8_t type{0};
        std::uint16_t id{0};
        std::uint16_t recipe{0};
    };
    struct ExtraRowFields {
        std::uint32_t price{0};
        std::uint32_t name{0};  // guest address of the name text
        std::uint16_t state{0}; // 0 can be forged, 1 not (materials, zenny or a full box)
    };
    // Where the armor list was when the tree opened: its part (as an armor type), class filter, page and cursor.
    struct ListSpot {
        std::uint8_t type{0};
        std::uint8_t cls{0};
        std::uint16_t page{0};
        std::uint16_t cursor{0};
    };
    // kRestore: drop the extra row and put the armor list back on `spot`.
    enum class ExtraRowWant : std::uint8_t { kNothing, kPlace, kDrop, kRestore };
    struct ExtraRowRequest {
        ExtraRowWant want{ExtraRowWant::kNothing};
        ExtraRow row;
        ListSpot spot;
    };
    [[nodiscard]] ExtraRowRequest take_extra_row() noexcept;
    void place_extra_row(psprecomp::GuestMemory &memory, std::uint32_t list, const ExtraRow &row,
                         const ExtraRowFields &fields) noexcept;
    void drop_extra_row(psprecomp::GuestMemory &memory, std::uint32_t list) noexcept;
    // The create armor list holds one part and class filter at a time. Points it at the part of armor `type` and class
    // filter `cls` (0 every class), and true when that changed it: the caller then runs the game's list builder.
    [[nodiscard]] bool aim_armor_list(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint8_t type,
                                      std::uint8_t cls) noexcept;
    // Highlights the list's row for the equipment, true when the list has one.
    bool focus_list_row(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint8_t type, std::uint16_t id) noexcept;
    // Highlights row page * 8 + cursor, or the first row when the list is shorter now.
    void put_list_spot(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint16_t page,
                       std::uint16_t cursor) noexcept;

    // Frontend thread.
    void poll(psprecomp::GuestMemory &memory, const mhf::psp::ControllerState &input, std::uint64_t now_us,
              bool enabled);
    [[nodiscard]] bool shown(std::uint64_t now_us) const noexcept;
    // Changes whenever the drawing would.
    [[nodiscard]] std::uint64_t ui_key(std::uint64_t now_us) const noexcept;
    void render(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint64_t now_us);
    // While open, and after closing until every button is up (the X, Circle or SELECT that closed it is not the list's).
    [[nodiscard]] bool suppress_game_input() const noexcept { return open_ || release_guard_ || open_pending_; }
    // SELECT on a weapon list opens the tree, so the list doesn't get it.
    [[nodiscard]] std::uint32_t game_button_clear_mask() const noexcept;

private:
    enum class View : std::uint8_t { kTree, kModel, kConfirm };
    enum class CraftMode : std::uint8_t { kForge, kUpgrade };
    enum class BuyResult : std::uint8_t { kRunning, kDone, kRefused, kLeft };
    struct BuyCheck {
        std::uint32_t cost{0}, zenny{0};
        bool materials{false};
    };

    [[nodiscard]] bool list_live(std::uint64_t now_us) const noexcept;
    // The equipment at the cursor, as the game's list and the buy see it.
    struct Pick {
        std::uint8_t type{0};
        std::uint16_t id{0};
        std::uint8_t rarity{0};
        std::uint32_t price{0};
        const ForgeRecipe *forge{nullptr};
        bool known{false}; // discovered: named and shown
        bool owned{false};
    };
    struct ListRow {
        std::uint8_t type{0};
        std::uint16_t id{0};
    };
    struct CraftOptions {
        bool can_forge{false};
        bool can_upgrade{false};
        std::optional<ArmorUpgradeInfo> armor_upgrade;
        std::uint16_t box_slot{kNoBoxSlot};
        ListRow box_item{};
    };
    struct BuyRequest {
        bool want_improve{false};
        bool is_armor{false};
        bool return_to_create{false};
        std::uint8_t target_type{0};
        std::uint16_t target_id{0};
        std::uint16_t forge_recipe{0};
        std::uint8_t box_type{0};
        std::uint16_t box_id{0};
        std::uint16_t box_slot{kNoBoxSlot};
    };

    [[nodiscard]] std::optional<Pick> pick() const;
    [[nodiscard]] const std::string &pick_name() const;
    [[nodiscard]] CraftOptions craft_options(const Pick &p) const;
    [[nodiscard]] std::uint32_t buy_frame(psprecomp::GuestMemory &memory, std::uint32_t list, std::uint8_t state,
                                          std::uint64_t now_us) noexcept;
    void go_through_menu(std::uint64_t now_us) noexcept;
    [[nodiscard]] bool menu_live(std::uint64_t now_us) const noexcept;
    void poll_menu(std::uint32_t buttons, std::uint64_t now_us);
    void poll_buy(psprecomp::GuestMemory &memory, std::uint64_t now_us);
    void buy(psprecomp::GuestMemory &memory, std::uint64_t now_us);
    [[nodiscard]] BuyCheck buy_check(const psprecomp::GuestMemory &memory, const Pick &p, CraftMode mode,
                                     const CraftOptions &opts) const;
    void draw_confirm(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory);
    void draw_armor_upgrade(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::int16_t piece,
                            float x, float y, float w);
    [[nodiscard]] std::uint64_t hold_steps(std::uint64_t now_us) const noexcept;
    // The list's highlighted row, when it is one the tree opens on (a weapon, or armor on the create list).
    [[nodiscard]] std::optional<ListRow> selected_row(const psprecomp::GuestMemory &memory) const noexcept;
    // `back`: the tree as it was before a buy (class, cursor and scroll), else on the list's row.
    bool open(psprecomp::GuestMemory &memory, bool back = false);
    [[nodiscard]] std::uint32_t zenny(const psprecomp::GuestMemory &memory) const noexcept;
    void close(psprecomp::GuestMemory &memory);
    void show_class(const psprecomp::GuestMemory &memory, std::uint8_t weapon_class, std::int16_t focus);
    void preview(psprecomp::GuestMemory &memory);
    void move(std::uint32_t buttons);
    void poll_model_control(const mhf::psp::ControllerState &input, std::uint32_t pressed);
    void turn_model(const mhf::psp::ControllerState &input, std::uint64_t now_us);
    [[nodiscard]] std::optional<std::uint32_t> list_row_of(const psprecomp::GuestMemory &memory, std::uint8_t type,
                                                           std::uint16_t id) const noexcept;
    bool show_list_row(psprecomp::GuestMemory &memory, const Pick &p);
    [[nodiscard]] bool extra_row_allowed(const psprecomp::GuestMemory &memory, const Pick &p) const noexcept;
    void want_extra_row(const Pick &p) noexcept;
    void jump(psprecomp::GuestMemory &memory, std::uint64_t now_us);
    // Square: a tap wishes for what is at the cursor (or takes it off), a hold for its whole line or set. True while
    // Square is down or just let go, so nothing else takes it.
    bool poll_wish(std::uint32_t buttons, std::uint32_t pressed, std::uint64_t now_us);
    void wish_one(std::uint64_t now_us);
    void wish_many(std::uint64_t now_us);
    [[nodiscard]] bool wished(std::uint8_t type, std::uint16_t id) const noexcept { return wishlist_.contains({type, id}); }
    [[nodiscard]] const std::string &wish_name(const psprecomp::GuestMemory &memory, const Wish &wish);
    void toast(std::string text, std::uint64_t now_us);
    // An entry of the master text: the live one, else the copy read from disk.
    [[nodiscard]] std::optional<std::string> game_text(const psprecomp::GuestMemory &memory, std::uint32_t group,
                                                       std::uint32_t entry) const;
    [[nodiscard]] const std::string &weapon_name(const psprecomp::GuestMemory &memory, const WeaponNode &w);
    [[nodiscard]] const std::string &item_name(const psprecomp::GuestMemory &memory, std::uint16_t item);
    [[nodiscard]] const WeaponNode &node(std::int16_t index) const;
    void draw_tree(mhf::overlay::Painter &painter);
    void draw_info(mhf::overlay::Painter &painter);
    float draw_stats(mhf::overlay::Painter &painter, const WeaponNode &n, float x, float y, float w);
    float draw_materials(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, const char *title,
                         const Materials &items, float x, float y, float w);
    void draw_help(mhf::overlay::Painter &painter, float y);

    // The armor screen (smithy_armor.cpp).
    struct SetSkill {
        std::uint8_t tree{0};
        int points{0};
        std::uint8_t skill{0}; // what the points turn on, 0 nothing
    };
    struct ArmorRow {
        std::size_t set{0}; // in armor_sets_
        std::string label;  // the set's name, "????" while no piece is discovered
        std::array<std::string, kArmorParts> names; // per column, empty while undiscovered or missing
        std::vector<SetSkill> skills; // over the discovered pieces: skills that are on first, then by points
        bool all_known{true};
        int searched{0}; // the searched tree's points
    };
    [[nodiscard]] bool armor_known(std::int16_t piece) const noexcept;
    [[nodiscard]] std::int16_t armor_at() const noexcept; // the piece at the cursor, kNoNode on a set without it
    [[nodiscard]] std::uint8_t armor_mask() const noexcept;
    // Rows of armor_rarity_ for the hunter's class and gender, the cursor on `focus` when it is among them.
    void show_armor(std::int16_t focus);
    void show_armor_on(std::int16_t focus); // its tab and class first
    void step_armor_rarity(int step);
    void move_armor(std::uint32_t buttons);
    void read_armor_names(const psprecomp::GuestMemory &memory);
    [[nodiscard]] const std::string &armor_name(std::int16_t piece) const;
    [[nodiscard]] const std::string &tree_name(std::uint8_t tree) const;
    [[nodiscard]] const std::string &skill_text(std::uint8_t skill) const;
    void read_skill_names(const psprecomp::GuestMemory &memory);
    [[nodiscard]] static int tree_points(const ArmorPiece &piece, std::uint8_t tree) noexcept;
    void set_skills(ArmorRow &row) const;
    // Triangle: the skill search list, of the trees on discovered pieces for this class.
    void rebuild_search_trees();
    void open_search();
    void poll_search(std::uint32_t pressed, std::uint32_t moved);
    void step_search(int step);
    void draw_armor(mhf::overlay::Painter &painter);
    void draw_search(mhf::overlay::Painter &painter);
    void draw_armor_info(mhf::overlay::Painter &painter);
    void draw_set_skills(mhf::overlay::Painter &painter, float x, float y, float w);

    SmithySymbols symbols_;
    std::optional<std::uint32_t> resource_manager_;
    LoadoutIcons icons_;
    const std::vector<std::uint8_t> *text_archive_{nullptr};

    std::atomic<std::uint32_t> list_{0};
    std::atomic<bool> improve_{false};
    std::atomic<std::uint64_t> list_seen_us_{0};
    std::atomic<std::uint64_t> menu_seen_us_{0}; // when Create Weapon / Improve Weapon was last up
    std::atomic<bool> menu_decide_{false};       // the game's menu takes its highlighted choice
    std::atomic<bool> menu_through_{false};      // and the weapon type menu after it too
    std::atomic<bool> menu_armor_{false};        // the menu up is the armor one
    std::atomic<bool> menu_no_tree_{false};      // and its choice leads to no tree (improving armor)
    // Frontend writes buy_req_ then publishes a non-zero sequence in buy_want_ (release); game thread consumes it
    // (acquire), drives the game's smithy state machine to completion, and posts buy_result_ (release) before clearing.
    BuyRequest buy_req_{};
    std::atomic<std::uint32_t> buy_want_{0};
    std::atomic<std::uint8_t> buy_result_{0}; // BuyResult
    // Game thread only: the buy being driven.
    std::uint32_t g_buy_seq_{0};
    BuyRequest g_buy_req_{};
    std::uint64_t g_buy_decided_us_{0}, g_buy_started_us_{0}, g_buy_seek_us_{0};
    std::uint32_t g_buy_decided_key_{0};
    bool g_buy_asked_{false}, g_buy_extra_sent_{false};

    // The model's requests to the game thread.
    std::atomic<bool> model_open_{false};    // the tree is up
    std::atomic<bool> model_control_{false}; // START: the stick moves the model
    std::atomic<std::int32_t> model_pan_x_{0}, model_pan_y_{0}; // -127..127, as the game's stick
    std::atomic<std::int32_t> model_turn_{0};                  // turn not applied yet (65536 = a full turn)
    std::uint32_t model_turn_written_{0};                      // game thread: the turn as drive_model left it
    std::atomic<bool> model_zoom_{false};
    std::atomic<bool> model_reset_{false};

    // The extra row the tree wants: kExtraNone, kExtraDrop, kExtraPlace | type << 32 | id << 16 | recipe, or
    // kExtraRestore | cursor << 32 | page << 16 | class << 8 | armor type.
    static constexpr std::uint64_t kExtraNone = 0u, kExtraDrop = 1u, kExtraPlace = 1ull << 48, kExtraRestore = 1ull << 49;
    std::atomic<std::uint64_t> extra_want_{kExtraNone};
    // Game thread only: the list holding the extra row and its index.
    std::uint32_t extra_list_{0}, extra_index_{0};

    std::optional<SmithyCatalog> catalog_; // the game's tables: read once
    HunterProgress progress_;              // read each time the tree opens
    std::uint32_t text_res_{0};

    bool open_{false};
    View view_{View::kTree};
    bool weapon_list_{false}; // a list the tree opens on is up (weapons, or the create armor list)
    bool list_armor_{false};  // and it is the armor one
    bool release_guard_{false};
    bool menu_up_{false}; // Create Weapon / Improve Weapon is up
    bool select_holding_{false};
    std::uint64_t select_hold_start_us_{0};
    bool open_pending_{false}; // the menu took the choice: open on the list once it is up
    bool buying_{false};       // the game is making the weapon under the tree
    std::uint32_t buy_seq_{0};
    CraftMode confirm_mode_{CraftMode::kForge};
    bool confirm_can_switch_{false};
    CraftMode buy_mode_{CraftMode::kForge};
    std::uint16_t buy_armor_level_{0};
    std::uint32_t buy_zenny_before_{0};
    std::uint32_t zenny_shown_{0}; // read when the tree opens
    bool reopen_back_{false};  // the pending open is the tree coming back after a buy
    bool buy_left_done_{false}; // BuyResult::kLeft succeeded: remove wish & toast once reopened
    std::uint64_t buy_since_us_{0};
    std::int16_t buy_node_{kNoNode};  // the tree's cursor when Circle bought, and its view
    std::int16_t buy_armor_{kNoNode}; // the same on the armor screen
    int buy_scroll_col_{0}, buy_scroll_row_{0};
    std::uint64_t open_pending_until_us_{0};
    std::uint32_t prev_buttons_{0};
    std::uint64_t repeat_at_us_{0};
    std::uint64_t last_poll_us_{0};

    // Where the game's list was when the tree opened: put back on closing.
    std::uint16_t list_page_{0}, list_top_{0}, list_cursor_{0};
    std::uint8_t list_part_{0}, list_class_{0}, list_mode_{0}, list_action_{0};
    bool model_shown_{false}; // the list's highlighted row is the weapon at the cursor, so the game draws it
    std::uint32_t previewed_{0}; // preview_key() of what the list shows

    std::uint8_t class_{0};
    int zoom_{1};
    std::span<const TreeCell> cells_; // the class's layout in class_cells_
    std::vector<std::string> names_;              // per cell, empty while undiscovered
    std::vector<bool> ready_;                     // per cell: can be made now
    int max_col_{0};                              // the class's last column
    std::array<std::vector<TreeCell>, kWeaponClasses> class_cells_; // each class's layout, made once
    std::vector<std::string> weapon_names_, item_names_;            // read once, by node and item id
    std::vector<std::vector<std::size_t>> rows_;  // cells per row
    std::vector<std::int32_t> cell_of_;           // per node, its cell in this class or -1
    std::size_t cursor_{0};
    int scroll_col_{0}, scroll_row_{0};
    // The armor screen.
    bool armor_{false};
    std::uint8_t armor_rarity_{0};
    bool armor_gunner_{false};
    std::vector<ArmorSet> armor_sets_; // made from the names once, the first time the screen opens
    std::vector<std::string> armor_names_;              // by piece, read with the sets
    std::vector<std::string> tree_names_, skill_names_; // by tree and skill id, read with the sets
    std::vector<ArmorRow> armor_rows_;
    std::size_t armor_row_{0}, armor_col_{0};
    int armor_scroll_{0};
    // The skill search: a tree to search for (0 none: the rarity tabs), and its list while it is up.
    std::uint8_t armor_search_{0};
    bool search_open_{false};
    std::vector<std::uint8_t> search_trees_; // 0 (every set), then the trees by name
    std::size_t search_cursor_{0};
    int search_scroll_{0};

    Wishlist wishlist_;
    std::uint64_t square_since_us_{0}; // when Square went down, 0 while it is up
    bool square_held_{false};          // and it was held long enough for a line or set
    // The notice: which wishes were ready at the last check (empty: none made yet), for which version of the list,
    // when to check next, whether there was a quest since the last check in town (and the wait for the town to come
    // up has begun), and what the notice says until when.
    std::vector<bool> wish_ready_;
    bool quested_{false}, settling_{false};
    std::uint32_t wish_ready_version_{0};
    std::uint64_t wish_check_us_{0};
    std::string notice_;
    std::uint64_t notice_until_us_{0};

    std::string toast_;
    std::uint64_t toast_until_us_{0};
    std::uint32_t toast_seq_{0};
};

} // namespace mhf::mhfu
