#version 330 core
#extension GL_ARB_separate_shader_objects : enable
// Mesa 等严格驱动要求显式启用该扩展，否则 location 限定符会导致编译失败。

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vTint;

uniform sampler2D menu;
layout(location = 0) out vec4 outColor;

void main() {
    outColor = texture(menu, vUV) * vTint;
}
