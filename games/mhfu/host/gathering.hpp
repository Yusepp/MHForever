#pragma once

#include "gathering_art.hpp"
#include "mhf/psp/runtime.hpp"
#include <array>
#include <functional>
#include <string>

namespace mhf::mhfu {
// Opt-in gathering assistance for mapped releases. Inspired by Lunng's Gathering Nodes mod.
// Uses the game's own interaction routine; no injected MIPS or fixed scratch
// RAM.
class Gathering {
public:
    bool indicators = false, automatic_tools = false, modern_carving = false, infinite_tools = false,
         quest_box_icons = false;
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

    // The radial menu (radial_sets.hpp). While it is open the pouch is read on every update for its counts; an item id
    // put in radial_item is used at the next update from the pouch slot holding it, through the game's own item use,
    // as if chosen on the item bar (which is put back when the action ends).
    bool radial_open = false;
    std::uint16_t radial_item = 0;
    // The hunter is in a quest and free to act (no menu, dialog or cut-in), as of an update within the last 200 ms.
    [[nodiscard]] bool radial_ready(std::uint64_t now_us) const noexcept {
        return radial_ready_ && now_us - radial_ready_at_ < 200'000u;
    }
    // How many of an item the pouch held at the last update the menu was open.
    [[nodiscard]] unsigned pouch_count(std::uint16_t id) const noexcept;

private:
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
    void update_radial(psp::Runtime &rt, psp::Context &ctx, std::uint32_t sys, std::uint32_t player, std::uint16_t use);
    bool radial_ready_ = false;
    std::uint64_t radial_ready_at_ = 0;
    std::array<GatheringItem, 25> radial_pouch_{};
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
