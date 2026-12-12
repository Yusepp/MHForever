#version 460
#extension GL_EXT_samplerless_texture_functions : require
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
layout(location = 1) out vec4 o_reactive;

float linear_eye_z(VolFireParams p, float d) {
    float zn = (d * 65535.0 - p.vz_and_size.y) / max(abs(p.vz_and_size.x), 1e-3);
    float denom = zn + p.proj_info.z;
    if (abs(denom) < 1e-5) denom = (denom >= 0.0 ? 1e-5 : -1e-5);
    return clamp(abs(p.proj_info.w / denom), 0.1, 20000.0);
}

void main() {
    VolFireParams p = pc.buf.p;
    vec2 uv = gl_FragCoord.xy / max(p.vz_and_size.zw, vec2(1.0));
    vec4 fire = textureLod(sampler2D(u_textures[p.slots.w], u_samplers[p.slots.z]), uv, 0.0);
    if (max(max(fire.r, fire.g), max(fire.b, fire.a)) <= 0.001) discard;
    // Refine only covered pixels. The ray marcher clips against depth at each half-res texel centre.
    ivec2 full = textureSize(u_textures[p.slots.x], 0);
    ivec2 halfSize = ivec2(p.time_and_count.zw);
    float d = texelFetch(u_textures[p.slots.x], ivec2(uv * vec2(full)), 0).r;
    bool sky = d >= 0.99992 || d <= 0.00001;
    float z = linear_eye_z(p, d);
    vec2 pos = uv * vec2(halfSize) - 0.5;
    vec2 f = fract(pos);
    vec4 sum = vec4(0.0);
    float total = 0.0;
    for (int i = 0; i < 4; ++i) {
        ivec2 offset = ivec2(i & 1, i >> 1);
        ivec2 q = clamp(ivec2(floor(pos)) + offset, ivec2(0), halfSize - 1);
        ivec2 samplePx = ivec2((vec2(q) + 0.5) / vec2(halfSize) * vec2(full));
        float dq = texelFetch(u_textures[p.slots.x], samplePx, 0).r;
        if (sky != (dq >= 0.99992 || dq <= 0.00001)) continue;
        vec2 weights = mix(1.0 - f, f, vec2(offset));
        float w = weights.x * weights.y;
        if (!sky) w *= max(0.0, 1.0 - abs(linear_eye_z(p, dq) - z) / max(4.0, z * 0.05));
        sum += texelFetch(u_textures[p.slots.w], q, 0) * w;
        total += w;
    }
    if (total < 1e-4) discard;
    o_color = sum / total;
    o_reactive = vec4(0.0, 0.0, 0.0, clamp(o_color.a, 0.0, 1.0));
}
