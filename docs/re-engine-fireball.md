# RE Engine-Style Volumetric Fireball Guide (Disabled Reference)

> **Status:** Disabled / reference only. Runtime code is untouched and uses MHFU's native fireball sprites with `MaterialClass::FireBall` warm dynamic lighting.

This document preserves the reverse-engineered `ProjectileManager` layout and the exact tested patch for the velocity-aligned 3D volumetric fireball renderer (with expanding impact burst) so it can be re-enabled cleanly later.

## 1. Reversed `ProjectileManager` (`game_task.ovl`, `ULJM05500-FUC`)

- Global singleton pointer: `0x09C14250` (`ProjectileManager* mgr`)
- Intrusive doubly-linked list:
  - `head  = *(mgr + 0x502C)` (`20524`)
  - `tail  = *(mgr + 0x5030)`
  - `count = *(mgr + 0x5034)`
- `ProjectileBase` layout (base vtable `0x089B8318`, ctor `f_09B62320`):
  - `+0x00` `vtable` (`u32`)
  - `+0x04` `next` (`u32`)
  - `+0x08` `prev` (`u32`)
  - `+0x0C` `act` (`u8`) — fireball uses `8`
  - `+0x0D` `subtype` (`u8`)
  - `+0x0F` `owner_id` (`u8`)
  - `+0x10` `owner` (`Enemy*`)
  - `+0x15` `em_id` (`u8`)
  - `+0x40..+0x4B` `pos[3]` (`float` world XYZ, cm)
  - `+0x6C` `state` (`u8`) — `3` = in flight, `1` = impact / dying
  - `+0x90..+0x9B` `rot[3]` (`float`)
  - `+0xD8` `id` (`u8`)
- Fireball class: vtable `0x089B84F4` (factory `0x09B5EFD8`, 592 B), shared by `em01, em02, em15, em17, em20, em33, em40, em82, em83` (Rathian, Rathalos, Kut-Ku, Garuga, etc.).

### Live Verification Summary (Yian Garuga Hunt)
- `36/36` fireball samples matched `vt=0x089B84F4 act=8 sub=0 em=0`, `st=3` in flight (`st=1` on impact).
- Constant flight speed: `120.0 cm/tick` straight line.
- Zero false positives; unrelated projectiles had `act=11, 13, 25, 27`.
- GPU cost in area 4: `fire=36..192 us` (`0.04..0.19 ms`) at 81–106 FPS.

## 2. Visual Findings & Tuning Notes

- The tight flying comet (`radius=36 cm`, box `[-1.08..+1.08]` cross-section, `[-2.85..+1.05]` along velocity, high-freq FBM erosion, light soot only for `tail_t > 0.46`, `5.2` HDR core with `0.36` tonemap shoulder) looked sharp and punchy in flight.
- Frame-0 spawn direction is skipped until a valid velocity delta is measured (prevents flashing toward world `+Z`).
- `impactBurstEval` was tightened from `0.30 s` / `1.0 + 1.65*sqrt(age)` down to `0.22 s` / `1.0 + 0.85*sqrt(age)` with stronger noise erosion (`3.85` freq + `2.3x` detail) to avoid a soft orange bubble on hit.
- **Multi-region todo before shipping:** move `0x09C14250` and `0x089B84F4` out of `main.cpp` into `symbols.toml` for all regions (`ULJM05500-FUC`, `ULJM05500`, `ULES01213`, `ULUS10391`).

## 3. How to Re-Enable

1. Extract the diff block below to a file (e.g. `re_engine_fireball.patch`).
2. Apply it from the repository root:
   ```bash
   git apply re_engine_fireball.patch
   ```
3. Regenerate SPIR-V headers and rebuild:
   ```bash
   python3 platforms/psp/frontend/backends/vulkan/shaders/compile.py
   cmake --build build/linux-clang --target mhfu-fuc -j$(nproc)
   ```
4. Test in-game against Yian Garuga, Rathalos, Rathian, or Yian Kut-Ku.

## 4. Exact Patch

```diff
diff --git a/games/mhfu/host/main.cpp b/games/mhfu/host/main.cpp
index edc183d4..c1b508d4 100644
--- a/games/mhfu/host/main.cpp
+++ b/games/mhfu/host/main.cpp
@@ -1621,6 +1621,96 @@ void publish_fog_camera(Runtime &rt, mhf::psp::Frontend &frontend) {
         } else {
             s_player_hit_prev = false;
         }
+        // Read-only live fireball tracker from game_task.ovl ProjectileManager (0x09C14250 -> +0x502C list).
+        // Exact class: vt=0x089B84F4, act=8, state=3 (shared across Rathian, Rathalos, Kut-Ku, Garuga, Gravios, etc.).
+        {
+            constexpr std::uint32_t kProjMgrPtr = 0x09C14250u;
+            constexpr std::uint32_t kFireballVtable = 0x089B84F4u;
+            constexpr std::uint8_t kFireballAct = 8u;
+            constexpr float kFireballRadiusCm = 36.0f;
+            constexpr float kBurstDurationSec = 0.22f;
+            struct PrevFb { std::uint32_t addr; float x, y, z, vx, vy, vz; bool has_dir; bool seen; };
+            struct BurstFb { float x, y, z; std::chrono::steady_clock::time_point start; };
+            static std::array<PrevFb, mhf::psp::SceneCamera::kMaxFireballs> s_prev_fb{};
+            static std::size_t s_prev_fb_n = 0u;
+            static std::array<BurstFb, mhf::psp::SceneCamera::kMaxFireballs> s_bursts{};
+            static std::size_t s_burst_n = 0u;
+            const auto fb_now = std::chrono::steady_clock::now();
+
+            std::array<PrevFb, mhf::psp::SceneCamera::kMaxFireballs> cur_fb{};
+            std::size_t cur_fb_n = 0u;
+
+            const auto &pm = rt.memory();
+            if (pm.contains(kProjMgrPtr, 4u)) {
+                const std::uint32_t mgr = pm.load32(kProjMgrPtr);
+                if (mgr >= 0x08800000u && mgr < 0x0BF00000u && (mgr & 3u) == 0u && pm.contains(mgr + 0x5034u, 4u)) {
+                    std::uint32_t obj = pm.load32(mgr + 0x502Cu);
+                    std::size_t guard = 0u;
+                    while (obj >= 0x08800000u && obj < 0x0BF00000u && (obj & 3u) == 0u &&
+                           guard++ < 64u && cur_fb_n < cur_fb.size() && pm.contains(obj, 0x70u)) {
+                        const std::uint32_t vt = pm.load32(obj + 0x00u);
+                        const std::uint32_t next = pm.load32(obj + 0x04u);
+                        const std::uint8_t act = pm.load8(obj + 0x0Cu);
+                        const std::uint8_t st = pm.load8(obj + 0x6Cu);
+                        if (vt == kFireballVtable && act == kFireballAct && st == 3u) {
+                            const float px = std::bit_cast<float>(pm.load32(obj + 0x40u));
+                            const float py = std::bit_cast<float>(pm.load32(obj + 0x44u));
+                            const float pz = std::bit_cast<float>(pm.load32(obj + 0x48u));
+                            float vx = 0.0f, vy = 0.0f, vz = 0.0f;
+                            bool has_dir = false;
+                            for (std::size_t pi = 0u; pi < s_prev_fb_n; ++pi) {
+                                if (s_prev_fb[pi].addr == obj) {
+                                    s_prev_fb[pi].seen = true;
+                                    const float dx = px - s_prev_fb[pi].x;
+                                    const float dy = py - s_prev_fb[pi].y;
+                                    const float dz = pz - s_prev_fb[pi].z;
+                                    const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
+                                    if (len > 1.0f && len < 400.0f) {
+                                        vx = dx / len;
+                                        vy = dy / len;
+                                        vz = dz / len;
+                                        has_dir = true;
+                                    } else if (s_prev_fb[pi].has_dir) {
+                                        vx = s_prev_fb[pi].vx;
+                                        vy = s_prev_fb[pi].vy;
+                                        vz = s_prev_fb[pi].vz;
+                                        has_dir = true;
+                                    }
+                                    break;
+                                }
+                            }
+                            cur_fb[cur_fb_n++] = {obj, px, py, pz, vx, vy, vz, has_dir, false};
+                            // Skip frame-0 emit until real flight direction is known.
+                            if (has_dir && pose.fireball_count < mhf::psp::SceneCamera::kMaxFireballs) {
+                                pose.fireballs[pose.fireball_count++] = {px, py, pz, kFireballRadiusCm, vx, vy, vz, -1.0f};
+                            }
+                        }
+                        obj = next;
+                    }
+                }
+            }
+            // Spawn brief expanding impact burst for any flying fireball that just impacted/ended.
+            for (std::size_t pi = 0u; pi < s_prev_fb_n; ++pi) {
+                if (!s_prev_fb[pi].seen && s_prev_fb[pi].has_dir && s_burst_n < s_bursts.size()) {
+                    s_bursts[s_burst_n++] = {s_prev_fb[pi].x, s_prev_fb[pi].y, s_prev_fb[pi].z, fb_now};
+                }
+            }
+            std::size_t keep_n = 0u;
+            for (std::size_t bi = 0u; bi < s_burst_n; ++bi) {
+                const float age = std::chrono::duration<float>(fb_now - s_bursts[bi].start).count() / kBurstDurationSec;
+                if (age >= 0.0f && age < 1.0f) {
+                    s_bursts[keep_n++] = s_bursts[bi];
+                    if (pose.fireball_count < mhf::psp::SceneCamera::kMaxFireballs) {
+                        const float burst_r = kFireballRadiusCm * (1.0f + 0.85f * std::sqrt(age));
+                        pose.fireballs[pose.fireball_count++] = {
+                            s_bursts[bi].x, s_bursts[bi].y, s_bursts[bi].z, burst_r, 0.0f, 0.0f, 0.0f, age};
+                    }
+                }
+            }
+            s_burst_n = keep_n;
+            s_prev_fb = cur_fb;
+            s_prev_fb_n = cur_fb_n;
+        }
     }
     frontend.set_scene_camera(pose);
 }
diff --git a/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.frag b/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.frag
index c3093d04..adeb1ddb 100644
--- a/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.frag
+++ b/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.frag
@@ -25,6 +25,7 @@ struct VolFireParams {
     uvec4 slots;
     vec4 fire_pos_rad[16];
     vec4 fire_heights[4];
+    vec4 fire_vel[16];
 };
 
 layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer VolFireParamsBuf {
@@ -220,11 +221,124 @@ vec4 spatialFireEval(vec3 pos, float t, float seed, bool is_torch) {
     return vec4(emission, density);
 }
 
-vec2 intersectBox(vec3 ro, vec3 rd) {
+// Analytic blackbody radiation approximation (Kelvin -> linear RGB) inspired by SIGGRAPH pyro shading.
+vec3 blackbodyLinear(float heat) {
+    float k = mix(900.0, 5200.0, clamp(heat, 0.0, 1.0));
+    float t = k * 0.01;
+    vec3 c;
+    c.r = (t <= 66.0) ? 1.0 : clamp(pow(t - 60.0, -0.13320476) * 1.292936, 0.0, 1.0);
+    c.g = (t <= 66.0) ? clamp((99.470802 * log(max(t, 1.0)) - 161.119568) / 255.0, 0.0, 1.0)
+                      : clamp(pow(t - 60.0, -0.07551485) * 1.129891, 0.0, 1.0);
+    c.b = (t >= 66.0) ? 1.0 : ((t <= 19.0) ? 0.0 : clamp((138.517731 * log(max(t - 10.0, 1.0)) - 305.044793) / 255.0, 0.0, 1.0));
+    return pow(clamp(c, vec3(0.0), vec3(1.0)), vec3(2.2));
+}
+
+// RE Engine / MH Wilds / Niagara velocity-aligned volumetric fireball.
+// Local frame: +Z = flight nose (bow shock), -Z = sleek eroded comet wake, X/Y = cross-section (units of R).
+vec4 cometFireballEval(vec3 pos, float t, float seed) {
+    float z = pos.z;
+    if (z > 1.02 || z < -2.82) return vec4(0.0);
+
+    // Aerodynamic teardrop profile: compact compressed head, crisp tapering flame ribbon tail.
+    float tail_t = clamp((0.68 - z) / 3.45, 0.0, 1.0);
+    float target_r = mix(0.68, 0.08, pow(tail_t, 0.72));
+    // Slight bow-shock shoulder just behind the nose.
+    target_r *= 1.0 + 0.14 * smoothstep(0.0, 0.18, tail_t) * (1.0 - smoothstep(0.18, 0.55, tail_t));
+    float r_xy = length(pos.xy);
+    if (r_xy > target_r + 0.36) return vec4(0.0);
+
+    // High-frequency backward-churning 3D pyro turbulence (RE Engine ribbon/erosion look).
+    float wake_amp = mix(0.14, 0.44, smoothstep(0.05, 0.78, tail_t));
+    vec3 flow = pos * vec3(2.65, 2.65, 1.45) + vec3(seed * 7.1, -t * 2.1, t * 9.5 + seed * 11.3);
+    vec3 wobble = (vec3(noise3(flow), noise3(flow + 17.3), noise3(flow + 31.7)) - 0.5) * wake_amp;
+    float n_body = fbm3(flow + wobble * 1.45);
+    float n_detail = noise3(flow * 2.4 + vec3(5.2, 8.7, t * 5.8));
+    float turb = mix(n_body, n_detail, 0.42);
+
+    // Crisp SDF with strong high-contrast erosion in the tail (no fuzzy cotton-candy cloud).
+    float nose_dist = max(z - 0.62, 0.0);
+    float sdf = sqrt(r_xy * r_xy + nose_dist * nose_dist * 2.1) - target_r;
+    sdf += (turb - 0.48) * mix(0.24, 0.68, tail_t);
+    float tail_fade = (1.0 - smoothstep(0.54, 1.0, tail_t)) * (1.0 - smoothstep(0.76, 1.0, z));
+
+    float density = 0.0;
+    float smoke_mask = 0.0;
+    if (sdf < 0.08) {
+        // High-contrast pyro lobe edge instead of soft smoothstep blur.
+        float erode = smoothstep(0.18, 0.64, turb);
+        float shape = smoothstep(-0.04, 0.34, -sdf * 1.9 - erode * mix(0.16, 0.52, tail_t));
+        density = clamp(shape * tail_fade, 0.0, 1.0);
+        // Soot ONLY in the far trailing wake — never wraps the flying nose as a dark smudge.
+        smoke_mask = clamp(smoothstep(0.46, 0.94, tail_t) * 0.72, 0.0, 0.72);
+    }
+
+    // Sharp incandescent embers whipping backward along the wake.
+    float spark_mask = 0.0;
+    if (z < 0.05 && z > -2.76 && r_xy < target_r + 0.38) {
+        vec3 sp = pos * vec3(8.2, 8.2, 4.8) + vec3(0.0, 0.0, t * 14.0);
+        vec3 cell = floor(sp);
+        vec3 cf = fract(sp) - 0.5;
+        if (hash31(cell + vec3(seed * 29.0)) > 0.972) {
+            vec3 off = (vec3(hash31(cell + 1.3), hash31(cell + 2.7), hash31(cell + 4.1)) - 0.5) * 0.40;
+            spark_mask = smoothstep(0.12, 0.02, length(cf - off)) * tail_fade;
+        }
+    }
+
+    if (density <= 0.005 && spark_mask <= 0.005) return vec4(0.0);
+
+    // Single-step volumetric self-shadowing toward the hot bow-shock core.
+    vec3 to_core = normalize(vec3(0.0, 0.0, 0.28) - pos + vec3(0.0, 0.0, 1e-4));
+    float sh_n = noise3((pos + to_core * 0.18) * vec3(2.65, 2.65, 1.45) + vec3(seed * 7.1, -t * 2.1, t * 9.5));
+    float shadow = mix(1.0, 0.48, smoothstep(0.36, 0.84, sh_n) * mix(0.25, 0.95, tail_t));
+
+    // Hot bow-shock plasma core (white-yellow -> vivid orange -> deep crimson tongues -> light soot wake).
+    float core_dist = length(vec3(pos.xy * 1.45, z - 0.26));
+    float core_heat = 1.0 - smoothstep(0.06, 0.68, core_dist);
+    float rim_heat = smoothstep(0.10, 0.68, z) * (1.0 - smoothstep(0.35, 0.72, r_xy));
+    float temp = clamp(max(core_heat, rim_heat * 0.85) * 0.95 + (1.0 - tail_t) * 0.22 + (turb - 0.50) * 0.42, 0.0, 1.0);
+    vec3 col = blackbodyLinear(temp);
+    vec3 soot = vec3(0.045, 0.018, 0.010);
+    col = mix(col, soot, smoke_mask * (1.0 - core_heat * 0.92));
+
+    float energy = mix(0.95, 5.2, core_heat * core_heat) * mix(1.0, 0.48, smoke_mask * 0.7) * shadow;
+    vec3 emission = col * energy;
+
+    if (spark_mask > density) {
+        emission = blackbodyLinear(0.84) * 4.4;
+        density = spark_mask;
+    }
+    return vec4(emission, density);
+}
+
+// Short-lived expanding impact burst (crisp flash -> torn fiery lobes -> dark smoke fade).
+vec4 impactBurstEval(vec3 pos, float burst_t, float t, float seed) {
+    float r = length(pos);
+    if (r > 1.02) return vec4(0.0);
+
+    vec3 flow = pos * 3.85 + vec3(seed * 9.1, -t * 3.0, seed * 5.7);
+    float n_body = fbm3(flow);
+    float n_detail = noise3(flow * 2.3 + vec3(4.1, 7.3, -t * 4.2));
+    float n = mix(n_body, n_detail, 0.45);
+    float shell_r = mix(0.24, 0.78, smoothstep(0.0, 0.70, burst_t));
+    float sdf = r - shell_r + (n - 0.50) * mix(0.36, 0.74, burst_t);
+    float erode = smoothstep(0.14, 0.56, n + burst_t * 0.52);
+    float fade = 1.0 - smoothstep(0.14, 1.0, burst_t);
+    float density = clamp(smoothstep(-0.02, 0.24, -sdf * 2.1 - erode * 0.62) * fade, 0.0, 1.0);
+    if (density <= 0.005) return vec4(0.0);
+
+    float flash = (1.0 - smoothstep(0.0, 0.32, burst_t));
+    float core_heat = (1.0 - smoothstep(0.05, 0.62, r)) * (1.0 - burst_t * 0.78);
+    float temp = clamp(core_heat * 0.95 + flash * 0.48 + (n - 0.48) * 0.42, 0.0, 1.0);
+    vec3 col = blackbodyLinear(temp);
+    float smoke_k = smoothstep(0.24, 0.85, burst_t) * 0.78;
+    col = mix(col, vec3(0.045, 0.018, 0.010), smoke_k * (1.0 - flash));
+    float energy = mix(0.95, 5.4, max(flash, core_heat * core_heat));
+    return vec4(col * energy, density);
+}
+
+vec2 intersectBox(vec3 ro, vec3 rd, vec3 lo, vec3 hi) {
     vec3 safe_rd = mix(rd - 1e-6, rd + 1e-6, greaterThanEqual(rd, vec3(0.0)));
     vec3 inv_rd = 1.0 / safe_rd;
-    vec3 lo = vec3(-1.0, 0.0, -1.0);
-    vec3 hi = vec3( 1.0, 2.5,  1.0);
     vec3 a = (lo - ro) * inv_rd;
     vec3 b = (hi - ro) * inv_rd;
     vec3 tmin = min(a, b);
@@ -247,11 +361,12 @@ void main() {
 
     vec4 pr = p.fire_pos_rad[fi];
     float h_world = p.fire_heights[fi >> 2u][fi & 3u];
-    float rad_w = pr.w * 1.18;
-    float hgt_w = h_world * 1.02;
-    vec3 base_w = pr.xyz - vec3(0.0, h_world * 0.04, 0.0);
-    bool is_candle = (pr.w < 9.0);
-    bool is_torch = !is_candle && (pr.w < 28.0) && (h_world >= pr.w * 2.15);
+    vec4 fv = p.fire_vel[fi];
+    bool is_burst = (fv.w >= 1.5);
+    bool is_fireball = (fv.w > 0.5) && !is_burst;
+    float burst_t = clamp(fv.w - 2.0, 0.0, 1.0);
+    bool is_candle = !is_fireball && !is_burst && (pr.w < 9.0);
+    bool is_torch = !is_fireball && !is_burst && !is_candle && (pr.w < 28.0) && (h_world >= pr.w * 2.15);
 
     vec2 uv = gl_FragCoord.xy / max(p.time_and_count.zw, vec2(1.0));
     vec2 ndc = uv * 2.0 - 1.0;
@@ -259,13 +374,42 @@ void main() {
     vec3 cam_w = p.inv_view[3].xyz;
     vec3 ray_w = normalize(mat3(p.inv_view) * ray_psp);
 
-    vec3 inv_scale = vec3(1.0 / max(rad_w, 1.0), 2.5 / max(hgt_w, 1.0), 1.0 / max(rad_w, 1.0));
-    vec3 ro = (cam_w - base_w) * inv_scale;
-    vec3 rd_unnorm = ray_w * inv_scale;
+    vec3 ro;
+    vec3 rd_unnorm;
+    vec3 box_lo;
+    vec3 box_hi;
+    if (is_burst) {
+        float inv_r = 1.0 / max(pr.w, 1.0);
+        ro = (cam_w - pr.xyz) * inv_r;
+        rd_unnorm = ray_w * inv_r;
+        box_lo = vec3(-1.15, -1.15, -1.15);
+        box_hi = vec3( 1.15,  1.15,  1.15);
+    } else if (is_fireball) {
+        float vlen = length(fv.xyz);
+        vec3 fwd = (vlen > 0.01) ? (fv.xyz / vlen) : vec3(0.0, 0.0, 1.0);
+        vec3 ref = (abs(fwd.y) < 0.9) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
+        vec3 right = normalize(cross(ref, fwd));
+        vec3 up = cross(fwd, right);
+        float inv_r = 1.0 / max(pr.w, 1.0);
+        vec3 rel = cam_w - pr.xyz;
+        ro = vec3(dot(rel, right), dot(rel, up), dot(rel, fwd)) * inv_r;
+        rd_unnorm = vec3(dot(ray_w, right), dot(ray_w, up), dot(ray_w, fwd)) * inv_r;
+        box_lo = vec3(-1.08, -1.08, -2.85);
+        box_hi = vec3( 1.08,  1.08,  1.05);
+    } else {
+        float rad_w = pr.w * 1.18;
+        float hgt_w = h_world * 1.02;
+        vec3 base_w = pr.xyz - vec3(0.0, h_world * 0.04, 0.0);
+        vec3 inv_scale = vec3(1.0 / max(rad_w, 1.0), 2.5 / max(hgt_w, 1.0), 1.0 / max(rad_w, 1.0));
+        ro = (cam_w - base_w) * inv_scale;
+        rd_unnorm = ray_w * inv_scale;
+        box_lo = vec3(-1.0, 0.0, -1.0);
+        box_hi = vec3( 1.0, 2.5,  1.0);
+    }
     float rd_len = length(rd_unnorm);
     vec3 rd = rd_unnorm / max(rd_len, 1e-6);
 
-    vec2 bounds = intersectBox(ro, rd);
+    vec2 bounds = intersectBox(ro, rd, box_lo, box_hi);
     float start = max(bounds.x, 0.0);
     float end = bounds.y;
     if (end <= start) discard;
@@ -286,7 +430,7 @@ void main() {
     }
 
     float angle_factor = clamp(1.0 - abs(ray_w.y), 0.0, 1.0);
-    int steps = int(mix(20.0, 36.0, angle_factor));
+    int steps = (is_fireball || is_burst) ? 32 : int(mix(20.0, 36.0, angle_factor));
     float ds = (end - start) / float(steps);
     float jitter = ign(gl_FragCoord.xy);
     float t_anim = p.time_and_count.x;
@@ -295,15 +439,17 @@ void main() {
     vec3 radiance = vec3(0.0);
     float transmittance = 1.0;
     float top = is_candle ? 2.22 : 2.44;
-    float extinction_k = is_candle ? 5.2 : 5.8;
+    float extinction_k = is_burst ? 6.4 : (is_fireball ? 7.2 : (is_candle ? 5.2 : 5.8));
 
     for (int i = 0; i < 36; ++i) {
         if (i >= steps) break;
         float t = start + (float(i) + jitter) * ds;
         vec3 pos = ro + rd * t;
-        if (pos.y <= 0.0 || pos.y >= top) continue;
+        if (!is_fireball && !is_burst && (pos.y <= 0.0 || pos.y >= top)) continue;
 
-        vec4 ed = is_candle ? candleEval(pos, t_anim, seed) : spatialFireEval(pos, t_anim, seed, is_torch);
+        vec4 ed = is_burst ? impactBurstEval(pos, burst_t, t_anim, seed)
+                : (is_fireball ? cometFireballEval(pos, t_anim, seed)
+                : (is_candle ? candleEval(pos, t_anim, seed) : spatialFireEval(pos, t_anim, seed, is_torch)));
         float density = ed.a;
         if (density > 0.01) {
             float prox = smoothstep(0.0, 0.16, scene_t - t);
@@ -324,7 +470,9 @@ void main() {
 
     vec3 avg_rad = radiance / max(raw_a, 1e-4);
     float lum = dot(avg_rad, vec3(0.2126, 0.7152, 0.0722));
-    float mapped_lum = lum / (1.0 + lum * 0.72);
+    // Softer shoulder for plasma fireballs/bursts so white-hot bow-shock core pops like RE Engine.
+    float shoulder = (is_fireball || is_burst) ? 0.36 : 0.72;
+    float mapped_lum = lum / (1.0 + lum * shoulder);
     vec3 col = avg_rad * (mapped_lum / max(lum, 1e-4));
     col = pow(clamp(col, vec3(0.0), vec3(1.0)), vec3(1.0 / 2.2));
 
diff --git a/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.vert b/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.vert
index 2db2c6f3..00ffe363 100644
--- a/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.vert
+++ b/platforms/psp/frontend/backends/vulkan/shaders/vol_fire.vert
@@ -13,8 +13,9 @@ struct VolFireParams {
     vec4 vz_and_size;     // x = vz_scale, y = vz_center, z = full_w, w = full_h
     vec4 time_and_count;  // x = elapsed_sec (120 Hz), y = float(fire_count), z = 0, w = 0
     uvec4 slots;          // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = 0
-    vec4 fire_pos_rad[16];// xyz = world base center (cm), w = radius_xz (cm)
+    vec4 fire_pos_rad[16];// xyz = world base/center (cm), w = radius (cm)
     vec4 fire_heights[4]; // 16 packed heights (cm), 4 per vec4
+    vec4 fire_vel[16];    // xyz = unit flight dir, w = 1.0 for live projectile fireball (0 = upright flame)
 };
 
 layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer VolFireParamsBuf {
@@ -60,11 +61,31 @@ void main() {
 
     vec4 pr = p.fire_pos_rad[fi];
     float h = p.fire_heights[fi >> 2u][fi & 3u];
-    float rad = pr.w * 1.05;
-    float hgt = h * 0.96;
+    vec4 fv = p.fire_vel[fi];
 
     vec3 corner = kCubePos[gl_VertexIndex];
-    vec3 world_pos = pr.xyz + vec3(corner.x * rad, corner.y * hgt - h * 0.03, corner.z * rad);
+    vec3 world_pos;
+    if (fv.w >= 1.5) {
+        // Expanding fireball impact burst sphere box.
+        float r = pr.w * 1.15;
+        world_pos = pr.xyz + vec3(corner.x * r, (corner.y * 2.0 - 1.0) * r, corner.z * r);
+    } else if (fv.w > 0.5) {
+        // Velocity-aligned comet bounding box: tight leading nose (+Z = +1.05 R), sleek wake (-Z = -2.85 R).
+        float vlen = length(fv.xyz);
+        vec3 fwd = (vlen > 0.01) ? (fv.xyz / vlen) : vec3(0.0, 0.0, 1.0);
+        vec3 ref = (abs(fwd.y) < 0.9) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
+        vec3 right = normalize(cross(ref, fwd));
+        vec3 up = cross(fwd, right);
+        float r = pr.w;
+        float lx = corner.x * r * 1.08;
+        float ly = (corner.y * 2.0 - 1.0) * r * 1.08;
+        float lz = mix(-2.85, 1.05, corner.z * 0.5 + 0.5) * r;
+        world_pos = pr.xyz + right * lx + up * ly + fwd * lz;
+    } else {
+        float rad = pr.w * 1.05;
+        float hgt = h * 0.96;
+        world_pos = pr.xyz + vec3(corner.x * rad, corner.y * hgt - h * 0.03, corner.z * rad);
+    }
     vec3 vp = (p.view * vec4(world_pos, 1.0)).xyz; // PSP view (+Y up, -Z forward)
 
     // Proper homogeneous clip space: z = 0.5 * clip_w maps to NDC z = 0.5 for all points
diff --git a/platforms/psp/frontend/backends/vulkan/vk_lighting.cpp b/platforms/psp/frontend/backends/vulkan/vk_lighting.cpp
index 3318ea27..f8c85280 100644
--- a/platforms/psp/frontend/backends/vulkan/vk_lighting.cpp
+++ b/platforms/psp/frontend/backends/vulkan/vk_lighting.cpp
@@ -2726,11 +2726,14 @@ bool LightingPipeline::dispatch(VkCommandBuffer cmd, const Context &ctx, Bindles
         gathering_cue_pipe_[fmt_idx] != VK_NULL_HANDLE ? gathering_cue_spots(in) : 0u;
     const std::uint32_t fire_w = std::max((scene_w + 1u) / 2u, 1u);
     const std::uint32_t fire_h = std::max((scene_h + 1u) / 2u, 1u);
+    const std::uint32_t total_fire_inputs =
+        in.fire_volume_count + std::min<std::uint32_t>(in.fog_camera.fireball_count,
+                                                       static_cast<std::uint32_t>(SceneCamera::kMaxFireballs));
     const std::uint32_t vol_fire_count =
-        (fog_view != nullptr && in.fire_volume_count > 0u && vol_fire_pipe_ != VK_NULL_HANDLE &&
+        (fog_view != nullptr && total_fire_inputs > 0u && vol_fire_pipe_ != VK_NULL_HANDLE &&
          vol_fire_composite_pipe_[fmt_idx] != VK_NULL_HANDLE && fire_noise_tex_.bindless_slot != 0u &&
          ensure_fire_half(ctx, desc, fire_w, fire_h))
-            ? std::min<std::uint32_t>(in.fire_volume_count, static_cast<std::uint32_t>(LightingFrameInput::kMaxFireVolumes))
+            ? std::min<std::uint32_t>(total_fire_inputs, static_cast<std::uint32_t>(LightingFrameInput::kMaxFireVolumes))
             : 0u;
     const bool run_vol_fire_pass = (vol_fire_count > 0u);
     const bool run_overlay_vfx = run_vol_fire_pass || run_weather_pass || run_combat_pass || cue_spots != 0u;
@@ -2756,13 +2759,29 @@ bool LightingPipeline::dispatch(VkCommandBuffer cmd, const Context &ctx, Bindles
             vfp.slots[1] = fire_noise_tex_.bindless_slot;
             vfp.slots[2] = base.aux_slots[1];
             vfp.slots[3] = fire_half_tex_.bindless_slot;
-            for (std::uint32_t fi = 0u; fi < vol_fire_count; ++fi) {
-                const auto &fv = in.fire_volumes[fi];
+            std::uint32_t fi = 0u;
+            for (std::uint32_t i = 0u; i < in.fire_volume_count && fi < vol_fire_count; ++i, ++fi) {
+                const auto &fv = in.fire_volumes[i];
                 vfp.fire_pos_rad[fi][0] = fv.x;
                 vfp.fire_pos_rad[fi][1] = fv.base_y;
                 vfp.fire_pos_rad[fi][2] = fv.z;
                 vfp.fire_pos_rad[fi][3] = fv.radius;
                 vfp.fire_heights[fi >> 2u][fi & 3u] = fv.height;
+                vfp.fire_vel[fi][3] = 0.0f;
+            }
+            const std::uint32_t fb_n = std::min<std::uint32_t>(in.fog_camera.fireball_count,
+                                                               static_cast<std::uint32_t>(SceneCamera::kMaxFireballs));
+            for (std::uint32_t i = 0u; i < fb_n && fi < vol_fire_count; ++i, ++fi) {
+                const auto &fb = in.fog_camera.fireballs[i];
+                vfp.fire_pos_rad[fi][0] = fb.x;
+                vfp.fire_pos_rad[fi][1] = fb.y;
+                vfp.fire_pos_rad[fi][2] = fb.z;
+                vfp.fire_pos_rad[fi][3] = fb.radius;
+                vfp.fire_heights[fi >> 2u][fi & 3u] = fb.radius * 2.0f;
+                vfp.fire_vel[fi][0] = fb.vx;
+                vfp.fire_vel[fi][1] = fb.vy;
+                vfp.fire_vel[fi][2] = fb.vz;
+                vfp.fire_vel[fi][3] = (fb.age >= 0.0f) ? (2.0f + std::clamp(fb.age, 0.0f, 1.0f)) : 1.0f;
             }
             static_assert(sizeof(VolFireParams) <= 2 * sizeof(LightingComputeParams));
             std::memcpy(&slots[kSlotVolFire], &vfp, sizeof(vfp));
diff --git a/platforms/psp/frontend/backends/vulkan/vk_lighting.hpp b/platforms/psp/frontend/backends/vulkan/vk_lighting.hpp
index 8fd094a0..06431008 100644
--- a/platforms/psp/frontend/backends/vulkan/vk_lighting.hpp
+++ b/platforms/psp/frontend/backends/vulkan/vk_lighting.hpp
@@ -181,10 +181,11 @@ struct alignas(16) VolFireParams {
     float vz_and_size[4]{};
     float time_and_count[4]{};    // x = elapsed_sec (120 Hz), y = float(fire_count), zw = half-res fire target size
     std::uint32_t slots[4]{};     // x = depth_slot, y = fire_noise_slot, z = linear_sampler, w = fire_half_slot
-    float fire_pos_rad[16][4]{};  // xyz = world base center (cm), w = radius_xz (cm)
+    float fire_pos_rad[16][4]{};  // xyz = world base/center (cm), w = radius (cm)
     float fire_heights[4][4]{};   // 16 packed heights (cm)
+    float fire_vel[16][4]{};      // xyz = unit flight dir, w = 1.0 for live projectile fireball (0 = upright flame)
 };
-static_assert(sizeof(VolFireParams) == 512);
+static_assert(sizeof(VolFireParams) == 768);
 
 struct FireVolume {
     float x = 0.0f;
diff --git a/platforms/psp/frontend/semantic_scene.hpp b/platforms/psp/frontend/semantic_scene.hpp
index a1e25ca4..ed6ed1ff 100644
--- a/platforms/psp/frontend/semantic_scene.hpp
+++ b/platforms/psp/frontend/semantic_scene.hpp
@@ -137,11 +137,20 @@ struct SceneGatheringSpot {
     std::span<const SceneCrackLine> crack; // of a mining spot, in static storage; empty = not known
 };
 
+// Exact live monster fireball read from game_task.ovl's ProjectileManager (vt=0x089B84F4, act=8).
+struct SceneFireball {
+    float x = 0.0f, y = 0.0f, z = 0.0f;    // world center (cm)
+    float radius = 36.0f;                   // core radius (cm)
+    float vx = 0.0f, vy = 0.0f, vz = 0.0f; // unit flight direction
+    float age = -1.0f;                      // < 0 = flying comet; 0..1 = expanding impact burst progress
+};
+
 struct SceneCamera {
     static constexpr std::size_t kMaxWakeActors = 16u;
     static constexpr std::size_t kMaxSnowImpacts = 4u;
     static constexpr std::size_t kMaxCombatHits = 8u;
     static constexpr std::size_t kMaxGatheringSpots = 16u; // the game lists up to four in an area
+    static constexpr std::size_t kMaxFireballs = 4u;
     std::array<float, 16> world_to_eye{};
     bool valid = false;
     std::array<float, 3> hunter_feet{};
@@ -162,6 +171,8 @@ struct SceneCamera {
     std::uint32_t combat_hit_count = 0u;
     std::array<SceneGatheringSpot, kMaxGatheringSpots> gathering_spots{};
     std::uint32_t gathering_spot_count = 0u;
+    std::array<SceneFireball, kMaxFireballs> fireballs{};
+    std::uint32_t fireball_count = 0u;
     int gathering_cue_level = 0; // 0 off, 1 subtle, 2 clear
     std::array<float, 3> mining_glow{}; // rgb of the light in the cracks
     GroundHeightField heightfield{};
```
