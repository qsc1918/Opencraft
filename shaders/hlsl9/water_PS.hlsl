// SM3 水面像素着色器。没有位运算，wf 的 1/2/4 位标记用 fmod/floor 算术还原。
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
    // 顶点 w 的位标记：1=U 平铺、2=V 平铺、4=岩浆
    float wf = floor(v.extra.y + 0.5);
    float lava = (wf >= 3.5) ? 1.0 : 0.0;
    float tiledX = (fmod(wf, 2.0) >= 0.5) ? 1.0 : 0.0;
    float tiledY = (fmod(floor(wf * 0.5), 2.0) >= 0.5) ? 1.0 : 0.0;
    float4 r = tex2Dlod(tileTable, float4((texf + 0.5) / 128.0, 0.5, 0.0, 0.0));
    float2 atlasSize = float2(misc.y, misc.z);
    float2 uv = (r.xy + tileUV * r.zw / 16.0) / atlasSize;
    float2 rel = uv * atlasSize - r.xy;
    rel.x = lerp(rel.x, fmod(rel.x, r.z), tiledX);
    rel.y = lerp(rel.y, fmod(rel.y, r.w), tiledY);
    float2 wuv = (r.xy + rel) / atlasSize;
    float4 c = lerp(tex2D(atlas, uv), tex2D(atlas, wuv), saturate(tiledX + tiledY));
    float3 tint = lerp(pow(float3(0.40, 0.62, 1.10), float3(2.2, 2.2, 2.2)), float3(1.0, 1.0, 1.0), lava);
    float3 col = c.rgb * shade * day.x * tint;
    float fog = saturate((dist - fogParams.x) / (fogParams.y - fogParams.x));
    float3 sky = lerp(float3(0.10, 0.13, 0.24), float3(fogParams.z, fogParams.w, misc.x), day.x);
    col = lerp(col, sky, fog);
    if (camPos.w > 0.5 && lava < 0.5) {
        float3 waterCol = float3(0.06, 0.22, 0.40);
        float depth = saturate(dist / fogParams.y);
        col = lerp(col, waterCol, saturate(0.30 + depth * 0.70));
    }
    return float4(col, lerp(0.82, 1.0, lava));
}
