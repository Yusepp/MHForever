#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_buffer_reference_uvec2 : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_GOOGLE_include_directive : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require
#include "material_audit.glsl"

// Preserve the GE water shading and add reflections: the scene where the screen-space trace hits, the area's sky
// where it misses (a screen-space ray cannot see what is off screen, such as the sky when the camera looks down).

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];

struct DrawParams {
    vec4 uv_xform;
    vec4 env_and_flags;
    vec4 fog_and_zmin;
    vec2 target_size;
    vec2 zmax_pad;
    uint tex_idx;
    uint sampler_idx;
    uint tex_func_bits;
    uint alpha_bits;
    vec4 jitter_and_lod;
    uvec4 material; // xy = water parameters address, z = water flags, w = material ID and flags
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer DrawParamsBuf {
    DrawParams items[];
};

struct WaterFrameParams {
    mat4 inv_view;        // column-major: PSP view (+Y up) -> area-space world (cm, +Y up)
    vec4 proj_info;       // x = 1/proj[0], y = 1/proj[5], z = proj[10], w = proj[14]
    vec4 vz_and_size;     // x = vz_scale, y = vz_offset, z = viewport_w, w = viewport_h
    vec4 sun_dir_view;    // xyz = view-space sun dir (+Y down), w = is_cave (1 or 0)
    vec4 world_up_view;   // xyz = view-space world up (+Y down), w = has_inv_view (1 or 0)
    vec4 sky_zenith;      // rgb = linear biome zenith sky reflection, w = elapsed_sec
    vec4 sky_horizon;     // rgb = linear biome horizon reflection, w = max_fresnel
    vec4 deep_col;        // rgb = linear biome deep-water scatter accent, w = wave_chop
    vec4 sigma_abs;       // rgb = Beer-Lambert absorption (1/cm), w = caustic_str
    uvec4 slots;          // x = water_bg_color_slot, y = water_bg_depth_slot, z = noise3d_slot, w = linear_sampler_idx
    uint ripple_count;
    float rain_intensity;
    float storm_night_mood;
    uint pad2;
    vec4 ripples[24];     // xy = world (x, z), z = age_sec, w = radius_cm
    uvec4 planar;         // x = mirror colour slot, y = mirror depth slot, z = on
    uvec2 planar_mirror;  // MirrorBuf address
    uvec2 planar_pad;
};

// The planar mirror's parameters; water_plane.comp found the plane on the GPU when depth.z is 1.
layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer MirrorBuf {
    vec4 proj;
    vec4 depth;
    vec4 plane; // xyz = world up (+Y down view), w = the mirrored water height along it
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer WaterFrameBuf {
    WaterFrameParams wf;
};

layout(push_constant) uniform DrawPush {
    DrawParamsBuf params;
    uint draw_idx;
    uint motion_on;
} pc;

layout(constant_id = 0) const uint kSpecClear = 0u;
layout(constant_id = 1) const uint kSpecTextured = 1u;
layout(constant_id = 2) const uint kSpecAlphaTest = 1u;
layout(constant_id = 3) const uint kSpecZRange = 0u;
layout(constant_id = 4) const uint kSpecHdr = 0u;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;
layout(location = 2) in vec3 v_spec;
layout(location = 3) in float v_fog;
layout(location = 6) in vec3 v_obj_motion;
layout(location = 7) flat in uint v_draw_idx;

layout(location = 0) out vec4 o_color;
layout(location = 1) out uint o_mat_id;
// Native FSR pass only: eye-space object motion, masked to the draws that write o_mat_id.
layout(location = 2) out vec4 o_obj_motion;

vec3 srgb_to_linear(vec3 c) {
    vec3 a = max(c, vec3(0.0));
    return a * (a * (a * 0.305306011 + 0.682171111) + 0.012522878);
}

vec3 linear_to_srgb(vec3 c) {
    vec3 a = max(c, vec3(0.0));
    vec3 s1 = sqrt(a);
    vec3 s2 = sqrt(s1);
    vec3 s3 = sqrt(s2);
    return clamp(0.662002687 * s1 + 0.684122060 * s2 - 0.323583601 * s3 - 0.0225411470 * a, vec3(0.0), vec3(1.0));
}

#include "depth_common.glsl"

float linear_eye_z(WaterFrameParams wf, float d) {
    return depth_to_eye_z(d, wf.vz_and_size, wf.proj_info);
}

float ign(vec2 p) {
    return fract(52.9829189 * fract(dot(p, vec2(0.06711056, 0.00583715))));
}

// Smooth, glassy 4-wave analytic directional Gerstner/sine slope (pure ALU, 0 texture fetches!).
// Produces clean, natural ocean/lake swells and readable mirror-like reflections with zero fog-noise static.
vec2 eval_analytic_wave_slope(vec2 wxz, float t, float chop, float close_fade) {
    // 4 crossing wave trains (directions, spatial frequencies in rad/cm, phase speeds, gentle amplitudes).
    const vec2 d0 = vec2( 0.866,  0.500);
    const vec2 d1 = vec2(-0.423,  0.906);
    const vec2 d2 = vec2( 0.940, -0.342);
    const vec2 d3 = vec2(-0.766, -0.643);

    float p0 = dot(wxz, d0) * 0.0155 + t * 1.15;
    float p1 = dot(wxz, d1) * 0.0245 - t * 1.45;
    float p2 = dot(wxz, d2) * 0.0430 + t * 1.95;
    float p3 = dot(wxz, d3) * 0.0780 - t * 2.55;

    // Gentle asymmetric swell (trochoidal-like sharpening via sin + 0.22*sin(2p)) for crisp, readable 3D waves.
    float g0 = (cos(p0) + 0.24 * cos(2.0 * p0)) * 0.115;
    float g1 = (cos(p1) + 0.20 * cos(2.0 * p1)) * 0.088;
    float g2 = cos(p2) * 0.058;
    float g3 = cos(p3) * (0.036 * close_fade) * (1.0 - smoothstep(1.0, 3.14, fwidth(p3)));

    vec2 slope = (d0 * g0 + d1 * g1 + d2 * g2 + d3 * g3) * chop;
    return clamp(slope, vec2(-0.28), vec2(0.28));
}

// Sebastien Lagarde-style procedural raindrop impact rings (pure ALU, 4 staggered world-space grids, 0 fetches).
vec2 eval_rain_ripples(vec2 wxz, float t, float rain_int, float close_w, out float crest) {
    vec2 s_acc = vec2(0.0);
    crest = 0.0;
    const float cell_sizes[4] = float[4](26.0, 44.0, 72.0, 110.0);
    const float speeds[4] = float[4](1.85, 1.50, 1.18, 0.90);
    const float weights[4] = float[4](0.95, 1.00, 0.88, 0.72);
    for (int layer = 0; layer < 4; ++layer) {
        float lw = (layer == 0) ? (weights[0] * close_w) : weights[layer];
        if (lw < 0.01) continue;
        vec2 g = wxz / cell_sizes[layer] + vec2(float(layer) * 0.41, float(layer) * 0.67);
        vec2 id = floor(g);
        vec2 lv = fract(g);
        vec3 p3 = fract(vec3(id.xyx) * vec3(0.1031, 0.1030, 0.0973));
        p3 += dot(p3, p3.yzx + 33.33);
        vec3 h = fract((p3.xxy + p3.yzz) * p3.zyx);
        float life = fract(t * speeds[layer] + h.z);
        vec2 center = vec2(0.20) + h.xy * 0.60;
        vec2 d = lv - center;
        float dist = length(d);
        float front = life * 0.44;
        float fade = (1.0 - life) * (1.0 - life) * smoothstep(0.0, 0.05, life);
        // Primary expanding ring crest + crisp trailing harmonic ripple.
        float ring_env = exp(-abs(dist - front) * 19.0) * fade;
        float wave = cos((dist - front) * 42.0) * ring_env;
        float slope_w = -sin((dist - front) * 42.0) * ring_env;
        vec2 dir = (dist > 1e-4) ? (d / dist) : vec2(0.0);
        s_acc += dir * (slope_w * 0.30 * rain_int * lw);
        crest += max(wave, 0.0) * 1.15 * rain_int * lw;
    }
    return s_acc;
}

bool alpha_compare(uint f, uint a, uint b) {
    if (f == 0u) return false;
    if (f == 1u) return true;
    if (f == 2u) return a == b;
    if (f == 3u) return a != b;
    if (f == 4u) return a < b;
    if (f == 5u) return a <= b;
    if (f == 6u) return a > b;
    return a >= b;
}

// Strength of the sky in a screen-space miss at grazing angles: below 1 so MHFU's water colour still shows through.
const float kSkyReflection = 0.8;

void main() {
    DrawParams p = pc.params.items[v_draw_idx];
    o_obj_motion = vec4(v_obj_motion, min(float((p.alpha_bits >> 24u) & 0x7Fu) / 127.0, 0.9)); // reactive (ge_draw.frag)
    uint mat_id = p.material.w & 0xFu;
    bool shallow = (p.material.z & 1u) != 0u;
    bool cutout_puddle = (p.material.z & 2u) != 0u;

    if (kSpecZRange != 0u && ((p.tex_func_bits & 0x100u) != 0u)) {
        bool rev_z = (pc.motion_on & 8u) != 0u;
        float z_psp = (rev_z ? (1.0 - gl_FragCoord.z) : gl_FragCoord.z) * 65535.0;
        if (z_psp < p.fog_and_zmin.w || z_psp > p.zmax_pad.x + 0.5) discard;
    }

    // Sample MHFU's original water texture & vertex color so we RESPECT each map's exact palette & art style!
    vec4 orig_c = v_color;
    if (kSpecTextured != 0u && ((p.tex_func_bits & 0x40u) != 0u)) {
        vec4 t_orig = texture(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]), v_uv, p.jitter_and_lod.z);
        uint func = p.tex_func_bits & 7u;
        bool rgba = (p.tex_func_bits & 8u) != 0u;
        if (func == 0u) { orig_c.rgb *= t_orig.rgb; if (rgba) orig_c.a *= t_orig.a; }
        else if (func == 1u) { orig_c.rgb = rgba ? mix(orig_c.rgb, t_orig.rgb, t_orig.a) : t_orig.rgb; }
        else if (func == 2u) { orig_c.rgb = mix(orig_c.rgb, p.env_and_flags.rgb, t_orig.rgb); if (rgba) orig_c.a *= t_orig.a; }
        else if (func == 3u) { orig_c.rgb = t_orig.rgb; if (rgba) orig_c.a = t_orig.a; }
        else { orig_c.rgb += t_orig.rgb; if (rgba) orig_c.a *= t_orig.a; }
        if ((p.tex_func_bits & 16u) != 0u) orig_c.rgb *= 2.0;
    }
    bool alpha_passed = true;
    if (kSpecAlphaTest != 0u) {
        uint af = p.alpha_bits & 7u;
        if (af != 1u) {
            uint mask = (p.alpha_bits >> 16u) & 0xFFu;
            uint ref = ((p.alpha_bits >> 8u) & 0xFFu) & mask;
            uint a = uint(clamp(orig_c.a, 0.0, 1.0) * 255.0 + 0.5) & mask;
            alpha_passed = alpha_compare(af, a, ref);
        }
    }
    if (!cutout_puddle && !alpha_passed) discard;
    if (cutout_puddle && alpha_passed && orig_c.a >= 0.35) {
        // Solid rock crust around the alpha-cutout puddle hole: render 100% identically to standard ge_draw.frag.
        vec3 rock_srgb = clamp(orig_c.rgb + v_spec, vec3(0.0), vec3(1.0));
        if ((p.tex_func_bits & 0x80u) != 0u) {
            float f = clamp(v_fog, 0.0, 1.0);
            if (p.jitter_and_lod.w > 0.5) f = smoothstep(0.0, 0.08, f);
            rock_srgb = mix(p.fog_and_zmin.rgb, rock_srgb, f);
        }
        float ra = clamp(orig_c.a, 0.0, 1.0);
        o_color = vec4(rock_srgb, ra);
        o_color.rgb = audit_color(o_color.rgb, p.material.w);
        uint ra4 = uint(ra * 15.0 + 0.5);
        // Default rock material reserves opacity code 14 for skinned meshes.
        o_mat_id = ((ra4 == 14u ? 13u : ra4) << 4u);
        return;
    }
    // Poison water (the Swamp's toxic marsh, MaterialClass::PoisonWater): a thick, opaque liquid, not clear water.
    // Murky liquids hide what lies under them and move sluggishly; this one mirrors nothing and is opaque. The
    // composite hangs a purple haze over it (lighting_composite.comp, 4c).
    float poison = (p.material.z & 4u) != 0u ? 1.0 : 0.0;
    float hole_mask = cutout_puddle ? (1.0 - smoothstep(0.08, 0.35, clamp(orig_c.a, 0.0, 1.0))) : 1.0;
    float shore_alpha = cutout_puddle ? 1.0 : clamp(orig_c.a, 0.0, 1.0);
    orig_c.rgb += v_spec;
    vec3 orig_lin = cutout_puddle ? vec3(0.0) : srgb_to_linear(clamp(orig_c.rgb, vec3(0.0), vec3(1.0)));

    WaterFrameBuf wf_buf = WaterFrameBuf(p.material.xy);
    WaterFrameParams wf = wf_buf.wf;

    ivec2 ip = ivec2(gl_FragCoord.xy);
    vec2 vp_size = max(wf.vz_and_size.zw, vec2(1.0));
    vec2 uv = clamp((vec2(ip) + 0.5) / vp_size, vec2(0.001), vec2(0.999));

    uint bg_col_slot = wf.slots.x;
    uint bg_dep_slot = wf.slots.y;
    ivec2 bg_sz = textureSize(u_textures[bg_col_slot], 0);
    vec2 bg_vp = max(floor(vp_size * 0.5), vec2(1.0));
    ivec2 bg_max = max(min(ivec2(bg_vp), bg_sz) - ivec2(1), ivec2(0));
    float z_water = linear_eye_z(wf, gl_FragCoord.z);
    vec2 ndc = uv * 2.0 - 1.0;
    vec3 P = vec3(ndc.x * z_water * wf.proj_info.x, ndc.y * z_water * wf.proj_info.y, -z_water);
    vec3 V = normalize(-P);
    vec3 U = normalize(wf.world_up_view.xyz);
    if (cutout_puddle) {
        // Only treat horizontal floor cutouts as reflective puddles; discard steep rock/cliff cutouts normally.
        vec3 n_flat = cross(dFdx(P), dFdy(P));
        float nlen = length(n_flat);
        if (nlen < 1e-6 || abs(dot(n_flat / nlen, U)) < 0.55) discard;
    }
    float t = wf.sky_zenith.w;
    float max_fresnel = wf.sky_horizon.w;
    float wave_chop = wf.deep_col.w * (shallow ? 0.20 : 0.35) * mix(1.0, 0.30, poison); // viscous: slow, low waves

    // 1. Area-space world position & smooth glassy analytic wave normal + analytic actor wake ripples.
    vec2 wxz = P.xz;
    bool has_world = (wf.world_up_view.w > 0.5);
    if (has_world) {
        vec3 P_psp = vec3(P.x, -P.y, P.z);
        vec3 P_world = (wf.inv_view * vec4(P_psp, 1.0)).xyz;
        wxz = P_world.xz;
    }

    float dist_fade = 1.0 - smoothstep(1000.0, 4800.0, z_water);
    float close_fade = 1.0 - smoothstep(500.0, 1600.0, z_water);
    vec2 slope = eval_analytic_wave_slope(wxz, t, wave_chop * mix(0.45, 1.0, dist_fade), close_fade);

    // Expanding concentric footstep/wading ripple rings around hunter & large monsters (world-locked, 120 Hz).
    float ripple_crest = 0.0;
    uint rcnt = min(wf.ripple_count, 24u);
    if (has_world && rcnt > 0u) {
        for (uint i = 0u; i < rcnt; ++i) {
            vec4 rp = wf.ripples[i];
            float age = rp.z;
            if (age < 0.0 || age > 2.2) continue;
            vec2 dv = wxz - rp.xy;
            float d2 = dot(dv, dv);
            float max_r = rp.w + age * 155.0;
            if (d2 > max_r * max_r || d2 < 2.0) continue;
            float dist = sqrt(d2);
            float front = age * 115.0 + 14.0;
            float env = exp(-abs(dist - front) * 0.052) * exp(-age * 1.15) *
                        (1.0 - smoothstep(max_r * 0.55, max_r, dist));
            float phase = (dist - front) * 0.34;
            float dhd = cos(phase) * env * 0.14;
            slope += (dv / dist) * dhd;
            // Crisp, glassy expanding ring highlight that doesn't wash out the reflection underneath.
            float sp = max(sin(phase), 0.0);
            float crest = (sp * sp) * env;
            ripple_crest += crest;
        }
        slope = clamp(slope, vec2(-0.24), vec2(0.24));
        ripple_crest = clamp(ripple_crest, 0.0, 1.0) * close_fade * mix(1.0, 0.45, poison);
    }

    // Procedural raindrop impact rings on water & puddles when raining (world-locked, 120 Hz).
    if (has_world && wf.rain_intensity > 0.01 && z_water < 4800.0) {
        float rain_fade = (1.0 - smoothstep(2400.0, 4800.0, z_water)) * wf.rain_intensity;
        float close_rain = 1.0 - smoothstep(1000.0, 2200.0, z_water);
        float rain_crest = 0.0;
        vec2 rain_slope = eval_rain_ripples(wxz, t, rain_fade, close_rain, rain_crest);
        slope = clamp(slope + rain_slope, vec2(-0.32), vec2(0.32));
        ripple_crest = clamp(ripple_crest + rain_crest, 0.0, 1.25);
    }

    vec3 N_water = U;
    if (has_world) {
        vec3 Nw = normalize(vec3(-slope.x, 1.0, -slope.y));
        vec3 Np = normalize(transpose(mat3(wf.inv_view)) * Nw);
        N_water = normalize(vec3(Np.x, -Np.y, Np.z));
        if (dot(N_water, U) < 0.0) N_water = U;
    } else {
        vec3 ref_axis = (abs(U.z) > 0.96) ? vec3(1.0, 0.0, 0.0) : vec3(0.0, 0.0, 1.0);
        vec3 T = normalize(cross(U, ref_axis));
        vec3 B = normalize(cross(T, U));
        N_water = normalize(U - T * slope.x - B * slope.y);
    }

    // Trace against the scene snapshot, including later geometry where replay is available.
    // Compare the sampled geometry against the unperturbed water plane as well as
    // the ray depth. The lakebed and submerged parts of actors cannot reflect.
    // Third-person readable Fresnel curve: keeps reflections of the hunter, monsters, piers, trees, and mountains
    // crisp and immediately recognizable at normal third-person gameplay camera angles while preserving MHFU's water palette.
    float ndotv = clamp(dot(N_water, V), 0.0, 1.0);
    float fresnel = mix(0.55, max(max_fresnel * 1.65, 0.82), pow(1.0 - ndotv, 1.7));
    vec3 ssr_col = orig_lin;
    float ssr_conf = 0.0;
    float trace_conf = 0.0;
    vec3 refl_ray = reflect(-V, normalize(mix(U, N_water, 0.12)));

    // Sample planar mirror first (1 depth + 1 color fetch): when planar_conf == 1.0 on opaque water
    // (shore_alpha >= 0.999), the planar result completely overwrites SSR and trace_conf does not affect
    // out_alpha, so we can skip the entire 32+5 step SSR raymarch with zero visual difference.
    bool planar_hit = false;
    vec3 planar_col = vec3(0.0);
    float planar_conf = 0.0;
    MirrorBuf mirror = MirrorBuf(wf.planar_mirror);
    if (poison < 0.5 && wf.planar.z != 0u && !cutout_puddle && mirror.depth.z > 0.5 &&
        abs(dot(mirror.plane.xyz, P) - mirror.plane.w) < 60.0) {
        vec2 puv_active = clamp(uv + (N_water.xy - U.xy) * 0.05, vec2(0.001), vec2(0.999));
        vec2 planar_alloc = vec2(max(textureSize(u_textures[wf.planar.x], 0), ivec2(1)));
        vec2 puv = clamp(puv_active * bg_vp, vec2(0.5), max(bg_vp - vec2(0.5), vec2(0.5))) / planar_alloc;
        float pd = textureLod(sampler2D(u_textures[wf.planar.y], u_samplers[wf.slots.w]), puv, 0.0).r;
        if (!depth_is_sky_eps(pd, wf.vz_and_size, 0.00002)) {
            planar_hit = true;
            planar_col = srgb_to_linear(
                textureLod(sampler2D(u_textures[wf.planar.x], u_samplers[wf.slots.w]), puv, 0.0).rgb);
            // Weaker looking down, where water shows what lies under it more than what it reflects.
            planar_conf = (1.0 - smoothstep(12000.0, 18000.0, z_water)) *
                          mix(0.35, 1.0, smoothstep(0.85, 0.45, ndotv));
        }
    }

    bool skip_ssr = planar_hit && planar_conf >= 0.999 && shore_alpha >= 0.999;
    if (!skip_ssr && poison < 0.5 && z_water < 18000.0) {
        vec2 inv_proj = wf.proj_info.xy;
        vec3 ray = refl_ray;
        // Hoist linear_eye_z constants once outside the 32+5 raymarch loop (works for Forward-Z and Reversed-Z).
        float inv_vz = 1.0 / max(abs(wf.vz_and_size.x), 1e-3);
        bool rev_z = depth_is_reversed(wf.vz_and_size);
        float z_kA = rev_z ? (-65535.0 * inv_vz) : (65535.0 * inv_vz);
        float z_kB = rev_z ? (wf.proj_info.z + (65535.0 - wf.vz_and_size.y) * inv_vz)
                           : (wf.proj_info.z - wf.vz_and_size.y * inv_vz);
        float z_p14 = wf.proj_info.w;
        // 2-stage raymarch (32 steps total):
        //   steps 0..17: fine near/mid-field precision (hunter, thin monsters like Ioprey, piers, boats, lily pads)
        //   steps 18..31: exponential horizon reach (distant trees, hills, cliffs, snowy mountains up to 200m+)
        float step_len = max(4.0, z_water * 0.007);
        float prev_t = 0.0;
        float ray_t = step_len * (0.78 + 0.22 * ign(gl_FragCoord.xy));
        if (dot(ray, U) > -0.02) {
            if (dot(ray, U) < 0.01) ray = normalize(ray + U * (0.01 - dot(ray, U)));
            for (int i = 0; i < 32; ++i) {
                vec3 q = P + ray * ray_t;
                float eye_z = -q.z;
                if (eye_z <= 12.0 || eye_z > 19500.0) break;
                vec2 sample_uv = (q.xy / (eye_z * inv_proj)) * 0.5 + 0.5;
                if (any(lessThan(sample_uv, vec2(0.002))) ||
                    any(greaterThan(sample_uv, vec2(0.998)))) break;
                ivec2 sample_ip = clamp(ivec2(sample_uv * bg_vp), ivec2(0), bg_max);
                float sample_d = texelFetch(u_textures[bg_dep_slot], sample_ip, 0).r;
                if (!depth_is_sky_eps(sample_d, wf.vz_and_size, 0.00002)) {
                    float denom = sample_d * z_kA + z_kB;
                    if (abs(denom) < 1e-7) denom = (denom >= 0.0 ? 1e-7 : -1e-7);
                    float scene_z = clamp(abs(z_p14 / denom), 0.1, 20000.0);
                    float delta = eye_z - scene_z;
                    float coarse_tol = max(32.0, step_len * 2.5);
                    if (delta > 0.0 && delta < coarse_tol) {
                        float lo = prev_t;
                        float hi = ray_t;
                        float best_delta = delta;
                        float best_eye_z = eye_z;
                        for (int j = 0; j < 5; ++j) {
                            float mid = (lo + hi) * 0.5;
                            vec3 qmid = P + ray * mid;
                            float mid_z = -qmid.z;
                            vec2 mid_uv = (qmid.xy / (mid_z * inv_proj)) * 0.5 + 0.5;
                            ivec2 mid_ip = clamp(ivec2(mid_uv * bg_vp), ivec2(0), bg_max);
                            float mid_d = texelFetch(u_textures[bg_dep_slot], mid_ip, 0).r;
                            bool mid_hit = false;
                            float mid_scene_z = 1e9;
                            float mid_delta = -1.0;
                            if (!depth_is_sky_eps(mid_d, wf.vz_and_size, 0.00002)) {
                                float md = mid_d * z_kA + z_kB;
                                if (abs(md) < 1e-7) md = (md >= 0.0 ? 1e-7 : -1e-7);
                                mid_scene_z = clamp(abs(z_p14 / md), 0.1, 20000.0);
                                mid_delta = mid_z - mid_scene_z;
                                mid_hit = (mid_delta > 0.0 && mid_delta < coarse_tol);
                            }
                            if (mid_hit) {
                                hi = mid;
                                sample_uv = mid_uv;
                                sample_ip = mid_ip;
                                scene_z = mid_scene_z;
                                best_delta = mid_delta;
                                best_eye_z = mid_z;
                            } else {
                                lo = mid;
                            }
                        }
                        // After 5 binary-search steps (hi - lo = step_len / 32), true surface hits converge
                        // to a tiny residual depth error, whereas rays passing behind a foreground silhouette
                        // (monster/character bottom edge or puddle rock rim) stay stuck at a large depth cliff.
                        // Rejecting non-converged silhouette hits eliminates vertical curtain/filament streaks.
                        float post_tol = max(6.0, min(step_len * 0.45, 18.0 + best_eye_z * 0.010));
                        vec2 sample_ndc = ((vec2(sample_ip) + 0.5) / bg_vp) * 2.0 - 1.0;
                        vec3 scene_p = vec3(sample_ndc * inv_proj * scene_z, -scene_z);
                        float above_water = dot(scene_p - P, U);
                        if (above_water > 0.0 && best_delta < post_tol) {
                            vec2 edge = smoothstep(vec2(0.0), vec2(0.05), sample_uv) *
                                        (1.0 - smoothstep(vec2(0.95), vec2(1.0), sample_uv));
                            float min_h = cutout_puddle ? 8.0 : 2.0;
                            ssr_conf = edge.x * edge.y * (1.0 - smoothstep(12000.0, 18000.0, z_water)) *
                                       smoothstep(0.0, min_h, above_water) *
                                       (1.0 - smoothstep(post_tol * 0.55, post_tol, best_delta));
                            vec2 bg_uv = clamp(sample_uv * bg_vp, vec2(0.5), bg_vp - vec2(0.5)) /
                                         vec2(max(bg_sz, ivec2(1)));
                            ssr_col = srgb_to_linear(textureLod(sampler2D(u_textures[bg_col_slot], u_samplers[wf.slots.w]), bg_uv, 0.0).rgb);
                            break;
                        }
                    }
                }
                prev_t = ray_t;
                ray_t += step_len;
                step_len *= (i < 18) ? 1.12 : 1.35;
            }
        }
    }

    trace_conf = ssr_conf;
    if (planar_hit) {
        ssr_col = mix(ssr_col, planar_col, planar_conf);
        ssr_conf = max(ssr_conf, planar_conf);
    }

    // Sky fallback for open water: the reflected ray's elevation picks between the area's horizon and zenith tint.
    float sky_conf = 0.0, sky_strength = 0.0;
    vec3 sky_lin = wf.sky_horizon.rgb;
    if (!cutout_puddle) {
        float elevation = dot(refl_ray, U);
        sky_lin = mix(wf.sky_horizon.rgb, wf.sky_zenith.rgb, smoothstep(0.0, 0.7, elevation));
        // Physical (Schlick, water F0 = 0.02) strength: the sky shows on distant, grazing water and barely below
        // the camera, where the game's own water colour stays.
        float f1 = 1.0 - ndotv;
        float f2 = f1 * f1;
        float sky_fresnel = 0.02 + 0.98 * (f2 * f2 * f1);
        sky_strength = kSkyReflection * sky_fresnel * smoothstep(-0.05, 0.05, elevation);
        sky_conf = (1.0 - ssr_conf) * sky_strength;
    }
    vec3 reflected = (ssr_col * fresnel * ssr_conf + sky_lin * sky_conf) / max(fresnel * ssr_conf + sky_conf, 1e-4);
    float reflection_weight = clamp(fresnel * ssr_conf + sky_conf, 0.0, 0.82);
    float coverage_weight = clamp(fresnel * trace_conf + (1.0 - trace_conf) * sky_strength, 0.0, 0.82);
    reflection_weight *= 1.0 - poison; // a thick liquid mirrors nothing
    coverage_weight *= 1.0 - poison;

    if (cutout_puddle) {
        // Inside an alpha-cutout puddle hole: blend dynamic SSR reflections (hunter, monsters, pillars) + 3D ripples
        // cleanly OVER the underlying static planar reflection; discard misses so the underlying mirror stays untouched!
        if (reflection_weight <= 0.005 && ripple_crest <= 0.008) discard;
        vec3 puddle_lin = ssr_col;
        if (ripple_crest > 0.008) {
            vec3 ring_col = mix(vec3(0.32, 0.36, 0.39), wf.sky_horizon.rgb * 0.90, 0.40);
            puddle_lin = mix(puddle_lin, ring_col * 1.4, clamp(ripple_crest * 0.85, 0.0, 1.0));
        }
        vec3 puddle_srgb = linear_to_srgb(clamp(puddle_lin, vec3(0.0), vec3(1.0)));
        if ((p.tex_func_bits & 0x80u) != 0u) {
            float f = clamp(v_fog, 0.0, 1.0);
            if (p.jitter_and_lod.w > 0.5) f = smoothstep(0.0, 0.08, f);
            puddle_srgb = mix(p.fog_and_zmin.rgb, puddle_srgb, f);
        }
        float puddle_a = clamp(reflection_weight * 1.25 + ripple_crest * 0.75, 0.0, 0.88) * hole_mask;
        o_color = vec4(puddle_srgb, puddle_a);
        o_color.rgb = audit_color(o_color.rgb, p.material.w);
        uint pa4 = uint(puddle_a * 15.0 + 0.5);
        o_mat_id = (2u) | (pa4 << 4u);
        return;
    }

    // Night / stormy rain mood: mute bright daytime tropical turquoise into stormy slate-grey / muddy coastal tones.
    vec3 base_water_lin = orig_lin;
    if (poison > 0.0 && kSpecTextured != 0u && ((p.tex_func_bits & 0x40u) != 0u) && (p.tex_func_bits & 7u) == 0u) {
        // The game paints a pale riverbed under its poison, as for clear water: a thick liquid shows none of it.
        // Pull each texel toward the pool's local average colour (a wide 5-tap blur of the same texture) and let
        // the body absorb a little more light.
        vec2 du = vec2(0.09, 0.0), dv = vec2(0.0, 0.09);
        uint ts = p.tex_idx, ss = p.sampler_idx;
        vec3 avg = (texture(sampler2D(u_textures[ts], u_samplers[ss]), v_uv).rgb +
                    texture(sampler2D(u_textures[ts], u_samplers[ss]), v_uv + du).rgb +
                    texture(sampler2D(u_textures[ts], u_samplers[ss]), v_uv - du).rgb +
                    texture(sampler2D(u_textures[ts], u_samplers[ss]), v_uv + dv).rgb +
                    texture(sampler2D(u_textures[ts], u_samplers[ss]), v_uv - dv).rgb) * 0.2;
        vec3 body = avg * v_color.rgb * (((p.tex_func_bits & 16u) != 0u) ? 2.0 : 1.0);
        vec3 body_lin = srgb_to_linear(clamp(body + v_spec, vec3(0.0), vec3(1.0)));
        base_water_lin = mix(base_water_lin, body_lin, 0.70) * 0.85;
    }
    if (wf.storm_night_mood > 0.01) {
        float wluma = dot(base_water_lin, vec3(0.2126, 0.7152, 0.0722));
        vec3 stormy = vec3(wluma) * vec3(0.68, 0.72, 0.71);
        float mood = wf.storm_night_mood * (1.0 - poison); // poison keeps its own colour
        base_water_lin = mix(base_water_lin, stormy, mood * 0.92);
        base_water_lin *= mix(1.0, 0.76, mood);
    }
    vec3 water_lin = mix(base_water_lin, reflected, reflection_weight);
    // Crisp, glassy expanding footstep & raindrop ripple ring highlight (SDR-safe, readable even in dark night rain).
    if (ripple_crest > 0.008) {
        vec3 ring_col = mix(vec3(0.42, 0.46, 0.50), wf.sky_horizon.rgb * 1.10, 0.35);
        water_lin += ring_col * (ripple_crest * 0.42);
    }
    vec3 out_srgb = (reflection_weight > 0.0 || ripple_crest > 0.008 || wf.storm_night_mood > 0.01 || poison > 0.0)
                        ? linear_to_srgb(clamp(water_lin, vec3(0.0), vec3(1.0)))
                        : orig_c.rgb;
    if ((p.tex_func_bits & 0x80u) != 0u) {
        float f = clamp(v_fog, 0.0, 1.0);
        if (p.jitter_and_lod.w > 0.5) {
            f = smoothstep(0.0, 0.08, f);
        }
        out_srgb = mix(p.fog_and_zmin.rgb, out_srgb, f);
    }

    // Smooth shoreline feathering via MHFU's vertex alpha: 0 at dry sand -> 1 across the water body.
    // On translucent puddles (shore_alpha ~0.3-0.6), Fresnel surface reflection & ripple crests sit on top of the
    // air-water interface, so boost alpha smoothly without ever creating a hard quad edge at dry shorelines.
    // In stormy/night weather (e.g. Jungle Night ocean where va <= 0.53 exposes a bright tropical turquoise seabed),
    // increase water turbidity smoothly across the water body so the murky stormy ocean covers the bright seabed!
    float water_presence = smoothstep(0.06, 0.30, shore_alpha);
    float out_alpha = mix(shore_alpha, 1.0, clamp(coverage_weight * 0.85 + ripple_crest * 0.65, 0.0, 1.0) * water_presence);
    // Opaque: nothing shows through, but the game's soft shoreline fade is kept.
    out_alpha = mix(out_alpha, smoothstep(0.02, 0.20, shore_alpha), poison);
    if (wf.storm_night_mood > 0.01 && poison == 0.0) {
        out_alpha = mix(out_alpha, 0.94, wf.storm_night_mood * 0.85 * water_presence);
    }
    o_color = vec4(clamp(out_srgb, vec3(0.0), vec3(1.0)), out_alpha);
    o_color.rgb = audit_color(o_color.rgb, p.material.w);

    uint a4 = uint(clamp(out_alpha, 0.0, 1.0) * 15.0 + 0.5);
    // Poison marks itself as MaterialClass::PoisonWater (15) for the composite's haze over the pool.
    o_mat_id = (poison > 0.0 ? 15u : (mat_id & 0xFu)) | (a4 << 4u);
}
