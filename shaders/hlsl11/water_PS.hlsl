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
    // 顶点 w 的位标记：1=U 平铺、2=V 平铺、4=岩浆
    int wf = (int)floor(v.extra.y + 0.5);
    bool lava = (wf & 4) != 0;
    float4 r = tileRect[tex];
    float2 px = r.xy + tileUV * r.zw / 16.0;
    float2 uv = px / float2(misc.y, misc.z);
    float4 c;
    if ((wf & 3) == 0) c = atlas.Sample(atlasSamp, uv);
    else {
        float2 atlasSize = float2(misc.y, misc.z);
        float2 rel = uv * atlasSize - r.xy;
        if ((wf & 1) != 0) rel.x = fmod(rel.x, r.z);
        if ((wf & 2) != 0) rel.y = fmod(rel.y, r.w);
        c = atlas.SampleGrad(atlasSamp, (r.xy + rel) / atlasSize, ddx(uv), ddy(uv));
    }
    float3 tint = lava ? float3(1.0, 1.0, 1.0) : pow(float3(0.40, 0.62, 1.10), float3(2.2, 2.2, 2.2));
    float3 col = c.rgb * shade * day.x * tint;
    float fog = saturate((dist - fogParams.x) / (fogParams.y - fogParams.x));
    float3 sky = lerp(float3(0.10, 0.13, 0.24), float3(fogParams.z, fogParams.w, misc.x), day.x);
    col = lerp(col, sky, fog);
    if (camPos.w > 0.5 && !lava) {
        float3 waterCol = float3(0.06, 0.22, 0.40);
        float depth = saturate(dist / fogParams.y);
        col = lerp(col, waterCol, saturate(0.30 + depth * 0.70));
    }
    return float4(col, lava ? 1.0 : 0.82);
}
