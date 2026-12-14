// Diagnostic RGB444 tint in unused upper bits. Leave coverage and material IDs untouched.
vec3 audit_color(vec3 rgb, uint flags) {
    uint tint = flags >> 16;
    if (tint == 0u) return rgb;
    return mix(rgb, vec3((tint >> 8) & 15u, (tint >> 4) & 15u, tint & 15u) / 15.0, 0.8);
}
