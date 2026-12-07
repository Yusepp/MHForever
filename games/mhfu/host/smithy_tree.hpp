#pragma once

// The smithy's weapon tree: hold SELECT on a weapon list to open it. It shows one weapon class as lines of upgrades,
// hides what the hunter hasn't discovered yet, and Circle on a weapon moves the game's own list to it, so forging and
// upgrading stay the game's. START shows the weapon's 3D model: the game's own smithy model, which the list draws for
// its highlighted row, seen through a window in the overlay and turned, moved and zoomed through the game's model.

#include "gathering_game_art.hpp"
#include "mhf/psp/host.hpp"
#include "overlay/painter.hpp"
#include "psprecomp/guest_memory.hpp"
#include "smithy_catalog.hpp"

#include <atomic>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace mhf::mhfu {

class SmithyTree {
public:
    SmithyTree(SmithySymbols symbols, std::optional<std::uint32_t> resource_manager) noexcept
        : symbols_(symbols), resource_manager_(resource_manager) {}

    void set_icons(LoadoutIcons icons) { icons_ = std::move(icons); }
    // The master text read from disk, for when the live one isn't loaded (it isn't in the smithy).
    void set_text_archive(std::vector<std::uint8_t> archive) { text_archive_ = std::move(archive); }

    // Game thread, from the smithy list hooks: the List* on screen, and whether it is the improve list.
    void mark_list(std::uint32_t list, bool improve, std::uint64_t now_us) noexcept;
    // Game thread, from the smithy model's update (Model*), before it reads the game's Pad* (`pad`): while the 3D view
    // is up, the view's stick, turn and zoom go to the model.
    void drive_model(psprecomp::GuestMemory &memory, std::uint32_t model, std::uint32_t pad) noexcept;

    // Frontend thread.
    void poll(psprecomp::GuestMemory &memory, const mhf::psp::ControllerState &input, std::uint64_t now_us,
              bool enabled);
    [[nodiscard]] bool shown(std::uint64_t now_us) const noexcept;
    // Changes whenever the drawing would.
    [[nodiscard]] std::uint64_t ui_key(std::uint64_t now_us) const noexcept;
    void render(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint64_t now_us);
    [[nodiscard]] bool suppress_game_input() const noexcept { return open_; }
    // SELECT is held back from the list until a short tap is known not to be a hold.
    [[nodiscard]] std::uint32_t game_button_clear_mask() const noexcept;
    [[nodiscard]] std::uint32_t game_button_force_mask() const noexcept;

private:
    enum class View : std::uint8_t { kTree, kModel };

    [[nodiscard]] bool list_live(std::uint64_t now_us) const noexcept;
    [[nodiscard]] std::optional<WeaponNode> selected_row(const psprecomp::GuestMemory &memory) const noexcept;
    bool open(const psprecomp::GuestMemory &memory);
    void close(psprecomp::GuestMemory &memory, bool keep_list);
    void show_class(const psprecomp::GuestMemory &memory, std::uint8_t weapon_class, std::int16_t focus);
    void move(std::uint32_t buttons);
    void poll_model_view(psprecomp::GuestMemory &memory, const mhf::psp::ControllerState &input, std::uint32_t pressed,
                         std::uint64_t now_us);
    [[nodiscard]] std::optional<std::uint32_t> list_row_of(const psprecomp::GuestMemory &memory,
                                                           const WeaponNode &w) const noexcept;
    bool show_list_row(psprecomp::GuestMemory &memory, const WeaponNode &w);
    void jump(psprecomp::GuestMemory &memory, std::uint64_t now_us);
    void toast(std::string text, std::uint64_t now_us);
    [[nodiscard]] std::string weapon_name(const psprecomp::GuestMemory &memory, const WeaponNode &w) const;
    [[nodiscard]] std::string item_name(const psprecomp::GuestMemory &memory, std::uint16_t item) const;
    [[nodiscard]] const WeaponNode &node(std::int16_t index) const;
    void draw_tree(mhf::overlay::Painter &painter);
    void draw_side(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory);
    float draw_stats(mhf::overlay::Painter &painter, const WeaponNode &n, float x, float y, float w);
    float draw_materials(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, const WeaponNode &n,
                         float x, float y, float w);
    void draw_model_view(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory);
    void draw_help(mhf::overlay::Painter &painter, float y);

    SmithySymbols symbols_;
    std::optional<std::uint32_t> resource_manager_;
    LoadoutIcons icons_;
    std::vector<std::uint8_t> text_archive_;

    std::atomic<std::uint32_t> list_{0};
    std::atomic<bool> improve_{false};
    std::atomic<std::uint64_t> list_seen_us_{0};

    // The 3D view's requests to the game thread.
    std::atomic<bool> model_view_{false};
    std::atomic<std::int32_t> model_pan_x_{0}, model_pan_y_{0}; // -127..127, as the game's stick
    std::atomic<std::int32_t> model_turn_{0};                  // turn not applied yet (65536 = a full turn)
    std::atomic<bool> model_zoom_{false};
    std::atomic<bool> model_reset_{false};

    std::optional<SmithyCatalog> catalog_; // the game's tables: read once
    HunterProgress progress_;              // read each time the tree opens
    std::uint32_t text_res_{0};

    bool open_{false};
    View view_{View::kTree};
    bool weapon_list_{false};
    bool select_holding_{false};
    bool release_guard_{false};
    std::uint64_t select_hold_start_us_{0};
    std::uint64_t sort_pulse_until_us_{0};
    std::uint32_t prev_buttons_{0};
    std::uint64_t repeat_at_us_{0};
    std::uint64_t last_poll_us_{0};

    // Where the game's list was when the tree opened: put back on closing unless Circle moved it.
    std::uint16_t list_page_{0}, list_cursor_{0};
    bool model_shown_{false}; // the list's highlighted row is the weapon in the 3D view, so the game draws it

    std::uint8_t class_{0};
    int zoom_{1};
    std::vector<TreeCell> cells_;
    std::vector<std::string> names_;              // per cell, empty while undiscovered
    std::vector<std::vector<std::size_t>> rows_;  // cells per row
    std::vector<std::int32_t> cell_of_;           // per node, its cell in this class or -1
    std::size_t cursor_{0};
    int scroll_col_{0}, scroll_row_{0};
    std::string toast_;
    std::uint64_t toast_until_us_{0};
};

} // namespace mhf::mhfu
