#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

// True 3D World-Space Volumetric Raymarched Fire Fragment Shader (MHFU Artstyle-Faithful):
// - Exact 3D world-space ray-box intersection + scene depth occlusion (wraps around logs, kettles, walls).
// - Adapts automatically between slender teardrop candle flames (rad < 9 cm) and rich 5-plume asymmetric
//   3D campfire/fireplace/torch tongues with high-frequency ridged licks and tight rising sparks.
// - Saturated MHFU crimson-orange-amber-gold thermal ramp (never washes out to white or grey smoke).

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];

struct VolFireParams {
    mat4 inv_view;
    mat4 view;
    vec4 proj_info;
    vec4 vz_and_size;
    vec4 time_and_count;
    uvec4 slots;
    vec4 fire_pos_rad[16];
    vec4 fire_heights[4];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer VolFireParamsBuf {
    VolFireParams p;
};

layout(push_constant) uniform VolFirePush {
    VolFireParamsBuf buf;
} pc;

layout(location = 0) flat in uint v_fire_idx;

uint g_noise_slot;
uint g_sampler_slot;
layout(location = 0) out vec4 o_color;

float ign(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

float hash31(vec3 p) {
    p = fract(p * 0.1031);
    p += dot(p, p.yzx + 33.33);
    return fract((p.x + p.y) * p.z);
}

// Smooth value noise on a 32-periodic lattice. The RG8 atlas holds 32 z-slices of 33x33 texels
// (one wrap texel); R = slice z, G = slice z+1, so one bilinear fetch at the smoothstep-warped
// position gives both x/y-interpolated slices and only the z blend remains.
float noise3(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    vec3 c = mod(i, 32.0);
    vec2 tile = vec2(mod(c.z, 8.0), floor(c.z * 0.125)) * 33.0;
    vec2 uv = (tile + c.xy + f.xy + 0.5) * vec2(1.0 / 264.0, 1.0 / 132.0);
    vec2 v = textureLod(sampler2D(u_textures[g_noise_slot], u_samplers[g_sampler_slot]), uv, 0.0).rg;
    return mix(v.x, v.y, f.z);
}

float fbm3(vec3 p) {
    float value = 0.0;
    float amp = 0.52;
    for (int i = 0; i < 3; ++i) {
        value += amp * noise3(p);
        p = p * 2.06 + vec3(13.1, 7.7, 3.4);
        amp *= 0.48;
    }
    return value;
}

float ridged3(vec3 p) {
    float value = 0.0;
    float amp = 0.56;
    for (int i = 0; i < 3; ++i) {
        float n = 1.0 - abs(2.0 * noise3(p) - 1.0);
        value += amp * (n * n);
        p = p * 2.15 + vec3(9.3, 5.1, 11.7);
        amp *= 0.45;
    }
    return value;
}

float plumeField(vec3 p, vec2 center_xz, float h_scale, float r_scale) {
    float h = clamp(p.y / (2.35 * h_scale), 0.0, 1.0);
    // Natural convective draw pulls outer tongues inward as they rise and taper to sharp tips.
    vec2 axis = mix(center_xz, center_xz * 0.25, h * h);
    float rad = mix(0.42 * r_scale, 0.03 * r_scale, pow(h, 0.78));
    float d = length(p.xz - axis) / max(rad, 0.015);
    float base_env = 1.0 - d;
    float v_fade = smoothstep(0.0, 0.09, p.y) * (1.0 - smoothstep(1.35 * h_scale, 2.30 * h_scale, p.y));
    return base_env * v_fade;
}

// Delicate 3D teardrop candle flame for small lights (Pokke House dresser candles, etc.).
vec2 candleSample(vec3 p, float t, float seed) {
    float h = clamp(p.y / 2.2, 0.0, 1.0);
    float sway_x = sin(t * 5.2 + seed * 12.0 + p.y * 2.2) * 0.14 * h;
    float sway_z = cos(t * 4.5 + seed * 19.0 + p.y * 1.9) * 0.14 * h;
    vec2 q = p.xz - vec2(sway_x, sway_z);
    // Classic teardrop profile: narrow wick base, bulbous lower middle, pointed dancing tip.
    float rad = mix(0.22, 0.42, smoothstep(0.0, 0.28, h)) * (1.0 - smoothstep(0.28, 1.0, h));
    float d = length(q) / max(rad, 0.02);
    float density = smoothstep(1.0, 0.15, d) * smoothstep(0.0, 0.12, p.y) * (1.0 - smoothstep(1.85, 2.25, p.y));
    float heat = clamp((1.0 - d) * 0.72 + (1.0 - h) * 0.25, 0.0, 1.0);
    return vec2(density, heat);
}

// Asymmetric 5-plume 3D campfire/fireplace/torch field with crisp MHFU-style jagged flame licks.
vec2 fireSample(vec3 p, float t, float seed) {
    float h = clamp(p.y / 2.5, 0.0, 1.0);

    // Subtle 3D convective helical swirl so orbiting the camera shows distinct 3D tongue parallax.
    float twist = h * 0.85 + sin(t * 2.3 + seed * 6.283) * 0.18 * h;
    float ct = cos(twist), st = sin(twist);
    vec3 pw = p;
    pw.xz = mat2(ct, -st, st, ct) * p.xz;

    // Higher-frequency buoyant domain warp for lively, crisp licking tongues (not slow wide blobs).
    vec3 q = pw * vec3(4.0, 2.1, 4.0) + vec3(seed * 9.1, -t * 4.8, seed * 13.7);
    float wx = fbm3(q) - 0.5;
    float wz = fbm3(q + vec3(19.3, 4.7, 11.2)) - 0.5;
    float warp_amp = mix(0.10, 0.62, pow(h, 0.85));
    pw.x += wx * warp_amp;
    pw.z += wz * warp_amp;

    // 5 asymmetric 3D flame plumes spread across the firewood bed (fuller base, lively dancing crown).
    float f0 = plumeField(pw, vec2( 0.02, -0.04), 1.02, 0.96);
    float f1 = plumeField(pw, vec2(-0.36,  0.22), 0.80, 0.82);
    float f2 = plumeField(pw, vec2( 0.38,  0.14), 0.76, 0.80);
    float f3 = plumeField(pw, vec2(-0.14, -0.36), 0.84, 0.82);
    float f4 = plumeField(pw, vec2( 0.26, -0.28), 0.72, 0.76);
    float shape = max(max(max(f0, f1), max(f2, f3)), f4);
    // Early-out in empty outer bounding-box regions: max noise boost cannot lift raw above 0.24 when shape < -0.52.
    if (shape < -0.52) return vec2(0.0);

    // High-frequency ridged 3D turbulence carves sharp, fiery MHFU-style flame licks & forked tips!
    vec3 qt = pw * vec3(5.6, 2.8, 5.6) + vec3(seed * 5.7, -t * 6.8, seed * 3.1);
    float ridges = ridged3(qt);
    float ridge_shape = shape + (ridges - 0.47) * mix(0.58, 1.22, h);
    bool can_spark = p.y > 0.80 && p.y < 2.28 && length(p.xz) < 0.52;
    // The three fBm octaves sum to less than 0.90. Skip wisps where even
    // their maximum cannot contribute density, unless an ember can pass here.
    if (!can_spark && ridge_shape + 0.40 * 0.34 < 0.24) return vec2(0.0);
    float wisps  = fbm3(qt * 1.55 + vec3(7.1, -t * 2.8, 4.3));

    float raw = ridge_shape + (wisps - 0.50) * 0.34;
    float density = smoothstep(0.24, 0.56, raw);
    density *= smoothstep(0.0, 0.07, p.y);
    density *= 1.0 - smoothstep(1.62, 2.35, p.y);

    // Temperature gradient tuned to MHFU's iconic glowing fire aesthetic:
    // vivid crimson-orange outer licks + bright golden-yellow inner filaments tracing up each tongue.
    float radial_core = exp(-dot(pw.xz, pw.xz) * 4.5);
    float lower_core = (1.0 - smoothstep(0.04, 1.40, p.y));
    float filament = pow(clamp(ridges, 0.0, 1.0), 2.2) * 0.38;
    float heat = clamp(
        density * 0.32 +
        radial_core * lower_core * 0.46 +
        filament,
        0.0, 1.0);

    // Tight, tiny glowing embers rising only directly above the flame core (never straying outside logs).
    if (can_spark) {
        vec3 sp = p * vec3(8.0, 5.2, 8.0) + vec3(sin(t * 2.0 + p.y * 3.2) * 0.30, -t * 5.2, cos(t * 1.8 + p.y * 2.9) * 0.30);
        vec3 cell = floor(sp);
        vec3 cf = fract(sp) - 0.5;
        float r = hash31(cell + vec3(seed * 31.0));
        if (r > 0.962) {
            vec3 off = (vec3(hash31(cell + 1.1), hash31(cell + 2.3), hash31(cell + 3.7)) - 0.5) * 0.45;
            float spark = smoothstep(0.16, 0.02, length(cf - off)) * (1.0 - smoothstep(1.85, 2.28, p.y));
            if (spark > 0.01) {
                density = max(density, spark * 0.85);
                heat = max(heat, 0.72);
            }
        }
    }

    return vec2(density, heat);
}

// MHFU artstyle-faithful wood-fire emission palette (linear RGB):
// Vivid glowing vermilion-red rims -> saturated fiery orange tongues -> rich golden-amber veins -> warm yellow core.
vec3 fireColorLinear(float heat) {
    vec3 red    = vec3(0.98, 0.038, 0.001);
    vec3 orange = vec3(1.00, 0.185, 0.003);
    vec3 gold   = vec3(1.00, 0.54,  0.028);
    vec3 cream  = vec3(1.00, 0.90,  0.44);

    vec3 c = mix(red, orange, smoothstep(0.08, 0.44, heat));
    c = mix(c, gold, smoothstep(0.44, 0.78, heat));
    c = mix(c, cream, smoothstep(0.80, 0.98, heat));
    return c;
}

vec2 intersectBox(vec3 ro, vec3 rd) {
    vec3 safe_rd = mix(rd - 1e-6, rd + 1e-6, greaterThanEqual(rd, vec3(0.0)));
    vec3 inv_rd = 1.0 / safe_rd;
    vec3 lo = vec3(-1.0, 0.0, -1.0);
    vec3 hi = vec3( 1.0, 2.5,  1.0);
    vec3 a = (lo - ro) * inv_rd;
    vec3 b = (hi - ro) * inv_rd;
    vec3 tmin = min(a, b);
    vec3 tmax = max(a, b);
    return vec2(max(max(tmin.x, tmin.y), tmin.z), min(min(tmax.x, tmax.y), tmax.z));
}

float linear_eye_z(VolFireParams p, float d) {
    float zn = (d * 65535.0 - p.vz_and_size.y) / max(abs(p.vz_and_size.x), 1e-3);
    float denom = zn + p.proj_info.z;
    if (abs(denom) < 1e-5) denom = (denom >= 0.0 ? 1e-5 : -1e-5);
    return clamp(abs(p.proj_info.w / denom), 0.1, 20000.0);
}

void main() {
    VolFireParams p = pc.buf.p;
    g_noise_slot = p.slots.y;
    g_sampler_slot = p.slots.z;
    uint fi = v_fire_idx;
    if (fi >= 16u) discard;

    vec4 pr = p.fire_pos_rad[fi];
    float h_world = p.fire_heights[fi >> 2u][fi & 3u];
    float rad_w = pr.w * 1.05;
    float hgt_w = h_world * 0.96;
    vec3 base_w = pr.xyz - vec3(0.0, h_world * 0.03, 0.0);
    bool is_candle = (pr.w < 9.0);

    vec2 uv = gl_FragCoord.xy / max(p.time_and_count.zw, vec2(1.0)); // half-res fire target size
    vec2 ndc = uv * 2.0 - 1.0;
    vec3 ray_psp = normalize(vec3(ndc.x * p.proj_info.x, -ndc.y * p.proj_info.y, -1.0));
    vec3 cam_w = p.inv_view[3].xyz;
    vec3 ray_w = normalize(mat3(p.inv_view) * ray_psp);

    vec3 inv_scale = vec3(1.0 / max(rad_w, 1.0), 2.5 / max(hgt_w, 1.0), 1.0 / max(rad_w, 1.0));
    vec3 ro = (cam_w - base_w) * inv_scale;
    vec3 rd_unnorm = ray_w * inv_scale;
    float rd_len = length(rd_unnorm);
    vec3 rd = rd_unnorm / max(rd_len, 1e-6);

    vec2 bounds = intersectBox(ro, rd);
    float start = max(bounds.x, 0.0);
    float end = bounds.y;
    if (end <= start) discard;

    uint dslot = p.slots.x;
    if (dslot != 0u) {
        ivec2 dsz = textureSize(u_textures[dslot], 0);
        // Rendered at half resolution: map the pixel center onto the full-res depth.
        ivec2 dip = clamp(ivec2(uv * vec2(dsz)), ivec2(0), dsz - ivec2(1));
        float d_scene = texelFetch(u_textures[dslot], dip, 0).r;
        if (d_scene < 0.99992 && d_scene > 0.00001) {
            float scene_z = linear_eye_z(p, d_scene);
            float scene_dist_w = scene_z / max(-ray_psp.z, 0.05);
            float scene_t = scene_dist_w * rd_len;
            end = min(end, scene_t);
            if (end <= start) discard;
        }
    }

    const int kSteps = 40;
    float ds = (end - start) / float(kSteps);
    float jitter = ign(gl_FragCoord.xy);
    float t_anim = p.time_and_count.x;
    float seed = fract(dot(pr.xz, vec2(0.0137, 0.0291)));

    vec3 radiance = vec3(0.0);
    float transmittance = 1.0;
    float heat_acc = 0.0;
    float w_acc = 0.0;
    float top = is_candle ? 2.25 : 2.35;

    for (int i = 0; i < kSteps; ++i) {
        float t = start + (float(i) + jitter) * ds;
        vec3 pos = ro + rd * t;
        if (pos.y <= 0.0 || pos.y >= top) continue;

        vec2 dh = is_candle ? candleSample(pos, t_anim, seed) : fireSample(pos, t_anim, seed);
        float density = dh.x;
        if (density > 0.01) {
            float heat = dh.y;
            float extinction = density * 4.4;
            float alpha = 1.0 - exp(-extinction * ds);

            vec3 source = fireColorLinear(heat) * (1.15 + heat * heat * 2.2);

            float w = transmittance * alpha;
            radiance += w * source;
            heat_acc += w * heat;
            w_acc += w;
            transmittance *= (1.0 - alpha);
            if (transmittance < 0.02) break;
        }
    }

    float raw_a = clamp(1.0 - transmittance, 0.0, 1.0);
    float out_a = smoothstep(0.06, 0.85, raw_a);
    if (out_a <= 0.005) discard;

    // Chroma-preserving tonemapping: preserves MHFU's vivid orange/crimson saturation (no white bleach!).
    vec3 avg_rad = radiance / max(raw_a, 1e-4);
    float lum = dot(avg_rad, vec3(0.2126, 0.7152, 0.0722));
    float mapped_lum = lum / (1.0 + lum * 0.55);
    vec3 col = avg_rad * (mapped_lum / max(lum, 1e-4));
    col = pow(clamp(col, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));

    // Luminous MHFU fire blend: outer crimson-orange licks glow semi-additively over logs & snow,
    // while hot golden-yellow cores stay rich and crisp!
    float avg_heat = heat_acc / max(w_acc, 1e-4);
    float blend_a = out_a * mix(0.42, 0.90, smoothstep(0.18, 0.78, avg_heat));
    o_color = vec4(col * (out_a * 1.12), blend_a);
}
