#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require

// True 3D World-Space Volumetric Fire Bounding-Box Vertex Shader.
// Draws back-faces of each fire's 3D world bounding box (36 verts/instance) so every pixel
// covered by the fire volume is raymarched exactly once — even when the camera is inside the box.

struct VolFireParams {
    mat4 inv_view;        // column-major: PSP view (+Y up) -> world space (cm)
    mat4 view;            // column-major: world space (cm) -> PSP view (+Y up)
    vec4 proj_info;       // x = 1/p00, y = 1/p11, z = p10, w = p14
    vec4 vz_and_size;     // x = vz_scale, y = vz_center, z = full_w, w = full_h
    vec4 time_and_count;  // x = elapsed_sec (120 Hz), y = float(fire_count), z = 0, w = 0
    uvec4 slots;          // x = depth_slot, y = noise3d_slot, z = linear_sampler, w = 0
    vec4 fire_pos_rad[16];// xyz = world base center (cm), w = radius_xz (cm)
    vec4 fire_heights[4]; // 16 packed heights (cm), 4 per vec4
};

layout(buffer_reference, scalar, buffer_reference_align = 16) readonly buffer VolFireParamsBuf {
    VolFireParams p;
};

layout(push_constant) uniform VolFirePush {
    VolFireParamsBuf buf;
} pc;

layout(location = 0) flat out uint v_fire_idx;

// Unit cube [-1..+1] in X/Z, [0..+1] in Y; 12 triangles (36 verts), outward CCW winding.
const vec3 kCubePos[36] = vec3[36](
    // +Z (front)
    vec3(-1.0, 0.0,  1.0), vec3( 1.0, 0.0,  1.0), vec3( 1.0, 1.0,  1.0),
    vec3(-1.0, 0.0,  1.0), vec3( 1.0, 1.0,  1.0), vec3(-1.0, 1.0,  1.0),
    // -Z (back)
    vec3( 1.0, 0.0, -1.0), vec3(-1.0, 0.0, -1.0), vec3(-1.0, 1.0, -1.0),
    vec3( 1.0, 0.0, -1.0), vec3(-1.0, 1.0, -1.0), vec3( 1.0, 1.0, -1.0),
    // +X (right)
    vec3( 1.0, 0.0,  1.0), vec3( 1.0, 0.0, -1.0), vec3( 1.0, 1.0, -1.0),
    vec3( 1.0, 0.0,  1.0), vec3( 1.0, 1.0, -1.0), vec3( 1.0, 1.0,  1.0),
    // -X (left)
    vec3(-1.0, 0.0, -1.0), vec3(-1.0, 0.0,  1.0), vec3(-1.0, 1.0,  1.0),
    vec3(-1.0, 0.0, -1.0), vec3(-1.0, 1.0,  1.0), vec3(-1.0, 1.0, -1.0),
    // +Y (top)
    vec3(-1.0, 1.0,  1.0), vec3( 1.0, 1.0,  1.0), vec3( 1.0, 1.0, -1.0),
    vec3(-1.0, 1.0,  1.0), vec3( 1.0, 1.0, -1.0), vec3(-1.0, 1.0, -1.0),
    // -Y (bottom)
    vec3(-1.0, 0.0, -1.0), vec3( 1.0, 0.0, -1.0), vec3( 1.0, 0.0,  1.0),
    vec3(-1.0, 0.0, -1.0), vec3( 1.0, 0.0,  1.0), vec3(-1.0, 0.0,  1.0)
);

void main() {
    VolFireParams p = pc.buf.p;
    uint fi = uint(gl_InstanceIndex);
    v_fire_idx = fi;
    if (fi >= uint(p.time_and_count.y) || fi >= 16u) {
        gl_Position = vec4(2.0, 2.0, 2.0, 1.0);
        return;
    }

    vec4 pr = p.fire_pos_rad[fi];
    float h = p.fire_heights[fi >> 2u][fi & 3u];
    float rad = pr.w * 1.05;
    float hgt = h * 0.96;

    vec3 corner = kCubePos[gl_VertexIndex];
    vec3 world_pos = pr.xyz + vec3(corner.x * rad, corner.y * hgt - h * 0.03, corner.z * rad);
    vec3 vp = (p.view * vec4(world_pos, 1.0)).xyz; // PSP view (+Y up, -Z forward)

    // Proper homogeneous clip space: z = 0.5 * clip_w maps to NDC z = 0.5 for all points
    // in front of the camera, and hardware clips cleanly at the camera plane if inside the box.
    float p00 = 1.0 / max(abs(p.proj_info.x), 1e-5);
    float p11 = 1.0 / max(abs(p.proj_info.y), 1e-5);
    float clip_w = -vp.z;
    gl_Position = vec4(vp.x * p00, -vp.y * p11, 0.5 * clip_w, clip_w);
}
