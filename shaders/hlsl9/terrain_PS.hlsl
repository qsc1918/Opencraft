// SM3 地形像素着色器。tileRect 由 128x1 查找纹理 t2 代替常量数组。
// D3D9 没有 sRGB 渲染目标，末尾手动编码成显示空间。
sampler2D atlas : register(s0);
sampler2D atlasSharp : register(s1);
sampler2D tileTable : register(s2);
float4 camPos : register(c4);
float4 fogParams : register(c5);
float4 misc : register(c6);
float4 day : register(c7);
float4 texSharp : register(c8);

struct PSIn {
    float4 params : TEXCOORD0;
    float4 extra : TEXCOORD1;
};

float4 PSMain(PSIn v) : COLOR {
    float2 tileUV = v.params.xy;
    float texf = floor(v.params.z + 0.5);
    float shade = pow(saturate(v.params.w / 255.0), 2.2);
    float dist = v.extra.x;
    float wrap = floor(v.extra.y + 0.5);
    float4 r = tex2Dlod(tileTable, float4((texf + 0.5) / 128.0, 0.5, 0.0, 0.0));
    float2 atlasSize = float2(misc.y, misc.z);
    float2 uv = (r.xy + tileUV * r.zw / 16.0) / atlasSize;
    float t = saturate((dist - texSharp.x) / max(texSharp.y - texSharp.x, 0.001));
    // 平铺分支改写成"两条路都采样再插值"，避免 SM3 里在条件块内做 texld。
    float tiledX = (fmod(wrap, 2.0) >= 0.5) ? 1.0 : 0.0;
    float tiledY = (wrap >= 1.5) ? 1.0 : 0.0;
    float2 rel = uv * atlasSize - r.xy;
    rel.x = lerp(rel.x, fmod(rel.x, r.z), tiledX);
    rel.y = lerp(rel.y, fmod(rel.y, r.w), tiledY);
    float2 wuv = (r.xy + rel) / atlasSize;
    float tiled = saturate(tiledX + tiledY);
    float4 cs = lerp(tex2D(atlasSharp, uv), tex2D(atlasSharp, wuv), tiled);
    float4 cc = lerp(tex2D(atlas, uv), tex2D(atlas, wuv), tiled);
    float4 c = lerp(cs, cc, t);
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
