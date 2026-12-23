// Shared by the sun-shadow writers and readers (vk_shadows.hpp, VULKAN.md 4.9).

// BindlessDescriptors::kShadowCompareSampler: LESS_OR_EQUAL, bilinear where D32_SFLOAT allows it, white border.
const uint kShadowCompareSampler = 48u;

// Cascade 1 shares cascade 0's centre and light basis with 5x the footprint (105 m) and 2.5x the depth range
// (SunShadowMap::kFarXy, kFarZ), so its clip coordinates are cascade 0's rescaled.
vec3 far_cascade_clip(vec3 c0) {
    return vec3(c0.xy * 0.20, (c0.z - 0.5) * 0.4 + 0.5);
}

const vec2 kShadowPoisson4[4] = vec2[4](
    vec2(-0.613,  0.342), vec2( 0.728,  0.221),
    vec2(-0.241, -0.785), vec2( 0.412, -0.619)
);
