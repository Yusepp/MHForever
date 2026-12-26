#pragma once

#include "gathering_game_art.hpp"
#include "mhf/psp/host.hpp"
#include "overlay/painter.hpp"
#include "psprecomp/guest_memory.hpp"
#include "radial_catalog.hpp"
#include "radial_sets.hpp"
#include "smithy_wishlist.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace mhf::mhfu {

struct ItemLoadoutsSymbols {
    std::optional<std::uint32_t> game_sys;            // GameSys* pointer in guest RAM
    std::optional<std::uint32_t> resource_manager;    // ResourceManager* pointer in guest RAM (for live localized names)
    std::optional<std::uint32_t> blademaster_weapons; // 24-byte blademaster weapon records
    std::optional<std::uint32_t> gunner_weapons;      // 28-byte gunner weapon records
    std::optional<std::uint32_t> weapon_model_classes;// u8[553] model->class table (5 armor table ptrs at -20)
    std::optional<std::uint32_t> item_table;          // 24-byte ItemInfo[id]: rarity(+2), icon_id(+5), icon_color(+6)

    [[nodiscard]] constexpr bool complete() const noexcept {
        return game_sys.has_value();
    }
};

struct ItemSlot {
    std::uint16_t id{0};
    std::uint16_t count{0};
};

// One 12-byte equipment record in MHFU (type, level/upgrade, model/id, 3 decoration slots).
using EquipPiece = std::array<std::uint8_t, 12u>;

inline constexpr std::size_t kItemPouchSlots = 24u;
inline constexpr std::size_t kItemBoxSlots = 1000u;
inline constexpr std::size_t kEquipSlots = 6u;       // Weapon, Legs, Head, Chest, Arms, Waist
inline constexpr std::size_t kEquipBoxSlots = 1000u;
inline constexpr std::size_t kItemLoadoutCount = 5u;

struct ItemLoadoutPreset {
    bool saved{false};
    std::string name;
    std::array<ItemSlot, kItemPouchSlots> slots{};
};

struct ArmorLoadoutPreset {
    bool saved{false};
    std::string name;
    std::array<std::uint16_t, kEquipSlots> box_indices{0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu, 0xFFFFu};
    std::array<EquipPiece, kEquipSlots> pieces{};
};

struct LoadoutResult {
    bool ok{false};
    std::string message;
};

// Manages Hunter Loadouts (5 Item Pouch Sets + 5 Armor/Equipment Sets) in Village / Gathering Hall, and the radial
// menu's 4 sets of 8 slots (radial_sets.hpp) the in-quest radial menu uses.
// Integrated directly into the House & Guild Hall Item Box with an MH-styled TrueType overlay UI.
// A stick for pointing at the Radial tab's slots (-1 full left or up, 1 full right or down), and the d-pad directions
// in the buttons that the host's right stick pressed rather than the d-pad itself.
struct LoadoutStick {
    float x = 0.0f, y = 0.0f;
    std::uint32_t dpad_from_stick = 0;
};

class ItemLoadouts {
public:
    enum class Tab { Items = 0, Armor = 1, Radial = 2, Wishlist = 3 };

    explicit ItemLoadouts(ItemLoadoutsSymbols symbols = {}, std::string storage_path = {}) noexcept;

    void set_storage_path(std::string path);
    void set_text_archive(std::vector<std::uint8_t> archive);
    [[nodiscard]] const std::vector<std::uint8_t> &text_archive() const noexcept { return text_archive_; }
    void set_icons(LoadoutIcons icons);
    void load_from_disk();
    void save_to_disk() const;
    bool save_items_to_disk() const;
    bool save_armor_to_disk() const;
    void save_radial_to_disk() const;

    // True when the hunter is in Village / Gathering Hall (not on an active quest or post-quest countdown).
    [[nodiscard]] bool can_use_loadouts(const psprecomp::GuestMemory &memory) const noexcept;
    [[nodiscard]] bool has_preset(std::size_t index) const noexcept;
    [[nodiscard]] const ItemLoadoutPreset &preset(std::size_t index) const noexcept;

    // Item Pouch Sets (0..4)
    LoadoutResult save_preset(const psprecomp::GuestMemory &memory, std::size_t index);
    LoadoutResult apply_preset(psprecomp::GuestMemory &memory, std::size_t index) const;
    LoadoutResult rename_preset(std::size_t index, std::string name);
    LoadoutResult clear_preset(std::size_t index);

    // Armor & Weapon Sets (0..4)
    LoadoutResult save_armor_preset(const psprecomp::GuestMemory &memory, std::size_t index);
    LoadoutResult apply_armor_preset(psprecomp::GuestMemory &memory, std::size_t index) const;
    // Consumes the one-shot flag raised by apply_armor_preset so the game thread can run mh_lobby_refresh_equip.
    [[nodiscard]] bool take_equip_refresh_pending() noexcept {
        return equip_refresh_pending_.exchange(false, std::memory_order_acq_rel);
    }
    LoadoutResult rename_armor_preset(std::size_t index, std::string name);
    LoadoutResult clear_armor_preset(std::size_t index);

    // Radial menu sets (0..3, 8 slots each, each set one kind: radial_kind_of_set), saved at once on every change.
    [[nodiscard]] const RadialSets &radial_sets() const noexcept { return radial_sets_; }
    void set_radial_slot(std::size_t set, std::size_t slot, RadialSlot value);
    // What the radial menu shows of the game as it is, read on the game's thread (Gathering).
    struct RadialLive {
        std::function<unsigned(std::uint16_t)> pouch_count;
        std::function<std::optional<int>(std::size_t)> combine_rate;
        std::function<const std::vector<CombineRecipe> &()> recipes;
        // The combination made (true) or missed in the last moment: its result, 0 for none.
        std::function<std::pair<std::uint16_t, bool>(std::uint64_t)> combine_notice;
    };
    void set_radial_live(RadialLive live) { live_ = std::move(live); }
    // The smithy wishlist the Wishlist tab shows (the smithy tree owns it): read when the tab comes up, and a wish to
    // take off it.
    struct WishlistLive {
        std::function<WishView(const psprecomp::GuestMemory &)> view;
        std::function<void(const Wish &)> remove;
    };
    void set_wishlist_live(WishlistLive live) { wish_live_ = std::move(live); }

    // House & Guild Hall Item Box integration (driven by mh_item_box_update hook).
    void mark_box_open(std::uint64_t now_us) noexcept;
    [[nodiscard]] bool box_open(std::uint64_t now_us) const noexcept;
    // box_open, or the loadout panel still up over a slow frame (it holds the input, so the box cannot have closed).
    [[nodiscard]] bool box_shown(std::uint64_t now_us) const noexcept;
    [[nodiscard]] bool panel_open() const noexcept { return panel_open_; }
    // Changes whenever the box overlay's look may have (input, a toast, the hold bar, the rename cursor), so it is drawn
    // again only then; what it reads from the game is caught by a slow redraw besides.
    [[nodiscard]] std::uint64_t box_ui_key(std::uint64_t now_us) const noexcept;
    [[nodiscard]] std::size_t radial_slot() const noexcept { return radial_slot_; }
    [[nodiscard]] bool renaming() const noexcept { return renaming_; }
    [[nodiscard]] bool suppress_game_input() const noexcept { return panel_open_ || release_guard_; }
    [[nodiscard]] std::uint32_t game_button_clear_mask() const noexcept;
    [[nodiscard]] std::uint32_t game_button_force_mask() const noexcept;
    [[nodiscard]] float select_hold_progress(std::uint64_t now_us) const noexcept;
    void poll_box_ui(psprecomp::GuestMemory &memory, std::uint32_t buttons, std::uint64_t now_us, bool enabled,
                     LoadoutStick stick = {});
    void handle_text_input(std::string_view text);
    void handle_text_backspace();
    void handle_text_confirm(std::uint64_t now_us);
    void handle_text_cancel();
    // Draws the MH-styled [SELECT] Loadouts pill or full two-column Item & Armor Sets visualizer using TrueType Painter.
    bool render_box_ui(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint64_t now_us) const;
    // The in-quest radial menu in the middle of the screen while it is up, then a moment's notice of a combination.
    void render_radial_wheel(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory,
                             const RadialWheel &wheel, std::uint64_t now_us) const;

private:
    [[nodiscard]] std::string armor_storage_path() const;
    [[nodiscard]] std::string radial_storage_path() const;
    // The Radial tab picker's choices for the chosen set's kind.
    void fill_picker(const psprecomp::GuestMemory &memory);
    void poll_radial_tab(const psprecomp::GuestMemory &memory, std::uint32_t pressed, LoadoutStick stick = {});
    void render_radial_tab(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                           float x, float y, float w, float h) const;
    // A set's 8 slots around the R stick, centred on (cx, cy); `live` adds the pouch's counts and a cross over what
    // cannot be used now.
    void draw_wheel(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                    std::size_t set, float cx,
                    float cy, std::optional<std::size_t> chosen, bool live, float opacity) const;
    void draw_slot_icon(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint16_t item, float x,
                        float y, float size, float opacity) const;
    [[nodiscard]] std::string radial_slot_name(const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                                               const RadialSlot &slot) const;
    [[nodiscard]] const CombineRecipe *recipe(std::size_t index) const;
    void refresh_wishlist(const psprecomp::GuestMemory &memory);
    void poll_wishlist_tab(std::uint32_t pressed, const psprecomp::GuestMemory &memory);
    // The wishes in the left window, what they take in the right one.
    void render_wishlist_tab(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint32_t text_res,
                             float l_x, float l_w, float r_x, float r_w, float win_y, float win_h) const;

    void set_toast(const LoadoutResult &res, std::uint64_t now_us);
    void commit_rename(std::uint64_t now_us);

    ItemLoadoutsSymbols symbols_;
    std::string storage_path_;
    std::vector<std::uint8_t> text_archive_;
    LoadoutIcons icons_{};
    std::array<ItemLoadoutPreset, kItemLoadoutCount> presets_{};
    std::array<ArmorLoadoutPreset, kItemLoadoutCount> armor_presets_{};
    RadialSets radial_sets_{};
    // The Radial tab: browsing the sets, then editing one's ring, then picking what a slot holds (the item ids found
    // in the pouch and the box when the picker opened).
    enum class RadialMode { sets, ring, picker };
    RadialMode radial_mode_{RadialMode::sets};
    std::size_t radial_set_{0};
    std::size_t radial_slot_{0};
    struct PickerEntry {
        std::uint16_t id; // an item id, a recipe index in the combinations set, or a gesture number
        bool held;        // the hunter holds the item, or both ingredients
    };
    std::vector<PickerEntry> picker_;
    std::size_t picker_pos_{0};
    RadialLive live_;
    WishlistLive wish_live_;
    WishView wish_view_;
    std::size_t wish_pos_{0};
    std::atomic<std::uint64_t> box_seen_us_{0};
    std::uint64_t ui_version_ = 0;
    std::uint32_t prev_buttons_{0};
    std::size_t selected_{0};
    Tab tab_{Tab::Items};
    bool box_active_{false};
    bool panel_open_{false};
    bool release_guard_{false};
    bool select_holding_{false};
    bool sort_pulse_active_{false};
    bool renaming_{false};
    std::string rename_buf_;
    int osk_row_{0};
    int osk_col_{0};
    int osk_page_{0}; // 0: ABC, 1: abc, 2: 123
    std::uint64_t select_hold_start_us_{0};
    std::uint64_t sort_pulse_until_us_{0};
    std::string toast_;
    bool toast_ok_{true};
    std::uint64_t toast_until_us_{0};
    enum class PendingAction : std::uint8_t { None = 0, Clear = 1, Overwrite = 2 };
    PendingAction pending_action_{PendingAction::None};
    std::uint64_t pending_until_us_{0};
    mutable std::atomic<bool> equip_refresh_pending_{false};
};

} // namespace mhf::mhfu
