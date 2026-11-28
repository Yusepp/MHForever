#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

// Stateless Camera-Locked Toroidal 3D Weather Volume (Rain, Snow, Blizzard, Sandstorm, Volcanic Embers).
// Runs at full 120 Hz with zero persistent GPU particle buffers, smooth curl-like turbulence,
// velocity-aligned screen ribbons, and exact eye-Z depth occlusion in weather.frag.

struct WeatherParams {
    mat4 view;             // column-major: world space (cm, +Y up) -> PSP view space (+Y up, -Z forward)
    vec4 cam_pos_time;     // xyz = camera world pos (cm), w = elapsed_sec (120 Hz)
    vec4 cam_right_kind;   // xyz = camera world right, w = float(weather_kind: 1..5)
    vec4 cam_up_intensity; // xyz = camera world up, w = intensity (0..1)
    vec4 wind_flash;       // xyz = wind velocity (cm/s), w = lightning_flash (0..1)
    vec4 proj_info;        // x = 1/p00, y = 1/p11, z = p10, w = p14
    vec4 vz_and_size;      // x = vz_scale, y = vz_center, z = full_w, w = full_h
    vec4 tint_and_floor;   // rgb = base weather tint (sRGB), w = ground floor_y (cm)
    uvec4 slots;           // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = instance_count
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer WeatherParamsBuf {
    WeatherParams p;
};

layout(push_constant) uniform WeatherPush {
    WeatherParamsBuf buf;
} pc;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out float v_eye_z;
layout(location = 2) out float v_alpha;
layout(location = 3) out vec3 v_color;
layout(location = 4) out float v_kind;

vec3 hash31(uint n) {
    n = (n ^ 61u) ^ (n >> 16u);
    n *= 9u;
    n = n ^ (n >> 4u);
    n *= 0x27d4eb2du;
    n = n ^ (n >> 15u);
    vec3 r;
    r.x = float(n & 0xFFFFu) / 65535.0;
    n = n * 1664525u + 1013904223u;
    r.y = float(n & 0xFFFFu) / 65535.0;
    n = n * 1664525u + 1013904223u;
    r.z = float(n & 0xFFFFu) / 65535.0;
    return r;
}

void main() {
    WeatherParams p = pc.buf.p;
    uint idx = uint(gl_InstanceIndex);
    uint vid = uint(gl_VertexIndex);

    const vec2 kQuad[6] = vec2[6](
        vec2(-1.0, -1.0), vec2( 1.0, -1.0), vec2( 1.0,  1.0),
        vec2(-1.0, -1.0), vec2( 1.0,  1.0), vec2(-1.0,  1.0)
    );
    vec2 corner = kQuad[vid % 6u];
    v_uv = corner * 0.5 + 0.5;

    float kind = p.cam_right_kind.w;
    v_kind = kind;
    float intensity = p.cam_up_intensity.w;
    if (kind < 0.5 || intensity <= 0.001) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_eye_z = 0.0;
        v_alpha = 0.0;
        v_color = vec3(0.0);
        return;
    }

    vec3 rnd = hash31(idx * 3u + 17u);
    vec3 rnd2 = hash31(idx * 3u + 9973u);
    float t = p.cam_pos_time.w;
    vec3 cam_w = p.cam_pos_time.xyz;

    // Volume extents (cm) & per-weather physical velocity + analytic divergence-free curl sway.
    vec3 box = vec3(2200.0, 1400.0, 2200.0);
    vec3 vel = p.wind_flash.xyz;
    float half_w = 2.0;
    float half_h = 2.0;
    bool streak = false;
    vec3 col = p.tint_and_floor.rgb;
    float base_a = 0.35;

    float min_screen_px = 0.0;
    bool is_ground_splash = false;

    if (kind < 1.5) {
        // 1: Rain — 3 physical layers (overdraw-budgeted for locked 120 FPS!):
        //    (a) 80% screen-space-clamped refractive 3D rain streaks (v_kind = 1.2)
        //    (b)  5% sweeping Perlin-Worley rain-mist curtains (v_kind = 1.8)
        //    (c) 15% ground-impact splash mist puffs right above floor_y (v_kind = 1.5)
        if (rnd2.z > 0.95) {
            v_kind = 1.8;
            box = vec3(2400.0, 1150.0, 2400.0);
            vel = vel * 0.55 + vec3(0.0, -95.0 - rnd2.x * 55.0, 0.0);
            half_w = mix(110.0, 190.0, rnd2.y);
            half_h = mix(65.0, 115.0, rnd2.x);
            streak = false;
            col = mix(vec3(0.72, 0.78, 0.84), vec3(0.86, 0.92, 0.98), rnd2.x);
            base_a = mix(0.040, 0.085, rnd2.y) * (1.0 + p.wind_flash.w * 0.45);
        } else if (rnd2.z > 0.80) {
            v_kind = 1.5;
            is_ground_splash = true;
            box = vec3(1450.0, 150.0, 1450.0);
            vel = vec3(0.0);
            float life = fract(t * (2.8 + rnd2.x * 1.6) + rnd.z);
            float pop = sin(life * 3.14159265);
            half_w = mix(4.5, 9.5, rnd2.y) * (0.45 + 0.75 * life);
            half_h = half_w * 0.65;
            streak = false;
            col = vec3(0.84, 0.90, 0.96);
            base_a = mix(0.20, 0.36, rnd2.x) * pop;
        } else {
            v_kind = 1.2;
            // Two depth bands: 60% dense near/mid-field rain core (12m box) + 20% distant storm curtain (22m box).
            bool near_band = (rnd2.z < 0.60);
            box = near_band ? vec3(1200.0, 950.0, 1200.0) : vec3(2200.0, 1300.0, 2200.0);
            vel += vec3(0.0, -1750.0 - rnd2.x * 480.0, 0.0);
            half_w = near_band ? mix(1.0, 1.85, rnd2.y) : mix(1.3, 2.2, rnd2.y);
            half_h = near_band ? mix(26.0, 52.0, rnd2.z) : mix(36.0, 68.0, rnd2.z);
            min_screen_px = near_band ? mix(1.15, 1.95, rnd2.y) : mix(1.0, 1.55, rnd2.y);
            streak = true;
            col = mix(vec3(0.78, 0.88, 1.0), vec3(0.96, 0.99, 1.0), rnd2.x * 0.55 + p.wind_flash.w * 0.45);
            base_a = mix(0.32, 0.68, rnd2.x) * (1.0 + p.wind_flash.w * 0.55);
        }
    } else if (kind < 2.5) {
        // 2: Gentle Snow (Pokke Village / lower snowy slopes) — drifting soft bokeh flakes.
        box = vec3(2200.0, 1300.0, 2200.0);
        vel += vec3(0.0, -85.0 - rnd2.x * 45.0, 0.0);
        half_w = mix(2.2, 4.2, rnd2.y);
        half_h = half_w;
        base_a = mix(0.28, 0.56, rnd2.z);
    } else if (kind < 3.5) {
        // 3: Blizzard (Snowy Peak) — gusting diagonal wind-whipped snow flurries.
        box = vec3(2300.0, 1250.0, 2300.0);
        vel += vec3(0.0, -230.0 - rnd2.x * 120.0, 0.0);
        half_w = mix(2.4, 4.8, rnd2.y);
        half_h = mix(4.2, 9.5, rnd2.z);
        streak = true;
        base_a = mix(0.32, 0.62, rnd2.x);
    } else if (kind < 4.5) {
        // 4: Desert Sandstorm — 2 physical layers:
        //    (a) 60% fine saltation sand grains (tiny fast sunlit specks hugging the dunes, v_kind = 4.2)
        //    (b) 40% large billowing volumetric dust-veil clouds (Perlin-Worley textured in FS, v_kind = 4.8)
        bool is_veil = (rnd2.z > 0.60);
        if (is_veil) {
            v_kind = 4.8;
            box = vec3(2600.0, 950.0, 2600.0);
            vel = vel * (0.48 + rnd2.x * 0.24) + vec3(0.0, -14.0 - rnd2.y * 16.0, 0.0);
            half_w = mix(115.0, 250.0, rnd2.y);
            half_h = mix(54.0, 118.0, rnd2.x);
            streak = false;
            // Warm sunlit sand-veil gradient (slightly lighter/cooler golden-beige than dark mud brown).
            col = mix(vec3(0.84, 0.72, 0.53), vec3(0.93, 0.83, 0.64), rnd2.x);
            base_a = mix(0.055, 0.125, rnd2.y);
        } else {
            v_kind = 4.2;
            box = vec3(1900.0, 720.0, 1900.0);
            vel = vel * (1.05 + rnd2.x * 0.35) + vec3(0.0, -38.0 - rnd2.y * 35.0, 0.0);
            half_w = mix(0.65, 1.35, rnd2.y);
            half_h = mix(4.5, 11.5, rnd2.z);
            streak = true;
            col = mix(vec3(0.92, 0.80, 0.58), vec3(0.98, 0.90, 0.72), rnd2.x);
            base_a = mix(0.16, 0.34, rnd2.x);
        }
    } else {
        // 5: Volcanic Embers & drifting ash (Volcano) — rising glowing sparks.
        v_kind = 5.5;
        box = vec3(2200.0, 1300.0, 2200.0);
        vel += vec3(0.0, 85.0 + rnd2.x * 75.0, 0.0);
        bool is_ember = (rnd2.z > 0.30);
        half_w = is_ember ? mix(1.6, 3.4, rnd2.y) : mix(2.6, 4.6, rnd2.y);
        half_h = is_ember ? half_w * 1.45 : half_w;
        float flick = 0.72 + 0.28 * sin(t * (5.0 + rnd.x * 7.0) + rnd.y * 6.2831853);
        col = is_ember ? mix(vec3(1.0, 0.38, 0.08), vec3(1.0, 0.82, 0.32), rnd2.x) * flick
                       : vec3(0.24, 0.22, 0.21);
        base_a = is_ember ? mix(0.45, 0.85, rnd2.y) : mix(0.20, 0.38, rnd2.y);
    }

    // Toroidal wrap around the camera so particles never pop at volume edges.
    vec3 raw_pos = rnd * box + vel * t;
    vec3 rel = mod(raw_pos - cam_w, box) - box * 0.5;
    vec3 pos_w = cam_w + rel;
    if (is_ground_splash) {
        // Pin splash puffs right above ground floor_y (offset slightly above hunter feet floor).
        pos_w.y = p.tint_and_floor.w + 84.0 + rnd.y * 22.0;
    }

    // Analytic divergence-free curl-like sway for organic snow/sand/ember eddies (0 texture fetches in VS!).
    if (kind >= 1.5) {
        float amp = (kind < 2.5) ? 42.0 : ((kind < 3.5) ? 85.0 : ((kind < 4.5) ? 75.0 : 58.0));
        float freq = (kind < 2.5) ? 0.0045 : 0.0065;
        float ph = t * (1.2 + rnd2.x * 0.9) + rnd.z * 6.2831853;
        vec3 sway = vec3(
            sin(pos_w.y * freq + ph) * cos(pos_w.z * freq * 0.7 + ph * 0.6),
            cos(pos_w.x * freq * 0.8 + ph * 0.5) * 0.35,
            cos(pos_w.y * freq + ph * 0.85) * sin(pos_w.x * freq * 0.7 - ph * 0.5)
        );
        pos_w += sway * amp;
    }

    // Transform particle center into PSP view space (+Y up, -Z forward).
    vec3 P_view = (p.view * vec4(pos_w, 1.0)).xyz;
    float eye_z = -P_view.z;
    if (eye_z < 65.0 || eye_z > 2100.0) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_eye_z = 0.0;
        v_alpha = 0.0;
        v_color = vec3(0.0);
        return;
    }

    // Fade smoothly near box borders, near camera, far distance, and below ground floor.
    vec3 box_edge = 1.0 - smoothstep(vec3(0.36), vec3(0.495), abs(rel) / box);
    float edge_fade = box_edge.x * box_edge.y * box_edge.z;
    float near_fade = smoothstep(65.0, 170.0, eye_z);
    float far_fade = 1.0 - smoothstep(1350.0, 2050.0, eye_z);
    float floor_fade = smoothstep(p.tint_and_floor.w - 35.0, p.tint_and_floor.w + 25.0, pos_w.y);
    float final_a = base_a * intensity * edge_fade * near_fade * far_fade * floor_fade;
    if (final_a <= 0.002) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        v_eye_z = 0.0;
        v_alpha = 0.0;
        v_color = vec3(0.0);
        return;
    }

    // Build camera-facing or velocity-aligned billboard basis in view space.
    vec3 right_v = vec3(1.0, 0.0, 0.0);
    vec3 up_v = vec3(0.0, 1.0, 0.0);
    if (streak) {
        vec3 vel_v = mat3(p.view) * vel;
        vec2 vel_xy = vel_v.xy;
        float vlen = length(vel_xy);
        if (vlen > 1.0) {
            up_v = vec3(vel_xy / vlen, 0.0);
            right_v = vec3(-up_v.y, up_v.x, 0.0);
        }
    }

    // Screen-space minimum width clamp so thin 3D rain streaks stay razor-crisp at mid/far distances (never sub-pixel).
    if (min_screen_px > 0.0) {
        float px_world = eye_z * p.proj_info.x * (min_screen_px / max(p.vz_and_size.z * 0.5, 1.0));
        half_w = max(half_w, px_world);
    }

    vec3 V_view = P_view + right_v * (corner.x * half_w) + up_v * (corner.y * half_h);
    float vz = max(-V_view.z, 10.0);
    vec2 ndc;
    ndc.x = V_view.x / (vz * p.proj_info.x);
    ndc.y = -(V_view.y / (vz * p.proj_info.y));

    gl_Position = vec4(ndc, 0.5, 1.0);
    v_eye_z = vz;
    v_alpha = final_a;
    v_color = col;
}
