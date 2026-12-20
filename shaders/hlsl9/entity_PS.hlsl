// SM3 实体/掉落物像素着色器（无平铺、无 sharp 采样）。
sampler2D atlas : register(s0);
sampler2D tileTable : register(s2);
float4 camPos : register(c4);
float4 fogParams : register(c5);
float4 misc : register(c6);
float4 day : register(c7);

struct PSIn {
    float4 params : TEXCOORD0;
    float4 extra : TEXCOORD1;
};

float4 PSMain(PSIn v) : COLOR {
    float2 tileUV = v.params.xy;
    float texf = floor(v.params.z + 0.5);
    float shade = pow(saturate(v.params.w / 255.0), 2.2);
    float dist = v.extra.x;
    float4 r = tex2Dlod(tileTable, float4((texf + 0.5) / 128.0, 0.5, 0.0, 0.0));
    // 实体的 u/v 是 0..255 的贴图比例，要除以 256；地形的 0..16 才除 16。
    float2 uv = (r.xy + tileUV * r.zw / 256.0) / float2(misc.y, misc.z);
    float4 c = tex2D(atlas, uv);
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
