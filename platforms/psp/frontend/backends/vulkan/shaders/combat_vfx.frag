#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

// Step 5B: 120 Hz Analytic Combat Hit VFX Fragment Shader.
// Crisp analytical shapes (blood droplets, MH cross-slash flare, shockwave ring,
// sparks, crimson-black Dragon lightning, soft elemental mist) with forgiving soft-depth occlusion.

layout(set = 0, binding = 0) uniform texture2D u_textures[];

struct CombatVfxParams {
    mat4 view;
    vec4 proj_info;
    vec4 vz_and_size;
    vec4 time_and_count;
    uvec4 slots;
    vec4 hit_pos_age[8];
    vec4 hit_dir_str[8];
    vec4 hit_col_kind[8];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer CombatVfxParamsBuf {
    CombatVfxParams p;
};

layout(push_constant) uniform CombatVfxPush {
    CombatVfxParamsBuf buf;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in float v_eye_z;
layout(location = 2) in float v_alpha;
layout(location = 3) in vec3 v_color;
layout(location = 4) in float v_shape;

layout(location = 0) out vec4 o_color;
layout(location = 1) out vec4 o_reactive;

#include "depth_common.glsl"

float linear_eye_z(CombatVfxParams p, float d) {
    return depth_to_eye_z(d, p.vz_and_size, p.proj_info);
}

void main() {
    CombatVfxParams p = pc.buf.p;
    vec2 q = v_uv * 2.0 - 1.0;

    float mask = 0.0;
    vec3 col = v_color;
    if (v_shape < 0.5) {
        // 0: Teardrop blood/water droplet.
        vec2 tq = vec2(q.x * mix(1.45, 0.85, v_uv.y), q.y);
        float r2 = dot(tq, tq);
        if (r2 >= 1.0) discard;
        mask = pow(1.0 - r2, 1.35);
        col *= mix(0.65, 1.12, 1.0 - r2);
    } else if (v_shape < 1.5) {
        // 1: Iconic MH razor-sharp cross-slash flare (bright white core + tinted edges).
        float across = exp(-q.x * q.x * 7.5);
        float along = smoothstep(1.0, 0.0, abs(q.y));
        mask = across * along * along;
        float core = exp(-q.x * q.x * 24.0) * smoothstep(0.85, 0.0, abs(q.y));
        col = mix(col, vec3(1.0), core * 0.78);
    } else if (v_shape < 2.5) {
        // 2: Expanding impact shockwave ring.
        float r = length(q);
        if (r >= 1.0) discard;
        mask = exp(-abs(r - 0.78) * 18.0) * smoothstep(1.0, 0.88, r);
    } else if (v_shape < 3.5) {
        // 3: Crisp metallic spark / electric bolt.
        float across = exp(-q.x * q.x * 6.5);
        float along = smoothstep(1.0, 0.08, abs(q.y));
        mask = across * along;
        col = mix(col, vec3(1.0), mask * 0.45);
    } else if (v_shape < 4.5) {
        // 4: Iconic MH Dragon element — glowing crimson outer aura + dark obsidian lightning core!
        float across = exp(-q.x * q.x * 4.5);
        float along = smoothstep(1.0, 0.06, abs(q.y));
        mask = across * along;
        float dark_core = exp(-q.x * q.x * 22.0) * smoothstep(0.85, 0.15, abs(q.y));
        col = mix(col, vec3(0.04, 0.01, 0.04), dark_core * 0.92);
    } else if (v_shape < 5.5) {
        // 5: Soft radial flash / elemental mist puff.
        float r2 = dot(q, q);
        if (r2 >= 1.0) discard;
        mask = pow(1.0 - r2, 2.0);
    } else {
        // 6: Stylized flame lick puff matching vol_fire.frag (crisp vermilion rim -> orange -> golden heart).
        float h = clamp(1.0 - v_uv.y, 0.0, 1.0);
        float rad = mix(0.35, 0.92, smoothstep(0.0, 0.28, h)) * (1.0 - smoothstep(0.28, 1.0, h));
        float d = abs(q.x) / max(rad, 0.04);
        float outer = smoothstep(1.0, 0.52, d) * smoothstep(0.0, 0.14, h) * (1.0 - smoothstep(0.76, 1.0, h));
        float inner = smoothstep(0.72, 0.24, d) * smoothstep(0.08, 0.28, h) * (1.0 - smoothstep(0.55, 0.86, h));
        mask = outer;
        vec3 rim = vec3(0.95, 0.09, 0.008);
        vec3 core = vec3(1.00, 0.92, 0.46);
        col = mix(rim, v_color, smoothstep(0.18, 0.65, outer));
        col = mix(col, core, inner * 0.85);
    }

    if (mask <= 0.008) discard;

    // Forgiving soft-depth occlusion so impacts on the monster's skin are never clipped by its own torso,
    // while still hiding behind foreground cliffs/walls/trees.
    uint dslot = p.slots.x;
    float occ = 1.0;
    if (dslot != 0u) {
        ivec2 dsz = textureSize(u_textures[dslot], 0);
        ivec2 dip = clamp(ivec2(gl_FragCoord.xy), ivec2(0), dsz - ivec2(1));
        float d_scene = texelFetch(u_textures[dslot], dip, 0).r;
        if (!depth_is_sky(d_scene, p.vz_and_size)) {
            float scene_z = linear_eye_z(p, d_scene);
            occ = smoothstep(-55.0, 25.0, scene_z - v_eye_z);
            if (occ <= 0.005) discard;
        }
    }

    float a = clamp(v_alpha * mask * occ, 0.0, 0.95);
    o_color = vec4(clamp(col, vec3(0.0), vec3(1.0)), a);
    o_reactive = vec4(0.0, 0.0, 0.0, clamp(o_color.a, 0.0, 1.0));
}
