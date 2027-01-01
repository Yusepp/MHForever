// Shared setup for the SMAA 1x compute passes (smaa_edges/smaa_weights/smaa_blend.comp).
// Ports third_party/smaa/SMAA.hlsl through SMAA_CUSTOM_SL. Every pass reads one SmaaParams
// (C++ vk::SmaaComputeParams); textures are passed as texture2D and combined with a clamp sampler at each lookup,
// linear like the reference HLSL4 port, point for SMAASample*Point.

#extension GL_EXT_nonuniform_qualifier : require
#extension GL_EXT_samplerless_texture_functions : require
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
#extension GL_GOOGLE_include_directive : require

layout(local_size_x = 8, local_size_y = 8, local_size_z = 1) in;

layout(set = 0, binding = 0) uniform texture2D u_textures[];
layout(set = 0, binding = 1) uniform sampler u_samplers[];
#ifdef SMAA_OUT_UNTYPED
layout(set = 1, binding = 0) uniform writeonly image2D u_out;
#else
#ifndef SMAA_OUT_FORMAT
#define SMAA_OUT_FORMAT rgba8
#endif
layout(set = 1, binding = 0, SMAA_OUT_FORMAT) uniform writeonly image2D u_out;
#endif

struct SmaaParams {
    uvec4 slots;    // x = color (LDR, gamma), y = edges, z = blend weights, w = area texture
    uvec4 samplers; // x = search texture, y = linear clamp sampler, z = point clamp sampler, w = 0
    uvec4 size;     // xy = pass size in pixels
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer SmaaParamsBuf {
    SmaaParams p;
};

layout(push_constant) uniform SmaaPush {
    SmaaParamsBuf buf;
} pc;

vec4 g_smaa_rt_metrics;
uint g_smaa_linear;
uint g_smaa_point;

#define SMAA_RT_METRICS g_smaa_rt_metrics
#define SMAA_PRESET_HIGH
#define SMAA_CUSTOM_SL
#define SMAA_INCLUDE_VS 1
#define SMAA_INCLUDE_PS 1

// Compute has no implicit derivatives, so every sample is an explicit LOD 0 lookup.
#define SMAA_LINEAR(tex) sampler2D(tex, u_samplers[g_smaa_linear])
#define SMAA_POINT(tex) sampler2D(tex, u_samplers[g_smaa_point])
#define SMAATexture2D(tex) texture2D tex
#define SMAATexturePass2D(tex) tex
#define SMAASampleLevelZero(tex, coord) textureLod(SMAA_LINEAR(tex), coord, 0.0)
#define SMAASampleLevelZeroPoint(tex, coord) textureLod(SMAA_POINT(tex), coord, 0.0)
#define SMAASampleLevelZeroOffset(tex, coord, offset) textureLodOffset(SMAA_LINEAR(tex), coord, 0.0, offset)
#define SMAASample(tex, coord) textureLod(SMAA_LINEAR(tex), coord, 0.0)
#define SMAASamplePoint(tex, coord) textureLod(SMAA_POINT(tex), coord, 0.0)
#define SMAASampleOffset(tex, coord, offset) textureLodOffset(SMAA_LINEAR(tex), coord, 0.0, offset)
#define SMAA_FLATTEN
#define SMAA_BRANCH
#define lerp(a, b, t) mix(a, b, t)
#define saturate(a) clamp(a, 0.0, 1.0)
#define mad(a, b, c) fma(a, b, c)
#define float2 vec2
#define float3 vec3
#define float4 vec4
#define int2 ivec2
#define int3 ivec3
#define int4 ivec4
#define bool2 bvec2
#define bool3 bvec3
#define bool4 bvec4
// The edge detection functions discard pixels without an edge; a compute pass stores zero edges instead.
#define discard return float2(0.0, 0.0)

#include "SMAA.hlsl"

#undef discard

// Sets SMAA_RT_METRICS, the samplers and the pixel's texcoord; returns false for invocations outside the pass.
bool smaa_begin(out ivec2 ip, out vec2 texcoord) {
    ip = ivec2(gl_GlobalInvocationID.xy);
    const vec2 alloc_sz = vec2(max(textureSize(u_textures[pc.buf.p.slots.x], 0), ivec2(1)));
    g_smaa_rt_metrics = vec4(1.0 / alloc_sz, alloc_sz);
    g_smaa_linear = pc.buf.p.samplers.y;
    g_smaa_point = pc.buf.p.samplers.z;
    texcoord = (vec2(ip) + 0.5) * g_smaa_rt_metrics.xy;
    return all(lessThan(uvec2(ip), pc.buf.p.size.xy));
}
