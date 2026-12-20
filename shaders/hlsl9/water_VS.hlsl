// SM3 水面顶点着色器（与地形同一套常量排布）。
float4x4 viewProj : register(c0);
float4 camPos : register(c4);
float4 pcOrigin : register(c9);

struct VSIn { float4 inPos : POSITION; float4 inMeta : TEXCOORD0; };
struct VSOut {
    float4 params : TEXCOORD0;
    float4 extra : TEXCOORD1;
    float4 pos : POSITION;
};

VSOut VSMain(VSIn input) {
    VSOut o;
    float3 p = input.inPos.xyz / 16.0;
    float3 wp = p + pcOrigin.xyz;
    o.pos = mul(viewProj, float4(wp, 1.0));
    o.pos.y = -o.pos.y;
    o.params = float4(input.inMeta.x, input.inMeta.y, input.inMeta.z, input.inMeta.w);
    o.extra = float4(length(wp - camPos.xyz), input.inPos.w, 0.0, 0.0);
    return o;
}
