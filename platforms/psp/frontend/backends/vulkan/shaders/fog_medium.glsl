// One fog medium: the density, wind, lighting and colour formulas shared by froxel_inject.comp (3D fog),
// ground_mist.comp (the Swamp ground layer) and lighting_composite.comp (the analytic height fog).
// Include after the bindless u_textures[] / u_samplers[] declarations.
#ifndef FOG_MEDIUM_GLSL
#define FOG_MEDIUM_GLSL

#include "wind_gust.glsl"

// One wind for every fog layer: a world-space drift in cm/s along the Swamp fluid's default breeze
// (semantic_scene.hpp wind_x/z = 0.85/0.45 texels/s, 12.5 cm a texel). Layers sample their noise at P - drift,
// so features move with the wind. Banks aloft keep their old speed; the ground detail moves with the fluid. Both
// gust with the weather particles (weather_wind.hpp kFogGustAmp).
const vec2 kFogWindDir = vec2(0.884, 0.468);
const float kFogWindAloft = 36.0;  // cm/s: froxel vapour banks, 2D fallback fog
const float kFogWindGround = 40.0; // cm/s: ground mist (fluid_advect.comp's resting field drifts the same)
const float kFogGust = 0.35;       // gust strength, +-35% of the base speed
vec3 fog_wind_drift(float seconds, float speed) {
    vec2 d = kFogWindDir * (speed * wind_gust_clock(seconds, kFogGust));
    return vec3(d.x, 0.0, d.y);
}

// Fast trilinear sample of our 32x32x32 Perlin-Worley vapor noise atlas (256x128 = 8x4 tiles, L1-cached).
float sample_vapor_noise(uint nslot, uint lsamp, vec3 uvw) {
    vec3 f = fract(uvw);
    float zf = f.z * 32.0;
    float z0 = floor(zf);
    float z1 = mod(z0 + 1.0, 32.0);
    float zt = fract(zf);
    vec2 tile0 = vec2(mod(z0, 8.0), floor(z0 / 8.0));
    vec2 tile1 = vec2(mod(z1, 8.0), floor(z1 / 8.0));
    vec2 local_uv = (f.xy * 30.0 + 1.0) / 32.0;
    vec2 uv0 = (tile0 + local_uv) / vec2(8.0, 4.0);
    vec2 uv1 = (tile1 + local_uv) / vec2(8.0, 4.0);
    float v0 = texture(sampler2D(u_textures[nslot], u_samplers[lsamp]), uv0).r;
    float v1 = texture(sampler2D(u_textures[nslot], u_samplers[lsamp]), uv1).r;
    return mix(v0, v1, zt);
}

float hg_phase(float cos_theta, float g) {
    float g2 = g * g;
    float denom = max(1.0 + g2 - 2.0 * g * cos_theta, 0.05);
    return (1.0 - g2) / (4.0 * 3.14159265 * denom * sqrt(denom));
}

vec3 srgb_to_linear_hdr(vec3 c) {
    vec3 a = max(c, vec3(0.0));
    return a * (a * (a * 0.305306011 + 0.682171111) + 0.012522878);
}

// ---- 3D medium (froxel fog) ----

// Thin base haze, thinning out over ~10 m above the floor.
float fog_air_density(float rel_y, float vapor_str) {
    return 0.000022 * vapor_str * exp(-max(rel_y, 0.0) / 950.0);
}

// Optical depth of the base air between heights rel_y0 and rel_y0 + dir_y * len above the floor: the exponential
// integral above the floor, constant density below it.
float fog_air_optical_depth(float rel_y0, float dir_y, float len, float vapor_str) {
    const float kH = 950.0;
    float a = 0.000022 * vapor_str;
    float ya = max(rel_y0, 0.0);
    float yb = max(rel_y0 + dir_y * len, 0.0);
    float above_len = abs(dir_y) > 1e-4 ? abs(yb - ya) / abs(dir_y) : (rel_y0 > 0.0 ? len : 0.0);
    float od_above = abs(dir_y) > 1e-4 ? a * kH * abs(exp(-ya / kH) - exp(-yb / kH)) / abs(dir_y)
                                       : a * exp(-ya / kH) * above_len;
    return od_above + a * max(len - above_len, 0.0);
}

// World-locked macro (~14 m cells: banks and clear pockets pinned to the terrain) and meso (~4.5 m, wind-advected
// curls) vapour banks, 1.9-5.2 m tall. The noise coordinates are kept for the self-shadow taps.
struct FogBank {
    float dens;
    float top;
    vec3 uvw_macro;
    vec3 uvw_meso;
};

FogBank fog_bank(vec3 P_world, float rel_y, float seconds, float vapor_str, uint nslot, uint lsamp, bool enabled) {
    FogBank b;
    b.dens = 0.0;
    b.top = 120.0;
    b.uvw_macro = vec3(0.0);
    b.uvw_meso = vec3(0.0);
    if (!enabled) return b;
    vec3 Pw = P_world - fog_wind_drift(seconds, kFogWindAloft);
    b.uvw_macro = vec3(Pw.x * 0.00018, rel_y * 0.00045, Pw.z * 0.00018);
    b.uvw_meso  = vec3(Pw.x * 0.00062, rel_y * 0.00110 - seconds * 0.00224, Pw.z * 0.00062);
    float n_macro = 0.5;
    float n_meso = 0.5;
    if (nslot != 0u) {
        n_macro = sample_vapor_noise(nslot, lsamp, b.uvw_macro);
        n_meso  = sample_vapor_noise(nslot, lsamp, b.uvw_meso);
    }
    b.top = 190.0 + n_macro * 330.0;
    float height_mask = (1.0 - smoothstep(b.top * 0.50, b.top, rel_y)) * smoothstep(-80.0, 20.0, rel_y);
    float raw_cloud = n_macro * 0.68 + n_meso * 0.32;
    float billow = smoothstep(0.42, 0.78, raw_cloud);
    billow = billow * billow * (3.0 - 2.0 * billow);
    b.dens = 0.00038 * billow * height_mask * vapor_str;
    return b;
}

// 2-tap Beer-Lambert self-shadow toward the sun with a powder term: lit crests, shaded interiors.
float fog_bank_self_lit(FogBank b, float rel_y, vec3 sun_w, uint nslot, uint lsamp) {
    float self_lit = 0.60;
    if (nslot != 0u && b.dens > 0.00005) {
        vec3 sun_step_m = vec3(sun_w.x * 0.00018, sun_w.y * 0.00045, sun_w.z * 0.00018) * 260.0;
        vec3 sun_step_s = vec3(sun_w.x * 0.00062, sun_w.y * 0.00110, sun_w.z * 0.00062) * 110.0;
        float occ_m = sample_vapor_noise(nslot, lsamp, b.uvw_macro + sun_step_m);
        float occ_s = sample_vapor_noise(nslot, lsamp, b.uvw_meso  + sun_step_s);
        float occ_cloud = smoothstep(0.36, 0.78, occ_m * 0.65 + occ_s * 0.35);
        float beer = exp(-occ_cloud * 2.2);
        float height_lit = smoothstep(-20.0, b.top * 0.85, rel_y);
        self_lit = clamp(beer * (0.45 + 0.75 * height_lit), 0.14, 1.35);
    }
    return self_lit;
}

// Neutral grey-white banks: soft grey interiors, near-white lit crests (no blue cast on top of the fog colour).
vec3 fog_bank_albedo(vec3 fog_rgb, float self_lit) {
    vec3 shadow_col = fog_rgb * 0.52;
    vec3 crest_col  = fog_rgb * 1.40 + vec3(0.11);
    return mix(shadow_col, crest_col, clamp(self_lit, 0.0, 1.0));
}

// Radiance of air-only fog (no banks: self-lit 0.60, sun fully visible), as froxel_inject.comp scatters it per
// unit extinction. cos_sun is between the view ray and the sun, both +Y-down view space.
float fog_phase(float cos_sun) {
    return clamp(hg_phase(cos_sun, 0.72) * 1.15 + 0.22, 0.0, 3.0);
}
vec3 fog_air_radiance(vec3 fog_lin, vec3 scat_lin, float scatter_strength, float cos_sun) {
    return fog_bank_albedo(fog_lin, 0.60) +
           scat_lin * (0.60 * fog_phase(clamp(cos_sun, -1.0, 1.0)) * scatter_strength * 2.2);
}

// ---- Ground layer (Swamp mist) ----

// Surge 0..1: from the fog intensity (vstr), or the host's explicit surge (phase1_slots.w = surge * 1024 + 1).
float fog_mist_surge(float fog_int, uint surge_override) {
    float surge = smoothstep(0.48, 1.05, fog_int);
    if (surge_override != 0u) {
        surge = float(surge_override - 1u) / 1024.0;
    }
    return surge;
}

// Mist colours from the fog and scatter colours and the zone tint.
void fog_mist_colours(vec3 fog_rgb, vec3 scatter_rgb, vec3 tint, float surge,
                      out vec3 mist_shadow, out vec3 mist_crest, out vec3 scat_lin) {
    vec3 fog_lin = srgb_to_linear_hdr(fog_rgb) * tint;
    // Grey-white mist: half way from the (often blue) fog colour to its own grey.
    fog_lin = mix(fog_lin, vec3(dot(fog_lin, vec3(0.2126, 0.7152, 0.0722))), 0.5);
    scat_lin = srgb_to_linear_hdr(scatter_rgb) * tint;
    // Close to the fog colour: in rain the fog is already pale, and anything brighter reads as snow.
    mist_shadow = fog_lin * 0.70;
    mist_crest  = mix(fog_lin * 1.05, fog_lin * 1.15, surge);
}

// Coverage of one fur shell at layer lf (0 bottom .. 1 top): the fluid density inside the simulated box, noise
// outside it, with piled-up vortex crests reaching the higher shells and parted wakes staying clear.
// ambient_d is the resting field (mist_ambient.glsl) at Q, which the sim relaxes to: outside the sim box the mist is
// that field, so the box edge blends like with like as it moves with the hunter.
float fog_mist_shell(vec2 Q_xz, vec2 sim_vel, float sim_d, float ambient_d, float sim_vort, float in_sim, float lf,
                     float surge, float seconds, uint nslot, uint lsamp) {
    // Seamless fallback outside the 32m Navier-Stokes box + crisp fine smoke tendrils inside.
    float detail = 0.55;
    if (nslot != 0u) {
        vec2 Qa = Q_xz - sim_vel * (2.4 + lf * 1.8) - fog_wind_drift(seconds, kFogWindGround).xz;
        // Neighbouring shells sample nearby noise so wisps stack into one body instead of separate sheets.
        detail = sample_vapor_noise(nslot, lsamp, vec3(Qa.x * 0.0020, lf * 0.22 + seconds * 0.0060, Qa.y * 0.0020));
    }
    float smoke_d = mix(ambient_d, sim_d, in_sim) * (0.78 + 0.45 * detail);
    // High enough that only the denser parts of the field are mist: wisps with clear gaps, not a sheet.
    float shell_thresh = mix(0.42, 0.36, surge) + lf * 0.30 - sim_vort * 0.28;
    // Wide, noise-broken edge so the mist fades out softly instead of ending in a crisp outline.
    return smoothstep(shell_thresh - 0.12, shell_thresh + 0.45, smoke_d) * mix(0.45, 1.0, detail);
}

#endif
