// SM3 天空顶点着色器：D3D9 没有 SV_VertexID，改由后端喂一个 3 顶点全屏三角形
// （顶点 p 为 (0,0)(2,0)(0,2)，等于 Vulkan 的 gl_VertexIndex 生成值）。
struct VSIn { float2 inPos : POSITION; float2 inUV : TEXCOORD0; };
struct VSOut { float2 uv : TEXCOORD0; float4 pos : POSITION; };

VSOut VSMain(VSIn input) {
    VSOut o;
    float2 ndc = input.inPos * 2.0 - 1.0;
    o.pos = float4(ndc.x, -ndc.y, 0.0, 1.0);
    o.uv = input.inPos;
    return o;
}
