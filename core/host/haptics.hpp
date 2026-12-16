#pragma once

// Lightweight, zero-dependency tactile rumble envelope mixer for modern gamepads (DualSense, Xbox, Switch Pro).
// Mixes up to 8 overlapping quadratic-decay pulses into 16-bit low/high motor + L/R trigger amplitudes.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>

namespace mhf::host {

struct HapticPulse {
    float low = 0.0f;           // 0..1 heavy low-frequency motor
    float high = 0.0f;          // 0..1 crisp high-frequency motor
    float left_trigger = 0.0f;  // 0..1 left impulse trigger (DualSense/Xbox)
    float right_trigger = 0.0f; // 0..1 right impulse trigger
    std::uint32_t duration_ms = 100u;
};

struct HapticSample {
    std::uint16_t low = 0u;
    std::uint16_t high = 0u;
    std::uint16_t left_trigger = 0u;
    std::uint16_t right_trigger = 0u;
    bool active = false;
};

// Maps rumble level (0=Off, 1=Low, 2=Medium, 3=High) to amplitude multiplier.
[[nodiscard]] inline constexpr float rumble_level_scale(int level) noexcept {
    switch (level) {
    case 1: return 0.35f;
    case 2: return 0.68f;
    case 3: return 1.00f;
    default: return 0.0f;
    }
}

class HapticsMixer {
public:
    static constexpr std::size_t kMaxSlots = 8u;

    void trigger(const HapticPulse &pulse, std::uint64_t now_ms) noexcept {
        if (pulse.duration_ms == 0u) return;
        std::size_t dst = 0u;
        std::uint64_t oldest_end = UINT64_MAX;
        for (std::size_t i = 0u; i < kMaxSlots; ++i) {
            if (!slots_[i].active || slots_[i].end_ms <= now_ms) {
                dst = i;
                break;
            }
            if (slots_[i].end_ms < oldest_end) {
                oldest_end = slots_[i].end_ms;
                dst = i;
            }
        }
        slots_[dst] = {pulse, now_ms, now_ms + pulse.duration_ms, true};
    }

    void clear() noexcept {
        for (auto &s : slots_) s.active = false;
    }

    [[nodiscard]] HapticSample sample(std::uint64_t now_ms, float scale) noexcept {
        HapticSample out{};
        if (scale <= 0.0f) return out;
        float low = 0.0f, high = 0.0f, lt = 0.0f, rt = 0.0f;
        for (auto &s : slots_) {
            if (!s.active) continue;
            if (now_ms >= s.end_ms) {
                s.active = false;
                continue;
            }
            const float dur = static_cast<float>(s.end_ms - s.start_ms);
            const float elapsed = now_ms > s.start_ms ? static_cast<float>(now_ms - s.start_ms) : 0.0f;
            const float t = dur > 0.0f ? std::clamp(elapsed / dur, 0.0f, 1.0f) : 1.0f;
            // Smooth quadratic ease-out: punchy initial attack, natural tail.
            const float env = (1.0f - t) * (1.0f - t);
            low = std::max(low, s.pulse.low * env);
            high = std::max(high, s.pulse.high * env);
            lt = std::max(lt, s.pulse.left_trigger * env);
            rt = std::max(rt, s.pulse.right_trigger * env);
            out.active = true;
        }
        const auto to_u16 = [scale](float v) noexcept -> std::uint16_t {
            return static_cast<std::uint16_t>(std::lround(std::clamp(v * scale, 0.0f, 1.0f) * 65535.0f));
        };
        out.low = to_u16(low);
        out.high = to_u16(high);
        out.left_trigger = to_u16(lt);
        out.right_trigger = to_u16(rt);
        return out;
    }

private:
    struct Slot {
        HapticPulse pulse{};
        std::uint64_t start_ms = 0u;
        std::uint64_t end_ms = 0u;
        bool active = false;
    };
    std::array<Slot, kMaxSlots> slots_{};
};

} // namespace mhf::host
