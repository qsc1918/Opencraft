// SM3 菜单像素着色器：菜单画布是 sRGB 存储，硬件解码后透明混色在线性空间做，
// 最后编回显示值（D3D11 靠 sRGB 目标自动完成这一步）。
sampler2D menu : register(s0);

struct PSIn { float2 uv : TEXCOORD0; float4 tint : TEXCOORD1; };

float4 PSMain(PSIn v) : COLOR {
    float4 c = tex2Dlod(menu, float4(v.uv, 0.0, 0.0)) * v.tint;
    return float4(c.rgb, c.a);
}
