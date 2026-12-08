#pragma once

// The smithy wishlist: weapons and armor pieces the hunter means to make, and the materials they still take. The
// smithy tree adds to it (Square), the item box lists it. Saved next to the loadouts, one line per wish.

#include "smithy_catalog.hpp"

#include <cstdint>
#include <span>
#include <string>
#include <vector>

namespace mhf::mhfu {

struct Wish {
    std::uint8_t type{0}; // as the equipment box: armor parts 0-4, kBlademasterType, kGunnerType
    std::uint16_t id{0};

    bool operator==(const Wish &) const = default;
};

class Wishlist {
public:
    // Reads the file; a missing one is an empty list, and a damaged line (hand-edited, cut short) is skipped.
    void load(std::string path);
    [[nodiscard]] const std::vector<Wish> &wishes() const noexcept { return wishes_; }
    [[nodiscard]] bool contains(const Wish &wish) const noexcept;
    // Adds or takes away one wish; true when it is in the list now. Each change is saved at once.
    bool toggle(const Wish &wish);
    void add(std::span<const Wish> wishes); // those not in it yet
    void remove(const Wish &wish);
    // Changes with every change, so what shows the list is drawn again only then.
    [[nodiscard]] std::uint32_t version() const noexcept { return version_; }

private:
    void changed();

    std::string path_;
    std::vector<Wish> wishes_;
    std::uint32_t version_{0};
};

// What making a wish takes: a weapon's upgrade cost when it is upgraded from one the hunter owns or also wishes for (or
// it has no forge recipe), else its forge materials; an armor piece's forge materials. Null when it can't be made.
[[nodiscard]] const Materials *wish_cost(const SmithyCatalog &catalog, const Wish &wish, std::span<const Wish> wishes,
                                         const HunterProgress &progress) noexcept;

// Whether the hunter holds everything `wish` takes now.
[[nodiscard]] bool wish_ready(const SmithyCatalog &catalog, const Wish &wish, std::span<const Wish> wishes,
                              const HunterProgress &progress) noexcept;

// Everything the wishes take, per item in the order the wishes first need it, and how many the hunter holds.
struct WishNeed {
    std::uint16_t item{0};
    std::uint32_t need{0};
    std::uint32_t have{0};
};
[[nodiscard]] std::vector<WishNeed> wish_needs(const SmithyCatalog &catalog, std::span<const Wish> wishes,
                                               const HunterProgress &progress);

// What the item box's Wishlist tab shows: each wish, whether its materials are in hand, and the totals.
struct WishView {
    struct Entry {
        Wish wish;
        std::string name;
        std::uint8_t rarity{0};
        bool ready{false};
    };
    std::vector<Entry> entries;
    std::vector<WishNeed> needs;
};

// The weapons up to `wish` that the hunter doesn't own yet, first upgrade (or the forged root) first.
[[nodiscard]] std::vector<Wish> wish_line(const SmithyCatalog &catalog, const Wish &wish, const HunterProgress &progress);

} // namespace mhf::mhfu
