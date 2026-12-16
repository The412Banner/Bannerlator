#version 450
// Fullscreen triangle for the present-time upscaler passes (present_upscale in metal_runtime.cpp). Draw 3 vertices.
//   glslc --target-env=vulkan1.1 -O -mfmt=num present_fullscreen.vert -o present_fullscreen.vert.spv.inc
void main() {
    const vec2 p = vec2(float((gl_VertexIndex << 1) & 2), float(gl_VertexIndex & 2));
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
