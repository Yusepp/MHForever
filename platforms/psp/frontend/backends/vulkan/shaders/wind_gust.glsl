// The world wind's gusts (weather_wind.hpp wind_gust, keep the two in step): about -1..1, periods of 4 to 11 s.
#ifndef WIND_GUST_GLSL
#define WIND_GUST_GLSL

// The wind's clock: seconds of base-speed drift by time `s`, with gusts of +-`amp` (the integral of 1 + amp *
// wind_gust). Drifting by speed * clock instead of speed * s makes a layer surge and ease with the weather particles.
float wind_gust_clock(float s, float amp) {
    float g = -0.55 / 1.5325 * cos(s * 1.5325 + 0.7) - 0.30 / 0.9378 * cos(s * 0.9378 + 2.1) -
              0.15 / 0.5764 * cos(s * 0.5764 + 4.4);
    return s + amp * g;
}

#endif
