// Froxel grid shared by froxel_inject, froxel_integrate and lighting_composite (VK FroxelFog kWidth/kHeight/
// kDepth/kNearZ/kFarZ must match): 160x90 columns, 80 log-spaced slices from 0.7 m to 60 m.
#ifndef FROXEL_GRID_GLSL
#define FROXEL_GRID_GLSL
const float kFroxelNear = 70.0;
const float kFroxelFar = 6000.0;
const int kFroxelSlices = 80;
// Sky keeps the haze it had when the grid ended at 22 m.
const float kFroxelSkyDepth = 2200.0;

// Slice coordinate 0..1 of a view depth (log distribution).
float froxel_w(float z) {
    return log(z / kFroxelNear) / log(kFroxelFar / kFroxelNear);
}
#endif
