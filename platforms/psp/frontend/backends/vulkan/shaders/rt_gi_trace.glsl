// Shading a GI ray's hit, shared by the probe update (rt_gi_probes.comp) and the per-pixel GI rays
// (rt_shadows.comp). Include after rt_gi_common.glsl and after declaring `u_tlas` (set 1, binding 0).
#ifndef RT_GI_TRACE_GLSL
#define RT_GI_TRACE_GLSL

// The one ray query of the shader. RADV gives each its own stack in shared memory, and that limits how many waves run
// at once. Read a hit before calling anything that traces.
rayQueryEXT g_ray;

const float kGiLavaGlow = 5.0;

vec3 srgb_to_linear(vec3 c) {
    vec3 a = max(c, vec3(0.0));
    return a * (a * (a * 0.305306011 + 0.682171111) + 0.012522878);
}

vec3 gi_hit_normal(GiVertexBuf vb, uint prim, vec3 dir) {
    uint b = prim * 9u;
    vec3 a = vec3(vb.v[b + 0u], vb.v[b + 1u], vb.v[b + 2u]);
    vec3 e1 = vec3(vb.v[b + 3u], vb.v[b + 4u], vb.v[b + 5u]) - a;
    vec3 e2 = vec3(vb.v[b + 6u], vb.v[b + 7u], vb.v[b + 8u]) - a;
    vec3 n = cross(e1, e2);
    float len = length(n);
    n = len > 1e-6 ? n / len : -dir;
    // PSP geometry is single-sided and often wound either way: shade the side the ray sees.
    return dot(n, dir) > 0.0 ? -n : n;
}

uint gi_hash(uint x) {
    x ^= x >> 16u;
    x *= 0x7feb352du;
    x ^= x >> 15u;
    x *= 0x846ca68bu;
    x ^= x >> 16u;
    return x;
}

// Indirect light at a ray's hit, for the next bounce: the one probe on the lit side of the surface (cheap next to
// gi_sample's eight, and the hysteresis smooths it), if it is on and up to date. Leaves `light` (a sky guess) else.
void gi_bounce(RtGiParams g, vec3 hit, vec3 n, inout vec3 light) {
    ivec3 cell = ivec3(floor((hit + n * (0.5 * g.grid.x)) / g.grid.x));
    ivec3 lo = g.origin_cell.xyz;
    if (any(lessThan(cell, lo)) || any(greaterThanEqual(cell, lo + ivec3(g.dims.xyz)))) return;
    uint slot = gi_slot_of_cell(cell, g.dims.xyz);
    GiProbeState st = g.state.probes[slot];
    if (st.cell_epoch.xyz != cell || st.cell_epoch.w != int(g.phase.y)) return;
    if ((st.flags & (kGiProbeOff | kGiProbeStale)) != 0u) return;
    light = gi_probe_irradiance(g, slot, n);
}

bool gi_visible(vec3 from, vec3 dir, float dist) {
    rayQueryInitializeEXT(g_ray, u_tlas,
                          gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT | gl_RayFlagsSkipClosestHitShaderEXT,
                          0xFF, from, 0.0, dir, dist);
    while (rayQueryProceedEXT(g_ray)) {}
    return rayQueryGetIntersectionTypeEXT(g_ray, true) == gl_RayQueryCommittedIntersectionNoneEXT;
}

// The unshadowed light point light `l` gives a hit (0 out of its reach).
vec3 gi_light_at(GiLight gl, vec3 hit, vec3 n) {
    vec3 to_l = gl.pos_radius.xyz - hit;
    float d2 = dot(to_l, to_l);
    float r2 = gl.pos_radius.w * gl.pos_radius.w;
    if (d2 >= r2 || d2 <= 1.0) return vec3(0.0);
    float dn2 = d2 / r2;
    float t = 1.0 - dn2;
    return gl.color.rgb * (max(dot(n, to_l * inversesqrt(d2)), 0.0) * (t * t) / (1.0 + dn2 * 4.5));
}

// One of the game's point lights at `hit`, picked with probability by its unshadowed contribution, shadow-traced and
// divided by that probability (one shadow ray per hit for any number of lights). Two passes over the lights instead
// of an array of weights keeps the register count, and with it the occupancy ray queries need, down; the lights are
// read from the buffer, since indexing a local copy of the params would put it in scratch memory.
vec3 gi_point_light(RtGiParamsBuf pb, uint count, vec3 hit, vec3 n, uint seed) {
    if (count == 0u) return vec3(0.0);
    const vec3 kLuma = vec3(0.2126, 0.7152, 0.0722);
    float total = 0.0;
    for (uint l = 0u; l < count; ++l) total += dot(gi_light_at(pb.p.lights[l], hit, n), kLuma);
    if (total <= 1e-5) return vec3(0.0);
    float pick = float(gi_hash(seed) >> 8u) * (1.0 / 16777216.0) * total;
    uint chosen = count - 1u;
    vec3 c = vec3(0.0);
    for (uint l = 0u; l < count; ++l) {
        c = gi_light_at(pb.p.lights[l], hit, n);
        pick -= dot(c, kLuma);
        if (pick <= 0.0) {
            chosen = l;
            break;
        }
    }
    float w = dot(c, kLuma);
    if (w <= 1e-6) return vec3(0.0);
    vec3 to_l = pb.p.lights[chosen].pos_radius.xyz - hit;
    float d = length(to_l);
    if (d > 20.0 && !gi_visible(hit + n * 2.0, to_l / d, d - 15.0)) return vec3(0.0);
    // Clamp RIS inverse-probability weight to suppress rare dim-light firefly spikes in probes.
    return min(c * min(total / w, 8.0), vec3(12.0));
}

// The light a ray's hit sends back along the ray (radiance, in the probes' units): albedo x (the probes' light there,
// which adds a bounce + the sun with a shadow ray + one point light with a shadow ray), plus lava's own glow.
vec3 gi_shade_hit(RtGiParamsBuf pb, RtGiParams g, vec3 hit, vec3 n, vec3 albedo, bool glows, uint seed) {
    // Indirect light at the hit: the probes' (last updates' bounces, so each update adds one), else a sky guess
    // outdoors or a dark cave floor indoors so stale cave probes never leak outdoor sky light.
    vec3 light = (g.sun_dir.w > 0.0) ? g.sky_rgb.rgb * (0.35 + 0.35 * max(n.y, 0.0)) : vec3(0.03);
    gi_bounce(g, hit, n, light);
    float ndl = dot(n, g.sun_dir.xyz);
    if (g.sun_dir.w > 0.0 && ndl > 0.0 && gi_visible(hit + n * 2.0, g.sun_dir.xyz, 8000.0)) {
        light += g.sun_rgb.rgb * ndl;
    }
    light += gi_point_light(pb, min(g.phase.w, uint(kGiMaxLights)), hit, n, seed);
    // Energy guard: one bright texel cannot run away through the bounce feedback.
    vec3 radiance = min(albedo * light, vec3(64.0));
    // Lava lights its surroundings in its own colour (about twice the sun's strength).
    if (glows) radiance += albedo * kGiLavaGlow;
    return radiance;
}

#endif
