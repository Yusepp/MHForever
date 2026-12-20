#version 460
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];

layout(push_constant) uniform PresentPush {
    vec2 uv_max;
    uint tex_idx;
    uint sampler_idx;
    float dither_lsb; // 1/1023 on 10-bit SDR swapchains, 0 on 8-bit (already dithered in lighting_composite)
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

float ign(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

void main() {
    vec3 rgb = texture(sampler2D(u_textures[pc.tex_idx],
                                 u_samplers[pc.sampler_idx]), v_uv).rgb;
    if (pc.dither_lsb > 0.0) {
        // Triangular-PDF IGN dither matched to 10-bit UNORM quantization step.
        float d = (ign(gl_FragCoord.xy) + ign(gl_FragCoord.xy + vec2(17.0, 31.0)) - 1.0) * pc.dither_lsb;
        rgb = clamp(rgb + vec3(d), vec3(0.0), vec3(1.0));
    }
    o_color = vec4(rgb, 1.0);
}
