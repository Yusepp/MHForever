#pragma once

// The radial menu's sets, as the modern games have them: 4 sets of 8 slots, each holding something to do in a quest.
// The loadout panel edits them (its Radial tab) and the in-quest radial menu uses them. Saved next to the loadouts.

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace mhf::mhfu {

enum class RadialKind : std::uint8_t {
    empty,
    item,    // an item id, used from the pouch
    combine, // a combination recipe
    ammo,    // an ammo or coating to load
    gesture, // a gesture or signal
};

struct RadialSlot {
    RadialKind kind = RadialKind::empty;
    std::uint16_t id = 0;

    [[nodiscard]] bool empty() const noexcept { return kind == RadialKind::empty; }
    bool operator==(const RadialSlot &) const = default;
};

inline constexpr std::size_t kRadialSets = 4u;
inline constexpr std::size_t kRadialSlots = 8u;
using RadialSet = std::array<RadialSlot, kRadialSlots>;
using RadialSets = std::array<RadialSet, kRadialSets>;

[[nodiscard]] std::size_t filled_slots(const RadialSet &set) noexcept;

// One line per filled slot, "set slot kind id" ("0 3 item 13"). Loading starts from empty sets; a missing file leaves
// them so, and a damaged line (hand-edited, cut short) is skipped.
[[nodiscard]] RadialSets load_radial_sets(const std::string &path);
void save_radial_sets(const std::string &path, const RadialSets &sets);

// The slot a stick points at, slot 0 at the top and the rest clockwise; none inside the deadzone (0..1). The stick's
// x is right-positive and its y down-positive, as ControllerState gives them.
[[nodiscard]] std::optional<std::size_t> radial_slot_at(float x, float y, float deadzone) noexcept;

// The in-quest radial menu's input, read on every host poll. Holding L shows the wheel after a moment, or at once when
// the right stick is pushed; the stick points at a slot (it stays chosen until the stick comes back near the centre),
// R3 moves to the next set, and letting go of L uses the chosen slot. A stick already pushed when L goes down (the
// camera turning) counts only after it has come back to the centre, so a tap of L to reset the camera never uses
// anything. Pressing a face button while L is held before the wheel shows (L with Square or Circle scrolls the item
// bar) keeps it closed until L is let go.
class RadialWheel {
public:
    struct Input {
        bool allowed = false; // in a quest, with the hunter free to act and no menu up
        bool l_held = false;
        bool face_held = false; // Cross/Circle/Square/Triangle held (vanilla L+face item/ammo bar scroll)
        bool r3_pressed = false;
        float x = 0.0f, y = 0.0f; // the right stick
        std::uint64_t now_us = 0;
    };
    static constexpr std::uint64_t kOpenDelayUs = 200'000, kOpenAnimUs = 150'000;
    static constexpr float kPointAt = 0.55f, kCentre = 0.25f;

    // The slot to use when L is let go with one chosen; none otherwise.
    std::optional<std::size_t> step(const Input &in) noexcept;
    void set_count(std::size_t sets) noexcept { sets_ = sets == 0u ? 1u : sets; }

    [[nodiscard]] bool visible() const noexcept { return visible_; }
    [[nodiscard]] std::size_t set() const noexcept { return set_; }
    [[nodiscard]] std::optional<std::size_t> chosen() const noexcept { return chosen_; }
    // 0..1, eased, over the first kOpenAnimUs after the wheel shows.
    [[nodiscard]] float open_progress(std::uint64_t now_us) const noexcept;

private:
    void close() noexcept;
    bool visible_ = false, waiting_ = false, blocked_ = false, stick_armed_ = false;
    std::uint64_t since_ = 0, opened_at_ = 0;
    std::size_t set_ = 0, sets_ = kRadialSets;
    std::optional<std::size_t> chosen_;
};

} // namespace mhf::mhfu
