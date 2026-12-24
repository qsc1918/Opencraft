Texture2D<float4> atlas : register(t0);
SamplerState texSamp : register(s0);
struct PSIn { float2 uv : TEXCOORD0; float4 tint : TEXCOORD1; };

// UI 整段画在"显示空间"目标上（见 renderer 的 UI 段）：顶点色和图集字节都是
// 显示值，直接相乘就是原版的混合结果。图集是 sRGB 格式，采样时被硬件解回线性，
// 所以要用同一条曲线编回显示值，否则图标会发暗。
float3 LinearToSrgb(float3 c) {
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float4 PSMain(PSIn v) : SV_Target {
    float4 c = atlas.SampleLevel(texSamp, v.uv, 0);
    return float4(LinearToSrgb(c.rgb) * v.tint.rgb, c.a * v.tint.a);
}
