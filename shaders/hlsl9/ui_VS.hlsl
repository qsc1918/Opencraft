// SM3 UI 顶点着色器：顶点 NDC 按 Vulkan 约定（y 向下为正），这里翻 y。
// D3D9 的采样点比 D3D10+ 偏半个像素，c10 由后端按视口填 (1/w, -1/h)，把顶点补回去，
// 否则整层 UI 会糊半像素、文字发虚。
float4 pcPixel : register(c10);

struct VSIn { float2 inPos : POSITION; float2 inUV : TEXCOORD0; float4 inTint : COLOR; };
struct VSOut { float2 uv : TEXCOORD0; float4 tint : TEXCOORD1; float4 pos : POSITION; };

VSOut VSMain(VSIn input) {
    VSOut o;
    o.pos = float4(input.inPos, 0.0, 1.0);
    o.pos.y = -o.pos.y;
    o.pos.x += pcPixel.x * o.pos.w;
    o.pos.y += pcPixel.y * o.pos.w;
    o.uv = input.inUV;
    o.tint = input.inTint;
    return o;
}
