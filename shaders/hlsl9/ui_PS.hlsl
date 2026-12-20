// SM3 UI 像素着色器：UI 段画在 8 位显示空间目标上（见 gfxD3D9UISpaceBegin）。
// 图集字节是 sRGB 存储，硬件解码成线性，所以要编回显示值再乘顶点色（显示值）。
sampler2D atlas : register(s0);

struct PSIn { float2 uv : TEXCOORD0; float4 tint : TEXCOORD1; };

float3 LinToSrgb(float3 c) {
    float3 lo = c * 12.92;
    float3 hi = 1.055 * pow(max(c, 0.0), 1.0 / 2.4) - 0.055;
    return lerp(lo, hi, step(0.0031308, c));
}

float4 PSMain(PSIn v) : COLOR {
    float4 c = tex2Dlod(atlas, float4(v.uv, 0.0, 0.0));
    return float4(LinToSrgb(c.rgb) * v.tint.rgb, c.a * v.tint.a);
}
