#include "weather_wind.hpp"

#include "check.hpp"

#include <cmath>

int main() {
    using mhf::psp::vk::WeatherWind;

    // The drift is continuous across a change of speed: a step from rain to blizzard moves the particles by at most
    // one frame of the faster wind, never by speed x elapsed time.
    WeatherWind wind;
    const double frame = 1.0 / 120.0;
    double t = 1000.0;
    for (int i = 0; i < 600; ++i, t += frame) wind.step(t, 367.0f, 0.35f);
    const double before[2]{wind.offset[0], wind.offset[1]};
    const float speed = wind.step(t, 391.0f, 0.45f);
    const double jump = std::hypot(wind.offset[0] - before[0], wind.offset[1] - before[1]);
    MHF_CHECK(jump <= speed * frame * 1.001);

    // The drift follows the world wind's direction.
    MHF_CHECK(std::fabs(wind.offset[0] * mhf::psp::vk::kWindDirXZ[1] - wind.offset[1] * mhf::psp::vk::kWindDirXZ[0]) <
              1e-6 * std::hypot(wind.offset[0], wind.offset[1]));

    // A pause or clock jump moves nothing more than a quarter second's drift.
    const double before_jump = wind.offset[0];
    wind.step(t + 60.0, 391.0f, 0.45f);
    MHF_CHECK(wind.offset[0] - before_jump <= 391.0 * 1.45 * 0.25 + 1e-3);

    // Gusts stay within +-1 and never stop the wind.
    for (double s = 0.0; s < 120.0; s += 0.05) {
        const float g = mhf::psp::vk::wind_gust(s);
        MHF_CHECK(g >= -1.0f && g <= 1.0f);
    }
    return mhf::test::finish("weather_wind");
}
