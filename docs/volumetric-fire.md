# Volumetric Fire & FireBall Reference Guide (Removed / Disabled)

> **Status:** Removed from runtime. MHFU's native 2D fire quads (campfires, torches, candles) and native monster fireball sprites now render directly without volumetric replacement or `MaterialClass::FireBall` overrides. `MaterialClass::Fire` remains as a core semantic class (exempt from diffuse AO, marked reactive, and used for point-light emission).

This document preserves every shader, constant, hash, and wiring step needed to re-enable volumetric fire and fireball enhancements later. For the reverse-engineered `ProjectileManager` struct and velocity-aligned 3D projectile fireball patch, see [re-engine-fireball.md](re-engine-fireball.md).

## What Was Removed

1. **Half-res raymarched volumetric fire pass (`vol_fire`)**:
   - `platforms/psp/frontend/backends/vulkan/shaders/vol_fire.vert`
   - `platforms/psp/frontend/backends/vulkan/shaders/vol_fire.frag`
   - `platforms/psp/frontend/backends/vulkan/shaders/vol_fire_composite.vert`
   - `platforms/psp/frontend/backends/vulkan/shaders/vol_fire_composite.frag`
   - `compile.py` entries: `kVolFireVertSpv`, `kVolFireFragSpv`, `kVolFireCompositeVertSpv`, `kVolFireCompositeFragSpv`
   - `vk_lighting.hpp` / `vk_lighting.cpp`: `VolFireParams`, `FireVolume`, `kMaxFireVolumes`, `fire_volumes`, `fire_volume_count`, `vol_fire_pipe_`, `vol_fire_composite_pipe_`, `vol_fire_composite_reactive_pipe_`, `fire_noise_tex_`, `fire_half_tex_`, `ensure_fire_noise()`, `ensure_fire_half()`, and the half-res raymarch + overlay composite draws
   - `vk_backend.cpp`: `replace_2d_fire` suppression of native 2D fire quads and `fire_volumes` bounding-box emitter loop
   - `vk_scene.cpp`: skip of native `MaterialClass::Fire` additive draws (`!clear && !rb.setup.through && mat_cls == MaterialClass::Fire && rb.setup.is_additive_vfx && enhanced_lighting_active()`) and batch-merge exclusion
2. **`MaterialClass::FireBall` (originally commit `874f389a`)**:
   - `platforms/psp/frontend/semantic_scene.hpp`: `FireBall = 16`
   - `games/mhfu/host/material_hashes.inc`: `0xffbde644u` (Yian Garuga / monster orange fireball additive quads)
   - `platforms/psp/frontend/backends/vulkan/vk_backend.cpp`: reactive mask, `is_non_surface_mat`, forced warm dynamic point light (`cr>=1.0, cg>=0.48, cb<=0.14`, `intensity=0.42`, `radius=165+...`, bypassing `near_hunter` exclusion)
   - `platforms/psp/frontend/backends/vulkan/vk_scene.cpp`: water/replay/cull exclusions for `MaterialClass::FireBall`
3. **Combat VFX stylized fire lick puff (originally commit `c4e481e7`)**:
   - Reverted `combat_vfx.vert` (`elem == 1`) and `combat_vfx.frag` (shape `6`) back to soft radial flame puff + rising embers.

## Existing Git Commits to Reference

- `c4e481e7` — `vulkan: model volumetric fire after Spatial Fire Raymarched v2`
- `874f389a` — `mhfu: add MaterialClass::FireBall with warm dynamic light`
- `c431bd7f` — `vulkan/shaders: fix water rev-z, fire bounds, smoothstep UB, dust sampling, and dead code`

You can inspect or cherry-pick the exact original diffs with:

```bash
git show 874f389a
git show c4e481e7 -- platforms/psp/frontend/backends/vulkan/shaders/combat_vfx.frag platforms/psp/frontend/backends/vulkan/shaders/combat_vfx.vert
```

## Wiring Required to Re-Enable

### 1. Re-add `compile.py` entries

In `platforms/psp/frontend/backends/vulkan/shaders/compile.py`:

```python
("kVolFireVertSpv", "vol_fire.vert"),
("kVolFireFragSpv", "vol_fire.frag"),
("kVolFireCompositeVertSpv", "vol_fire_composite.vert"),
("kVolFireCompositeFragSpv", "vol_fire_composite.frag"),
```

### 2. Re-add `vk_lighting.hpp` structs & members

- `struct alignas(16) VolFireParams` (`sizeof == 512`, `inv_view`, `view`, `proj_info`, `vz_and_size`, `time_and_count`, `slots`, `fire_pos_rad[16][4]`, `fire_heights[4][4]`)
- `struct FireVolume { float x, base_y, z, radius, height; };`
- On `LightingFrameInput`: `static constexpr std::size_t kMaxFireVolumes = 16;`, `FireVolume fire_volumes[kMaxFireVolumes]{};`, `std::uint32_t fire_volume_count = 0u;`
- On `LightingPipeline`: `ensure_fire_noise()`, `ensure_fire_half()`, `vol_fire_pipe_`, `vol_fire_composite_pipe_[2]`, `vol_fire_composite_reactive_pipe_[2]`, `fire_noise_tex_`, `fire_half_tex_`

### 3. Re-add `vk_lighting.cpp` resources & render pass

- Pipeline creation (back-face culled cube `VK_CULL_MODE_FRONT_BIT`, premultiplied emission-absorption `ONE` / `ONE_MINUS_SRC_ALPHA`, plus full-screen triangle composite variants via `make_overlay_variants`)
- Destruction of `fire_noise_tex_`, `fire_half_tex_`, `vol_fire_pipe_`, `vol_fire_composite_pipe_`, `vol_fire_composite_reactive_pipe_`
- `ensure_fire_noise()`: 32-periodic `RG8_UNORM` lattice atlas (`8x4` tiles of `33x33`, `264x132` total) holding slices `z` and `z+1` so one bilinear fetch gives x/y interpolation
- `ensure_fire_half()`: half-res `R16G16B16A16_SFLOAT` premultiplied RGBA render target
- In `run_weather`: upload `VolFireParams` to `kSlotVolFire = 20u`, raymarch 36 verts x `vol_fire_count` instances into `fire_half_tex_`, then composite over the scene before weather/combat particles (`vkCmdDraw(cmd, 3u, 1u, 0u, 0u)`)

### 4. Re-add `vk_backend.cpp` & `vk_scene.cpp` fire suppression + emitter

- In `vk_backend.cpp`:
  - `replace_2d_fire`: skip native 2D crossed fire quads when `!clear && !setup_.through && is_shown_target(setup_.target) && mat_cls == MaterialClass::Fire && setup_.is_additive_vfx && enhanced_lighting_active()`
  - Emit/merge bounding boxes (`batch_world_cnt_ >= 6u`) into `cur_light_in_.fire_volumes[]` (radius clamped `[3, 110]`, height `[6, 200]`, merge radius `min(30, max(r1, r2) * 0.85)`, merge Y `min(55, max(h1, h2) * 0.90)`)
- In `vk_scene.cpp`:
  - Skip native `MaterialClass::Fire && rb.setup.is_additive_vfx && enhanced_lighting_active()` draws and exclude them from batch merging

### 5. Re-add `MaterialClass::FireBall` (optional)

Apply `git show 874f389a`:
- `MaterialClass::FireBall = 16` in `semantic_scene.hpp`
- `0xffbde644u` -> `MC::FireBall` in `games/mhfu/host/material_hashes.inc`
- Warm point-light override + reactive mask + non-surface/water exclusions in `vk_backend.cpp` and `vk_scene.cpp`

## Preserved Shader Sources

### `vol_fire.vert`

```glsl
#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

// True 3D World-Space Volumetric Fire Bounding-Box Vertex Shader.
// Draws back-faces of each fire's 3D world bounding box (36 verts/instance) so every pixel
// covered by the fire volume is raymarched exactly once — even when the camera is inside the box.

struct VolFireParams {
    mat4 inv_view;        // column-major: PSP view (+Y up) -> world space (cm)
    mat4 view;            // column-major: world space (cm) -> PSP view (+Y up)
    vec4 proj_info;       // x = 1/p00, y = 1/p11, z = p10, w = p14
    vec4 vz_and_size;     // x = vz_scale, y = vz_center, z = full_w, w = full_h
    vec4 time_and_count;  // x = elapsed_sec (120 Hz), y = float(fire_count), z = 0, w = 0
    uvec4 slots;          // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = 0
    vec4 fire_pos_rad[16];// xyz = world base center (cm), w = radius_xz (cm)
    vec4 fire_heights[4]; // 16 packed heights (cm), 4 per vec4
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer VolFireParamsBuf {
    VolFireParams p;
};

layout(push_constant) uniform VolFirePush {
    VolFireParamsBuf buf;
} pc;

layout(location = 0) flat out uint v_fire_idx;

const vec3 kCubePos[36] = vec3[36](
    vec3(-1.0, 0.0,  1.0), vec3( 1.0, 0.0,  1.0), vec3( 1.0, 1.0,  1.0),
    vec3(-1.0, 0.0,  1.0), vec3( 1.0, 1.0,  1.0), vec3(-1.0, 1.0,  1.0),
    vec3( 1.0, 0.0, -1.0), vec3(-1.0, 0.0, -1.0), vec3(-1.0, 1.0, -1.0),
    vec3( 1.0, 0.0, -1.0), vec3(-1.0, 1.0, -1.0), vec3( 1.0, 1.0, -1.0),
    vec3( 1.0, 0.0,  1.0), vec3( 1.0, 0.0, -1.0), vec3( 1.0, 1.0, -1.0),
    vec3( 1.0, 0.0,  1.0), vec3( 1.0, 1.0, -1.0), vec3( 1.0, 1.0,  1.0),
    vec3(-1.0, 0.0, -1.0), vec3(-1.0, 0.0,  1.0), vec3(-1.0, 1.0,  1.0),
    vec3(-1.0, 0.0, -1.0), vec3(-1.0, 1.0,  1.0), vec3(-1.0, 1.0, -1.0),
    vec3(-1.0, 1.0,  1.0), vec3( 1.0, 1.0,  1.0), vec3( 1.0, 1.0, -1.0),
    vec3(-1.0, 1.0,  1.0), vec3( 1.0, 1.0, -1.0), vec3(-1.0, 1.0, -1.0),
    vec3(-1.0, 0.0, -1.0), vec3( 1.0, 0.0, -1.0), vec3( 1.0, 0.0,  1.0),
    vec3(-1.0, 0.0, -1.0), vec3( 1.0, 0.0,  1.0), vec3(-1.0, 0.0,  1.0)
);

void main() {
    VolFireParams p = pc.buf.p;
    uint fi = uint(gl_InstanceIndex);
    v_fire_idx = fi;
    if (fi >= uint(p.time_and_count.y) || fi >= 16u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }

    vec4 pr = p.fire_pos_rad[fi];
    float h = p.fire_heights[fi >> 2u][fi & 3u];
    float rad = pr.w * 1.18;
    float hgt = h * 1.02;

    vec3 corner = kCubePos[gl_VertexIndex];
    vec3 world_pos = pr.xyz + vec3(corner.x * rad, corner.y * hgt - h * 0.04, corner.z * rad);
    vec3 vp = (p.view * vec4(world_pos, 1.0)).xyz;

    float p00 = 1.0 / max(abs(p.proj_info.x), 1e-5);
    float p11 = 1.0 / max(abs(p.proj_info.y), 1e-5);
    float clip_w = -vp.z;
    gl_Position = vec4(vp.x * p00, -vp.y * p11, 0.5 * clip_w, clip_w);
}
```

### `vol_fire.frag`

```glsl
#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

// World-Space Raymarched Volumetric Fire modeled after Dari0us's Spatial Fire Raymarched v2.0.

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
    float v = 0.54 * noise3(p);
    v += 0.30 * noise3(p * 2.13 + vec3(11.3, 6.1, 4.7));
    v += 0.16 * noise3(p * 4.37 + vec3(3.7, 17.9, 9.2));
    return v;
}

float sdfBox(vec3 p, vec3 b) {
    vec3 q = abs(p) - b;
    return length(max(vec3(0.0), q)) + min(0.0, max(q.x, max(q.y, q.z)));
}

vec3 sampleWobble(vec3 p, float t, float seed, float strength, float freq, float speed) {
    vec3 s = vec3(seed * 7.3, 0.0, seed * 11.9);
    float wx = noise3((p + vec3(13.1, 0.0, 0.0)) * freq + s + vec3(0.0, -t * speed, 0.0));
    float wy = noise3((p + vec3(0.0, 27.4, 0.0)) * freq + s + vec3(0.0, -t * speed * 1.2, 0.0));
    float wz = noise3((p + vec3(0.0, 0.0, 41.7)) * freq + s + vec3(0.0, -t * speed * 0.8, 0.0));
    return (vec3(wx, wy, wz) - 0.5) * strength;
}

float fireSdf(vec3 pos, float t, float seed, bool is_torch) {
    const vec3 box_half = vec3(is_torch ? 0.66 : 0.88, 1.18, is_torch ? 0.66 : 0.88);
    vec3 local_p = pos - vec3(0.0, 1.22, 0.0);
    float h = clamp(pos.y / 2.44, 0.0, 1.0);

    float taper_factor = is_torch ? 0.62 : 0.52;
    float current_taper = max(0.08, 1.0 - h * taper_factor);
    vec3 tapered_p = local_p;
    tapered_p.xz /= current_taper;

    float wobble_mask = mix(0.18, 1.0, smoothstep(0.0, 0.16, h));
    vec3 wobble = sampleWobble(
        local_p, t, seed,
        (is_torch ? 0.62 : 0.78) * wobble_mask,
        is_torch ? 0.95 : 0.82,
        is_torch ? 2.15 : 1.75);

    float dist = sdfBox(tapered_p, box_half);
    float sdf_freq = is_torch ? 1.55 : 1.32;
    float sdf_scroll = is_torch ? 3.2 : 2.5;
    float distortion = fbm3((local_p + wobble) * sdf_freq + vec3(seed * 5.1, -t * sdf_scroll, seed * 8.3));
    return dist + distortion * 0.42;
}

vec4 candleEval(vec3 p, float t, float seed) {
    float h = clamp(p.y / 2.20, 0.0, 1.0);
    float sway_mask = smoothstep(0.08, 0.90, h);
    float sway_x = sin(t * 4.8 + seed * 12.0 + p.y * 1.8) * 0.12 * sway_mask;
    float sway_z = cos(t * 4.1 + seed * 19.0 + p.y * 1.6) * 0.12 * sway_mask;
    vec2 q = p.xz - vec2(sway_x, sway_z);

    float rad = mix(0.22, 0.44, smoothstep(0.0, 0.26, h)) * (1.0 - smoothstep(0.26, 1.0, h));
    float d = length(q) / max(rad, 0.02);

    float outer = (1.0 - smoothstep(0.46, 1.0, d)) * smoothstep(0.0, 0.12, p.y) * (1.0 - smoothstep(1.80, 2.22, p.y));
    float inner_sway = sin((t + 0.06) * 4.8 + seed * 12.0 + p.y * 1.8) * 0.08 * sway_mask;
    float d_in = length(p.xz - vec2(inner_sway, sway_z * 0.72)) / max(rad * 0.56, 0.015);
    float inner = (1.0 - smoothstep(0.28, 0.90, d_in)) * smoothstep(0.10, 0.28, h) * (1.0 - smoothstep(0.58, 0.86, h));

    float density = max(outer, inner);
    if (density <= 0.005) return vec4(0.0);

    vec3 outer_c = vec3(0.86, 0.045, 0.002);
    vec3 mid_c   = vec3(1.00, 0.360, 0.012);
    vec3 core_c  = vec3(1.00, 0.820, 0.280);
    vec3 wick_c  = vec3(0.24, 0.460, 0.960);

    float root_hint = (1.0 - smoothstep(0.02, 0.18, h)) * (1.0 - smoothstep(0.25, 0.85, d));
    vec3 col = mix(outer_c, mid_c, smoothstep(0.0, 0.75, 1.0 - d));
    col = mix(col, core_c, inner);
    col = mix(col, wick_c, root_hint * 0.55);
    return vec4(col * mix(1.0, 2.1, inner), density);
}

vec4 spatialFireEval(vec3 pos, float t, float seed, bool is_torch) {
    float h = clamp(pos.y / 2.44, 0.0, 1.0);
    vec3 local_p = pos - vec3(0.0, 1.22, 0.0);

    float sdf_dist = fireSdf(pos, t, seed, is_torch);
    float density = 0.0;
    float noise_val = 0.0;

    if (sdf_dist < 0.0) {
        float wobble_mask = mix(0.20, 1.0, smoothstep(0.0, 0.16, h));
        vec3 wobble = sampleWobble(
            local_p, t, seed + 0.37,
            (is_torch ? 0.48 : 0.62) * wobble_mask,
            is_torch ? 1.15 : 1.00,
            is_torch ? 2.00 : 1.65);

        float dens_freq = is_torch ? 2.15 : 1.85;
        float dens_scroll = is_torch ? 4.4 : 3.4;
        noise_val = fbm3((local_p + wobble) * dens_freq + vec3(seed * 3.7, -t * dens_scroll, seed * 9.1));

        float thresh = 0.44;
        float noise_shaping = 1.0 - smoothstep(thresh * 0.72, thresh * 1.28, noise_val);
        float sharpness = 0.78;
        density = clamp(smoothstep(0.0, sharpness, -sdf_dist * 0.85 + noise_shaping * 0.72), 0.0, 1.0);

        float height_alpha = pow(smoothstep(0.46, 1.0, h), 0.42);
        density *= (1.0 - height_alpha);
        density *= smoothstep(0.0, 0.09, h);

        float max_r = is_torch ? 0.68 : 0.90;
        density *= 1.0 - smoothstep(0.0, max_r * 0.96, length(local_p.xz));
    }

    float spark_mask = 0.0;
    if (pos.y > 0.75 && pos.y < 2.38 && length(pos.xz) < (is_torch ? 0.42 : 0.62)) {
        vec3 sp = pos * vec3(8.5, 5.2, 8.5)
                + vec3(sin(t * 2.2 + pos.y * 2.6) * 0.24, -t * 5.4, cos(t * 1.9 + pos.y * 2.3) * 0.24);
        vec3 cell = floor(sp);
        vec3 cf = fract(sp) - 0.5;
        float r = hash31(cell + vec3(seed * 31.0));
        if (r > 0.980) {
            vec3 off = (vec3(hash31(cell + 1.1), hash31(cell + 2.3), hash31(cell + 3.7)) - 0.5) * 0.40;
            spark_mask = (1.0 - smoothstep(0.02, 0.11, length(cf - off))) * (1.0 - smoothstep(1.95, 2.38, pos.y));
        }
    }

    if (density <= 0.005 && spark_mask <= 0.005) return vec4(0.0);

    vec3 color_outer = vec3(0.82, 0.016, 0.002);
    vec3 color_mid   = vec3(1.00, 0.340, 0.006);
    vec3 color_core  = vec3(1.00, 0.800, 0.240);
    vec3 color_smoke = vec3(0.045, 0.014, 0.007);

    vec3 col = mix(color_outer, color_mid, smoothstep(0.18, 0.80, noise_val));
    float core_factor = smoothstep(0.36, 0.84, density * (is_torch ? 1.75 : 1.90) * (1.0 - h * 0.35));
    col = mix(col, color_core, core_factor);

    float smoke_factor = smoothstep(0.58, 1.0, h * (1.0 - density));
    col = mix(col, color_smoke, smoke_factor * 0.72);

    vec3 emission = col * mix(0.85, 2.35, core_factor);
    if (spark_mask > density) {
        emission = vec3(1.00, 0.62, 0.10) * 2.4;
        density = spark_mask;
    }

    return vec4(emission, density);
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

#include "depth_common.glsl"

float linear_eye_z(VolFireParams p, float d) {
    return depth_to_eye_z(d, p.vz_and_size, p.proj_info);
}

void main() {
    VolFireParams p = pc.buf.p;
    g_noise_slot = p.slots.y;
    g_sampler_slot = p.slots.z;
    uint fi = v_fire_idx;
    if (fi >= 16u) discard;

    vec4 pr = p.fire_pos_rad[fi];
    float h_world = p.fire_heights[fi >> 2u][fi & 3u];
    float rad_w = pr.w * 1.18;
    float hgt_w = h_world * 1.02;
    vec3 base_w = pr.xyz - vec3(0.0, h_world * 0.04, 0.0);
    bool is_candle = (pr.w < 9.0);
    bool is_torch = !is_candle && (pr.w < 28.0) && (h_world >= pr.w * 2.15);

    vec2 uv = gl_FragCoord.xy / max(p.time_and_count.zw, vec2(1.0));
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

    float scene_t = end + 1e3;
    uint dslot = p.slots.x;
    if (dslot != 0u) {
        ivec2 dsz = textureSize(u_textures[dslot], 0);
        ivec2 dip = clamp(ivec2(uv * vec2(dsz)), ivec2(0), dsz - ivec2(1));
        float d_scene = texelFetch(u_textures[dslot], dip, 0).r;
        if (!depth_is_sky(d_scene, p.vz_and_size)) {
            float scene_z = linear_eye_z(p, d_scene);
            float scene_dist_w = scene_z / max(-ray_psp.z, 0.05);
            scene_t = scene_dist_w * rd_len;
            end = min(end, scene_t);
            if (end <= start) discard;
        }
    }

    float angle_factor = clamp(1.0 - abs(ray_w.y), 0.0, 1.0);
    int steps = int(mix(20.0, 36.0, angle_factor));
    float ds = (end - start) / float(steps);
    float jitter = ign(gl_FragCoord.xy);
    float t_anim = p.time_and_count.x;
    float seed = fract(dot(pr.xz, vec2(0.0137, 0.0291)));

    vec3 radiance = vec3(0.0);
    float transmittance = 1.0;
    float top = is_candle ? 2.22 : 2.44;
    float extinction_k = is_candle ? 5.2 : 5.8;

    for (int i = 0; i < 36; ++i) {
        if (i >= steps) break;
        float t = start + (float(i) + jitter) * ds;
        vec3 pos = ro + rd * t;
        if (pos.y <= 0.0 || pos.y >= top) continue;

        vec4 ed = is_candle ? candleEval(pos, t_anim, seed) : spatialFireEval(pos, t_anim, seed, is_torch);
        float density = ed.a;
        if (density > 0.01) {
            float prox = smoothstep(0.0, 0.16, scene_t - t);
            density *= prox;
            if (density <= 0.005) continue;

            float alpha = 1.0 - exp(-density * ds * extinction_k);
            radiance += transmittance * alpha * ed.rgb;
            transmittance *= (1.0 - alpha);
            if (transmittance < 0.015) break;
        }
    }

    float raw_a = clamp(1.0 - transmittance, 0.0, 1.0);
    float out_a = smoothstep(0.06, 0.38, raw_a);
    if (out_a <= 0.005) discard;

    vec3 avg_rad = radiance / max(raw_a, 1e-4);
    float lum = dot(avg_rad, vec3(0.2126, 0.7152, 0.0722));
    float mapped_lum = lum / (1.0 + lum * 0.72);
    vec3 col = avg_rad * (mapped_lum / max(lum, 1e-4));
    col = pow(clamp(col, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));

    o_color = vec4(col * out_a, out_a);
}
```

### `vol_fire_composite.vert`

```glsl
#version 460

// Full-screen triangle for compositing the half-res volumetric fire.
void main() {
    vec2 p = vec2((gl_VertexIndex & 1) * 2.0, (gl_VertexIndex & 2) * 1.0);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
```

### `vol_fire_composite.frag`

```glsl
#version 460
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require

// Upsamples the half-res premultiplied volumetric fire over the scene (blend ONE, ONE_MINUS_SRC_ALPHA).

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];

struct VolFireParams {
    mat4 inv_view;
    mat4 view;
    vec4 proj_info;
    vec4 vz_and_size;     // z, w = full target size
    vec4 time_and_count;
    uvec4 slots;          // z = linear_sampler, w = fire_half_slot
    vec4 fire_pos_rad[16];
    vec4 fire_heights[4];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer VolFireParamsBuf {
    VolFireParams p;
};

layout(push_constant) uniform VolFirePush {
    VolFireParamsBuf buf;
} pc;

layout(location = 0) out vec4 o_color;
layout(location = 1) out vec4 o_reactive;

#include "depth_common.glsl"

float linear_eye_z(VolFireParams p, float d) {
    return depth_to_eye_z(d, p.vz_and_size, p.proj_info);
}

void main() {
    VolFireParams p = pc.buf.p;
    vec2 uv = gl_FragCoord.xy / max(p.vz_and_size.zw, vec2(1.0));
    vec4 fire = textureLod(sampler2D(u_textures[p.slots.w], u_samplers[p.slots.z]), uv, 0.0);
    if (max(max(fire.r, fire.g), max(fire.b, fire.a)) <= 0.001) discard;
    ivec2 full = textureSize(u_textures[p.slots.x], 0);
    ivec2 halfSize = ivec2(p.time_and_count.zw);
    float d = texelFetch(u_textures[p.slots.x], ivec2(uv * vec2(full)), 0).r;
    bool sky = depth_is_sky(d, p.vz_and_size);
    float z = linear_eye_z(p, d);
    vec2 pos = uv * vec2(halfSize) - 0.5;
    vec2 f = fract(pos);
    vec4 sum = vec4(0.0);
    float total = 0.0;
    for (int i = 0; i < 4; ++i) {
        ivec2 offset = ivec2(i & 1, i >> 1);
        ivec2 q = clamp(ivec2(floor(pos)) + offset, ivec2(0), halfSize - 1);
        ivec2 samplePx = ivec2((vec2(q) + 0.5) / vec2(halfSize) * vec2(full));
        float dq = texelFetch(u_textures[p.slots.x], samplePx, 0).r;
        if (sky != depth_is_sky(dq, p.vz_and_size)) continue;
        vec2 weights = mix(1.0 - f, f, vec2(offset));
        float w = weights.x * weights.y;
        if (!sky) w *= max(0.0, 1.0 - abs(linear_eye_z(p, dq) - z) / max(4.0, z * 0.05));
        sum += texelFetch(u_textures[p.slots.w], q, 0) * w;
        total += w;
    }
    if (total < 1e-4) discard;
    o_color = sum / total;
    o_reactive = vec4(0.0, 0.0, 0.0, clamp(o_color.a, 0.0, 1.0));
}
```
