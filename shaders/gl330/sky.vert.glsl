#version 330 core
#extension GL_ARB_separate_shader_objects : enable
// Mesa 等严格驱动要求显式启用该扩展，否则 location 限定符会导致编译失败。

layout(location = 0) out vec2 vUV;

void main() {
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vUV = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
    gl_Position.y = -gl_Position.y;
}
