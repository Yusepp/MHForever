#pragma once

// The smithy's weapon tree: hold SELECT on a weapon list to open it. It shows one weapon class as lines of upgrades,
// hides what the hunter hasn't discovered yet, and Circle on a weapon moves the game's own list to it, so forging and
// upgrading stay the game's.

#include "gathering_game_art.hpp"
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

    // Game thread, from the smithy list hooks: the List* on screen, and whether it is the improve list.
    void mark_list(std::uint32_t list, bool improve, std::uint64_t now_us) noexcept;

    // Frontend thread.
    void poll(psprecomp::GuestMemory &memory, std::uint32_t buttons, std::uint64_t now_us, bool enabled);
    [[nodiscard]] bool shown(std::uint64_t now_us) const noexcept;
    // Changes whenever the drawing would.
    [[nodiscard]] std::uint64_t ui_key(std::uint64_t now_us) const noexcept;
    void render(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory, std::uint64_t now_us);
    [[nodiscard]] bool suppress_game_input() const noexcept { return open_; }
    // SELECT is held back from the list until a short tap is known not to be a hold.
    [[nodiscard]] std::uint32_t game_button_clear_mask() const noexcept;
    [[nodiscard]] std::uint32_t game_button_force_mask() const noexcept;

private:
    [[nodiscard]] bool list_live(std::uint64_t now_us) const noexcept;
    [[nodiscard]] std::optional<WeaponNode> selected_row(const psprecomp::GuestMemory &memory) const noexcept;
    bool open(const psprecomp::GuestMemory &memory);
    void show_class(const psprecomp::GuestMemory &memory, std::uint8_t weapon_class, std::int16_t focus);
    void move(std::uint32_t pressed);
    void jump(psprecomp::GuestMemory &memory, std::uint64_t now_us);
    void toast(std::string text, std::uint64_t now_us);
    void draw_tree(mhf::overlay::Painter &painter);
    void draw_side(mhf::overlay::Painter &painter, const psprecomp::GuestMemory &memory);

    SmithySymbols symbols_;
    std::optional<std::uint32_t> resource_manager_;
    LoadoutIcons icons_;

    std::atomic<std::uint32_t> list_{0};
    std::atomic<bool> improve_{false};
    std::atomic<std::uint64_t> list_seen_us_{0};

    std::optional<SmithyCatalog> catalog_; // the game's tables: read once
    HunterProgress progress_;              // read each time the tree opens
    std::uint32_t text_res_{0};

    bool open_{false};
    bool weapon_list_{false};
    bool select_holding_{false};
    bool release_guard_{false};
    std::uint64_t select_hold_start_us_{0};
    std::uint64_t sort_pulse_until_us_{0};
    std::uint32_t prev_buttons_{0};
    std::uint64_t repeat_at_us_{0};

    std::uint8_t class_{0};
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
