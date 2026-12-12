// SV_Position 放最后：D3D 把位置落在 o0，插值量按声明顺序紧跟其后；
// 若位置写在最前，VS 的 TEXCOORD1 落在 o1 而 PS 的 TEXCOORD1 落在 v0，会整体错位一位。
struct VSOut { float2 uv : TEXCOORD0; float4 pos : SV_Position; };
// 全屏三角形：顶点按 Vulkan 的 NDC 约定生成（y 向下为正），D3D 的 y 朝上，
// 不翻的话整个天空渐变会上下颠倒（地平线色跑到天顶、天顶色跑到地平线）。
// 只翻 pos.y、uv 跟着顶点走，渐变方向就对了——和 ui_VS 的修法一致。
VSOut VSMain(uint id : SV_VertexID) { VSOut o; float2 p = float2(float((id << 1) & 2), float(id & 2)); o.uv = p; float2 ndc = p * 2.0 - 1.0; o.pos = float4(ndc.x, -ndc.y, 0.0, 1.0); return o; }
