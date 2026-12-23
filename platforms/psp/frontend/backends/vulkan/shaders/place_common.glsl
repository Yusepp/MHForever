// A retained scene's vertices and how a native frame places them (place_v2.comp, rt_place.comp).
// Matches vk_interpolate.hpp.

struct RawGpuVertex {
    vec3 world_pos;
    uint draw_idx;
    vec2 uv;
    uint color_rgba;
    uint spec_rgba;
    float fog;
    vec3 world_normal;
};

struct DrawTransform {
    vec4 mv_old[3];   // 3x4 affine: eye_blend * inverse(older_world)
    vec4 mv_new[3];   // 3x4 affine: eye_blend * inverse(newer_world)
    mat4 proj;        // projection matrix
    vec4 vp_scale;    // x_scale, y_scale, z_scale, one-based sampled skin vertex offset
    vec4 vp_center;   // x_center - off_x, y_center - off_y, z_center, overlay_stretch
    uvec4 pair_info;  // x = older_raw_start, y = newer_raw_start, z = flags, w = floatBitsToUint(max_deform_dist)
    vec4 mv_prev[3];  // 3x4 affine: this draw's previous-frame eye position from its current one (same camera)
};

struct SkinGpuVertex {
    vec3 bind_pos;
    uint bind_normal_oct;
    uvec4 packed_weights; // 8 x uint16 (2 per uint32): weight * 32768
};

struct BonePaletteGpu {
    vec4 curr[24]; // 8 bones x 3 rows (row-major 3x4 affine)
    vec4 prev[24]; // 8 bones x 3 rows for previous native frame motion
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer RawVertexBuf {
    RawGpuVertex items[];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer SkinVertexBuf {
    SkinGpuVertex items[];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer BonePaletteBuf {
    BonePaletteGpu items[];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer TransformBuf {
    DrawTransform items[];
};

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer TransformIndexBuf {
    uint of_draw[]; // draws that only follow the same camera share a transform
};

vec3 mul_3x4(vec4 m[3], vec3 p) {
    vec4 p4 = vec4(p, 1.0);
    return vec3(dot(m[0], p4), dot(m[1], p4), dot(m[2], p4));
}
