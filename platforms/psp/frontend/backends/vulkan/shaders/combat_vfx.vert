#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

// Step 5B: Stateless 120 Hz Analytic Ballistic Combat Hit VFX (0 VRAM buffers, 0.00 ms when idle).
// Each active hit spawns 48 particles:
//   - 0..3:   Impact cross-slash flare + flash core + heavy-hit shockwave ring
//   - 4..27:  Gravity-arcing velocity-stretched crimson blood droplets
//   - 28..47: Weapon element/status signature particles (Physical sparks, Fire, Water, Thunder,
//             Dragon crimson-black lightning, Ice shards, Poison, Paralysis, Sleep)

struct CombatVfxParams {
    mat4 view;               // column-major: world space (cm, +Y up) -> PSP view space (+Y up, -Z forward)
    vec4 proj_info;          // x = 1/p00, y = 1/p11, z = p10, w = p14
    vec4 vz_and_size;        // x = vz_scale, y = vz_center, z = full_w, w = full_h
    vec4 time_and_count;     // x = elapsed_sec, y = float(hit_count), z = 0, w = 0
    uvec4 slots;             // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = 0
    vec4 hit_pos_age[8];     // xyz = world impact pos (cm), w = age_sec
    vec4 hit_dir_str[8];     // xyz = normalized spray dir, w = strength (0.4..1.8)
    vec4 hit_col_kind[8];    // rgb = elemental/impact tint (sRGB), w = float(kind) + (heavy ? 16.0 : 0.0)
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer CombatVfxParamsBuf {
    CombatVfxParams p;
};

layout(push_constant) uniform CombatVfxPush {
    CombatVfxParamsBuf buf;
} pc;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out float v_eye_z;
layout(location = 2) out float v_alpha;
layout(location = 3) out vec3 v_color;
layout(location = 4) out float v_shape; // 0=blood drop, 1=slash flare, 2=shock ring, 3=spark/bolt, 4=dragon bolt, 5=soft puff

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

void kill_vert() {
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
    v_eye_z = 0.0;
    v_alpha = 0.0;
    v_color = vec3(0.0);
    v_shape = 0.0;
}

void main() {
    CombatVfxParams p = pc.buf.p;
    uint idx = uint(gl_InstanceIndex);
    uint vid = uint(gl_VertexIndex);

    const vec2 kQuad[6] = vec2[6](
        vec2(-1.0, -1.0), vec2( 1.0, -1.0), vec2( 1.0,  1.0),
        vec2(-1.0, -1.0), vec2( 1.0,  1.0), vec2(-1.0,  1.0)
    );
    vec2 corner = kQuad[vid % 6u];
    v_uv = corner * 0.5 + 0.5;

    uint hit_idx = idx / 48u;
    uint lid = idx % 48u;
    uint hit_count = uint(p.time_and_count.y + 0.5);
    if (hit_idx >= hit_count || hit_idx >= 8u) {
        kill_vert();
        return;
    }

    vec4 pos_age = p.hit_pos_age[hit_idx];
    vec4 dir_str = p.hit_dir_str[hit_idx];
    vec4 col_kind = p.hit_col_kind[hit_idx];
    float age = pos_age.w;
    if (age < 0.0 || age > 0.45) {
        kill_vert();
        return;
    }

    float strength = clamp(dir_str.w, 0.45, 1.80);
    float raw_kind = col_kind.w;
    bool heavy = (raw_kind >= 15.5);
    int elem = int(floor((heavy ? (raw_kind - 16.0) : raw_kind) + 0.5));
    vec3 elem_col = col_kind.rgb;

    uint seed_base = floatBitsToUint(pos_age.x) ^ (floatBitsToUint(pos_age.z) * 2654435761u) ^ (lid * 97u + 13u);
    vec3 r1 = hash31(seed_base);
    vec3 r2 = hash31(seed_base + 7919u);

    // Orthonormal spray basis around hit direction.
    vec3 fwd = normalize(length(dir_str.xyz) > 0.01 ? dir_str.xyz : vec3(0.0, 0.3, 1.0));
    vec3 ref_up = (abs(fwd.y) < 0.9) ? vec3(0.0, 1.0, 0.0) : vec3(1.0, 0.0, 0.0);
    vec3 side = normalize(cross(ref_up, fwd));
    vec3 up_b = normalize(cross(fwd, side));

    vec3 pos_w = pos_age.xyz;
    vec3 vel_w = vec3(0.0);
    float half_w = 4.0;
    float half_h = 4.0;
    float alpha = 0.0;
    vec3 col = elem_col;
    float shape = 0.0;
    bool align_vel = false;
    float rot_ang = 0.0;

    if (lid < 4u) {
        // 0..3: Iconic MH impact cross-slash flare, flash core, and heavy shockwave ring (cuts cleanly over 2nd G blood!).
        float max_t = heavy ? 0.21 : 0.16;
        if (age > max_t) { kill_vert(); return; }
        float u = age / max_t;
        if (lid < 2u) {
            // Two crossed diagonal slash flares.
            shape = 1.0;
            float base_ang = (r1.x - 0.5) * 0.7 + (lid == 0u ? 0.72 : -0.72);
            rot_ang = base_ang;
            float grow = smoothstep(0.0, 0.22, u);
            float fade = 1.0 - smoothstep(0.28, 1.0, u);
            half_w = (heavy ? 7.5 : 4.8) * strength * (1.0 - 0.40 * u);
            half_h = (heavy ? 74.0 : 46.0) * strength * (0.45 + 0.85 * grow);
            col = heavy ? mix(vec3(1.0, 0.96, 0.78), vec3(1.0, 0.42, 0.16), 0.28)
                        : mix(vec3(1.0, 0.98, 0.90), elem_col, 0.42);
            alpha = (heavy ? 0.96 : 0.86) * fade;
        } else if (lid == 2u) {
            // Crisp bright impact flash core.
            shape = 5.0;
            float fade = pow(1.0 - u, 1.6);
            half_w = (heavy ? 32.0 : 20.0) * strength * (0.5 + 0.65 * u);
            half_h = half_w;
            col = mix(vec3(1.0, 0.97, 0.88), elem_col, 0.30);
            alpha = (heavy ? 0.90 : 0.72) * fade;
        } else {
            // Expanding shockwave ring (stronger on heavy/weakspot hits).
            if (!heavy && strength < 0.75) { kill_vert(); return; }
            shape = 2.0;
            float fade = 1.0 - smoothstep(0.15, 1.0, u);
            half_w = (16.0 + u * 72.0) * strength;
            half_h = half_w;
            col = mix(vec3(1.0, 0.92, 0.68), elem_col, 0.48);
            alpha = (heavy ? 0.82 : 0.52) * fade;
        }
    } else if (lid < 16u) {
        // 4..15: 12 crisp 120 Hz gravity-arcing crimson droplets accenting 2nd G's massive vanilla blood!
        float max_t = mix(0.26, 0.40, r2.x);
        if (age > max_t) { kill_vert(); return; }
        float u = age / max_t;
        float theta = r1.x * 6.2831853;
        float cone = mix(0.25, 1.05, pow(r1.y, 0.75));
        vec3 dir = normalize(fwd * cos(cone) + (side * cos(theta) + up_b * sin(theta)) * sin(cone) + vec3(0.0, 0.42, 0.0));
        float spd = mix(220.0, 520.0, r1.z) * (0.78 + 0.45 * strength);
        vec3 v0 = dir * spd;
        const vec3 g = vec3(0.0, -980.0, 0.0);
        pos_w += v0 * age + 0.5 * g * age * age;
        vel_w = v0 + g * age;
        shape = 0.0;
        align_vel = true;
        half_w = mix(1.4, 3.0, r2.y) * (0.8 + 0.3 * strength);
        half_h = half_w * mix(2.2, 4.2, r2.z);
        col = mix(vec3(0.68, 0.04, 0.04), vec3(0.95, 0.14, 0.08), r2.z);
        alpha = mix(0.58, 0.85, r2.x) * (1.0 - smoothstep(0.55, 1.0, u));
    } else {
        // 16..47: 32 vivid high-velocity sparks & elemental signatures flying wide past the blood cloud!
        float max_t = (elem == 3 || elem == 4 || elem == 7) ? mix(0.20, 0.34, r2.x) : mix(0.28, 0.44, r2.x);
        if (age > max_t) { kill_vert(); return; }
        float u = age / max_t;
        float theta = r1.x * 6.2831853;
        float phi = (r1.y - 0.5) * 3.14159265;
        vec3 sdir = normalize(vec3(cos(theta) * cos(phi), sin(phi) + 0.30, sin(theta) * cos(phi)) + fwd * 0.40);
        float spd = mix(240.0, 620.0, r1.z) * (0.78 + 0.42 * strength);

        if (elem == 0) {
            // Physical: vivid white-gold metallic hit sparks streaking wide past the blood!
            vec3 v0 = sdir * (spd * 1.15);
            vec3 g = vec3(0.0, -640.0, 0.0);
            pos_w += v0 * age + 0.5 * g * age * age;
            vel_w = v0 + g * age;
            shape = 3.0;
            align_vel = true;
            half_w = mix(1.6, 3.2, r2.y);
            half_h = mix(12.0, 26.0, r2.z);
            col = mix(vec3(1.0, 0.92, 0.56), vec3(1.0, 0.99, 0.90), r2.z);
            alpha = mix(0.78, 1.00, r2.x) * (1.0 - smoothstep(0.38, 1.0, u));
        } else if (elem == 1) {
            // Fire: stylized rising embers & sculpted flame licks matching vol_fire.frag palette.
            vec3 v0 = sdir * (spd * 0.72) + vec3(0.0, 150.0, 0.0);
            pos_w += v0 * age + vec3(0.0, 170.0 * age * age, 0.0);
            vel_w = v0;
            bool puff = (lid >= 40u);
            shape = puff ? 6.0 : 3.0;
            align_vel = !puff;
            half_w = puff ? mix(9.0, 18.0, r2.y) * (0.65 + 0.75 * u) : mix(1.8, 3.6, r2.y);
            half_h = puff ? half_w * 1.38 : half_w * 4.0;
            col = mix(vec3(0.98, 0.22, 0.02), vec3(1.0, 0.92, 0.44), r2.z * (1.0 - 0.40 * u));
            alpha = (puff ? 0.80 : 0.98) * (1.0 - smoothstep(0.32, 1.0, u));
        } else if (elem == 2) {
            // Water: crisp translucent cyan-white splash droplets.
            vec3 v0 = sdir * (spd * 0.95);
            vec3 g = vec3(0.0, -900.0, 0.0);
            pos_w += v0 * age + 0.5 * g * age * age;
            vel_w = v0 + g * age;
            shape = 0.0;
            align_vel = true;
            half_w = mix(2.2, 4.4, r2.y);
            half_h = half_w * 3.0;
            col = mix(vec3(0.35, 0.84, 1.0), vec3(0.92, 0.98, 1.0), r2.z);
            alpha = mix(0.65, 0.92, r2.x) * (1.0 - smoothstep(0.45, 1.0, u));
        } else if (elem == 3 || elem == 7) {
            // Thunder / Paralysis: crackling bright electric arcs.
            pos_w += sdir * (spd * 0.52 * age);
            vel_w = sdir;
            shape = 3.0;
            align_vel = true;
            half_w = mix(2.0, 4.0, r2.y);
            half_h = mix(16.0, 36.0, r2.z);
            col = (elem == 3) ? mix(vec3(0.45, 0.88, 1.0), vec3(0.96, 0.99, 1.0), r2.z)
                              : mix(vec3(1.0, 0.88, 0.16), vec3(1.0, 0.98, 0.76), r2.z);
            float flick = step(0.22, fract(p.time_and_count.x * 24.0 + r1.x * 11.0));
            alpha = mix(0.62, 0.98, flick) * (1.0 - smoothstep(0.28, 1.0, u));
        } else if (elem == 4) {
            // Dragon: iconic MH crimson-black crackling dragon lightning!
            pos_w += sdir * (spd * 0.58 * age);
            vel_w = sdir;
            shape = 4.0;
            align_vel = true;
            half_w = mix(3.0, 5.8, r2.y);
            half_h = mix(20.0, 42.0, r2.z);
            col = mix(vec3(0.96, 0.08, 0.24), vec3(1.0, 0.28, 0.44), r2.z);
            alpha = 0.96 * (1.0 - smoothstep(0.32, 1.0, u));
        } else if (elem == 5) {
            // Ice: sharp frost crystal shards + cold vapor.
            vec3 v0 = sdir * (spd * 0.88);
            vec3 g = vec3(0.0, -500.0, 0.0);
            pos_w += v0 * age + 0.5 * g * age * age;
            vel_w = v0 + g * age;
            shape = (lid >= 40u) ? 5.0 : 3.0;
            align_vel = (lid < 40u);
            half_w = (lid >= 40u) ? mix(10.0, 18.0, r2.y) * (0.6 + 0.7 * u) : mix(2.2, 4.4, r2.y);
            half_h = (lid >= 40u) ? half_w : half_w * 2.8;
            col = mix(vec3(0.55, 0.90, 1.0), vec3(0.94, 0.99, 1.0), r2.z);
            alpha = ((lid >= 40u) ? 0.42 : 0.92) * (1.0 - smoothstep(0.40, 1.0, u));
        } else {
            // Poison (6) / Sleep (8): rising toxic bubbles / dreamy sleep motes.
            vec3 v0 = sdir * (spd * 0.52) + vec3(0.0, 95.0, 0.0);
            pos_w += v0 * age;
            shape = 5.0;
            half_w = mix(5.5, 11.5, r2.y) * (0.7 + 0.6 * u);
            half_h = half_w;
            col = (elem == 6) ? mix(vec3(0.65, 0.16, 0.95), vec3(0.88, 0.45, 1.0), r2.z)
                              : mix(vec3(0.42, 0.86, 0.98), vec3(0.80, 0.94, 1.0), r2.z);
            alpha = 0.72 * (1.0 - smoothstep(0.35, 1.0, u));
        }
    }

    vec3 P_view = (p.view * vec4(pos_w, 1.0)).xyz;
    float eye_z = -P_view.z;
    if (eye_z < 35.0 || eye_z > 4500.0 || alpha <= 0.005) {
        kill_vert();
        return;
    }

    vec3 right_v = vec3(1.0, 0.0, 0.0);
    vec3 up_v = vec3(0.0, 1.0, 0.0);
    if (align_vel) {
        vec3 vel_v = mat3(p.view) * vel_w;
        float vlen = length(vel_v.xy);
        if (vlen > 1.0) {
            up_v = vec3(vel_v.xy / vlen, 0.0);
            right_v = vec3(-up_v.y, up_v.x, 0.0);
        }
    } else if (abs(rot_ang) > 1e-4) {
        float c = cos(rot_ang), s = sin(rot_ang);
        right_v = vec3(c, s, 0.0);
        up_v = vec3(-s, c, 0.0);
    }

    vec3 V_view = P_view + right_v * (corner.x * half_w) + up_v * (corner.y * half_h);
    float vz = max(-V_view.z, 10.0);
    vec2 ndc;
    ndc.x = V_view.x / (vz * p.proj_info.x);
    ndc.y = -(V_view.y / (vz * p.proj_info.y));

    gl_Position = vec4(ndc, 0.5, 1.0);
    v_eye_z = vz;
    v_alpha = alpha;
    v_color = col;
    v_shape = shape;
}
