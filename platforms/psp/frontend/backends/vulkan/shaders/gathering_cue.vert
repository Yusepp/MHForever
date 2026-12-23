#version 460
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

#include "gathering_cue_common.glsl"

layout(location = 0) out vec2 v_uv;
layout(location = 1) out float v_eye_z;
layout(location = 2) flat out float v_alpha;
layout(location = 3) flat out vec3 v_random;
layout(location = 4) flat out uint v_spot;
layout(location = 5) flat out uint v_first_line;

const vec2 kQuad[6] = vec2[6](vec2(-1.0, -1.0), vec2(1.0, -1.0), vec2(1.0, 1.0),
                              vec2(-1.0, -1.0), vec2(1.0, 1.0), vec2(-1.0, 1.0));

// The screen range a sphere can cover along one axis: `at` its centre there, `z` its depth.
vec2 sphere_range(float at, float radius, float inv_proj, float z) {
    float low = at - radius, high = at + radius, near = z - radius, far = z + radius;
    return vec2(low / (low < 0.0 ? near : far), high / (high > 0.0 ? near : far)) / inv_proj;
}

void main() {
    GatheringCueParams p = pc.buf.p;
    uint spot = uint(gl_InstanceIndex) / kCueInstances, instance = uint(gl_InstanceIndex) % kCueInstances;
    vec2 corner = kQuad[gl_VertexIndex];
    vec4 at = p.spots[spot];
    bool clear_level = p.time_and_level.y > 1.5;
    v_uv = corner;
    v_spot = spot;
    v_random = cue_hash(uvec3(floatBitsToUint(at.x), floatBitsToUint(at.z), instance));
    v_first_line = 0u;
    v_eye_z = 0.0;
    v_alpha = 0.0;
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0); // clipped away unless placed below

    if (at.w != 0.0) {
        if (at.w < 0.0 || instance != 0u) return;
        for (uint i = 0u; i < spot; ++i) v_first_line += uint(max(p.spots[i].w, 0.0));
        vec3 low = p.lines[v_first_line * 2u], high = low;
        for (uint i = 1u; i < uint(at.w) * 2u; ++i) {
            low = min(low, p.lines[v_first_line * 2u + i]);
            high = max(high, p.lines[v_first_line * 2u + i]);
        }
        vec3 c = (p.view * vec4((low + high) * 0.5, 1.0)).xyz;
        float z = -c.z;
        float radius = distance(low, high) * 0.5 + max(kPatch, crack_reach(p, z));
        if (z + radius < 10.0) return;
        vec4 box = vec4(-1.0, -1.0, 1.0, 1.0); // the whole screen when the eye is within the sphere's depth
        if (z - radius > 30.0) {
            vec2 x = sphere_range(c.x, radius, p.proj_info.x, z);
            vec2 y = sphere_range(-c.y, radius, p.proj_info.y, z);
            box = vec4(x.x, y.x, x.y, y.y);
        }
        v_alpha = 1.0;
        gl_Position = vec4(mix(box.xy, box.zw, corner * 0.5 + 0.5), 0.5, 1.0);
        return;
    }

    float range = insect_range(p);
    if (instance >= (clear_level ? 5u : 3u)) return;
    // Wandering loops with unrelated periods, so the insects never repeat a figure together.
    float t = p.time_and_level.x;
    vec3 phase = v_random * 6.2831853;
    vec3 speed = 0.55 + 0.65 * v_random.yzx;
    vec3 loop = vec3(sin(t * speed.x + phase.x) + 0.35 * sin(t * speed.x * 2.7 + phase.y),
                     0.6 * sin(t * speed.y * 1.6 + phase.y) + 0.2 * sin(t * 5.1 + phase.z),
                     cos(t * speed.z + phase.z) + 0.35 * cos(t * speed.z * 2.3 + phase.x));
    vec3 world = at.xyz + vec3(0.0, 80.0, 0.0) + loop * vec3(55.0, 38.0, 55.0);
    vec3 c = (p.view * vec4(world, 1.0)).xyz;
    float z = -c.z;
    if (z < 40.0 || z > range) return;
    // A real insect would be under a pixel from a few metres away: never let it get smaller than that.
    float pixel = z * p.proj_info.x * 2.0 / p.vz_and_size.z;
    float size = max(clear_level ? 7.0 : 5.5, pixel * (clear_level ? 4.0 : 3.0));
    v_eye_z = z;
    v_alpha = smoothstep(40.0, 110.0, z) * (1.0 - smoothstep(range * 0.7, range, z)) * (clear_level ? 0.95 : 0.8);
    c.xy += corner * size;
    gl_Position = vec4(c.x / (z * p.proj_info.x), -c.y / (z * p.proj_info.y), 0.5, 1.0);
}
