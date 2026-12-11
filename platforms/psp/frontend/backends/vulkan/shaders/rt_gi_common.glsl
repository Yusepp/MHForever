// Ray-traced probe GI (item 10a): the probe grid layout and its parameters, shared by rt_gi_probes.comp (which
// updates the probes) and rt_shadows.comp (whose MHF_VK_DEBUG_RTGI view samples them).
//
// The grid is a camera-centred clipmap of dims.xyz probes, `spacing` cm apart, in the trace's world (+Y up). Cell c
// (integer world cell) lives in storage slot c mod dims, so a probe keeps its slot while the grid scrolls; the slot's
// state records which cell and which epoch (zone) its irradiance belongs to, and a mismatch means "not valid yet".
// Each probe stores kGiIrrTexels x kGiIrrTexels octahedral texels of cosine-weighted radiance (RGB half floats).
#ifndef RT_GI_COMMON_GLSL
#define RT_GI_COMMON_GLSL

const int kGiIrrTexels = 6;
const int kGiIrrTexelCount = kGiIrrTexels * kGiIrrTexels;

layout(buffer_reference, scalar, buffer_reference_align = 8) buffer GiIrrBuf {
    uvec2 texels[]; // probe slot * kGiIrrTexelCount + texel: packHalf2x16(r, g), packHalf2x16(b, 0)
};

layout(buffer_reference, scalar, buffer_reference_align = 16) buffer GiStateBuf {
    ivec4 probes[]; // xyz = world cell whose irradiance the slot holds, w = epoch (0 = never written)
};

layout(buffer_reference, scalar, buffer_reference_align = 4) readonly buffer GiAlbedoBuf {
    uint rgba8[]; // one sRGB colour per static BLAS triangle (primitive index)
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
    vec4 grid;            // x = spacing (cm), y = hysteresis, z = ray length (cm)
    uvec4 phase;          // x = this frame's update phase (0..w-1), y = epoch, z = flags (bit0 = albedo is set)
    GiIrrBuf irr;
    GiStateBuf state;
    GiAlbedoBuf albedo;
    GiVertexBuf static_vtx;
    GiVertexBuf dyn_vtx;
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer RtGiParamsBuf {
    RtGiParams p;
};

float gi_sign_not_zero(float v) { return v >= 0.0 ? 1.0 : -1.0; }

// Octahedral map of the unit sphere onto [-1, 1]^2, +Y (world up) at the centre.
vec2 gi_oct_encode(vec3 n) {
    vec3 a = n.xzy / (abs(n.x) + abs(n.y) + abs(n.z));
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

// Irradiance at world point `pos` with normal `n` from the 8 surrounding probes (trilinear, weighted toward probes
// in front of the surface; no visibility test yet). Returns (rgb, total weight); weight 0 = no valid probe.
vec4 gi_sample(RtGiParams g, vec3 pos, vec3 n) {
    float spacing = g.grid.x;
    vec3 gp = pos / spacing - 0.5;
    ivec3 base = ivec3(floor(gp));
    vec3 f = gp - vec3(base);
    ivec3 lo = g.origin_cell.xyz;
    ivec3 hi = lo + ivec3(g.dims.xyz) - 1;
    vec3 sum = vec3(0.0);
    float wsum = 0.0;
    for (int i = 0; i < 8; ++i) {
        ivec3 off = ivec3(i & 1, (i >> 1) & 1, i >> 2);
        ivec3 cell = base + off;
        if (any(lessThan(cell, lo)) || any(greaterThan(cell, hi))) continue;
        uint slot = gi_slot_of_cell(cell, g.dims.xyz);
        ivec4 st = g.state.probes[slot];
        if (st.xyz != cell || st.w != int(g.phase.y)) continue;
        vec3 tri = mix(vec3(1.0) - f, f, vec3(off));
        float w = tri.x * tri.y * tri.z;
        vec3 to_probe = normalize(gi_probe_pos(cell, spacing) - pos);
        float facing = (dot(to_probe, n) + 1.0) * 0.5;
        w *= facing * facing + 0.2;
        sum += gi_probe_irradiance(g, slot, n) * w;
        wsum += w;
    }
    return vec4(wsum > 0.0 ? sum / wsum : vec3(0.0), wsum);
}

#endif
