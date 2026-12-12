cbuffer Ubo : register(b0) {
    float4x4 viewProj;
    float4 camPos;
    float4 fogParams;
    float4 misc;
    float4 day;
    float4 texSharp;
    float4 tileRect[128];
};
Texture2D<float4> atlas : register(t0);
SamplerState atlasSamp : register(s0);
Texture2D<float4> atlasSharp : register(t1);
SamplerState sharpSamp : register(s1);
struct PSIn {
    float4 params : TEXCOORD0;
    float4 extra : TEXCOORD1;
};
float4 PSMain(PSIn v) : SV_Target {
    float2 tileUV = v.params.xy;
    uint tex = (uint)(v.params.z + 0.5);
    float shade = pow(saturate(v.params.w / 255.0), 2.2);
    float dist = v.extra.x;
    float wrap = floor(v.extra.y + 0.5);
    float4 r = tileRect[tex];
    float2 px = r.xy + tileUV * r.zw / 16.0;
    float2 uv = px / float2(misc.y, misc.z);
    float t = saturate((dist - texSharp.x) / max(texSharp.y - texSharp.x, 0.001));
    float4 c;
    if (wrap < 0.5) {
        if (t <= 0.0) c = atlasSharp.SampleLevel(sharpSamp, uv, 0);
        else if (t >= 1.0) c = atlas.Sample(atlasSamp, uv);
        else c = lerp(atlasSharp.SampleLevel(sharpSamp, uv, 0), atlas.Sample(atlasSamp, uv), t);
    } else {
        float2 atlasSize = float2(misc.y, misc.z);
        float2 rel = uv * atlasSize - r.xy;
        if (fmod(wrap, 2.0) >= 1.0) rel.x = fmod(rel.x, r.z);
        if (wrap >= 2.0) rel.y = fmod(rel.y, r.w);
        float2 wuv = (r.xy + rel) / atlasSize;
        float2 dx = ddx(uv), dy = ddy(uv);
        c = lerp(atlasSharp.SampleGrad(sharpSamp, wuv, dx, dy), atlas.SampleGrad(atlasSamp, wuv, dx, dy), t);
    }
    if (c.a < 0.3) discard;
    float3 col = c.rgb * shade * day.x;
    float fog = saturate((dist - fogParams.x) / (fogParams.y - fogParams.x));
    float3 sky = lerp(float3(0.10, 0.13, 0.24), float3(fogParams.z, fogParams.w, misc.x), day.x);
    col = lerp(col, sky, fog);
    if (camPos.w > 0.5) {
        float3 waterCol = float3(0.06, 0.22, 0.40);
        float depth = saturate(dist / fogParams.y);
        col = lerp(col, waterCol, saturate(0.30 + depth * 0.70));
    }
    return float4(col, 1.0);
}
