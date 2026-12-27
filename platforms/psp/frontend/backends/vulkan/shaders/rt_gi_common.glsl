// Ray-traced probe GI (vkRtGi): the probe grid layout and its parameters, shared by rt_gi_probes.comp (which updates
// the probes), rt_gi_reduce.comp (their area average) and rt_shadows.comp (which samples them per pixel).
//
// The grid is a camera-centred clipmap of dims.xyz probes, `spacing` cm apart, in the trace's world (+Y up). Cell c
// (integer world cell) lives in storage slot c mod dims, so a probe keeps its slot while the grid scrolls; the slot's
// state records which cell and which epoch (zone) its irradiance belongs to, and a mismatch means "not valid yet".
// Each probe stores kGiIrrTexels x kGiIrrTexels octahedral texels of cosine-weighted radiance (RGB half floats) and
// kGiDepthTexels x kGiDepthTexels texels of ray-distance moments (mean, mean^2 in grid spacings) for a Chebyshev
// visibility test, so light never comes from a probe behind a wall.
#ifndef RT_GI_COMMON_GLSL
#define RT_GI_COMMON_GLSL

const int kGiIrrTexels = 6;
const int kGiIrrTexelCount = kGiIrrTexels * kGiIrrTexels;
const int kGiDepthTexels = 8;
const int kGiDepthTexelCount = kGiDepthTexels * kGiDepthTexels;
const float kGiMaxDepth = 1.5; // grid spacings: a ray that travels further (or escapes) counts as this far

layout(buffer_reference, scalar, buffer_reference_align = 8) buffer GiIrrBuf {
    uvec2 texels[]; // probe slot * kGiIrrTexelCount + texel: packHalf2x16(r, g), packHalf2x16(b, 0)
};

layout(buffer_reference, scalar, buffer_reference_align = 4) buffer GiDepthBuf {
    uint texels[]; // probe slot * kGiDepthTexelCount + texel: packHalf2x16(mean, mean^2), in grid spacings
};

// Probe flags. Off: buried (under the terrain or inside a solid), not sampled. Stale: just moved, its stored light is
// from the old spot until its next update. Surface: something lies within reach (the probes lit surfaces sample).
const uint kGiProbeOff = 1u;
const uint kGiProbeStale = 2u;
const uint kGiProbeSurface = 4u;

struct GiProbeState {
    ivec4 cell_epoch; // xyz = world cell whose irradiance the slot holds, w = epoch (0 = never written)
    vec3 offset;      // cm from the cell centre (relocation away from nearby surfaces)
    uint flags;       // kGiProbe*
};

layout(buffer_reference, scalar, buffer_reference_align = 16) buffer GiStateBuf {
    GiProbeState probes[];
};

// The average irradiance of the lit-surface probes (rt_gi_reduce.comp), blended over frames: the "typical" light of
// the area, which the composite compares each pixel's probe light to.
layout(buffer_reference, scalar, buffer_reference_align = 16) buffer GiAvgBuf {
    vec4 up;    // rgb = toward +Y, w = probes averaged
    vec4 down;  // toward -Y
    vec4 side;  // around the horizon
    ivec4 info; // x = epoch of the blend (0 = empty)
};

struct GiLight {
    vec4 pos_radius; // xyz = world position (cm), w = radius (cm)
    vec4 color;      // rgb = linear colour x intensity
};
const int kGiMaxLights = 16;

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer GiAlbedoBuf {
    uint rgba8[]; // one sRGB colour per static BLAS triangle (primitive index); alpha 0x40 = glows (lava)
};

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer GiVertexBuf {
    float v[]; // non-indexed triangles, 3 x vec3 each
};

struct RtGiParams {
    vec4 ray_rot[3];      // columns of this update's random rotation of the probe ray set
    vec4 sun_dir;         // xyz = direction to the sun (world), w = 1 when the sun lights hits (0 in caves)
    vec4 sun_rgb;         // linear sun radiance at a hit facing it
    vec4 sky_rgb;         // linear sky radiance (a ray that escapes)
    ivec4 origin_cell;    // xyz = the grid's lowest world cell
    uvec4 dims;           // xyz = probes per axis, w = update divisor (a probe updates every w-th frame)
    vec4 grid;            // x = spacing (cm), y = hysteresis, z = ray length (cm), w = strength (composite)
    uvec4 phase;          // x = this frame's update phase (0..w-1), y = epoch, z = flags (bit0 = albedo is set),
                          // w = light count
    GiIrrBuf irr;
    GiDepthBuf depth;
    GiStateBuf state;
    GiAlbedoBuf albedo;
    GiVertexBuf static_vtx;
    GiVertexBuf dyn_vtx;
    GiAvgBuf avg;
    uint pad[2];
    GiLight lights[kGiMaxLights]; // the game's dynamic point lights, in world space
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer RtGiParamsBuf {
    RtGiParams p;
};

float gi_sign_not_zero(float v) { return v >= 0.0 ? 1.0 : -1.0; }

// Octahedral map of the unit sphere onto [-1, 1]^2, +Y (world up) at the centre.
vec2 gi_oct_encode(vec3 n) {
    vec3 a = n.xzy / max(abs(n.x) + abs(n.y) + abs(n.z), 1e-6);
    vec2 e = a.xy;
    if (a.z < 0.0) e = (1.0 - abs(a.yx)) * vec2(gi_sign_not_zero(a.x), gi_sign_not_zero(a.y));
    return e;
}

vec3 gi_oct_decode(vec2 e) {
    vec3 a = vec3(e, 1.0 - abs(e.x) - abs(e.y));
    if (a.z < 0.0) a.xy = (1.0 - abs(a.yx)) * vec2(gi_sign_not_zero(a.x), gi_sign_not_zero(a.y));
    return normalize(a.xzy);
}

ivec3 gi_floor_mod(ivec3 a, ivec3 b) {
    return a - b * ivec3(floor(vec3(a) / vec3(b)));
}

uint gi_slot_of_cell(ivec3 cell, uvec3 dims) {
    ivec3 s = gi_floor_mod(cell, ivec3(dims));
    return uint(s.x) + dims.x * (uint(s.y) + dims.y * uint(s.z));
}

vec3 gi_probe_pos(ivec3 cell, float spacing) {
    return (vec3(cell) + 0.5) * spacing;
}

vec3 gi_unpack(uvec2 t) {
    return vec3(unpackHalf2x16(t.x), unpackHalf2x16(t.y).x);
}

uvec2 gi_pack(vec3 c) {
    return uvec2(packHalf2x16(c.rg), packHalf2x16(vec2(c.b, 0.0)));
}

// Bilinear irradiance of one probe slot toward `n` (no border texels: the octahedral seam is clamped).
vec3 gi_probe_irradiance(RtGiParams g, uint slot, vec3 n) {
    vec2 uv = (gi_oct_encode(n) * 0.5 + 0.5) * float(kGiIrrTexels) - 0.5;
    vec2 f = fract(uv);
    ivec2 t0 = ivec2(floor(uv));
    uint base = slot * uint(kGiIrrTexelCount);
    vec3 c[4];
    for (int i = 0; i < 4; ++i) {
        ivec2 t = clamp(t0 + ivec2(i & 1, i >> 1), ivec2(0), ivec2(kGiIrrTexels - 1));
        c[i] = gi_unpack(g.irr.texels[base + uint(t.y * kGiIrrTexels + t.x)]);
    }
    return mix(mix(c[0], c[1], f.x), mix(c[2], c[3], f.x), f.y);
}

// Bilinear distance moments of one probe slot toward `dir` (grid spacings).
vec2 gi_probe_moments(RtGiParams g, uint slot, vec3 dir) {
    vec2 uv = (gi_oct_encode(dir) * 0.5 + 0.5) * float(kGiDepthTexels) - 0.5;
    vec2 f = fract(uv);
    ivec2 t0 = ivec2(floor(uv));
    uint base = slot * uint(kGiDepthTexelCount);
    vec2 m[4];
    for (int i = 0; i < 4; ++i) {
        ivec2 t = clamp(t0 + ivec2(i & 1, i >> 1), ivec2(0), ivec2(kGiDepthTexels - 1));
        m[i] = unpackHalf2x16(g.depth.texels[base + uint(t.y * kGiDepthTexels + t.x)]);
    }
    return mix(mix(m[0], m[1], f.x), mix(m[2], m[3], f.x), f.y);
}

// Irradiance at world point `pos` with normal `n`, seen from direction `v` (toward the camera), from the 8
// surrounding probes (DDGI: trilinear, facing and Chebyshev visibility weights, with the self-shadow bias).
// `conf` (0..1) says how much of it the grid covers: 0 outside the grid or before its probes have light, fading
// over the outer two cells.
vec3 gi_sample(RtGiParams g, vec3 pos, vec3 n, vec3 v, out float conf) {
    float spacing = g.grid.x;
    vec3 biased = pos + (n * 0.2 + v * 0.8) * (0.75 * spacing * 0.3);
    vec3 gp = biased / spacing - 0.5;
    ivec3 base = ivec3(floor(gp));
    vec3 f = gp - vec3(base);
    ivec3 lo = g.origin_cell.xyz;
    ivec3 hi = lo + ivec3(g.dims.xyz) - 1;
    vec3 edge = min(gp - vec3(lo), vec3(hi) - gp);
    float fade = smoothstep(0.0, 5.0, min(edge.x, edge.z)) * smoothstep(0.0, 2.5, edge.y);
    vec3 sum = vec3(0.0);
    float wsum = 0.0;
    float covered = 0.0;
    for (int i = 0; i < 8; ++i) {
        ivec3 off = ivec3(i & 1, (i >> 1) & 1, i >> 2);
        ivec3 cell = base + off;
        if (any(lessThan(cell, lo)) || any(greaterThan(cell, hi))) continue;
        uint slot = gi_slot_of_cell(cell, g.dims.xyz);
        GiProbeState st = g.state.probes[slot];
        vec3 tri = mix(vec3(1.0) - f, f, vec3(off));
        float w_tri = tri.x * tri.y * tri.z;
        if (st.cell_epoch.xyz != cell || st.cell_epoch.w != int(g.phase.y)) continue;
        covered += w_tri; // a buried probe still counts as covered: its neighbours stand in for it
        if ((st.flags & (kGiProbeOff | kGiProbeStale)) != 0u) continue;
        vec3 probe = gi_probe_pos(cell, spacing) + st.offset;
        vec3 to_probe = (probe - pos) * inversesqrt(max(dot(probe - pos, probe - pos), 1e-4));
        float facing = (dot(to_probe, n) + 1.0) * 0.5;
        float w = facing * facing + 0.2;
        // Chebyshev: the chance the probe sees the biased point, from its ray distances toward it.
        vec3 from_probe = biased - probe;
        float dist = length(from_probe) / spacing;
        vec2 mom = gi_probe_moments(g, slot, from_probe / max(dist * spacing, 1e-4));
        if (dist > mom.x) {
            float variance = max(abs(mom.x * mom.x - mom.y), 1e-4);
            float d = dist - mom.x;
            float cheb = variance / (variance + d * d);
            w *= max(cheb * cheb * cheb, 0.05);
        }
        w = max(w, 1e-6);
        const float kCrush = 0.2; // DDGI: crush tiny weights so a barely-visible probe cannot leak
        if (w < kCrush) w *= w * w / (kCrush * kCrush);
        w *= w_tri;
        sum += gi_probe_irradiance(g, slot, n) * w;
        wsum += w;
    }
    conf = wsum > 0.0 ? clamp(covered, 0.0, 1.0) * fade : 0.0;
    return wsum > 0.0 ? sum / wsum : vec3(0.0);
}

// The irradiance a typical lit surface of the area gets with normal `n`: the average of the lit-surface probes
// (rt_gi_reduce.comp), or, before there is one, an open, unshadowed spot's (sky above, sunlit ground below). GI / this
// is 1 for typical light, below where geometry blocks it, above near light sources, tinted by coloured bounces.
vec3 gi_reference(RtGiParams g, vec3 n) {
    GiAvgBuf avg = g.avg;
    if (avg.info.x == int(g.phase.y) && avg.up.w > 0.0) {
        float vert = abs(n.y);
        vec3 pole = n.y >= 0.0 ? avg.up.rgb : avg.down.rgb;
        return max(mix(avg.side.rgb, pole, vert * vert), vec3(1e-3));
    }
    float up = 0.5 + 0.5 * n.y;
    vec3 sky = g.sky_rgb.rgb;
    vec3 ground = 0.3 * (sky * 0.70 + g.sun_rgb.rgb * max(g.sun_dir.y, 0.0) * g.sun_dir.w);
    return max(sky * up + ground * (1.0 - up), vec3(1e-3));
}

// Low-frequency isotropic spherical average of surrounding probes for volumetric scattering (fog has no surface
// normal). Rejects buried, stale, and mismatched-epoch probes and fades smoothly to 0 over the outer two cells.
vec3 gi_sample_medium(RtGiParams g, vec3 pos, out float conf) {
    float spacing = g.grid.x;
    vec3 gp = pos / spacing - 0.5;
    ivec3 lo = g.origin_cell.xyz;
    ivec3 hi = lo + ivec3(g.dims.xyz) - 1;
    vec3 edge = min(gp - vec3(lo), vec3(hi) - gp);
    float fade = smoothstep(0.0, 5.0, min(edge.x, edge.z)) * smoothstep(0.0, 2.5, edge.y);
    if (fade <= 0.0) {
        conf = 0.0;
        return vec3(0.0);
    }
    ivec3 base = ivec3(floor(gp));
    vec3 f = gp - vec3(base);
    // 4 tetrahedral unit directions form an exact L0 spherical average of cosine-weighted probe irradiance.
    const vec3 kTet[4] = vec3[4](
        vec3( 0.57735027,  0.57735027,  0.57735027),
        vec3(-0.57735027, -0.57735027,  0.57735027),
        vec3(-0.57735027,  0.57735027, -0.57735027),
        vec3( 0.57735027, -0.57735027, -0.57735027)
    );
    vec3 sum = vec3(0.0);
    float wsum = 0.0;
    for (int i = 0; i < 8; ++i) {
        ivec3 off = ivec3(i & 1, (i >> 1) & 1, i >> 2);
        ivec3 cell = base + off;
        if (any(lessThan(cell, lo)) || any(greaterThan(cell, hi))) continue;
        uint slot = gi_slot_of_cell(cell, g.dims.xyz);
        GiProbeState st = g.state.probes[slot];
        if (st.cell_epoch.xyz != cell || st.cell_epoch.w != int(g.phase.y)) continue;
        if ((st.flags & (kGiProbeOff | kGiProbeStale)) != 0u) continue;
        vec3 tri = mix(vec3(1.0) - f, f, vec3(off));
        float w = tri.x * tri.y * tri.z;
        if (w <= 1e-5) continue;
        vec3 iso = 0.25 * (gi_probe_irradiance(g, slot, kTet[0]) + gi_probe_irradiance(g, slot, kTet[1]) +
                           gi_probe_irradiance(g, slot, kTet[2]) + gi_probe_irradiance(g, slot, kTet[3]));
        sum += iso * w;
        wsum += w;
    }
    conf = wsum > 0.0 ? clamp(wsum, 0.0, 1.0) * fade : 0.0;
    return wsum > 0.0 ? sum / wsum : vec3(0.0);
}

// Isotropic area-average reference irradiance for volumetric fog (matches distant analytic fog in open air).
vec3 gi_reference_medium(RtGiParams g) {
    GiAvgBuf avg = g.avg;
    if (avg.info.x == int(g.phase.y) && avg.up.w > 0.0) {
        return max((avg.up.rgb + avg.down.rgb + 2.0 * avg.side.rgb) * 0.25, vec3(1e-3));
    }
    vec3 sky = g.sky_rgb.rgb;
    vec3 ground = 0.3 * (sky * 0.70 + g.sun_rgb.rgb * max(g.sun_dir.y, 0.0) * g.sun_dir.w);
    return max((sky + ground) * 0.5, vec3(1e-3));
}

#endif
