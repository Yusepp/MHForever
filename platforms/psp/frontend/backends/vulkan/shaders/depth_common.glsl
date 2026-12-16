// Shared depth utilities for Forward-Z (guest VRAM targets, vz_and_size.x >= 0)
// and Reversed-Z D32_SFLOAT (native 3D targets, vz_and_size.x < 0).
// Encoding Reversed-Z in the sign bit of vz_and_size.x requires zero extra UBO fields.

bool depth_is_reversed(vec4 vz_and_size) {
    return vz_and_size.x < 0.0;
}

bool depth_is_sky(float d, vec4 vz_and_size) {
    if (vz_and_size.x < 0.0) {
        return d <= 0.00008 || d >= 0.99999;
    }
    return d >= 0.99992 || d <= 0.00001;
}

bool depth_is_sky_eps(float d, vec4 vz_and_size, float eps) {
    return (vz_and_size.x < 0.0) ? (d <= eps) : (d >= 1.0 - eps);
}

// Reconstructs positive eye-space distance from depth buffer sample `d`.
// In Reversed-Z, expands (1 - d) algebraically to preserve full float32 mantissa at far distances.
float depth_to_eye_z(float d, vec4 vz_and_size, vec4 proj_info) {
    float vz_scale = max(abs(vz_and_size.x), 1e-3);
    if (vz_and_size.x < 0.0) {
        float k = (65535.0 - vz_and_size.y) / vz_scale;
        float denom = (k + proj_info.z) - (65535.0 / vz_scale) * d;
        if (abs(denom) < 1e-7) denom = (denom >= 0.0 ? 1e-7 : -1e-7);
        return clamp(abs(proj_info.w / denom), 0.1, 20000.0);
    }
    float zn = (d * 65535.0 - vz_and_size.y) / vz_scale;
    float denom = zn + proj_info.z;
    if (abs(denom) < 1e-5) denom = (denom >= 0.0 ? 1e-5 : -1e-5);
    return clamp(abs(proj_info.w / denom), 0.1, 20000.0);
}
