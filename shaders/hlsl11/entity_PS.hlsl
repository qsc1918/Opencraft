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
struct PSIn {
    float4 params : TEXCOORD0;
    float4 extra : TEXCOORD1;
};
float4 PSMain(PSIn v) : SV_Target {
    float2 tileUV = v.params.xy;
    uint tex = (uint)(v.params.z + 0.5);
    float shade = pow(saturate(v.params.w / 255.0), 2.2);
    float dist = v.extra.x;
    float wrap = v.extra.y;
    float4 r = tileRect[tex];
    // 实体的 u/v 是 0..255 的贴图比例，要除以 256；地形的 0..16 才除 16。
    float2 px = r.xy + tileUV * r.zw / 256.0;
    float2 uv = px / float2(misc.y, misc.z);
    float4 c = atlas.Sample(atlasSamp, uv);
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
