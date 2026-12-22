#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

struct DrawParams {
    vec4 uv_xform;      // scale.xy, offset.zw
    vec4 env_and_flags; // env.rgb, flags (bits)
    vec4 fog_and_zmin;  // fog_color.rgb, zrange_min
    vec2 target_size;   // render target size in PSP pixels
    vec2 zmax_pad;      // zrange_max, unused
    uint tex_idx;
    uint sampler_idx;
    uint tex_func_bits; // bits 0..2: tex_func, bit 3: tex_rgba, bit 4: tex_double, bit 5: clear, bit 6: tex_enable, bit 7: fog_enable, bit 8: zrange_enable
    uint alpha_bits;    // bits 0..2: alpha_func, bits 8..15: alpha_ref, bits 16..23: alpha_mask, 24..31: reactive
    vec4 jitter_and_lod; // xy = NDC jitter (TAA), z = mip LOD bias, w = unused
    uvec4 material; // xy = water parameters address, z = water flags, w = material ID and flags
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer DrawParamsBuf {
    DrawParams items[];
};

// Per vertex of the placed native stream: eye-space object displacement to the previous frame (packed halves).
layout(buffer_reference, scalar, buffer_reference_align = 8) readonly buffer MotionBuf {
    uvec2 items[];
};

// motion_on == 2: the planar water reflection pass; the address is this block instead of per-vertex motion.
layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer MirrorBuf {
    vec4 proj;  // 1/P00, 1/P11, P10, P14 of the game's projection
    vec4 depth; // |GE depth scale|, GE depth centre, 1 when water_plane.comp found the plane
    vec4 plane; // world up in +Y-down view space, w = water height along it
};

layout(push_constant) uniform DrawPush {
    DrawParamsBuf params;
    uint draw_idx;
    uint motion_on;
    MotionBuf motion;
} pc;

layout(location = 0) in vec4 a_pos;   // x, y in PSP pixels, z 0..65535, 1/w
layout(location = 1) in vec2 a_uv;
layout(location = 2) in vec4 a_color;
layout(location = 3) in vec4 a_spec;
layout(location = 4) in float a_fog;
layout(location = 5) in uint a_normal_oct;

layout(location = 0) out vec2 v_uv;
layout(location = 1) out vec4 v_color;
layout(location = 2) out vec3 v_spec;
layout(location = 3) out float v_fog;
layout(location = 4) out vec3 v_normal;
layout(location = 5) out float v_has_normal;
layout(location = 6) out vec3 v_obj_motion;
layout(location = 7) flat out uint v_draw_idx;

out gl_PerVertex {
    vec4 gl_Position;
    float gl_ClipDistance[1];
};

vec3 unpack_oct_normal(uint packed) {
    vec2 oct = unpackSnorm2x16(packed);
    vec3 n = vec3(oct.x, oct.y, 1.0 - abs(oct.x) - abs(oct.y));
    float t = max(-n.z, 0.0);
    n.x += (n.x >= 0.0) ? -t : t;
    n.y += (n.y >= 0.0) ? -t : t;
    return normalize(n);
}

void main() {
    uint draw_idx = pc.draw_idx + uint(gl_BaseInstance);
    v_draw_idx = draw_idx;
    DrawParams p = pc.params.items[draw_idx];
    uint motion_mode = pc.motion_on & 3u;
    bool clip_space = (pc.motion_on & 4u) != 0u;
    bool rev_z = (pc.motion_on & 8u) != 0u;
    float w;
    vec2 ndc_no_jitter_w;
    if (clip_space) {
        // place_v2.comp emits homogeneous clip-space (sx*w, sy*w, sz*w, w) at 1x vertex count.
        // Under Reversed-Z, place_v2.comp already receives negated vp_scale.z and (65535 - vp_center.z),
        // so a_pos.z / 65535.0 is already z_rev * w with full float32 far-plane precision.
        w = a_pos.w;
        ndc_no_jitter_w = (a_pos.xy / p.target_size) * 2.0 - vec2(w);
        gl_Position = vec4(ndc_no_jitter_w + p.jitter_and_lod.xy * w, a_pos.z / 65535.0, w);
    } else {
        w = 1.0 / a_pos.w;
        // Vulkan clip space: X in [-1, 1], Y in [-1, 1] (top = -1, bottom = +1, matching PSP row 0 at top), Z in [0, 1].
        vec2 ndc = a_pos.xy / p.target_size * 2.0 - 1.0;
        ndc_no_jitter_w = ndc * w;
        float z = clamp(a_pos.z / 65535.0, 0.0, 1.0);
        if (rev_z) z = 1.0 - z;
        gl_Position = vec4((ndc + p.jitter_and_lod.xy) * w, z * w, w);
    }
    gl_ClipDistance[0] = 1.0;
    if (motion_mode == 2u) {
        // Back to eye space (+Y down, as ge_draw_water.frag), mirror in the water plane, project again with the
        // game's own depth mapping. Geometry below the water is clipped: it cannot be reflected.
        // The projection spans the visible 480x272, not the target's 512 stride.
        MirrorBuf m = MirrorBuf(pc.motion);
        vec2 visible_ndc_w = (ndc_no_jitter_w + w) * p.target_size / vec2(480.0, 272.0) - w;
        vec3 e = vec3(visible_ndc_w * m.proj.xy, -w);
        float above = dot(m.plane.xyz, e) - m.plane.w;
        gl_ClipDistance[0] = m.depth.z > 0.5 ? above + 2.0 : -1.0;
        e -= 2.0 * above * m.plane.xyz;
        float we = -e.z;
        // GE depth = centre + scale * (P14 / we - P10), times we so it interpolates like the main pass.
        float zw = rev_z
            ? (((65535.0 - m.depth.y + m.depth.x * m.proj.z) * we - m.depth.x * m.proj.w) / 65535.0)
            : (((m.depth.y - m.depth.x * m.proj.z) * we + m.depth.x * m.proj.w) / 65535.0);
        gl_Position = vec4(e.xy / m.proj.xy, zw, we);
    }
    v_uv = a_uv * p.uv_xform.xy + p.uv_xform.zw;
    v_color = a_color;
    v_spec = a_spec.rgb;
    v_fog = a_fog;
    v_obj_motion = vec3(0.0);
    if (motion_mode == 1u) {
        uvec2 m = pc.motion.items[gl_VertexIndex];
        v_obj_motion = vec3(unpackHalf2x16(m.x), unpackHalf2x16(m.y).x);
    }
    if (a_normal_oct != 0u) {
        v_normal = unpack_oct_normal(a_normal_oct);
        v_has_normal = 1.0;
    } else {
        v_normal = vec3(0.0, 0.0, 1.0);
        v_has_normal = 0.0;
    }
}
