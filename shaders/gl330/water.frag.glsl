#version 330 core
#extension GL_ARB_separate_shader_objects : enable
// Mesa 等严格驱动要求显式启用该扩展，否则 location 限定符会导致编译失败。
#define kMaxTiles 128

layout(location = 0) in vec2 vUV;
layout(location = 1) in float vShade;
layout(location = 2) in float vDist;
layout(location = 3) flat in vec4 vTileRect;
layout(location = 4) flat in float vWrap;

uniform sampler2D atlas;
uniform vec4 camPos;
uniform vec4 fogParams;
uniform vec4 misc;
uniform vec4 day;

layout(location = 0) out vec4 outColor;

void main() {
    // 顶点 w 的位标记：1=U 平铺、2=V 平铺、4=岩浆
    int wf = int(vWrap + 0.5);
    bool lava = (wf & 4) != 0;
    vec4 c;
    if ((wf & 3) == 0) {
        c = texture(atlas, vUV);
    } else {
        vec2 atlasSize = vec2(misc.y, misc.z);
        vec2 rel = vUV * atlasSize - vTileRect.xy;
        if ((wf & 1) != 0) rel.x = mod(rel.x, vTileRect.z);
        if ((wf & 2) != 0) rel.y = mod(rel.y, vTileRect.w);
        vec2 uv = (vTileRect.xy + rel) / atlasSize;
        c = textureGrad(atlas, uv, dFdx(vUV), dFdy(vUV));
    }
    vec3 tint = lava ? vec3(1.0) : pow(vec3(0.40, 0.62, 1.10), vec3(2.2));
    vec3 col = c.rgb * vShade * day.x * tint;
    float fog = clamp((vDist - fogParams.x) / (fogParams.y - fogParams.x), 0.0, 1.0);
    vec3 sky = mix(vec3(0.10, 0.13, 0.24), vec3(fogParams.z, fogParams.w, misc.x), day.x);
    col = mix(col, sky, fog);
    if (camPos.w > 0.5 && !lava) {
        vec3 waterCol = vec3(0.06, 0.22, 0.40);
        float depth = clamp(vDist / fogParams.y, 0.0, 1.0);
        col = mix(col, waterCol, clamp(0.30 + depth * 0.70, 0.0, 1.0));
    }
    outColor = vec4(col, lava ? 1.0 : 0.82);
}
