#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_nonuniform_qualifier : require

// Upsamples the half-res premultiplied volumetric fire over the scene (blend ONE, ONE_MINUS_SRC_ALPHA).

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];

struct VolFireParams {
    mat4 inv_view;
    mat4 view;
    vec4 proj_info;
    vec4 vz_and_size;     // z, w = full target size
    vec4 time_and_count;
    uvec4 slots;          // z = linear_sampler, w = fire_half_slot
    vec4 fire_pos_rad[16];
    vec4 fire_heights[4];
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer VolFireParamsBuf {
    VolFireParams p;
};

layout(push_constant) uniform VolFirePush {
    VolFireParamsBuf buf;
} pc;

layout(location = 0) out vec4 o_color;

void main() {
    VolFireParams p = pc.buf.p;
    vec2 uv = gl_FragCoord.xy / max(p.vz_and_size.zw, vec2(1.0));
    vec4 fire = textureLod(sampler2D(u_textures[p.slots.w], u_samplers[p.slots.z]), uv, 0.0);
    if (max(max(fire.r, fire.g), max(fire.b, fire.a)) <= 0.001) discard;
    o_color = fire;
}
