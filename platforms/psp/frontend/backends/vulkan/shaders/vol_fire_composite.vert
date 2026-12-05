#version 460

// Full-screen triangle for compositing the half-res volumetric fire.
void main() {
    vec2 p = vec2((gl_VertexIndex & 1) * 2.0, (gl_VertexIndex & 2) * 1.0);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
