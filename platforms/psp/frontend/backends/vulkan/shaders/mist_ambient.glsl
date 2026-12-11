// The ground mist's resting field, shared by fluid_advect.comp (what the sim relaxes to) and fog_medium.glsl (the
// mist outside the sim box), so the box edge doesn't show as you walk.
#ifndef MIST_AMBIENT_GLSL
#define MIST_AMBIENT_GLSL

#include "wind_gust.glsl"
// Smooth 2D value noise for Bridson divergence-free curl-noise potential psi(x, z, t).
float hash21(vec2 p) {
    p = fract(p * vec2(123.34, 456.21));
    p += dot(p, p + 45.32);
    return fract(p.x * p.y);
}

float vnoise(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    float a = hash21(i);
    float b = hash21(i + vec2(1.0, 0.0));
    float c = hash21(i + vec2(0.0, 1.0));
    float d = hash21(i + vec2(1.0, 1.0));
    return mix(mix(a, b, f.x), mix(c, d, f.x), f.y);
}

float fbm2(vec2 p) {
    float v = 0.0;
    float a = 0.52;
    for (int i = 0; i < 3; ++i) {
        v += a * vnoise(p);
        p = mat2(1.6, 1.2, -1.2, 1.6) * p + vec2(13.7, 7.3);
        a *= 0.5;
    }
    return v;
}

// It drifts with fog_medium.glsl's ground wind (kFogWindDir at kFogWindGround = 40 cm/s, gusting by kFogGust = 0.35)
// and its warp keeps changing, so the resting mist moves on its own instead of only when something walks through it.
float ambient_mist_target(vec2 world_xz, float t) {
    vec2 q = world_xz - vec2(0.884, 0.468) * (40.0 * wind_gust_clock(t, 0.35));
    vec2 p1 = q * 0.0020;
    vec2 p2 = q * 0.0052 + vec2(-t * 0.026, t * 0.020);
    // Domain warp for organic curling smoke filaments, evolving over time.
    vec2 w = vec2(fbm2(p1 + vec2(t * 0.030, 0.0)) - 0.5, fbm2(p1 + vec2(5.2, 1.3 - t * 0.024)) - 0.5);
    float n = fbm2(p1 + w * 1.15) * 0.65 + fbm2(p2 + w * 0.85) * 0.35;
    return smoothstep(0.18, 0.88, n) * 1.15; // wide ramp: soft-edged banks, not crisp blobs
}

#endif
