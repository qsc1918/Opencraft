#version 100
precision highp float;
precision highp int;

varying vec2 vUV;
varying float vShade;
varying float vDist;
varying vec4 vTileRect;
varying float vWrap;

uniform sampler2D atlas;
uniform vec4 camPos;
uniform vec4 fogParams;
uniform vec4 misc;
uniform vec4 day;

void main() {
    // 顶点 w 的标记：+1=U 平铺、+2=V 平铺、+4=岩浆。这两档没有位运算，用取模还原。
    float wf = floor(vWrap + 0.5);
    bool lava = wf >= 3.5;
    float t = lava ? wf - 4.0 : wf;
    bool wrapU = mod(t, 2.0) > 0.5;
    bool wrapV = t >= 1.5;
    vec4 c;
    if (!wrapU && !wrapV) {
        c = texture2D(atlas, vUV);
    } else {
        vec2 atlasSize = vec2(misc.y, misc.z);
        vec2 rel = vUV * atlasSize - vTileRect.xy;
        if (wrapU) rel.x = mod(rel.x, vTileRect.z);
        if (wrapV) rel.y = mod(rel.y, vTileRect.w);
        c = texture2D(atlas, (vTileRect.xy + rel) / atlasSize);
    }
    vec3 tint = lava ? vec3(1.0) : pow(vec3(0.40, 0.62, 1.10), vec3(2.2));
    vec3 col = pow(c.rgb, vec3(2.2)) * vShade * day.x * tint;
    float fog = clamp((vDist - fogParams.x) / (fogParams.y - fogParams.x), 0.0, 1.0);
    vec3 sky = mix(vec3(0.10, 0.13, 0.24), vec3(fogParams.z, fogParams.w, misc.x), day.x);
    col = mix(col, sky, fog);
    if (camPos.w > 0.5 && !lava) {
        vec3 waterCol = vec3(0.06, 0.22, 0.40);
        float depth = clamp(vDist / fogParams.y, 0.0, 1.0);
        col = mix(col, waterCol, clamp(0.30 + depth * 0.70, 0.0, 1.0));
    }
    gl_FragColor = vec4(pow(col, vec3(1.0 / 2.2)), lava ? 1.0 : 0.82);
}
