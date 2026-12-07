#include "radial_sets.hpp"

#include <algorithm>
#include <cmath>
#include <fstream>
#include <numbers>
#include <sstream>
#include <string_view>

namespace mhf::mhfu {

namespace {

constexpr std::array<std::string_view, 5> kKindNames{"empty", "item", "combine", "ammo", "gesture"};

std::optional<RadialKind> kind_named(std::string_view name) noexcept {
    for (std::size_t i = 1; i < kKindNames.size(); ++i)
        if (kKindNames[i] == name) return static_cast<RadialKind>(i);
    return std::nullopt;
}

} // namespace

std::size_t filled_slots(const RadialSet &set) noexcept {
    return static_cast<std::size_t>(std::ranges::count_if(set, [](const RadialSlot &s) { return !s.empty(); }));
}

RadialSets load_radial_sets(const std::string &path) {
    RadialSets sets{};
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        if (line.empty() || line[0] == '#') continue;
        std::istringstream iss(line);
        std::size_t set = 0, slot = 0;
        std::string kind_name;
        unsigned id = 0;
        if (!(iss >> set >> slot >> kind_name >> id) || set >= kRadialSets || slot >= kRadialSlots || id > 0xFFFFu)
            continue;
        if (const auto kind = kind_named(kind_name)) sets[set][slot] = {*kind, static_cast<std::uint16_t>(id)};
    }
    return sets;
}

void save_radial_sets(const std::string &path, const RadialSets &sets) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) return;
    out << "# MHForever radial menu sets (set slot kind id)\n";
    for (std::size_t s = 0; s < kRadialSets; ++s)
        for (std::size_t i = 0; i < kRadialSlots; ++i)
            if (const RadialSlot &slot = sets[s][i]; !slot.empty())
                out << s << ' ' << i << ' ' << kKindNames[static_cast<std::size_t>(slot.kind)] << ' ' << slot.id << '\n';
}

std::optional<std::size_t> radial_slot_at(float x, float y, float deadzone) noexcept {
    if (!std::isfinite(x) || !std::isfinite(y) || std::hypot(x, y) < deadzone) return std::nullopt;
    // Clockwise from the top: atan2 of (right, up).
    float angle = std::atan2(x, -y);
    if (angle < 0.0f) angle += 2.0f * std::numbers::pi_v<float>;
    constexpr float kSector = 2.0f * std::numbers::pi_v<float> / static_cast<float>(kRadialSlots);
    return static_cast<std::size_t>(std::floor(angle / kSector + 0.5f)) % kRadialSlots;
}

} // namespace mhf::mhfu
