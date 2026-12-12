// Shared by the temporal resolves (temporal_resolve.comp for AO/contact, temporal_resolve_ssgi.comp for SSGI,
// temporal_resolve_gi.comp for the RT GI contact rays).
// Requires GL_EXT_buffer_reference, GL_EXT_scalar_block_layout, GL_EXT_samplerless_texture_functions and
// GL_EXT_nonuniform_qualifier, and u_textures[] at set 0 binding 0.

// LightingComputeParams up to shadow_info. In a resolve's slot, shadow_from_view carries the reprojection and
// shadow_info the history inputs (vk_lighting.cpp, kPassTemporalAo / kPassTemporalSsgi / kPassTemporalGi).
struct LightingParams {
    vec4 proj_info;     // x = 1/proj00, y = 1/proj11, z = proj10, w = proj14
    vec4 vz_and_size;   // x = vz_scale, y = vz_center, z = full_w, w = full_h
    vec4 sun_dir_view;
    vec4 sun_screen;
    vec4 shadow_tint;
    vec4 fog_color;
    vec4 scatter_color;
    vec4 bloom_rim;
    vec4 world_up_view;
    vec4 ground_bounce;
    vec4 spec_contact;
    uvec4 tex_slots;    // y = depth_slot
    uvec4 aux_slots;    // zw = this pass's size
    uvec4 ext_slots;    // y = this frame's raw input slot
    uvec4 phase1_slots;
    uvec2 lights_bda;
    uint light_count;
    uint lights_pad;
    vec4 row0;          // prev_from_curr 3x4 rows (eye space of this frame -> the previous native frame)
    vec4 row1;
    vec4 row2;
    vec4 prev_proj;     // x = previous proj00, y = previous proj11
    uvec4 history;      // x = previous history slot, y = 1 when the history is usable, z = object motion slot,
                        // w = the resolve's own (temporal_resolve_gi.comp: checkerboard phase)
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer LightingParamsBuf {
    LightingParams p;
};

layout(push_constant) uniform LightingPush {
    LightingParamsBuf buf;
} pc;

// Relative eye-depth difference that counts as another surface (a resolve may define a stricter one first).
#ifndef TEMPORAL_DEPTH_REJECT
#define TEMPORAL_DEPTH_REJECT 0.06
#endif
const float kDepthReject = TEMPORAL_DEPTH_REJECT;

float linear_eye_z(LightingParams p, float d) {
    float zn = (d * 65535.0 - p.vz_and_size.y) / max(abs(p.vz_and_size.x), 1e-3);
    float denom = zn + p.proj_info.z;
    if (abs(denom) < 1e-5) denom = (denom >= 0.0 ? 1e-5 : -1e-5);
    return clamp(abs(p.proj_info.w / denom), 0.1, 20000.0);
}

// Defined by each resolve: one history texel as (accumulated value, length) and its eye depth; false if empty.
bool history_texel(uint slot, ivec2 tp, out vec4 v, out float z);

// The history at this pixel's surface in the previous frame: (value, length), or length 0 when there is none.
// Reprojected as motion_vectors.comp does (PSP eye space, +Y up), with the object's own motion at render pixel
// `full_px`; bilinear over the four texels, keeping only those at the reprojected depth (disocclusion).
// `reactive` is the blended-draw mask there (particles, fire: 0..1).
vec4 sample_history(LightingParams p, ivec2 gid, ivec2 gsize, float z, ivec2 full_px, out float reactive) {
    reactive = 0.0;
    if (p.history.y == 0u) return vec4(0.0);
    vec4 obj = vec4(0.0);
    if (p.history.z != 0u) {
        ivec2 omax = textureSize(u_textures[p.history.z], 0) - ivec2(1);
        obj = texelFetch(u_textures[p.history.z], clamp(full_px, ivec2(0), omax), 0);
        reactive = obj.w;
    }
    vec2 uv = (vec2(gid) + 0.5) / vec2(gsize);
    vec2 ndc = vec2(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0);
    vec4 view = vec4(ndc.x * p.proj_info.x * z, ndc.y * p.proj_info.y * z, -z, 1.0);
    view.xyz += obj.xyz;
    vec3 prev = vec3(dot(p.row0, view), dot(p.row1, view), dot(p.row2, view));
    float prev_z = max(-prev.z, 1e-4);
    vec2 prev_ndc = vec2(prev.x * p.prev_proj.x, prev.y * p.prev_proj.y) / prev_z;
    vec2 prev_px = vec2(prev_ndc.x * 0.5 + 0.5, 0.5 - prev_ndc.y * 0.5) * vec2(gsize) - 0.5;

    ivec2 base = ivec2(floor(prev_px));
    vec2 f = prev_px - vec2(base);
    ivec2 gmax = gsize - ivec2(1);
    float wsum = 0.0;
    vec4 acc = vec4(0.0);
    for (int i = 0; i < 4; ++i) {
        ivec2 o = ivec2(i & 1, i >> 1);
        ivec2 tp = base + o;
        if (any(lessThan(tp, ivec2(0))) || any(greaterThan(tp, gmax))) continue;
        vec4 v;
        float hz;
        if (!history_texel(p.history.x, tp, v, hz) || abs(hz - prev_z) > kDepthReject * prev_z) continue;
        float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);
        acc += v * w;
        wsum += w;
    }
    // A surviving corner of the bilinear footprint is weak evidence at a moving edge.
    // Fade previous lighting there, preserving full history on continuous surfaces.
    reactive = max(reactive, 1.0 - smoothstep(0.05, 0.65, wsum));
    return wsum > 0.01 ? acc / wsum : vec4(0.0);
}
