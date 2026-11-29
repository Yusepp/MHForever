#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

// Toroidal 3D Weather Fragment Shader:
// Soft analytical shapes (rain streaks, bokeh snow, sand wisps, glowing embers)
// with exact eye-Z soft depth occlusion against scene geometry (never clips through caves/walls/hunter).

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];

struct WeatherParams {
    mat4 view;
    vec4 cam_pos_time;
    vec4 cam_right_kind;
    vec4 cam_up_intensity;
    vec4 wind_flash;
    vec4 proj_info;
    vec4 vz_and_size;
    vec4 tint_and_floor;
    uvec4 slots;           // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = instance_count
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer WeatherParamsBuf {
    WeatherParams p;
};

layout(push_constant) uniform WeatherPush {
    WeatherParamsBuf buf;
} pc;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in float v_eye_z;
layout(location = 2) in float v_alpha;
layout(location = 3) in vec3 v_color;
layout(location = 4) in float v_kind;

layout(location = 0) out vec4 o_color;

float linear_eye_z(WeatherParams p, float d) {
    float zn = (d * 65535.0 - p.vz_and_size.y) / max(abs(p.vz_and_size.x), 1e-3);
    float denom = zn + p.proj_info.z;
    if (abs(denom) < 1e-5) denom = (denom >= 0.0 ? 1e-5 : -1e-5);
    return clamp(abs(p.proj_info.w / denom), 0.1, 20000.0);
}

void main() {
    WeatherParams p = pc.buf.p;
    vec2 q = v_uv * 2.0 - 1.0;

    float shape = 0.0;
    vec3 out_col = v_color;
    float depth_feather = 48.0;
    if (v_kind < 1.35) {
        // Rain streak: razor-thin refractive core with tapered tail and bright specular droplet head.
        float across = exp(-q.x * q.x * 5.2);
        float along = smoothstep(1.0, 0.08, abs(q.y));
        float head = mix(0.45, 1.35, smoothstep(-0.85, 0.70, q.y));
        shape = across * along * head;
    } else if (v_kind < 1.65) {
        // Rain ground-impact splash crown: crisp base impact ring + tiny upward fountain spray arcs.
        float r2 = dot(q, q);
        if (r2 >= 1.0) discard;
        // Base elliptical splash ring near the bottom of the quad (q.y > 0.15 in Vulkan Y-down).
        vec2 bq = vec2(q.x, (q.y - 0.38) * 2.4);
        float br = length(bq);
        float base_ring = exp(-abs(br - 0.58) * 9.0) * smoothstep(1.0, 0.55, br);
        // Upward V-shaped spray droplets rising from the impact point (q.y < 0.45).
        float h = clamp((0.45 - q.y) / 1.35, 0.0, 1.0);
        float spread = 0.16 + h * 0.52;
        float jet_l = exp(-pow((q.x + spread) * 6.5, 2.0));
        float jet_r = exp(-pow((q.x - spread) * 6.5, 2.0));
        float jet_c = exp(-pow(q.x * 7.5, 2.0)) * smoothstep(0.75, 0.05, h);
        float crown = (jet_l + jet_r + jet_c * 0.85) * smoothstep(0.0, 0.18, h) * smoothstep(1.0, 0.25, h);
        shape = clamp(base_ring * 0.90 + crown * 0.85, 0.0, 1.25);
        depth_feather = 24.0;
    } else if (v_kind < 2.0) {
        // Sweeping volumetric rain-mist curtain: soft Perlin-Worley downpour veil.
        float r2 = q.x * q.x + q.y * q.y * 1.1;
        if (r2 >= 1.0) discard;
        float env = pow(1.0 - r2, 2.2);
        float turb = 0.70;
        if (p.slots.y != 0u) {
            float t = p.cam_pos_time.w;
            vec2 nuv1 = fract(v_uv * vec2(0.55, 0.40) + vec2(t * 0.14, -t * 0.35));
            vec2 nuv2 = fract(v_uv * vec2(1.10, 0.75) + vec2(t * 0.22 + 0.31, -t * 0.55 + 0.17));
            float n1 = texture(sampler2D(u_textures[p.slots.y], u_samplers[p.slots.z]), nuv1).r;
            float n2 = texture(sampler2D(u_textures[p.slots.y], u_samplers[p.slots.z]), nuv2).r;
            turb = smoothstep(0.18, 0.88, n1 * 0.65 + n2 * 0.35);
        }
        shape = env * turb;
        depth_feather = 150.0;
    } else if (v_kind < 3.5) {
        // Snow / Blizzard flake: soft circular bokeh disc.
        float r2 = dot(q, q);
        if (r2 >= 1.0) discard;
        shape = pow(1.0 - r2, 1.5);
    } else if (v_kind < 4.5) {
        // Desert saltation grain: tiny sharp wind-whipped sand speck.
        float across = exp(-q.x * q.x * 6.5);
        float along = smoothstep(1.0, 0.10, abs(q.y));
        shape = across * along;
    } else if (v_kind < 5.0) {
        // Desert volumetric billowing dust veil: soft Gaussian cloud modulated by scrolling Perlin-Worley noise!
        float r2 = q.x * q.x + q.y * q.y * 1.15;
        if (r2 >= 1.0) discard;
        float env = pow(1.0 - r2, 2.2);
        float turb = 0.72;
        if (p.slots.y != 0u) {
            float t = p.cam_pos_time.w;
            vec2 nuv1 = fract(v_uv * vec2(0.45, 0.45) + vec2(t * 0.22, t * 0.04));
            vec2 nuv2 = fract(v_uv * vec2(0.95, 0.85) + vec2(t * 0.36 + 0.37, -t * 0.06 + 0.19));
            float n1 = texture(sampler2D(u_textures[p.slots.y], u_samplers[p.slots.z]), nuv1).r;
            float n2 = texture(sampler2D(u_textures[p.slots.y], u_samplers[p.slots.z]), nuv2).r;
            turb = smoothstep(0.16, 0.88, n1 * 0.65 + n2 * 0.35);
        }
        // Subtle sunlit golden top rim, warmer dusty shadow underside.
        out_col *= mix(0.86, 1.10, smoothstep(0.85, 0.15, v_uv.y));
        shape = env * turb;
        depth_feather = 160.0;
    } else {
        // Volcanic ember / ash: crisp hot core with soft halo.
        float r2 = dot(q, q);
        if (r2 >= 1.0) discard;
        shape = pow(1.0 - r2, 2.0);
    }

    if (shape <= 0.005) discard;

    // Exact scene depth occlusion against solid geometry (cliffs, trees, walls, hunter, monsters).
    uint dslot = p.slots.x;
    float occ = 1.0;
    if (dslot != 0u) {
        ivec2 dsz = textureSize(u_textures[dslot], 0);
        ivec2 dip = clamp(ivec2(gl_FragCoord.xy), ivec2(0), dsz - ivec2(1));
        float d_scene = texelFetch(u_textures[dslot], dip, 0).r;
        if (d_scene < 0.99992 && d_scene > 0.00001) {
            float scene_z = linear_eye_z(p, d_scene);
            occ = smoothstep(0.0, depth_feather, scene_z - v_eye_z);
            if (occ <= 0.005) discard;
        }
    }

    float a = clamp(v_alpha * shape * occ, 0.0, 0.92);
    o_color = vec4(clamp(out_col, vec3(0.0), vec3(1.0)), a);
}
