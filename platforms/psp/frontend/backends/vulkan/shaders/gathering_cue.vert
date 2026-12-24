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

layout(location = 6) flat out uvec2 v_lines;
layout(location = 7) flat out vec2 v_depth;

void main() {
    GatheringCueParamsBuf cue = pc.buf;
    uint instance = uint(gl_InstanceIndex);
    uint spot = 0u, first = 0u;
    bool clear_level = cue.p.time_and_level.y > 1.5;
    for (; spot < cue.p.slots.w; ++spot) {
        float count = cue.p.spots[spot].w;
        uvec2 tiles = cue.p.spot_tiles[spot];
        uint instances = count == 0.0 ? (clear_level ? 5u : 3u)
                                      : uint(bitCount(tiles.x) + bitCount(tiles.y));
        if (instance < instances) break;
        instance -= instances;
        first += uint(max(count, 0.0));
    }
    vec2 corner = kQuad[gl_VertexIndex];
    v_uv = corner;
    v_spot = spot;
    v_random = vec3(0.0);
    v_first_line = first;
    v_eye_z = 0.0;
    v_alpha = 0.0;
    v_lines = uvec2(0u);
    v_depth = vec2(1e30, 0.0);
    gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
    if (spot == cue.p.slots.w) return;
    vec4 at = cue.p.spots[spot];

    if (at.w > 0.0) {
        uvec2 tiles = cue.p.spot_tiles[spot];
        uint low_count = uint(bitCount(tiles.x));
        uint word = uint(instance >= low_count);
        uint bits = tiles[word];
        uint rank = word == 0u ? instance : instance - low_count;
        for (uint i = 0u; i < rank; ++i) bits &= bits - 1u;
        uint tile = word * 32u + uint(findLSB(bits));
        uint bit = 1u << (tile % 32u);
        for (uint i = first; i < first + uint(at.w); ++i) {
            if ((cue.p.line_tiles[i][word] & bit) == 0u) continue;
            v_lines[i / 32u] |= 1u << (i % 32u);
            v_depth = vec2(min(v_depth.x, cue.p.line_depth[i].x), max(v_depth.y, cue.p.line_depth[i].y));
        }
        vec2 tile_xy = vec2(tile % 8u, tile / 8u);
        v_alpha = 1.0;
        gl_Position = vec4((tile_xy + corner * 0.5 + 0.5) * 0.25 - 1.0, 0.5, 1.0);
        return;
    }

    v_random = cue_hash(uvec3(floatBitsToUint(at.x), floatBitsToUint(at.z), instance));
    float range = insect_range(cue);
    if (instance >= (clear_level ? 5u : 3u)) return;
    // Wandering loops with unrelated periods, so the insects never repeat a figure together.
    float t = cue.p.time_and_level.x;
    vec3 phase = v_random * 6.2831853;
    vec3 speed = 0.55 + 0.65 * v_random.yzx;
    vec3 loop = vec3(sin(t * speed.x + phase.x) + 0.35 * sin(t * speed.x * 2.7 + phase.y),
                     0.6 * sin(t * speed.y * 1.6 + phase.y) + 0.2 * sin(t * 5.1 + phase.z),
                     cos(t * speed.z + phase.z) + 0.35 * cos(t * speed.z * 2.3 + phase.x));
    vec3 world = at.xyz + vec3(0.0, 80.0, 0.0) + loop * vec3(55.0, 38.0, 55.0);
    vec3 c = (cue.p.view * vec4(world, 1.0)).xyz;
    float z = -c.z;
    if (z < 40.0 || z > range) return;
    // A real insect would be under a pixel from a few metres away: never let it get smaller than that.
    float pixel = z * cue.p.proj_info.x * 2.0 / cue.p.vz_and_size.z;
    float size = max(clear_level ? 7.0 : 5.5, pixel * (clear_level ? 4.0 : 3.0));
    v_eye_z = z;
    v_alpha = smoothstep(40.0, 110.0, z) * (1.0 - smoothstep(range * 0.7, range, z)) * (clear_level ? 0.95 : 0.8);
    c.xy += corner * size;
    gl_Position = vec4(c.x / (z * cue.p.proj_info.x), -c.y / (z * cue.p.proj_info.y), 0.5, 1.0);
}
