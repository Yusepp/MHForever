#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 1, binding = 0) uniform utexture2D u_mat_id;

#include "gathering_cue_common.glsl"
#include "depth_common.glsl"

layout(location = 0) in vec2 v_uv;
layout(location = 1) in float v_eye_z;
layout(location = 2) flat in float v_alpha;
layout(location = 3) flat in vec3 v_random;
layout(location = 4) flat in uint v_spot;
layout(location = 5) flat in uint v_first_line;
layout(location = 6) flat in uvec2 v_lines;
layout(location = 7) flat in vec2 v_depth;

layout(location = 0) out vec4 o_color;
layout(location = 1) out vec4 o_reactive;

vec4 crack(GatheringCueParamsBuf cue, vec3 world, float eye_z) {
    if (cue.p.slots.y != 0u) {
        uint m = texelFetch(u_mat_id, min(ivec2(gl_FragCoord.xy), textureSize(u_mat_id, 0) - 1), 0).r;
        if (m == 0xE0u || m == 0xE5u) return vec4(0.0); // hunters and monsters (ge_draw.frag)
    }

    // Distance to the crack as seen from the eye, which the coarse depth far away cannot disturb. The depth only
    // tells whether something else stands in front.
    vec3 eye = cue.p.inv_view[3].xyz, ray = world - eye;
    float along = length(ray);
    if (along <= 0.0) return vec4(0.0);
    ray /= along;
    float slack = 90.0 + 0.03 * along, nearest_sq = 1e12;
    // Without the materials only the depth keeps the light off a hunter at the wall.
    float front = cue.p.slots.y != 0u ? slack : 25.0 + 0.01 * along;
    for (uint word = 0u; word < 2u; ++word) {
        for (uint bits = v_lines[word]; bits != 0u; bits &= bits - 1u) {
            uint i = word * 32u + uint(findLSB(bits));
            vec3 a = cue.p.lines[i * 2u] - eye, b = cue.p.lines[i * 2u + 1u] - eye;
            float at_a = dot(a, ray), at_b = dot(b, ray);
            vec3 from = a - ray * at_a, span = b - ray * at_b - from;
            float s = clamp(-dot(from, span) / max(dot(span, span), 1e-3), 0.0, 1.0);
            float behind = mix(at_a, at_b, s) - along;
            if (behind < front && behind > -slack) {
                vec3 delta = from + span * s;
                nearest_sq = min(nearest_sq, dot(delta, delta));
            }
        }
    }

    bool patch_only = cue.p.lines[v_first_line * 2u] == cue.p.lines[v_first_line * 2u + 1u];
    float reach = patch_only ? max(kPatch, crack_reach(cue, eye_z)) : crack_reach(cue, eye_z);
    if (nearest_sq >= reach * reach) return vec4(0.0);
    float d = sqrt(nearest_sq);

    // A slow breath, never quite out, with embers of it drifting up the crack.
    bool clear_level = cue.p.time_and_level.y > 1.5;
    float t = cue.p.time_and_level.x;
    float breath = 0.5 + 0.5 * sin(t * 1.7 + cue.p.spots[v_spot].x * 0.01);
    float pulse = mix(0.4, 1.0, breath * breath);
    float drift = 0.5 + 0.25 * sin(world.y * 0.045 - t * 1.1 + sin(world.x * 0.03 + world.z * 0.03) * 2.0) +
                  0.25 * sin(world.y * 0.017 - t * 0.7);
    float around = max(1.0 - d / reach, 0.0);
    around *= around;
    if (patch_only) around *= mix(0.5, 1.5, drift);
    // The core is uneven, like the crack, and at least a pixel and a half wide.
    float pixel = eye_z * cue.p.proj_info.x * 2.0 / cue.p.vz_and_size.z;
    float core = max(8.0 + 4.0 * sin(world.y * 0.11 + world.x * 0.07) * sin(world.z * 0.09 + world.y * 0.05), pixel * 1.5);
    float inside = patch_only ? 0.0 : 1.0 - smoothstep(core * 0.4, core, d);
    float heat = inside * mix(0.45, 1.0, drift);
    float light = max(inside * mix(0.72, 1.0, heat) * (clear_level ? 1.0 : 0.65), around * (clear_level ? 0.5 : 0.28));
    vec3 color = cue.p.glow.rgb * mix(mix(0.85, 0.7, inside), 1.0, heat) + 0.45 * heat * heat * pulse;
    return vec4(min(color, 1.0), min(light * pulse, 1.0));
}

vec4 insect(GatheringCueParamsBuf cue) {
    bool dark = cue.p.time_and_level.z > 0.5;
    float t = cue.p.time_and_level.x;
    float flap = 0.35 + 0.65 * abs(sin(t * (19.0 + 8.0 * v_random.x) + v_random.y * 6.2831853));
    vec2 q = v_uv;
    vec2 wing = vec2(abs(q.x) / flap, q.y);
    float upper = 1.0 - length((wing - vec2(0.42, 0.22)) / vec2(0.42, 0.46));
    float lower = 1.0 - length((wing - vec2(0.30, -0.36)) / vec2(0.28, 0.32));
    float shape = smoothstep(0.0, 0.25, max(upper, lower));
    shape = max(shape, smoothstep(0.12, 0.05, abs(q.x)) * smoothstep(0.55, 0.45, abs(q.y)));
    vec3 color = mix(vec3(0.96, 0.93, 0.80), vec3(0.74, 0.86, 0.96), step(0.5, v_random.z));
    if (dark) { // a soft lamp, breathing slowly
        float glow = exp(-dot(q, q) * 5.0) * (1.0 - smoothstep(0.8, 1.0, length(q)));
        shape = max(shape * 0.35, glow * (0.55 + 0.45 * sin(t * 1.9 + v_random.x * 6.2831853)));
        color = vec3(0.78, 1.0, 0.52);
    }
    return vec4(color, shape * v_alpha);
}

void main() {
    GatheringCueParamsBuf cue = pc.buf;
    ivec2 last = textureSize(u_textures[cue.p.slots.x], 0) - 1;
    float d = texelFetch(u_textures[cue.p.slots.x], min(ivec2(gl_FragCoord.xy), last), 0).r;
    bool sky = depth_is_sky(d, cue.p.vz_and_size);
    float scene_z = depth_to_eye_z(d, cue.p.vz_and_size, cue.p.proj_info);
    vec4 color;
    if (cue.p.spots[v_spot].w > 0.0) {
        if (sky || scene_z < v_depth.x || scene_z > v_depth.y) discard;
        vec2 ndc = gl_FragCoord.xy / cue.p.vz_and_size.zw * 2.0 - 1.0;
        vec3 world = (cue.p.inv_view * vec4(ndc.x * cue.p.proj_info.x * scene_z, -ndc.y * cue.p.proj_info.y * scene_z, -scene_z, 1.0)).xyz;
        color = crack(cue, world, scene_z);
    } else {
        color = insect(cue);
        if (!sky) color.a *= smoothstep(-4.0, 8.0, scene_z - v_eye_z);
    }
    if (color.a <= 0.008) discard;
    o_color = color;
    o_reactive = vec4(0.0, 0.0, 0.0, color.a);
}
