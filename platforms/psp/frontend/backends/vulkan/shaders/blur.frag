#version 460
#extension GL_EXT_nonuniform_qualifier : require

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];

layout(push_constant) uniform BlurPush {
    vec2 uv_off;
    vec2 uv_scale;
    vec2 dir;
    float dim;
    uint tex_idx;
    uint sampler_idx;
    uint hud_idx;   // a separate HUD layer over the picture (premultiplied), 0 = none
    vec2 hud_scale; // from the picture's coordinates to the HUD layer's
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 0) out vec4 o_color;

vec3 tap(vec2 uv) {
    vec3 c = texture(sampler2D(u_textures[pc.tex_idx],
                               u_samplers[pc.sampler_idx]), uv).rgb;
    if (pc.hud_idx != 0u) {
        vec4 hud = texture(sampler2D(u_textures[pc.hud_idx],
                                     u_samplers[pc.sampler_idx]), uv * pc.hud_scale);
        c = c * (1.0 - hud.a) + hud.rgb;
    }
    return c;
}

void main() {
    vec3 c = tap(v_uv) * 0.2270270270;
    c += tap(v_uv + pc.dir * 1.3846153846) * 0.3162162162;
    c += tap(v_uv - pc.dir * 1.3846153846) * 0.3162162162;
    c += tap(v_uv + pc.dir * 3.2307692308) * 0.0702702703;
    c += tap(v_uv - pc.dir * 3.2307692308) * 0.0702702703;
    o_color = vec4(c * pc.dim, 1.0);
}
