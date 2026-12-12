struct VSIn { float2 inPos : POSITION; float2 inUV : TEXCOORD0; float4 inTint : COLOR; };
// SV_Position 放最后：D3D 把位置落在 o0，插值量按声明顺序紧跟其后；
// 若位置写在最前，VS 的 TEXCOORD1 落在 o1 而 PS 的 TEXCOORD1 落在 v0，会整体错位一位。
struct VSOut { float2 uv : TEXCOORD0; float4 tint : TEXCOORD1; float4 pos : SV_Position; };
VSOut VSMain(VSIn input) {
    VSOut o;
    o.pos = float4(input.inPos, 0.0, 1.0);
    // 菜单是铺满屏幕的单个四边形，顶点同样按 Vulkan 约定给（屏幕顶部 y=-1）。
    // D3D 的 NDC y 朝上，不翻 y 时菜单纹理整体上下倒置（按钮文字镜像、按钮次序颠倒）。
    o.pos.y = -o.pos.y;
    o.uv = input.inUV;
    o.tint = input.inTint;
    return o;
}
