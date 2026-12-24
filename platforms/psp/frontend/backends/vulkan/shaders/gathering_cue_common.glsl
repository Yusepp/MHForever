// Gathering cues: a slow pulse of light in the crack of a mining spot, a few insects over a bug spot. Matches
// GatheringCueParams in vk_lighting.hpp.

const uint kMaxLines = 48u;

struct GatheringCueParams {
    mat4 view;           // column-major: world space (cm, +Y up) -> PSP view space (+Y up, -Z forward)
    mat4 inv_view;
    vec4 proj_info;      // x = 1/p00, y = 1/p11, z = p10, w = p14
    vec4 vz_and_size;    // x = vz_scale, y = vz_center, z = full_w, w = full_h
    vec4 time_and_level; // x = elapsed_sec, y = 1 subtle or 2 clear, z = 1 in the dark, w = 0
    vec4 glow;           // rgb = colour of the light in the cracks
    uvec4 slots;         // x = depth slot, y = has material IDs, z = instances, w = spots
    vec4 spots[16];      // xyz = world position, w = its number of lines (mining), 0 = bugs
    vec3 lines[kMaxLines * 2u]; // both ends of every line, spot after spot; the same twice = no crack, a patch of light
    uvec2 line_tiles[kMaxLines];
    vec2 line_depth[kMaxLines];
    uvec2 spot_tiles[16];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer GatheringCueParamsBuf {
    GatheringCueParams p;
};

layout(push_constant) uniform GatheringCuePush {
    GatheringCueParamsBuf buf;
} pc;

const float kHalo = 60.0;         // light on the rock around a crack (cm)
const float kPatch = 110.0;       // radius of the light where there is no crack

// How far from a crack its light goes: never under a few pixels, to be seen at any distance.
float crack_reach(GatheringCueParamsBuf cue, float eye_z) {
    return max(kHalo, 5.0 * eye_z * cue.p.proj_info.x * 2.0 / cue.p.vz_and_size.z);
}

float insect_range(GatheringCueParamsBuf cue) { return cue.p.time_and_level.y > 1.5 ? 5000.0 : 3500.0; } // cm

// PCG3D (Jarzynski and Olano 2020), 0..1.
vec3 cue_hash(uvec3 v) {
    v = v * 1664525u + 1013904223u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    v ^= v >> 16u;
    v.x += v.y * v.z;
    v.y += v.z * v.x;
    v.z += v.x * v.y;
    return vec3(v >> 8u) / 16777215.0;
}
