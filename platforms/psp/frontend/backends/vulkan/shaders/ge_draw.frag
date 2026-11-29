#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require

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

layout(location = 0) out vec4 o_color;
layout(location = 1) out uint o_mat_id;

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
            o = 0.5 + 0.42 * sin(t * 0.45 + 6.2831853 * o);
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

// Smooth C2-quintic 3D gradient noise & 3D FBM (Inigo Quilez style) for volumetric raymarched fire.
vec3 hash33_fire(vec3 p) {
    p = fract(p * vec3(0.1031, 0.1030, 0.0973));
    p += dot(p, p.yxz + 33.33);
    return fract((p.xxy + p.yxx) * p.zyx) * 2.0 - 1.0;
}

float gnoise3(vec3 p) {
    vec3 i = floor(p);
    vec3 f = fract(p);
    // C2 quintic interpolation eliminates blocky grid creases in volumetric raymarching.
    vec3 u = f * f * f * (f * (f * 6.0 - 15.0) + 10.0);
    return mix(
        mix(mix(dot(hash33_fire(i + vec3(0.0, 0.0, 0.0)), f - vec3(0.0, 0.0, 0.0)),
                dot(hash33_fire(i + vec3(1.0, 0.0, 0.0)), f - vec3(1.0, 0.0, 0.0)), u.x),
            mix(dot(hash33_fire(i + vec3(0.0, 1.0, 0.0)), f - vec3(0.0, 1.0, 0.0)),
                dot(hash33_fire(i + vec3(1.0, 1.0, 0.0)), f - vec3(1.0, 1.0, 0.0)), u.x), u.y),
        mix(mix(dot(hash33_fire(i + vec3(0.0, 0.0, 1.0)), f - vec3(0.0, 0.0, 1.0)),
                dot(hash33_fire(i + vec3(1.0, 0.0, 1.0)), f - vec3(1.0, 0.0, 1.0)), u.x),
            mix(dot(hash33_fire(i + vec3(0.0, 1.0, 1.0)), f - vec3(0.0, 1.0, 1.0)),
                dot(hash33_fire(i + vec3(1.0, 1.0, 1.0)), f - vec3(1.0, 1.0, 1.0)), u.x), u.y),
        u.z);
}

float fbm3_fire(vec3 p) {
    float v = 0.0;
    float a = 0.52;
    for (int i = 0; i < 3; ++i) {
        v += a * gnoise3(p);
        p = p * 2.07 + vec3(13.1, 7.7, 23.4);
        a *= 0.48;
    }
    return v;
}

// 3D domain-warped buoyant wood-fire density field (multi-tongue licking flames + curling wisps).
float fire_volume_density(vec3 p, float t) {
    // p.y in [0, 1] (0 = coals/base, 1 = flame tip), p.xz in [-1, 1].
    float h = clamp(p.y, 0.0, 1.0);
    // Broad glowing hearth base tapering into lively multi-tongue upper flames.
    float radius_h = mix(0.90, 0.28, pow(h, 0.85));
    float r = length(p.xz);
    float radial = clamp(1.0 - (r / max(radius_h, 0.05)), 0.0, 1.0);
    float env = pow(radial, 1.30) * smoothstep(0.0, 0.08, h) * smoothstep(1.0, 0.10, h);
    if (env <= 0.002) return 0.0;

    // Upward buoyant advection + swirling 3D domain warp (curl-like eddies without 3D grid sim).
    vec3 q = vec3(p.x * 2.45, h * 2.75 - t * 2.65, p.z * 2.45);
    vec3 warp = vec3(
        gnoise3(q),
        gnoise3(q + vec3(5.2, 1.3, 2.8)),
        gnoise3(q + vec3(1.7, 9.2, 4.1))
    );
    // Map 3D FBM cleanly into [0, 1]; turbulence intensifies with height to carve dancing licking tongues.
    float n = clamp(fbm3_fire(q * 1.25 + warp * (0.55 + 0.78 * h)) * 0.65 + 0.50, 0.0, 1.0);
    float tongue = smoothstep(0.18 + h * 0.34, 0.72 + h * 0.16, n + env * 0.62);
    return tongue * env * 2.85;
}

// Physically-inspired Planckian blackbody emission ramp for wood fires (1100K crimson -> 3500K white-gold).
vec3 blackbody_fire(float temp, bool is_hdr) {
    float t = clamp(temp, 0.0, 1.8);
    vec3 col;
    col.r = smoothstep(0.02, 0.42, t);
    col.g = smoothstep(0.28, 0.92, t) * 0.94;
    col.b = smoothstep(0.82, 1.48, t) * 0.78;
    float lum = pow(clamp(t * 0.95, 0.0, 1.65), 1.45) * (is_hdr ? 2.15 : 1.30);
    return col * lum;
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
    vec4 c = v_color;
    uint mat_id = 0u;
    if (kSpecClear == 0u) {
        DrawParams p = pc.params.items[pc.draw_idx];
        mat_id = p.pbr_slots.w & 0xFFu;
        uint bits = p.tex_func_bits;
        if (kSpecTextured != 0u && ((bits & 0x400u) != 0u)) {
            // Quest-clear 4x killcam subtle peripheral cinematic bokeh (center subject stays razor-sharp, 0ms in combat!).
            vec2 dc = v_uv - vec2(0.5, 0.48);
            float coc = smoothstep(0.24, 0.62, length(dc)) * 0.0042;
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
                    b += texture(sampler2D(u_textures[p.tex_idx],
                                           u_samplers[p.sampler_idx]), suv) * 0.09;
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
                vec3 H = normalize(L + V);
                float ndotl = clamp(dot(N, L), 0.0, 1.0);
                float ndotv = max(dot(N, V), 0.02);
                float ndoth = clamp(dot(N, H), 0.0, 1.0);
                float vdoth = clamp(dot(V, H), 0.0, 1.0);
                float a = rough * rough;
                float a2 = a * a;
                float denom = ndoth * ndoth * (a2 - 1.0) + 1.0;
                float D = a2 / (3.14159265 * denom * denom + 1e-5);
                vec3 F0 = mix(vec3(0.04), clamp(c.rgb, vec3(0.02), vec3(1.0)), metal);
                vec3 F = F0 + (vec3(1.0) - F0) * pow(1.0 - vdoth, 5.0);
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
            float ndotv = clamp(dot(N, V), 0.05, 1.0);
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

            // Three refracted virtual depth layers of the real KHD texture with Beer-Lambert glacial absorption
            // plus subtle physical RGB chromatic dispersion (IOR 1.307..1.314) on the deepest interior layer.
            vec3 t_d1 = texture(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                v_uv + par_uv * 0.35, p.jitter_and_lod.z).rgb * v_color.rgb;
            vec3 t_d2 = texture(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                v_uv + par_uv * 0.75, p.jitter_and_lod.z).rgb * v_color.rgb;
            float t_d3r = texture(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                  v_uv + par_uv * 1.16, p.jitter_and_lod.z).r * v_color.r;
            float t_d3g = texture(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                  v_uv + par_uv * 1.24, p.jitter_and_lod.z).g * v_color.g;
            float t_d3b = texture(sampler2D(u_textures[p.tex_idx], u_samplers[p.sampler_idx]),
                                  v_uv + par_uv * 1.32, p.jitter_and_lod.z).b * v_color.b;
            vec3 t_d3 = vec3(t_d3r, t_d3g, t_d3b);
            vec3 interior = t_d1 * vec3(0.66, 0.90, 0.99) * 0.48
                          + t_d2 * vec3(0.36, 0.78, 0.96) * 0.32
                          + t_d3 * vec3(0.14, 0.56, 0.86) * 0.20;

            // Domain-warped, sparse organic internal stress veins + delicate trapped air-bubble flecks (zero grid look).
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

            // Composite translucent interior underneath surface frost without altering c.a.
            c.rgb = mix(c.rgb, interior, bare_ice * 0.42);

            // Dual-lobe OpenPBR/Frostbite glazed ice specular + Schlick dielectric Fresnel (F0 = 0.018):
            // sharp clearcoat glint on bare polished black ice + broad soft frosted sheen on textured ridges.
            vec3 N_fres = normalize(mix(N, N_micro, 0.55));
            float ndotv_m = clamp(dot(N_fres, V), 0.05, 1.0);
            float fres = 0.018 + (1.0 - 0.018) * pow(1.0 - ndotv_m, 4.0);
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
        // Step 4: In-Place Procedural Fire (8) & Lava (9) Upgrade — locked to MHFU's exact 3D billboards/meshes,
        // emitting physically-inspired blackbody HDR cores (>1.0) that naturally feed Karis bloom.
        if (kSpecProcMat != 0u && kSpecTextured != 0u && ((p.pbr_slots.w & 0x400u) != 0u) && (mat_id == 8u || mat_id == 9u)) {
            float t_anim = p.env_and_flags.w;
            if (mat_id == 8u) {
                // SIGGRAPH / Shadertoy-style 120 Hz 3D Volumetric Raymarched Fire:
                // - Exact per-batch UV bounds eliminate all flipbook wrap seams & 30 Hz frame jumps.
                // - 12 IGN-dithered raymarch steps through a 3D domain-warped buoyant convection volume.
                // - Emission-absorption radiative transfer + Planckian blackbody ramp gives real volumetric depth.
                vec2 luv = clamp((v_uv - p.sun_dir_view.xy) * p.sun_dir_view.zw, vec2(0.0), vec2(1.0));
                float h0 = 1.0 - luv.y; // PSP V=1 bottom (base), V=0 top (tip)
                float qx = (luv.x - 0.5) * 2.0;

                // Smooth oval border fade so crossed quads never show hard edges.
                float quad_mask = smoothstep(0.0, 0.14, luv.x) * smoothstep(1.0, 0.86, luv.x) *
                                  smoothstep(0.0, 0.10, h0) * smoothstep(1.0, 0.85, h0);
                if (quad_mask <= 0.004) discard;

                // Subtle 3D view-angle parallax into the virtual flame cylinder (reduces crossed-quad flatness).
                float ign_j = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
                vec3 ro = vec3(qx, h0, -0.72);
                vec3 rd = normalize(vec3(qx * 0.10, (h0 - 0.35) * 0.06, 1.0));

                const int kSteps = 12;
                float dt = 1.44 / float(kSteps);
                float t_ray = ign_j * dt;
                vec3 accum = vec3(0.0);
                float trans = 1.0;

                for (int s = 0; s < kSteps; ++s) {
                    vec3 sp = ro + rd * t_ray;
                    float dens = fire_volume_density(sp, t_anim);
                    if (dens > 0.01) {
                        // Inner lower core burns hottest; outer licking tongues cool to deep orange/crimson.
                        float r_in = length(sp.xz);
                        float temp = clamp(dens * (1.05 - sp.y * 0.42) * (1.18 - r_in * 0.45), 0.0, 1.65);
                        vec3 emit = blackbody_fire(temp, kSpecHdr != 0u);
                        float step_a = clamp(dens * dt * 2.2, 0.0, 0.85);
                        accum += emit * step_a * trans;
                        trans *= exp(-step_a * 1.15);
                        if (trans < 0.04) break;
                    }
                    t_ray += dt;
                }

                // Subtle realistic blue-oxygen combustion glow right at the bottom ignition core.
                float base_blue = exp(-qx * qx * 7.5) * smoothstep(0.22, 0.04, h0) * smoothstep(0.0, 0.08, h0);
                accum += vec3(0.14, 0.40, 1.10) * (base_blue * 0.22);

                // Crisp rising incandescent sparks lifting off the upper flame tips.
                vec2 sp_uv = vec2(qx * 2.8 + sin(h0 * 5.5 - t_anim * 3.8) * 0.28, h0 * 3.6 - t_anim * 2.6);
                vec2 sp_id = floor(sp_uv);
                vec2 sp_f = fract(sp_uv) - 0.5;
                vec2 sp_rnd = hash22_mat(sp_id);
                float sp_d = length(sp_f - (sp_rnd - 0.5) * 0.55);
                float sp_on = step(0.76, sp_rnd.x) * smoothstep(0.22, 0.58, h0) * smoothstep(0.95, 0.68, h0);
                float spark = exp(-sp_d * sp_d * 115.0) * sp_on;
                accum += vec3(1.65, 0.82, 0.18) * (spark * (kSpecHdr != 0u ? 1.25 : 0.85));

                // accum is already optically weighted (premultiplied by step_a * trans); keep c.a = v_color.a
                // so SRC_ALPHA + ONE additive blending does NOT double-attenuate the volumetric emission!
                c.rgb = accum * (quad_mask * 0.85) * max(v_color.rgb, vec3(0.70));
                c.a = v_color.a;
            } else {
                // Lava (Volcano magma rivers/pools): convective domain-warped Voronoi crust cracks over
                // incandescent blackbody veins, preserving MHFU's cooled basalt crust & rock banks.
                vec2 q = vec2(fbm2(v_uv * 3.2 + vec2(t_anim * 0.07, -t_anim * 0.05)),
                              fbm2(v_uv * 3.2 + vec2(5.2, 1.3) - vec2(t_anim * 0.05, t_anim * 0.06)));
                vec2 warped = v_uv * 4.5 + (q - 0.5) * 1.15;
                float crack_d = voronoi_crack_dist(warped, t_anim);
                float vein = 1.0 - smoothstep(0.02, 0.26, crack_d);
                float orig_molten = smoothstep(0.10, 0.62, c.r - c.b * 0.65);
                float pulse = 0.90 + 0.18 * sin(t_anim * 1.6 + q.x * 6.283);
                float heat = clamp((orig_molten * 0.75 + vein * (0.55 + 0.45 * orig_molten)) * pulse, 0.0, 1.45);
                vec3 lava_bb = blackbody_hdr(heat, kSpecHdr != 0u);
                vec3 crust = c.rgb * mix(0.45, 0.92, 1.0 - vein * 0.5);
                float glow_mix = clamp(vein * 0.65 + orig_molten * 0.50, 0.0, 1.0);
                c.rgb = mix(crust, lava_bb, glow_mix * (0.35 + 0.65 * orig_molten));
            }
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
        if (kSpecZRange != 0u && ((bits & 0x100u) != 0u)) {
            float z = gl_FragCoord.z * 65535.0;
            if (z < p.fog_and_zmin.w || z > p.zmax_pad.x + 0.5) discard;
        }
        // Soft 3D Particles: smoothly fade depth-tested non-depth-writing blended billboards
        // (smoke, snow puffs, dust, fireballs, flames) near solid geometry intersections!
        uint soft_depth_slot = bits >> 12u;
        if (soft_depth_slot != 0u && p.zmax_pad.y > 0.0) {
            ivec2 dsize = textureSize(u_textures[soft_depth_slot], 0);
            ivec2 dip = clamp(ivec2(gl_FragCoord.xy), ivec2(0), dsize - ivec2(1));
            float scene_d = texelFetch(u_textures[soft_depth_slot], dip, 0).r;
            if (scene_d < 0.99992) {
                // Camera-facing billboards have near-zero screen-space depth slope (constant Z across the quad);
                // angled floor/wall/cave transition meshes have large depth slope (> 4e-5) and must never be erased!
                vec2 dz_frag = vec2(dFdx(gl_FragCoord.z), dFdy(gl_FragCoord.z));
                if (length(dz_frag) < 3e-6) {
                    // Perspective depth delta scales with (1 - d)^2; scale fade smoothly across view distance.
                    float inv_z = max(1.0 - gl_FragCoord.z, 0.002);
                    float fade_range = p.zmax_pad.y * inv_z;
                    float diff = scene_d - gl_FragCoord.z;
                    float soft_fade = clamp(diff / max(fade_range, 1e-6), 0.0, 1.0);
                    soft_fade = soft_fade * soft_fade * (3.0 - 2.0 * soft_fade);
                    if ((bits & 0x200u) != 0u) {
                        c.rgb *= soft_fade; // additive (ONE+ONE) fire/sparks
                    }
                    c.a *= soft_fade;
                }
            }
        }
        // Color only the surviving fragments of the traced cave layer.
        if ((p.pbr_slots.w & 0x100u) != 0u) {
            c.rgb = vec3(1.0, 0.0, 1.0);
        }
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
    o_mat_id = (out_mat & 0xFu) | (a4 << 4u);
}
