// SM3 菜单顶点着色器：与 UI 相同（NDC 按 Vulkan 约定翻 y，再按 c10 补半像素）。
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
