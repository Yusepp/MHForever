#pragma once

#include "gathering_art.hpp"
#include "mhf/psp/runtime.hpp"
#include "radial_catalog.hpp"
#include <array>
#include <atomic>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

namespace mhf::mhfu {
// Opt-in gathering assistance for mapped releases. Inspired by Lunng's Gathering Nodes mod.
// Uses the game's own interaction routine; no injected MIPS or fixed scratch
// RAM.
class Gathering {
public:
    bool indicators = false, automatic_tools = false, modern_carving = false, infinite_tools = false,
         quest_box_icons = false;
    std::atomic<int> cue_level = 0; // natural cues in the world: 0 off, 1 subtle, 2 clear
    int language = 1; // PSP system language: Japanese, English, French, Spanish, German, Italian
    std::function<bool()> input_blocked; // frontend menu/dialog input and its release latch
    void update(psp::Runtime &rt, psp::Context &ctx);
    bool preserve_action(psp::Runtime &rt, psp::Context &ctx);
    void choose_crouched_pose(psp::Runtime &rt, psp::Context &ctx);
    void animation_sample(psp::Runtime &rt, psp::Context &ctx);
    void animation_update(psp::Runtime &rt, psp::Context &ctx);
    std::string hint(psp::Runtime &rt) const;
    void set_icons(GatheringArt art) { art_ = std::move(art); }
    std::vector<overlay::HintSprite> sprites(psp::Runtime &rt) const;

    // The area's mining and bug-catching spots with something left to gather, as of the last update in a quest.
    struct CueSpot {
        std::array<float, 3> position{};
        bool bugs = false; // otherwise mining
    };
    [[nodiscard]] std::vector<CueSpot> cue_spots() const {
        std::lock_guard<std::mutex> lock(cue_mutex_);
        return cue_spots_;
    }
    [[nodiscard]] std::uint16_t cue_area() const noexcept { return cue_area_.load(std::memory_order_acquire); }

    // The radial menu (radial_sets.hpp). While it is open the pouch is read on every update for its counts; an item id
    // put in radial_item is used at the next update from the pouch slot holding it, through the game's own item use,
    // as if chosen on the item bar (which is put back when the action ends).
    bool radial_open = false;
    bool radial_combine_set = false; // active radial set is Combinations (avoids 172 guest calls on other sets)
    std::uint16_t radial_item = 0;
    // A combination to make at the next update: its index in the game's recipe list plus one.
    std::uint16_t radial_combine = 0;
    // A gesture to start at the next update, numbered as the Start menu lists them (1 to 12).
    std::uint8_t radial_gesture = 0;
    // The hunter is in a quest and free to act (no menu, dialog or cut-in), as of an update within the last 200 ms.
    [[nodiscard]] bool radial_ready(std::uint64_t now_us) const noexcept {
        return radial_ready_ && now_us - radial_ready_at_ < kRadialReadyFreshUs;
    }
    // Whether an open radial menu may stay up: the last update found the hunter free. No update for a while is not
    // enough to close it, as the game's own L menu (held L) stops the hunter's updates until L is let go.
    [[nodiscard]] bool radial_stays_open() const noexcept { return radial_ready_; }
    // How many of an item the pouch held at the last update the menu was open.
    [[nodiscard]] unsigned pouch_count(std::uint16_t id) const noexcept;
    // The game's recipes, read lazily from main EBOOT RAM (works in Village too, not just in quests).
    [[nodiscard]] const std::vector<CombineRecipe> &combine_recipes() const noexcept { return recipes_; }
    [[nodiscard]] const std::vector<CombineRecipe> &ensure_combine_recipes(const psprecomp::GuestMemory &m);
    // The game's own success rate (0..100) of a recipe, with the hunter's skills and books and the combo books
    // option, read when the wheel opens and each second while it is up; -1 when the game would not make it, nullopt
    // before the first read.
    [[nodiscard]] std::optional<int> combine_rate(std::size_t recipe) const noexcept;
    // The last combination the menu made, for a moment's notice: its result, and whether it worked.
    struct CombineOutcome {
        std::uint16_t result = 0;
        bool made = false;
        std::uint64_t at_us = 0;
    };
    [[nodiscard]] const CombineOutcome &combine_outcome() const noexcept { return combine_outcome_; }
    // Changes whenever the counts, the rates or the outcome change, so the menu is drawn again only then.
    [[nodiscard]] std::uint32_t radial_version() const noexcept { return radial_version_; }

private:
    void read_cue_spots(psp::Runtime &rt, const psp::Context &ctx, std::uint32_t player);
    void clear_cue_spots() noexcept;
    void reset_repeat() noexcept;
    mutable std::mutex cue_mutex_;
    std::vector<CueSpot> cue_spots_;
    std::atomic<std::uint16_t> cue_area_{0};
    struct VirtualTool {
        std::uint32_t bag = 0;
        std::uint16_t slot = 0;
        std::uint16_t tool_id = 0;
        GatheringItem saved{};
    };
    struct Selection {
        std::uint32_t player = 0;
        std::uint16_t previous = 0, tool = 0;
        std::uint8_t action = 0;
        std::optional<VirtualTool> virtual_tool;
    };
    struct Repeat {
        std::uint32_t player = 0;
        std::uint32_t target = 0xffff;
        std::uint16_t type = 0, area = 0;
        std::uint8_t action = 0;
        bool armed = false, working = false;
    };
    struct ToolRepeat {
        std::uint32_t player = 0;
        std::uint32_t target = 0xffff;
        std::uint16_t type = 0, area = 0;
        std::uint8_t action = 0;
        bool active = false;
    };
    bool repeat_available(psp::Runtime &rt, psp::Context &ctx, std::uint32_t player);
    void update_radial(psp::Runtime &rt, psp::Context &ctx, std::uint32_t sys, std::uint32_t player, std::uint16_t use,
                       std::uint16_t combine, std::uint8_t gesture);
    void refresh_combine_rates(psp::Runtime &rt, psp::Context &ctx);
    void trace_action(psp::Runtime &rt, std::uint32_t player);
    std::uint32_t traced_player_ = 0;
    std::uint8_t traced_group_ = 0, traced_action_ = 0;
    std::uint32_t traced_not_ready_ = 0;
    std::vector<std::uint8_t> traced_bytes_;
    void make_combination(psp::Runtime &rt, psp::Context &ctx, std::uint32_t player, std::size_t recipe);
    static constexpr std::uint64_t kRadialReadyFreshUs = 200'000u;
    bool radial_ready_ = false;
    std::uint64_t radial_ready_at_ = 0;
    std::array<GatheringItem, 25> radial_pouch_{};
    std::vector<CombineRecipe> recipes_;
    std::array<std::int8_t, kCombineRecipeCount> rates_{};
    bool rates_known_ = false;
    std::uint64_t rates_at_ = 0;
    bool rates_open_ = false; // the wheel was up at the last update
    CombineOutcome combine_outcome_{};
    std::uint32_t radial_version_ = 0;
    std::optional<Selection> selection_;
    Repeat repeat_{};
    ToolRepeat tool_repeat_{};
    bool held_ = false, busy_ = false;
    std::uint32_t scratch_ = 0;
    std::uint64_t updated_ = 0;
    std::uint16_t repeat_remaining_ = 0xffff;
    std::uint32_t repeat_target_ = 0xffffffffu;
    bool reward_received_ = false;
    bool hold_crouched_pose_ = false, pose_next_cycle_ = false;
    std::string hint_;
    std::optional<GatheringArt> art_;
    GatheringKind kind_ = GatheringKind::none;
    bool visual_active_ = false, button_ = false, unavailable_ = false;
    std::uint8_t alpha_ = 0;
};
} // namespace mhf::mhfu
