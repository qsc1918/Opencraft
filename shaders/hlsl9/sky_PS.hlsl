// SM3 天空像素着色器：c0=horizon、c1=zenith。
// D3D9 没有 sRGB 渲染目标，末尾手动编码。
float4 horizon : register(c0);
float4 zenith : register(c1);

struct PSIn { float2 uv : TEXCOORD0; };

float4 PSMain(PSIn v) : COLOR {
    float3 c = lerp(zenith.rgb, horizon.rgb, saturate(v.uv.y));
    if (horizon.a > 0.5) c = lerp(c, float3(0.05, 0.18, 0.34), 0.85);
    return float4(c, 1.0);
}
