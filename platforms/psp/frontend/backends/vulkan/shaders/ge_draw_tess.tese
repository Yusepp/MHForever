#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

// Phong Tessellation Evaluation Shader (Boubekeur & Alexa 2008) in eye space.
// Uses symmetric pairwise edge terms with crease damping so smooth silhouettes round out cleanly
// while sharp armor/weapon edges stay crisp and watertight with zero cracks.

layout(triangles, fractional_odd_spacing, cw) in;

struct DrawParams {
    vec4 uv_xform;      // scale.xy, offset.zw
    vec4 env_and_flags; // env.rgb, flags (bits)
    vec4 fog_and_zmin;  // fog_color.rgb, zrange_min
    vec2 target_size;   // render target size in PSP pixels
    vec2 zmax_pad;      // zrange_max, |P00| for Phong tessellation
    uint tex_idx;
    uint sampler_idx;
    uint tex_func_bits;
    uint alpha_bits;
    vec4 jitter_and_lod; // xy = NDC jitter (TAA), z = mip LOD bias, w = |P11| for Phong tessellation
    uvec4 pbr_slots;
    vec4 sun_dir_view;
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer DrawParamsBuf {
    DrawParams items[];
};

layout(push_constant) uniform DrawPush {
    DrawParamsBuf params;
    uint draw_idx;
    uint motion_on;
    uvec2 motion_addr;
} pc;

in gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
} gl_in[gl_MaxPatchVertices];

out gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
};

layout(location = 0) in vec2 tc_uv[];
layout(location = 1) in vec4 tc_color[];
layout(location = 2) in vec3 tc_spec[];
layout(location = 3) in float tc_fog[];
layout(location = 4) in vec3 tc_normal[];
layout(location = 5) in float tc_has_normal[];
layout(location = 6) in vec3 tc_obj_motion[];
layout(location = 7) flat in uint tc_draw_idx[];

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_color;
layout(location = 2) out vec3 v_spec;
layout(location = 3) out float v_fog;
layout(location = 4) out vec3 v_normal;
layout(location = 5) out float v_has_normal;
layout(location = 6) out vec3 v_obj_motion;
layout(location = 7) flat out uint v_draw_idx;

vec3 clip_to_eye(vec4 c, vec2 jitter, float inv_p00, float inv_p11) {
    return vec3((c.x - jitter.x * c.w) * inv_p00,
                -(c.y - jitter.y * c.w) * inv_p11,
                -c.w);
}

// Pairwise Phong displacement term along edge (pa, pb), damped to 0 on sharp creases so cracks never open.
vec3 phong_edge_delta(vec3 pa, vec3 na, vec3 pb, vec3 nb, float base_alpha) {
    float ndot = clamp(dot(na, nb), -1.0, 1.0);
    float w_smooth = base_alpha * smoothstep(0.20, 0.65, ndot);
    if (w_smooth <= 0.0001) return vec3(0.0);
    vec3 ab = pb - pa;
    vec3 d = dot(ab, na) * na - dot(ab, nb) * nb;
    // Clamp displacement to 18% of edge length to prevent overshoot on extreme PSP low-poly spikes.
    float max_d = length(ab) * 0.18;
    float d_len = length(d);
    if (d_len > max_d && d_len > 1e-5) {
        d *= (max_d / d_len);
    }
    return -w_smooth * d;
}

void main() {
    float u = gl_TessCoord.x;
    float v = gl_TessCoord.y;
    float w = gl_TessCoord.z;

    v_uv = u * tc_uv[0] + v * tc_uv[1] + w * tc_uv[2];
    v_color = u * tc_color[0] + v * tc_color[1] + w * tc_color[2];
    v_spec = u * tc_spec[0] + v * tc_spec[1] + w * tc_spec[2];
    v_fog = u * tc_fog[0] + v * tc_fog[1] + w * tc_fog[2];
    v_has_normal = u * tc_has_normal[0] + v * tc_has_normal[1] + w * tc_has_normal[2];
    vec3 n_interp = u * tc_normal[0] + v * tc_normal[1] + w * tc_normal[2];
    float n_len = length(n_interp);
    v_normal = (n_len > 1e-5) ? (n_interp / n_len) : vec3(0.0, 0.0, 1.0);
    v_obj_motion = u * tc_obj_motion[0] + v * tc_obj_motion[1] + w * tc_obj_motion[2];
    uint draw_idx = tc_draw_idx[0];
    v_draw_idx = draw_idx;

    gl_ClipDistance[0] = u * gl_in[0].gl_ClipDistance[0] + v * gl_in[1].gl_ClipDistance[0] + w * gl_in[2].gl_ClipDistance[0];

    vec4 c0 = gl_in[0].gl_Position;
    vec4 c1 = gl_in[1].gl_Position;
    vec4 c2 = gl_in[2].gl_Position;
    vec4 clip = u * c0 + v * c1 + w * c2;

    DrawParams p = pc.params.items[draw_idx];
    uint packed_proj = floatBitsToUint(p.zmax_pad.y);
    float p00 = float(packed_proj & 0xFFFFu) * (1.0 / 4096.0);
    float p11 = float(packed_proj >> 16u) * (1.0 / 4096.0);

    if (p00 > 1e-3 && p11 > 1e-3 && c0.w > 1.0 && c1.w > 1.0 && c2.w > 1.0 &&
        tc_has_normal[0] > 0.5 && tc_has_normal[1] > 0.5 && tc_has_normal[2] > 0.5) {
        float inv_p00 = 1.0 / p00;
        float inv_p11 = 1.0 / p11;
        vec2 jitter = p.jitter_and_lod.xy;
        vec3 e0 = clip_to_eye(c0, jitter, inv_p00, inv_p11);
        vec3 e1 = clip_to_eye(c1, jitter, inv_p00, inv_p11);
        vec3 e2 = clip_to_eye(c2, jitter, inv_p00, inv_p11);

        // Fade displacement smoothly to zero beyond 18m to match TCS LOD.
        float dist_fade = 1.0 - smoothstep(550.0, 1800.0, clip.w);
        float alpha = 0.60 * dist_fade;

        vec3 delta = (u * v) * phong_edge_delta(e0, tc_normal[0], e1, tc_normal[1], alpha)
                   + (v * w) * phong_edge_delta(e1, tc_normal[1], e2, tc_normal[2], alpha)
                   + (w * u) * phong_edge_delta(e2, tc_normal[2], e0, tc_normal[0], alpha);

        float dw = -delta.z;
        bool rev_z = (pc.motion_on & 8u) != 0u;
        clip.x += p00 * delta.x + jitter.x * dw;
        clip.y += -p11 * delta.y + jitter.y * dw;
        if (!rev_z) clip.z += dw;
        clip.w = max(clip.w + dw, 0.5);
    }

    gl_Position = clip;
}
