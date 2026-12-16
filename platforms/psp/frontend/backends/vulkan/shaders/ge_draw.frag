#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_GOOGLE_include_directive : require
#include "material_audit.glsl"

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
    uvec4 pbr_slots;     // x = _n normal, y = _r rough/metal, z = _e emissive, w = 0
    vec4 sun_dir_view;   // xyz = view-space sun dir (+Y up), w = outdoor (1 or 0)
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer DrawParamsBuf {
    DrawParams items[];
};

layout(push_constant) uniform DrawPush {
    DrawParamsBuf params;
    uint draw_idx;
    uint motion_on;
} pc;

// Specialization constants eliminate divergent branches and keep Early-Z/Hi-Z enabled for opaque draws.
layout(constant_id = 0) const uint kSpecClear = 0u;
layout(constant_id = 1) const uint kSpecTextured = 1u;
layout(constant_id = 2) const uint kSpecAlphaTest = 1u;
layout(constant_id = 3) const uint kSpecZRange = 0u;
layout(constant_id = 4) const uint kSpecHdr = 0u;
layout(constant_id = 5) const uint kSpecProcMat = 0u;

layout(location = 0) in vec2 v_uv;
layout(location = 1) in vec4 v_color;
layout(location = 2) in vec3 v_spec;
layout(location = 3) in float v_fog;
layout(location = 4) in vec3 v_normal;
layout(location = 5) in float v_has_normal;
layout(location = 6) in vec3 v_obj_motion;
layout(location = 7) flat in uint v_draw_idx;

layout(location = 0) out vec4 o_color;
layout(location = 1) out uint o_mat_id;
// Native FSR pass only: eye-space object motion, masked to the draws that write o_mat_id.
layout(location = 2) out vec4 o_obj_motion;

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

// Step 4 procedural Fire & Lava helpers (fast value noise, 2-octave FBM, Voronoi crust cracks, Planckian blackbody).
vec2 hash22_mat(vec2 p) {
    vec3 p3 = fract(vec3(p.xyx) * vec3(0.1031, 0.1030, 0.0973));
    p3 += dot(p3, p3.yzx + 33.33);
    return fract((p3.xx + p3.yz) * p3.zy);
}

float vnoise2(vec2 p) {
    vec2 i = floor(p);
    vec2 f = fract(p);
    vec2 u = f * f * (3.0 - 2.0 * f);
    float a = hash22_mat(i).x;
    float b = hash22_mat(i + vec2(1.0, 0.0)).x;
    float c = hash22_mat(i + vec2(0.0, 1.0)).x;
    float d = hash22_mat(i + vec2(1.0, 1.0)).x;
    return mix(mix(a, b, u.x), mix(c, d, u.x), u.y);
}

float fbm2(vec2 p) {
    return 0.65 * vnoise2(p) + 0.35 * vnoise2(p * 2.03 + vec2(17.1, 31.7));
}

// Fast 3x3 cellular edge-distance approximation (f2 - f1) for glowing lava crust cracks.
float voronoi_crack_dist(vec2 x, float t) {
    vec2 n = floor(x);
    vec2 f = fract(x);
    float d1 = 8.0;
    float d2 = 8.0;
    for (int j = -1; j <= 1; ++j) {
        for (int i = -1; i <= 1; ++i) {
            vec2 g = vec2(float(i), float(j));
            vec2 o = hash22_mat(n + g);
            if (t != 0.0) o = 0.5 + 0.42 * sin(t * 0.45 + 6.2831853 * o);
            vec2 r = g + o - f;
            float d = dot(r, r);
            if (d < d1) {
                d2 = d1;
                d1 = d;
            } else if (d < d2) {
                d2 = d;
            }
        }
    }
    return sqrt(d2) - sqrt(d1);
}

// Planckian-inspired blackbody thermal ramp: dark crimson -> molten orange -> bright gold -> white-hot HDR core.
vec3 blackbody_hdr(float heat, bool is_hdr) {
    float h = clamp(heat, 0.0, 1.6);
    vec3 col;
    col.r = smoothstep(0.05, 0.42, h);
    col.g = smoothstep(0.28, 0.88, h);
    col.b = smoothstep(0.72, 1.35, h);
    float boost = is_hdr ? mix(0.65, 2.65, smoothstep(0.25, 1.35, h))
                         : mix(0.65, 1.15, smoothstep(0.25, 1.25, h));
    return col * boost;
}

void main() {
    o_obj_motion = vec4(v_obj_motion, 0.0);
    vec4 c = v_color;
    bool skinned = false;
    uint mat_id = 0u;
    if (kSpecClear == 0u) {
        DrawParams p = pc.params.items[v_draw_idx];
        skinned = (p.tex_func_bits & 2048u) != 0u;
        mat_id = p.pbr_slots.w & 0xFFu;
        uint bits = p.tex_func_bits;
        if (kSpecTextured != 0u && ((bits & 0x400u) != 0u)) {
            // Keep a wider sharp region for off-centre monsters.
            vec2 dc = v_uv - vec2(0.5, 0.48);
            float coc = smoothstep(0.36, 0.68, length(dc)) * 0.0024;
            vec4 t = texture(sampler2D(u_textures[p.tex_idx],
                                       u_samplers[p.sampler_idx]), v_uv);
            if (coc > 0.0003) {
                vec4 b = t * 0.28;
                const vec2 kRing[8] = vec2[8](
                    vec2( 1.0,  0.0), vec2(-1.0,  0.0), vec2( 0.0,  1.0), vec2( 0.0, -1.0),
                    vec2( 0.707,  0.707), vec2(-0.707,  0.707), vec2( 0.707, -0.707), vec2(-0.707, -0.707)
                );
                for (int i = 0; i < 8; ++i) {
                    vec2 suv = clamp(v_uv + kRing[i] * vec2(coc, coc * 1.77), vec2(0.001), vec2(0.999));
                    b += textureLod(sampler2D(u_textures[p.tex_idx],
                                              u_samplers[p.sampler_idx]), suv, 0.0) * 0.09;
                }
                t = b;
            }
            uint func = bits & 7u;
            bool rgba = (bits & 8u) != 0u;
            if (func == 0u) { c.rgb *= t.rgb; if (rgba) c.a *= t.a; }
            else if (func == 1u) { c.rgb = rgba ? mix(c.rgb, t.rgb, t.a) : t.rgb; }
            else if (func == 2u) { c.rgb = mix(c.rgb, p.env_and_flags.rgb, t.rgb); if (rgba) c.a *= t.a; }
            else if (func == 3u) { c.rgb = t.rgb; if (rgba) c.a = t.a; }
            else { c.rgb += t.rgb; if (rgba) c.a *= t.a; }
            if ((bits & 16u) != 0u) c.rgb *= 2.0;
        } else if (kSpecTextured != 0u && ((bits & 0x40u) != 0u)) {
            vec4 t = texture(sampler2D(u_textures[p.tex_idx],
                                       u_samplers[p.sampler_idx]), v_uv, p.jitter_and_lod.z);
            uint func = bits & 7u;
            bool rgba = (bits & 8u) != 0u;
            if (func == 0u) { c.rgb *= t.rgb; if (rgba) c.a *= t.a; }
            else if (func == 1u) { c.rgb = rgba ? mix(c.rgb, t.rgb, t.a) : t.rgb; }
            else if (func == 2u) { c.rgb = mix(c.rgb, p.env_and_flags.rgb, t.rgb); if (rgba) c.a *= t.a; }
            else if (func == 3u) { c.rgb = t.rgb; if (rgba) c.a = t.a; }
            else { c.rgb += t.rgb; if (rgba) c.a *= t.a; }
            if ((bits & 16u) != 0u) c.rgb *= 2.0;
        }
        if (kSpecHdr != 0u) {
            c.rgb = max(c.rgb + v_spec, vec3(0.0));
        } else {
            c.rgb = min(c.rgb + v_spec, vec3(1.0));
        }
        // Optional Moddable PBR Material Packs (_n normal, _r roughness/metallic, _e emissive):
        // Uniform-branched to 0.00ms cost when absent on standard PPSSPP/original PSP textures!
        if (kSpecTextured != 0u && ((p.pbr_slots.x | p.pbr_slots.y | p.pbr_slots.z) != 0u)) {
            vec3 N = (v_has_normal > 0.5) ? normalize(v_normal) : vec3(0.0, 0.0, 1.0);
            vec3 L = normalize(p.sun_dir_view.xyz);
            vec3 V = vec3(0.0, 0.0, 1.0);
            float base_ndotl = clamp(dot(N, L), 0.0, 1.0);

            if (p.pbr_slots.x != 0u) {
                vec3 tn = texture(sampler2D(u_textures[p.pbr_slots.x],
                                            u_samplers[p.sampler_idx]), v_uv, p.jitter_and_lod.z).xyz * 2.0 - 1.0;
                // Screen-space cotangent frame (requires zero PSP vertex tangents).
                vec3 dp1 = dFdx(vec3(gl_FragCoord.xy, gl_FragCoord.z * 65535.0));
                vec3 dp2 = dFdy(vec3(gl_FragCoord.xy, gl_FragCoord.z * 65535.0));
                vec2 duv1 = dFdx(v_uv);
                vec2 duv2 = dFdy(v_uv);
                vec3 dp2perp = cross(dp2, N);
                vec3 dp1perp = cross(N, dp1);
                vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
                vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
                float invmax = inversesqrt(max(dot(T, T), dot(B, B)) + 1e-8);
                N = normalize(T * (tn.x * invmax) + B * (tn.y * invmax) + N * max(tn.z, 0.05));
                float pbr_ndotl = clamp(dot(N, L), 0.0, 1.0);
                // Modulate diffuse relief cleanly relative to the base vertex normal.
                float relief = clamp((pbr_ndotl + 0.35) / (base_ndotl + 0.35), 0.65, 1.35);
                c.rgb *= mix(1.0, relief, 0.72);
            }

            if (p.pbr_slots.y != 0u) {
                vec4 rm = texture(sampler2D(u_textures[p.pbr_slots.y],
                                            u_samplers[p.sampler_idx]), v_uv, p.jitter_and_lod.z);
                float rough = clamp(rm.g, 0.08, 1.0);
                // Support both glTF ORM (G=rough, B=metal) and grayscale roughness maps (R==G==B -> metal=0).
                float is_gray = step(abs(rm.r - rm.g) + abs(rm.g - rm.b), 0.015);
                float metal = mix(clamp(rm.b, 0.0, 1.0), 0.0, is_gray);
                vec3 hv = L + V;
                vec3 H = dot(hv, hv) > 1e-6 ? normalize(hv) : N;
                float ndotl = clamp(dot(N, L), 0.0, 1.0);
                float ndotv = max(dot(N, V), 0.02);
                float ndoth = clamp(dot(N, H), 0.0, 1.0);
                float vdoth = clamp(dot(V, H), 0.0, 1.0);
                float a = rough * rough;
                float a2 = a * a;
                float denom = ndoth * ndoth * (a2 - 1.0) + 1.0;
                float D = a2 / (3.14159265 * denom * denom + 1e-5);
                vec3 F0 = mix(vec3(0.04), clamp(c.rgb, vec3(0.02), vec3(1.0)), metal);
                float vf1 = 1.0 - vdoth;
                float vf2 = vf1 * vf1;
                vec3 F = F0 + (vec3(1.0) - F0) * (vf2 * vf2 * vf1);
                float k = (rough + 1.0) * (rough + 1.0) * 0.125;
                float G = (ndotl / (ndotl * (1.0 - k) + k)) * (ndotv / (ndotv * (1.0 - k) + k));
                vec3 spec_brdf = (D * G * F) / max(4.0 * ndotl * ndotv, 0.08);
                float env_scale = mix(0.32, 0.75, p.sun_dir_view.w);
                c.rgb = c.rgb * (1.0 - metal * 0.45) + min(spec_brdf * ndotl * env_scale, vec3(1.35));
            }

            if (p.pbr_slots.z != 0u) {
                vec3 em = texture(sampler2D(u_textures[p.pbr_slots.z],
                                            u_samplers[p.sampler_idx]), v_uv, p.jitter_and_lod.z).rgb;
                c.rgb += em * (kSpecHdr != 0u ? 1.45 : 0.85);
            }
        }
        // Step 4: Forward In-Place Multi-Layer Parallax Glacial Ice (mat_id == 4) — inspired by MHW: Iceborne / GoW.
        // Runs directly in the forward pass on smooth interpolated vertex normals so vertex-alpha floor/wall
        // transitions stay 100% seamless with zero deferred depth-normal faceting or sawtooth artifacts!
        if (kSpecProcMat != 0u && kSpecTextured != 0u && ((p.pbr_slots.w & 0x400u) != 0u) && mat_id == 4u && p.pbr_slots.y == 0u) {
            vec3 N = (v_has_normal > 0.5) ? normalize(v_normal) : vec3(0.0, 0.0, 1.0);
            vec3 V = vec3(0.0, 0.0, 1.0);
            float luma = dot(c.rgb, vec3(0.2126, 0.7152, 0.0722));
            // Keep bright powdery frost/snow dust matte; give bare translucent ice full parallax depth & sheen.
            float bare_ice = (1.0 - smoothstep(0.62, 0.88, luma)) * smoothstep(0.04, 0.18, luma);

            // Screen-space cotangent frame -> refract view ray (IOR_ice = 1.31, eta = 0.763) into UV space.
            vec3 dp1 = dFdx(vec3(gl_FragCoord.xy, gl_FragCoord.z * 65535.0));
            vec3 dp2 = dFdy(vec3(gl_FragCoord.xy, gl_FragCoord.z * 65535.0));
            vec2 duv1 = dFdx(v_uv);
            vec2 duv2 = dFdy(v_uv);
            vec3 dp2perp = cross(dp2, N);
            vec3 dp1perp = cross(N, dp1);
            vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
            vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
            float tb_len2 = max(dot(T, T), dot(B, B));
            vec2 par_uv = vec2(0.0);
            vec3 N_micro = N;
            if (tb_len2 > 1e-8) {
                float invmax = inversesqrt(tb_len2);
                vec3 Tn = T * invmax;
                vec3 Bn = B * invmax;
                vec3 R_in = refract(-V, N, 0.763);
                par_uv = clamp(vec2(dot(R_in, Tn), dot(R_in, Bn)) * 0.075, vec2(-0.055), vec2(0.055));
                // KHD-derived micro-relief normal from hardware luminance derivatives (0 extra texture fetches):
                // makes every hand-painted crack edge and frost ridge catch directional glints.
                float gx = clamp(dFdx(luma) * 3.2, -0.38, 0.38);
                float gy = clamp(dFdy(luma) * 3.2, -0.38, 0.38);
                N_micro = normalize(N - Tn * (gx * 0.58) - Bn * (gy * 0.58));
            }

            // Three refracted virtual depth layers + Voronoi stress veins (skipped on opaque powdery frost where bare_ice == 0).
            if (bare_ice > 0.005) {
                float grad_scale = exp2(p.jitter_and_lod.z);
                vec2 gdx = duv1 * grad_scale;
                vec2 gdy = duv2 * grad_scale;
                vec3 t_d1 = textureGrad(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                        v_uv + par_uv * 0.35, gdx, gdy).rgb * v_color.rgb;
                vec3 t_d2 = textureGrad(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                        v_uv + par_uv * 0.75, gdx, gdy).rgb * v_color.rgb;
                float t_d3r = textureGrad(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                          v_uv + par_uv * 1.16, gdx, gdy).r * v_color.r;
                float t_d3g = textureGrad(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                          v_uv + par_uv * 1.24, gdx, gdy).g * v_color.g;
                float t_d3b = textureGrad(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                          v_uv + par_uv * 1.32, gdx, gdy).b * v_color.b;
                vec3 t_d3 = vec3(t_d3r, t_d3g, t_d3b);
                vec3 interior = t_d1 * vec3(0.66, 0.90, 0.99) * 0.48
                              + t_d2 * vec3(0.36, 0.78, 0.96) * 0.32
                              + t_d3 * vec3(0.14, 0.56, 0.86) * 0.20;

                vec2 warp = vec2(fbm2(v_uv * 2.4 + par_uv * 1.8),
                                 fbm2(v_uv * 2.4 + par_uv * 1.8 + vec2(5.2, 1.3))) - 0.5;
                float patch_m = smoothstep(0.46, 0.78, fbm2(v_uv * 1.5 + par_uv * 2.2));
                float cd1 = voronoi_crack_dist(v_uv * 4.2 + par_uv * 3.5 + warp * 1.65, 0.0);
                float cd2 = voronoi_crack_dist(v_uv * 7.8 + par_uv * 6.5 - warp * 1.35 + vec2(3.7, 8.1), 0.0);
                float crack1 = (1.0 - smoothstep(0.008, 0.055, cd1)) * patch_m;
                float crack2 = (1.0 - smoothstep(0.008, 0.050, cd2)) * patch_m;
                float bubbles = smoothstep(0.78, 0.95, fbm2(v_uv * 24.0 + par_uv * 9.0 + warp * 0.6));
                interior += vec3(0.62, 0.90, 1.00) * (crack1 * 0.09)
                          + vec3(0.28, 0.74, 0.96) * (crack2 * 0.07)
                          + vec3(0.74, 0.93, 1.00) * (bubbles * 0.06);

                c.rgb = mix(c.rgb, interior, bare_ice * 0.42);
            }

            // Dual-lobe OpenPBR/Frostbite glazed ice specular + Schlick dielectric Fresnel (F0 = 0.018):
            // sharp clearcoat glint on bare polished black ice + broad soft frosted sheen on textured ridges.
            vec3 N_fres = normalize(mix(N, N_micro, 0.55));
            float ndotv_m = clamp(dot(N_fres, V), 0.05, 1.0);
            float nf1 = 1.0 - ndotv_m;
            float nf2 = nf1 * nf1;
            float fres = 0.018 + (1.0 - 0.018) * (nf2 * nf2);
            vec3 L_cave1 = normalize(vec3(0.22, 0.86, 0.46));
            vec3 L_cave2 = normalize(vec3(-0.34, 0.70, 0.62));
            vec3 H1 = normalize(L_cave1 + V);
            vec3 H2 = normalize(L_cave2 + V);
            float coat_spec = (pow(clamp(dot(N_micro, H1), 0.0, 1.0), 96.0) * 0.24
                             + pow(clamp(dot(N_micro, H2), 0.0, 1.0), 72.0) * 0.14) * (bare_ice * bare_ice);
            float frost_spec = pow(clamp(dot(N, H1), 0.0, 1.0), 18.0) * (0.04 + 0.07 * bare_ice);

            // Ultra-fine crystalline micro-glints along the frost-to-ice border (view-dependent shimmer, zero noise).
            vec2 gcell = floor(v_uv * 165.0);
            vec2 grnd = hash22_mat(gcell) * 2.0 - 1.0;
            vec3 N_crys = normalize(N_micro + vec3(grnd * 0.42, 0.0));
            float frost_rim = smoothstep(0.28, 0.62, luma) * (1.0 - smoothstep(0.76, 0.94, luma));
            float crys_glint = pow(clamp(dot(N_crys, H1), 0.0, 1.0), 128.0) * frost_rim * 0.22;

            c.rgb += vec3(0.50, 0.79, 0.97) * (fres * (0.14 + 0.28 * bare_ice))
                   + vec3(0.84, 0.95, 1.00) * (coat_spec + crys_glint)
                   + vec3(0.68, 0.88, 0.98) * frost_spec;
        }
        // Step 4: Organic Molten Magma enhancement for Lava (9) — 100% faithful to MHFU's painted lava flow
        // and crust art (zero Voronoi pattern replacement), adding physical temperature depth, slow convective
        // thermal breathing, and rich crimson -> molten orange -> golden-amber incandescence on the texture's
        // own bright streaks.
        if (kSpecProcMat != 0u && kSpecTextured != 0u && ((p.pbr_slots.w & 0x400u) != 0u) && mat_id == 9u) {
            float t_anim = p.env_and_flags.w;
            float orig_molten = smoothstep(0.14, 0.72, c.r - c.b * 0.65);
            // Derive physical heat directly from MHFU's own painted bright/warm veins (high R+G = hottest core).
            float tex_heat = smoothstep(0.18, 0.86, c.r * 0.52 + c.g * 1.20);
            // Slow 2-octave convective flow modulation (never overwrites the painted shape, only breathes within it).
            float flow1 = fbm2(v_uv * 3.6 + vec2(t_anim * 0.035, -t_anim * 0.025));
            float flow2 = fbm2(v_uv * 7.2 - vec2(t_anim * 0.020, t_anim * 0.030));
            float conv = flow1 * 0.65 + flow2 * 0.35;
            float heat = clamp(tex_heat * (0.76 + 0.44 * conv) + (conv - 0.48) * 0.16 * orig_molten, 0.0, 1.0);
            float pulse = 0.94 + 0.08 * sin(t_anim * 1.35 + flow1 * 5.2);

            // Cool basalt-crimson troughs -> deep molten orange -> warm golden-amber core (never flat white).
            vec3 cooled = c.rgb * mix(0.62, 1.02, smoothstep(0.0, 0.42, heat));
            vec3 molten_mid = mix(vec3(1.18, 0.24, 0.03), vec3(1.48, 0.62, 0.10), smoothstep(0.32, 0.78, heat));
            vec3 hot_core = vec3(1.70, 0.96, 0.28);
            vec3 magma = mix(cooled, molten_mid, smoothstep(0.28, 0.72, heat) * 0.72);
            magma = mix(magma, hot_core, smoothstep(0.72, 0.98, heat) * 0.55);
            if (kSpecHdr == 0u) magma = min(magma, vec3(1.12));
            c.rgb = mix(c.rgb, magma * pulse, orig_molten);
        }
        // The footstep splash / water ring occupies one tile in the shared effect atlas:
        // crisp sunlit spray highlight & slightly fuller droplet presence (SDR-safe).
        if ((p.pbr_slots.w & 0x200u) != 0u &&
            all(greaterThanEqual(v_uv, vec2(0.625, 0.125))) &&
            all(lessThan(v_uv, vec2(0.75, 0.25)))) {
            float splash_w = smoothstep(0.06, 0.60, c.a);
            c.rgb += vec3(0.18, 0.21, 0.23) * splash_w;
            c.a = min(1.0, c.a * 1.18);
        }
        if ((bits & 0x80u) != 0u) {
            float f = clamp(v_fog, 0.0, 1.0);
            if (p.jitter_and_lod.w > 0.5) {
                // Replace PSP's flat radial camera-distance fog with our true 3D world-locked froxel fog,
                // keeping only the extreme far clip-plane horizon seam fade (f < 0.08).
                f = smoothstep(0.0, 0.08, f);
            }
            c.rgb = mix(p.fog_and_zmin.rgb, c.rgb, f);
        }
        if (kSpecAlphaTest != 0u) {
            uint af = p.alpha_bits & 7u;
            if (af != 1u) {
                uint mask = (p.alpha_bits >> 16u) & 0xFFu;
                uint ref = ((p.alpha_bits >> 8u) & 0xFFu) & mask;
                uint a = uint(clamp(c.a, 0.0, 1.0) * 255.0 + 0.5) & mask;
                if (!alpha_compare(af, a, ref)) discard;
            }
        }
        bool rev_z = (pc.motion_on & 8u) != 0u;
        if (kSpecZRange != 0u && ((bits & 0x100u) != 0u)) {
            float z = (rev_z ? (1.0 - gl_FragCoord.z) : gl_FragCoord.z) * 65535.0;
            if (z < p.fog_and_zmin.w || z > p.zmax_pad.x + 0.5) discard;
        }
        // Soft 3D Particles: smoothly fade depth-tested non-depth-writing blended billboards
        // (smoke, snow puffs, dust, fireballs, flames) near solid geometry intersections!
        uint soft_depth_slot = bits >> 12u;
        if (soft_depth_slot != 0u && p.zmax_pad.y > 0.0) {
            vec2 dz_frag = vec2(dFdx(gl_FragCoord.z), dFdy(gl_FragCoord.z));
            ivec2 dsize = textureSize(u_textures[soft_depth_slot], 0);
            ivec2 dip = clamp(ivec2(gl_FragCoord.xy), ivec2(0), dsize - ivec2(1));
            float scene_d = texelFetch(u_textures[soft_depth_slot], dip, 0).r;
            bool scene_valid = rev_z ? (scene_d > 0.00008) : (scene_d < 0.99992);
            if (scene_valid && length(dz_frag) < 3e-6) {
                // Camera-facing billboards have near-zero screen-space depth slope (constant Z across the quad);
                // angled floor/wall/cave transition meshes have large depth slope (> 4e-5) and must never be erased!
                // Perspective depth delta scales with distance; scale fade smoothly across view distance.
                float inv_z = max(rev_z ? gl_FragCoord.z : (1.0 - gl_FragCoord.z), 0.002);
                float fade_range = p.zmax_pad.y * inv_z;
                float diff = rev_z ? (gl_FragCoord.z - scene_d) : (scene_d - gl_FragCoord.z);
                float soft_fade = clamp(diff / max(fade_range, 1e-6), 0.0, 1.0);
                soft_fade = soft_fade * soft_fade * (3.0 - 2.0 * soft_fade);
                if ((bits & 0x200u) != 0u) {
                    c.rgb *= soft_fade; // additive (ONE+ONE) fire/sparks
                }
                c.a *= soft_fade;
            }
        }
        c.rgb = audit_color(c.rgb, p.pbr_slots.w);
    }
    if (kSpecHdr != 0u) {
        o_color = vec4(clamp(c.rgb, vec3(0.0), vec3(6.0)), clamp(c.a, 0.0, 1.0));
    } else {
        o_color = clamp(c, 0.0, 1.0);
    }
    // Discard nearly-invisible water fade-out fragments (e.g. ocean quads extending inland over sand with c.a -> 0)
    // so they never overwrite the underlying terrain's MaterialClass in the non-blended R8_UINT MRT!
    // Gated on kSpecAlphaTest so opaque 3D geometry compiles without OpKill (preserving hardware Early-Z / Hi-Z).
    if (kSpecAlphaTest != 0u && (mat_id == 1u || mat_id == 2u) && c.a < 0.05) {
        discard;
    }
    // If an explicit moddable PBR roughness/metallic map (_r) is bound on Snow/Ice/Metal/Wood,
    // clear the procedural MaterialClass nibble so lighting_composite.comp never double-shades modded PBR packs.
    uint out_mat = mat_id;
    if (kSpecClear == 0u && kSpecTextured != 0u && mat_id >= 3u && mat_id <= 6u) {
        if (pc.params.items[pc.draw_idx].pbr_slots.y != 0u) {
            out_mat = 0u;
        }
    }
    // Pack MaterialClass (low 4 bits) + surface opacity (high 4 bits, 0..15) into the single R8_UINT byte
    // so water reflections & ripples fade smoothly along vertex-alpha shorelines with zero hard quad edges!
    uint a4 = uint(clamp(c.a, 0.0, 1.0) * 15.0 + 0.5);
    // Default and metal only need the opaque (15) threshold for rain. Reserve 14 for
    // animated receivers in lighting_composite, leaving actual color alpha and water intact.
    if (out_mat == 0u || out_mat == 5u)
        a4 = skinned ? 14u : (a4 == 14u ? 13u : a4);
    o_mat_id = (out_mat & 0xFu) | (a4 << 4u);
    // Reactive mask for the upscaler (alpha_bits 24..31, set by reactive_bits): how much this surface's look changes
    // without moving (fire, sparks, smoke, water), by its coverage: colour for additive effects, alpha otherwise.
    if (kSpecHdr != 0u && kSpecClear == 0u) {
        uint rb = pc.params.items[pc.draw_idx].alpha_bits >> 24u;
        float cover = (rb & 0x80u) != 0u ? max(max(c.r, c.g), c.b) : c.a;
        o_obj_motion.w = min(float(rb & 0x7Fu) / 127.0 * clamp(cover, 0.0, 1.0), 0.9);
    }
}
