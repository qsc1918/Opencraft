#version 330 core
#extension GL_ARB_separate_shader_objects : enable
// Mesa 等严格驱动要求显式启用该扩展，否则 location 限定符会导致编译失败。

layout(location = 0) in vec2 vUV;
layout(location = 1) in vec4 vTint;

uniform sampler2D atlas;
layout(location = 0) out vec4 outColor;

// UI 整段画在"显示空间"目标上（见 renderer 的 UI 段）：顶点色和图集字节都是
// 显示值，直接相乘就是原版的混合结果。图集是 sRGB 格式，采样时被硬件解回线性，
// 所以要用同一条曲线编回显示值，否则图标会发暗。
vec3 linearToSrgb(vec3 c) {
    vec3 lo = c * 12.92;
    vec3 hi = 1.055 * pow(c, vec3(1.0 / 2.4)) - 0.055;
    return mix(lo, hi, step(vec3(0.0031308), c));
}

void main() {
    vec4 c = texture(atlas, vUV);
    outColor = vec4(linearToSrgb(c.rgb) * vTint.rgb, c.a * vTint.a);
}
