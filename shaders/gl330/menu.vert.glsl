#version 330 core
#extension GL_ARB_separate_shader_objects : enable
// Mesa 等严格驱动要求显式启用该扩展，否则 location 限定符会导致编译失败。

layout(location = 0) in vec2 inPos;
layout(location = 1) in vec2 inUV;
layout(location = 2) in vec4 inTint;

layout(location = 0) out vec2 vUV;
layout(location = 1) out vec4 vTint;

void main() {
    gl_Position = vec4(inPos, 0.0, 1.0);
    gl_Position.y = -gl_Position.y;
    vUV = inUV;
    vTint = inTint;
}
