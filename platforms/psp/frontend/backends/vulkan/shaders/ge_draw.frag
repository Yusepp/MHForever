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
    uvec4 material; // xy = water parameters address, z = water flags, w = material ID and flags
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

// Value noise for animated lava.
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

void main() {
    o_obj_motion = vec4(v_obj_motion, 0.0);
    vec4 c = v_color;
    bool skinned = false;
    uint mat_id = 0u;
    if (kSpecClear == 0u) {
        DrawParams p = pc.params.items[v_draw_idx];
        skinned = (p.tex_func_bits & 2048u) != 0u;
        mat_id = p.material.w & 0xFFu;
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
            vec2 tex_uv = v_uv;
            if (kSpecProcMat != 0u && mat_id == 8u) {
                // Single lightweight upward-scrolling heat wobble anchored at the flame base.
                float t_fire = p.env_and_flags.w;
                float tip_w = smoothstep(0.05, 0.75, 1.0 - fract(tex_uv.y * 4.0));
                float fire_n = fbm2(tex_uv * 11.0 + vec2(0.0, t_fire * 2.4));
                vec2 wobble = vec2((fire_n - 0.5) * 0.0042, (fire_n - 0.5) * 0.0018) * tip_w;
                tex_uv = clamp(tex_uv + wobble, vec2(0.001), vec2(0.999));
            }
            vec4 t = texture(sampler2D(u_textures[p.tex_idx],
                                       u_samplers[p.sampler_idx]), tex_uv, p.jitter_and_lod.z);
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
        // Step 4: Organic Molten Magma enhancement for Lava (9) — 100% faithful to MHFU's painted lava flow
        // and crust art (zero Voronoi pattern replacement), adding physical temperature depth, slow convective
        // thermal breathing, and rich crimson -> molten orange -> golden-amber incandescence on the texture's
        // own bright streaks.
        if (kSpecProcMat != 0u && kSpecTextured != 0u && mat_id == 9u) {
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
        // Faithful in-place enhancement for native Fire flipbooks (8): preserves the airy wispy tips and
        // warm yellow-white luminous core from MHFU's original art while adding subtle breathing & HDR bloom lift.
        if (kSpecProcMat != 0u && kSpecTextured != 0u && mat_id == 8u) {
            float t_anim = p.env_and_flags.w;
            float peak = max(c.r, c.g);
            float orig_flame = smoothstep(0.10, 0.55, peak);
            if (orig_flame > 0.001) {
                float tex_heat = smoothstep(0.28, 0.92, c.r * 0.40 + c.g * 1.10 + c.b * 0.25);
                float pulse = 0.95 + 0.05 * sin(t_anim * 4.6 + v_uv.x * 12.0 + v_uv.y * 8.0);
                vec3 rim_keep = c.rgb * vec3(1.02, 0.98, 0.92);
                vec3 core_lift = mix(c.rgb, vec3(1.52, 1.32, 0.78), tex_heat * 0.42);
                vec3 enhanced = mix(rim_keep, core_lift, smoothstep(0.32, 0.88, tex_heat)) * pulse;
                if (kSpecHdr == 0u) enhanced = min(enhanced, vec3(1.08));
                c.rgb = mix(c.rgb, enhanced, orig_flame);
            }
        }
        // The footstep splash / water ring occupies one tile in the shared effect atlas:
        // crisp sunlit spray highlight & slightly fuller droplet presence (SDR-safe).
        if ((p.material.w & 0x200u) != 0u &&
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
        c.rgb = audit_color(c.rgb, p.material.w);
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
    // Pack MaterialClass (low 4 bits) + surface opacity (high 4 bits, 0..15) into the single R8_UINT byte
    // so water reflections & ripples fade smoothly along vertex-alpha shorelines with zero hard quad edges!
    uint a4 = uint(clamp(c.a, 0.0, 1.0) * 15.0 + 0.5);
    // Default and metal only need the opaque (15) threshold for rain. Reserve 14 for
    // animated receivers in lighting_composite, leaving actual color alpha and water intact.
    if (mat_id == 0u || mat_id == 5u)
        a4 = skinned ? 14u : (a4 == 14u ? 13u : a4);
    o_mat_id = (mat_id & 0xFu) | (a4 << 4u);
    // Reactive mask for the upscaler (alpha_bits 24..31, set by reactive_bits): how much this surface's look changes
    // without moving (fire, sparks, smoke, water), by its coverage: colour for additive effects, alpha otherwise.
    if (kSpecHdr != 0u && kSpecClear == 0u) {
        uint rb = pc.params.items[v_draw_idx].alpha_bits >> 24u;
        float cover = (rb & 0x80u) != 0u ? max(max(c.r, c.g), c.b) : c.a;
        o_obj_motion.w = min(float(rb & 0x7Fu) / 127.0 * clamp(cover, 0.0, 1.0), 0.9);
    }
}
