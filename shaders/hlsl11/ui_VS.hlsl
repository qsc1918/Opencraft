struct VSIn { float2 inPos : POSITION; float2 inUV : TEXCOORD0; float4 inTint : COLOR; };
// SV_Position 放最后：D3D 把位置落在 o0，插值量按声明顺序紧跟其后；
// 若位置写在最前，VS 的 TEXCOORD1 落在 o1 而 PS 的 TEXCOORD1 落在 v0，会整体错位一位。
struct VSOut { float2 uv : TEXCOORD0; float4 tint : TEXCOORD1; float4 pos : SV_Position; };
VSOut VSMain(VSIn input) {
    VSOut o;
    o.pos = float4(input.inPos, 0.0, 1.0);
    // 顶点里的 NDC 按 Vulkan 约定给（y 向下为正，屏幕顶部 y=-1）；D3D 的 NDC y 朝上，
    // 不翻转会把整层 UI 上下镜像：文字倒置、快捷栏跑到屏幕顶部。
    // 只翻 y 就够：翻转后顶点仍落在同一个屏幕像素，uv 跟着顶点走，贴图不会跟着倒。
    o.pos.y = -o.pos.y;
    o.uv = input.inUV;
    o.tint = input.inTint;
    return o;
}
