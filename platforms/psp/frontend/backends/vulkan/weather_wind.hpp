#pragma once

#include <algorithm>
#include <cmath>

namespace mhf::psp::vk {

// The world wind: one direction for fog, mist and weather (shaders/fog_medium.glsl kFogWindDir), x/z.
inline constexpr float kWindDirXZ[2]{0.884f, 0.468f};

// How hard the fog and ground mist gust (shaders/fog_medium.glsl kFogGust, mist_ambient.glsl).
inline constexpr float kFogGustAmp = 0.35f;

// Smooth deterministic gusts: about -1..1, three periods between 4 and 11 s (shaders/wind_gust.glsl mirrors it).
[[nodiscard]] inline float wind_gust(double seconds) noexcept {
    return static_cast<float>(0.55 * std::sin(seconds * 1.5325 + 0.7) + 0.30 * std::sin(seconds * 0.9378 + 2.1) +
                              0.15 * std::sin(seconds * 0.5764 + 4.4));
}

// The weather wind's drift. Particles move by the integrated offset rather than speed x time, so a gust or a change
// of weather changes their speed without making them jump.
struct WeatherWind {
    double offset[2]{}; // cm along x/z
    double last_sec = -1.0;

    // Advances to `seconds` at `base_speed` cm/s with gusts of +-`gust_amp`; returns the current speed (cm/s).
    float step(double seconds, float base_speed, float gust_amp) noexcept {
        const float speed = base_speed * std::max(0.4f, 1.0f + gust_amp * wind_gust(seconds));
        // A pause, a reload or a clock jump moves nothing; frames are never longer than a quarter second here.
        const double dt = last_sec < 0.0 ? 0.0 : std::clamp(seconds - last_sec, 0.0, 0.25);
        last_sec = seconds;
        offset[0] += static_cast<double>(kWindDirXZ[0] * speed) * dt;
        offset[1] += static_cast<double>(kWindDirXZ[1] * speed) * dt;
        return speed;
    }
};

} // namespace mhf::psp::vk
