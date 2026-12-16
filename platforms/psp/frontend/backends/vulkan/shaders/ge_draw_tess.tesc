#version 460

// Adaptive Phong Tessellation Control Shader for skinned characters, monsters, armor, and weapons.
// Computes symmetric per-edge tessellation levels from screen-space edge length, normal curvature,
// and eye distance so shared edges stay 100% watertight and flat/distant triangles stay at 1x.

layout(vertices = 3) out;

in gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
} gl_in[gl_MaxPatchVertices];

out gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
} gl_out[];

layout(location = 0) in vec2 v_uv[];
layout(location = 1) in vec4 v_color[];
layout(location = 2) in vec3 v_spec[];
layout(location = 3) in float v_fog[];
layout(location = 4) in vec3 v_normal[];
layout(location = 5) in float v_has_normal[];
layout(location = 6) in vec3 v_obj_motion[];
layout(location = 7) flat in uint v_draw_idx[];

layout(location = 0) out vec2 tc_uv[];
layout(location = 1) out vec4 tc_color[];
layout(location = 2) out vec3 tc_spec[];
layout(location = 3) out float tc_fog[];
layout(location = 4) out vec3 tc_normal[];
layout(location = 5) out float tc_has_normal[];
layout(location = 6) out vec3 tc_obj_motion[];
layout(location = 7) flat out uint tc_draw_idx[];

// Strictly symmetric in (a, b) so adjacent triangles sharing an edge always pick the exact same tess level.
float edge_tess_level(int a, int b) {
    if (v_has_normal[a] < 0.5 || v_has_normal[b] < 0.5) return 1.0;
    vec4 ca = gl_in[a].gl_Position;
    vec4 cb = gl_in[b].gl_Position;
    if (ca.w <= 1.0 || cb.w <= 1.0) return 1.0;

    // Skip flat edges (parallel normals) and sharp creases (discontinuous normals).
    float ndot = clamp(dot(v_normal[a], v_normal[b]), -1.0, 1.0);
    if (ndot > 0.996 || ndot < 0.20) return 1.0;

    float mid_w = 0.5 * (ca.w + cb.w);
    float dist_fade = 1.0 - smoothstep(550.0, 1800.0, mid_w);
    if (dist_fade <= 0.001) return 1.0;

    vec2 ndc_a = ca.xy / ca.w;
    vec2 ndc_b = cb.xy / cb.w;
    float screen_len = length(ndc_a - ndc_b);

    // Smooth curvature weight: ramps up on curved silhouettes, fades out on sharp creases.
    float curv = clamp((1.0 - ndot) * 5.0, 0.0, 1.0) * smoothstep(0.20, 0.55, ndot);
    float target = clamp(screen_len * 34.0, 1.0, 4.0);
    return mix(1.0, target, curv * dist_fade);
}

void main() {
    gl_out[gl_InvocationID].gl_Position = gl_in[gl_InvocationID].gl_Position;
    gl_out[gl_InvocationID].gl_ClipDistance[0] = gl_in[gl_InvocationID].gl_ClipDistance[0];
    tc_uv[gl_InvocationID] = v_uv[gl_InvocationID];
    tc_color[gl_InvocationID] = v_color[gl_InvocationID];
    tc_spec[gl_InvocationID] = v_spec[gl_InvocationID];
    tc_fog[gl_InvocationID] = v_fog[gl_InvocationID];
    tc_normal[gl_InvocationID] = v_normal[gl_InvocationID];
    tc_has_normal[gl_InvocationID] = v_has_normal[gl_InvocationID];
    tc_obj_motion[gl_InvocationID] = v_obj_motion[gl_InvocationID];
    tc_draw_idx[gl_InvocationID] = v_draw_idx[gl_InvocationID];

    if (gl_InvocationID == 0) {
        // Outer edge i is opposite vertex i: edge 0 = (1,2), edge 1 = (2,0), edge 2 = (0,1).
        float e0 = edge_tess_level(1, 2);
        float e1 = edge_tess_level(2, 0);
        float e2 = edge_tess_level(0, 1);
        gl_TessLevelOuter[0] = e0;
        gl_TessLevelOuter[1] = e1;
        gl_TessLevelOuter[2] = e2;
        float avg = (e0 + e1 + e2) * (1.0 / 3.0);
        gl_TessLevelInner[0] = (max(max(e0, e1), e2) <= 1.01) ? 1.0 : max(1.0, avg);
    }
}
