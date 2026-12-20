// 最终输出 pass 的顶点着色器。位置和 uv 都在 CPU 侧按像素中心预算好，
// 这里只做直通，不再依赖任何矩阵或视口尺寸常量。
struct VSIn { float2 inPos : POSITION; float2 inUV : TEXCOORD0; };
struct VSOut { float2 uv : TEXCOORD0; float4 pos : POSITION; };

VSOut VSMain(VSIn input) {
    VSOut o;
    o.pos = float4(input.inPos, 0.0, 1.0);
    o.uv = input.inUV;
    return o;
}
