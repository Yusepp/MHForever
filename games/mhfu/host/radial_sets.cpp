#include "radial_sets.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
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
    if (path.empty()) return;
    const std::string tmp = path + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        if (!out) return;
        out << "# MHForever radial menu sets (set slot kind id)\n";
        for (std::size_t s = 0; s < kRadialSets; ++s)
            for (std::size_t i = 0; i < kRadialSlots; ++i)
                if (const RadialSlot &slot = sets[s][i]; !slot.empty())
                    out << s << ' ' << i << ' ' << kKindNames[static_cast<std::size_t>(slot.kind)] << ' ' << slot.id << '\n';
        out.close();
        if (!out.good()) {
            std::error_code ec;
            std::filesystem::remove(tmp, ec);
            return;
        }
    }
    std::error_code ec;
    std::filesystem::rename(tmp, path, ec);
    if (ec) std::filesystem::remove(tmp, ec);
}

std::optional<std::size_t> radial_slot_at(float x, float y, float deadzone) noexcept {
    if (!std::isfinite(x) || !std::isfinite(y) || std::hypot(x, y) < deadzone) return std::nullopt;
    // Clockwise from the top: atan2 of (right, up).
    float angle = std::atan2(x, -y);
    if (angle < 0.0f) angle += 2.0f * std::numbers::pi_v<float>;
    constexpr float kSector = 2.0f * std::numbers::pi_v<float> / static_cast<float>(kRadialSlots);
    return static_cast<std::size_t>(std::floor(angle / kSector + 0.5f)) % kRadialSlots;
}

void RadialWheel::close() noexcept {
    visible_ = waiting_ = false;
    chosen_.reset();
}

std::optional<std::size_t> RadialWheel::step(const Input &in) noexcept {
    if (!in.allowed) {
        close();
        blocked_ = in.l_held; // a menu closed under a held L: wait for it to be let go
        return std::nullopt;
    }
    if (!in.l_held) {
        const std::optional<std::size_t> use = visible_ ? chosen_ : std::nullopt;
        close();
        blocked_ = false;
        return use;
    }
    if (blocked_) return std::nullopt;
    const float push = std::isfinite(in.x) && std::isfinite(in.y) ? std::hypot(in.x, in.y) : 0.0f;
    if (!waiting_ && !visible_) {
        waiting_ = true;
        since_ = in.now_us;
        stick_armed_ = push < kCentre;
    }
    if (push < kCentre) stick_armed_ = true;
    const std::optional<std::size_t> pointed = stick_armed_ ? radial_slot_at(in.x, in.y, kPointAt) : std::nullopt;
    if (!visible_) {
        if (in.face_held) {
            blocked_ = true;
            close();
            return std::nullopt;
        }
        if (!pointed && in.now_us - since_ < kOpenDelayUs) return std::nullopt;
        visible_ = true;
        opened_at_ = in.now_us;
    }
    if (in.r3_pressed) {
        set_ = (set_ + 1u) % sets_;
        chosen_.reset();
    } else if (pointed) {
        chosen_ = pointed;
    } else if (push < kCentre) {
        chosen_.reset();
    }
    return std::nullopt;
}

float RadialWheel::open_progress(std::uint64_t now_us) const noexcept {
    if (!visible_ || now_us - opened_at_ >= kOpenAnimUs) return visible_ ? 1.0f : 0.0f;
    const float t = static_cast<float>(now_us - opened_at_) / static_cast<float>(kOpenAnimUs);
    return t * t * (3.0f - 2.0f * t);
}

} // namespace mhf::mhfu
