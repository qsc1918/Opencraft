// 最终输出 pass 的像素着色器：把线性浮点渲染目标编成 sRGB 显示值。
// alpha 原样透传，不做 gamma。
sampler2D src : register(s0);

float3 LinearToSrgb(float3 c) {
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

struct PSIn { float2 uv : TEXCOORD0; };

float4 PSMain(PSIn v) : COLOR {
    float4 c = tex2D(src, v.uv);
    return float4(LinearToSrgb(saturate(c.rgb)), saturate(c.a));
}
