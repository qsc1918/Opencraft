cbuffer Ubo : register(b0) {
    float4x4 viewProj;
    float4 camPos;
    float4 fogParams;
    float4 misc;
    float4 day;
    float4 texSharp;
    float4 tileRect[128];
};
cbuffer Pc : register(b1) { float4 pcOrigin; };
struct VSIn { int4 inPos : POSITION; uint4 inMeta : TEXCOORD0; };
// SV_Position 放最后：D3D 把位置落在 o0，插值量按声明顺序紧跟其后；
// 若位置写在最前，VS 的 TEXCOORD1 落在 o1 而 PS 的 TEXCOORD1 落在 v0，会整体错位一位。
struct VSOut {
    float4 params : TEXCOORD0;
    float4 extra : TEXCOORD1;
    float4 pos : SV_Position;
};
VSOut VSMain(VSIn input) {
    VSOut o;
    // inPos 是 1/16 格的整数局部坐标，除以 16 还原为方块单位。
    float3 p = float3(input.inPos.xyz) / 16.0;
    float3 wp = p + pcOrigin.xyz;
    o.pos = mul(viewProj, float4(wp, 1.0));
    // Mat4::perspective 的 m[5] = -f 是给 Vulkan 的 y 朝下做补偿的（GL 档靠
    // gl_Position.y 取反抵消），D3D 的 NDC 本来就是 y 朝上，这里再翻一次。
    o.pos.y = -o.pos.y;
    o.params = float4((float)input.inMeta.x, (float)input.inMeta.y,
                      (float)input.inMeta.z, (float)input.inMeta.w);
    o.extra = float4(length(wp - camPos.xyz), 0.0, 0.0, 0.0);
    return o;
}
