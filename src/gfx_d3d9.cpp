// 独立 D3D9 后端：SM3 着色器 + 没有 sRGB 渲染目标，场景在像素着色器里手动编码。
// 和 D3D11 档的差异全部来自 D3D9 的硬限制，不是省事：
//   1. ps_3_0 只有 224 个常量寄存器，tileRect[128] 塞不进去，改用 128x1 查找纹理 t2。
//   2. SM3 没有位运算，水面顶点的平铺/岩浆标记用 fmod/floor 还原。
//   3. 没有 SV_VertexID，天空改成后端自建的三顶点全屏三角形。
//   4. 没有 sRGB 渲染目标，像素着色器末尾手动走 LinearToSrgb 分段曲线。
//   5. 半透明混色发生在显示空间（D3D11 档在 sRGB 目标上是线性空间），这是格式决定的。
//   6. D3D9 的采样点比 D3D10+ 偏半个像素，UI/菜单顶点在 c10 里补回来，否则文字会糊。
// 运行库按需加载，显式 --renderer d3d9 才初始化，其他档位的启动路径不受影响。
#define GFX_SHIM_IMPL
#include "gfx_shim.hpp"
#include "vk.hpp"
#include "window.hpp"
#include "platform.hpp"
#include <windows.h>
#include <d3d9.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <unordered_map>
#include <vector>

#ifdef _MSC_VER
#define WINAPI_CC __stdcall
#else
#define WINAPI_CC __attribute__((stdcall))
#endif

namespace {

using Create9Fn = IDirect3D9* (WINAPI_CC *)(UINT);
using CompileFn = HRESULT (WINAPI_CC *)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
    ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3D10Blob**, ID3D10Blob**);

HMODULE g_d3d9Module = nullptr;
HMODULE g_compilerModule = nullptr;
Create9Fn g_create9 = nullptr;
CompileFn g_compile = nullptr;

IDirect3D9* g_d3d = nullptr;
IDirect3DDevice9* g_device = nullptr;
IDirect3DTexture9* g_rtTex = nullptr;
IDirect3DSurface9* g_rtSurf = nullptr;
IDirect3DSurface9* g_depth = nullptr;
IDirect3DSurface9* g_sysmem = nullptr;
IDirect3DTexture9* g_tileTex = nullptr;
IDirect3DVertexBuffer9* g_skyVB = nullptr;
IDirect3DVertexDeclaration9* g_skyDecl = nullptr;
// 最终输出：离屏目标是线性浮点，Present 前用全屏 quad 编一次 sRGB 写进后台缓冲。
IDirect3DSurface9* g_encodeSurf = nullptr;
IDirect3DVertexBuffer9* g_encodeVB = nullptr;
IDirect3DVertexDeclaration9* g_encodeDecl = nullptr;
IDirect3DVertexShader9* g_encodeVS = nullptr;
IDirect3DPixelShader9* g_encodePS = nullptr;
VkBuffer g_pendingShotBuf = VK_NULL_HANDLE;
// 本帧 UI 段是否已经画在 8 位中转表面 g_encodeSurf 上（画了就不用再编一次世界）。
bool g_uiDrawn = false;
VkCtx* g_ctx = nullptr;
bool g_initialized = false;
bool g_firstFrameDone = false;
bool g_inScene = false;
int g_frameSerial = 0;
int g_devGen = 0;
int g_rtW = 0, g_rtH = 0;
uint64_t g_nextHandle = 0x1000;
VkImage g_swapImageHandle = VK_NULL_HANDLE;
VkPipeline g_boundPipeline = VK_NULL_HANDLE;
UINT g_boundVBVertices = 0;  // 当前顶点流的顶点数，DrawIndexedPrimitive 的 NumVertices 要用真实值
VkBuffer g_boundVBHandle = VK_NULL_HANDLE;
VkBuffer g_boundIBHandle = VK_NULL_HANDLE;
VkDescriptorSet g_boundSet = VK_NULL_HANDLE;
std::vector<uint8_t> g_tableCopy;
D3DPRESENT_PARAMETERS g_pp = {};

uint64_t NextHandle() { return g_nextHandle++; }

template<typename T> T* Find(std::unordered_map<uint64_t, T>& map, uint64_t key) {
    auto it = map.find(key);
    return it == map.end() ? nullptr : &it->second;
}

struct BufferRec {
    size_t size = 0;
    std::vector<uint8_t> cpu;
    IDirect3DVertexBuffer9* vb = nullptr;
    IDirect3DIndexBuffer9* ib = nullptr;
    VkBufferUsageFlags usage = 0;
    bool uploaded = false;
    bool dynamic = false;
    int lastUploadFrame = -1;
    int lastUploadFrameIB = -1; // 同一个缓冲可能既当顶点又当索引，两种要各记一份
    size_t indexOff = size_t(-1); // 索引数据在共用缓冲里的起始字节
    size_t ibBytes = 0;
    int gen = -1; // 设备 Reset 过就重建 D3D9 资源
};
struct MemRec {
    size_t size = 0;
    VkBuffer buffer = VK_NULL_HANDLE;
    VkImage image = VK_NULL_HANDLE;
    std::vector<uint8_t> cpu;
};
struct ImageRec {
    int w = 0, h = 0;
    uint32_t mips = 1;
    bool srgb = false;
    IDirect3DTexture9* tex = nullptr;
    // 每级一份 CPU 影子：图集 mip 链是渲染层用 vkCmdBlitImage 自己缩的，
    // D3D9 没有对应的 GPU 缩放路径可依赖，只能在 CPU 上缩完再 LockRect 上传。
    std::vector<std::vector<uint8_t>> shadow;
    std::vector<int> sw, sh;
};
struct SamplerRec {
    bool aniso = false;
    bool point = false;
    bool mipLinear = true;
    float minLod = 0.0f;
    float maxLod = 1000.0f;
    int maxAniso = 1;
};
struct ViewRec { VkImage image = VK_NULL_HANDLE; };
struct DescSetRec {
    std::unordered_map<uint32_t, VkBuffer> buffers;
    std::unordered_map<uint32_t, VkImageView> images;
    std::unordered_map<uint32_t, VkSampler> samplers;
};
struct PipelineRec {
    IDirect3DVertexShader9* vs = nullptr;
    IDirect3DPixelShader9* ps = nullptr;
    IDirect3DVertexDeclaration9* decl = nullptr;
    int kind = 0; // 0=天空 1=整数顶点 2=UI
    bool blend = false;
    bool depthTest = true;
    bool depthWrite = true;
    bool cullNone = false;
    std::string name;
};

std::unordered_map<uint64_t, BufferRec> g_buffers;
std::unordered_map<uint64_t, MemRec> g_mems;
std::unordered_map<uint64_t, ImageRec> g_images;
std::unordered_map<uint64_t, SamplerRec> g_samplers;
std::unordered_map<uint64_t, DescSetRec> g_sets;
std::unordered_map<uint64_t, PipelineRec> g_pipelines;
std::unordered_map<uint64_t, ViewRec> g_views;
std::unordered_map<uint64_t, uint64_t> g_pipelineLayouts;

bool LoadProcs() {
    g_d3d9Module = LoadLibraryA("d3d9.dll");
    g_compilerModule = LoadLibraryA("d3dcompiler_47.dll");
    if (!g_d3d9Module || !g_compilerModule) {
        fprintf(stderr, "[d3d9] 系统缺少 d3d9.dll / d3dcompiler_47.dll\n");
        return false;
    }
    g_create9 = (Create9Fn)(void*)GetProcAddress(g_d3d9Module, "Direct3DCreate9");
    g_compile = (CompileFn)(void*)GetProcAddress(g_compilerModule, "D3DCompile");
    if (!g_create9 || !g_compile) {
        fprintf(stderr, "[d3d9] 无法解析 Direct3DCreate9 / D3DCompile 入口\n");
        return false;
    }
    return true;
}

float SrgbToLin(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    return c <= 0.04045f ? c / 12.92f : powf((c + 0.055f) / 1.055f, 2.4f);
}
uint8_t LinToSrgbByte(float c) {
    if (c <= 0.0f) return 0;
    if (c >= 1.0f) return 255;
    float s = c <= 0.0031308f ? c * 12.92f : 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
    int v = (int)(s * 255.0f + 0.5f);
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

void ReleaseTargets() {
    if (g_sysmem) { g_sysmem->Release(); g_sysmem = nullptr; }
    if (g_depth) { g_depth->Release(); g_depth = nullptr; }
    if (g_rtSurf) { g_rtSurf->Release(); g_rtSurf = nullptr; }
    if (g_rtTex) { g_rtTex->Release(); g_rtTex = nullptr; }
    if (g_encodeSurf) { g_encodeSurf->Release(); g_encodeSurf = nullptr; }
    if (g_encodeVB) { g_encodeVB->Release(); g_encodeVB = nullptr; }
}

// 最终编码用的全屏 quad。D3D9 没有 gl_VertexID，也不用 -0.5 那套半像素补偿：
// 它的像素中心就在 x+0.5，uv = x/w 正好让像素中心命中 texel 中心，所以顶点直接取 ±1。
void BuildEncodeQuad(int w, int h) {
    (void)w; (void)h;
    struct V { float x, y, u, v; };
    const V verts[4] = {
        {-1.0f,  1.0f, 0.0f, 0.0f},
        { 1.0f,  1.0f, 1.0f, 0.0f},
        {-1.0f, -1.0f, 0.0f, 1.0f},
        { 1.0f, -1.0f, 1.0f, 1.0f},
    };
    if (g_encodeVB) { g_encodeVB->Release(); g_encodeVB = nullptr; }
    if (FAILED(g_device->CreateVertexBuffer(sizeof(verts), D3DUSAGE_WRITEONLY, 0,
                                            D3DPOOL_MANAGED, &g_encodeVB, nullptr))) {
        g_encodeVB = nullptr;
        return;
    }
    void* p = nullptr;
    if (SUCCEEDED(g_encodeVB->Lock(0, 0, &p, 0)) && p) {
        memcpy(p, verts, sizeof(verts));
        g_encodeVB->Unlock();
    }
}

// 把线性浮点目标编一次 sRGB，写进 dst（后台缓冲或 8 位中转表面）。
void EncodeTo(IDirect3DSurface9* dst, int w, int h) {
    if (!dst || !g_rtTex || !g_encodeVB || !g_encodeVS || !g_encodePS) return;
    const bool own = !g_inScene;
    if (own) g_device->BeginScene();
    g_device->SetRenderTarget(0, dst);
    g_device->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp = {0, 0, (DWORD)w, (DWORD)h, 0.0f, 1.0f};
    g_device->SetViewport(&vp);
    g_device->SetVertexDeclaration(g_encodeDecl);
    g_device->SetVertexShader(g_encodeVS);
    g_device->SetPixelShader(g_encodePS);
    g_device->SetStreamSource(0, g_encodeVB, 0, 16);
    g_device->SetIndices(nullptr);
    g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
    g_device->SetRenderState(D3DRS_CULLMODE, D3DCULL_NONE);
    g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, FALSE);
    g_device->SetRenderState(D3DRS_ALPHATESTENABLE, FALSE);
    g_device->SetRenderState(D3DRS_ZENABLE, D3DZB_FALSE);
    g_device->SetRenderState(D3DRS_SCISSORTESTENABLE, FALSE);
    g_device->SetTexture(0, g_rtTex);
    g_device->SetSamplerState(0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
    g_device->SetSamplerState(0, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
    g_device->SetSamplerState(0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
    g_device->SetSamplerState(0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    g_device->SetSamplerState(0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    // 源是线性浮点，不能再让采样器做 sRGB 解码。
    g_device->SetSamplerState(0, D3DSAMP_SRGBTEXTURE, FALSE);
    g_device->DrawPrimitive(D3DPT_TRIANGLESTRIP, 0, 2);
    if (own) g_device->EndScene();
    // 状态被打乱了，下一帧的 CmdBindPipeline/CmdSetViewport 会重设，这里只需作废缓存。
    g_boundPipeline = VK_NULL_HANDLE;
}

bool CreateTargets(int w, int h) {
    ReleaseTargets();
    w = std::max(1, w);
    h = std::max(1, h);
    // 线性浮点目标：半透明混合在真正的线性空间做，和 D3D11/D3D12 的 sRGB 目标等价。
    // 8 位 A8R8G8B8 会在显示空间混合，黑 alpha 0.85 叠白会明显偏暗。
    if (FAILED(g_device->CreateTexture((UINT)w, (UINT)h, 1, D3DUSAGE_RENDERTARGET,
                                       D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_rtTex, nullptr))) {
        fprintf(stderr, "[d3d9] 线性渲染目标创建失败 (%dx%d)\n", w, h);
        return false;
    }
    if (FAILED(g_rtTex->GetSurfaceLevel(0, &g_rtSurf))) return false;
    if (FAILED(g_device->CreateDepthStencilSurface((UINT)w, (UINT)h, D3DFMT_D24S8,
                                                   D3DMULTISAMPLE_NONE, 0, TRUE, &g_depth, nullptr))) {
        fprintf(stderr, "[d3d9] 深度缓冲创建失败 (%dx%d)\n", w, h);
        return false;
    }
    // 编码后的 8 位中转表面，既是回读源也是截图路径的统一出口。
    if (FAILED(g_device->CreateRenderTarget((UINT)w, (UINT)h, D3DFMT_A8R8G8B8,
                                            D3DMULTISAMPLE_NONE, 0, FALSE, &g_encodeSurf, nullptr))) {
        fprintf(stderr, "[d3d9] 编码中转表面创建失败 (%dx%d)\n", w, h);
        return false;
    }
    // 截图/回读用的系统内存表面，A8R8G8B8 在内存里就是 BGRA，和 shim 约定一致。
    if (FAILED(g_device->CreateOffscreenPlainSurface((UINT)w, (UINT)h, D3DFMT_A8R8G8B8,
                                                     D3DPOOL_SYSTEMMEM, &g_sysmem, nullptr))) {
        fprintf(stderr, "[d3d9] 回读表面创建失败 (%dx%d)\n", w, h);
        return false;
    }
    BuildEncodeQuad(w, h);
    g_rtW = w;
    g_rtH = h;
    return true;
}

// RGBA 影子 → A8R8G8B8 纹理某级（内存顺序 BGRA，必须交换）。
bool UploadLevel(IDirect3DTexture9* tex, UINT level, const uint8_t* rgba, int w, int h) {
    if (!tex || !rgba) return false;
    D3DLOCKED_RECT lr = {};
    if (FAILED(tex->LockRect(level, &lr, nullptr, 0))) return false;
    for (int y = 0; y < h; y++) {
        uint8_t* d = (uint8_t*)lr.pBits + (size_t)y * (size_t)lr.Pitch;
        const uint8_t* s = rgba + (size_t)y * (size_t)w * 4;
        for (int x = 0; x < w; x++) {
            d[x * 4 + 0] = s[x * 4 + 2];
            d[x * 4 + 1] = s[x * 4 + 1];
            d[x * 4 + 2] = s[x * 4 + 0];
            d[x * 4 + 3] = s[x * 4 + 3];
        }
    }
    tex->UnlockRect(level);
    return true;
}

bool CreateGpuBuffer(BufferRec& rec, bool index) {
    UINT len = (UINT)std::max<size_t>(16, rec.size);
    if (index) {
        if (rec.ib) { rec.ib->Release(); rec.ib = nullptr; }
        if (FAILED(g_device->CreateIndexBuffer(len, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
                                               D3DFMT_INDEX32, D3DPOOL_DEFAULT, &rec.ib, nullptr)))
            return false;
    } else {
        if (rec.vb) { rec.vb->Release(); rec.vb = nullptr; }
        if (FAILED(g_device->CreateVertexBuffer(len, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY,
                                                0, D3DPOOL_DEFAULT, &rec.vb, nullptr)))
            return false;
    }
    rec.gen = g_devGen;
    return true;
}

void UploadBuffer(VkBuffer handle, bool asIndex) {
    BufferRec* b = Find(g_buffers, (uint64_t)handle);
    if (!b || b->cpu.empty()) return;
    // 渲染层的区块缓冲只用 VK_BUFFER_USAGE_VERTEX_BUFFER_BIT|INDEX_BUFFER_BIT 一个对象
    // 同时当顶点和索引用，所以这里按"这次拿它当什么"来决定建哪一种 D3D9 缓冲，
    // 不能只看 usage 位（否则顶点流永远是空的）。
    int& lastFrame = asIndex ? b->lastUploadFrameIB : b->lastUploadFrame;
    if (lastFrame == g_frameSerial) return;
    // 顶点/索引缓冲会从对象池复用并原地改写 CPU 副本，渲染层不会调 Unmap，
    // 所以不能按"已上传"跳过，否则复用后画的是上一块区块的几何。
    if (b->gen != g_devGen || (asIndex ? !b->ib : !b->vb)) {
        if (!CreateGpuBuffer(*b, asIndex)) {
            fprintf(stderr, "[d3d9] %s缓冲创建失败 (%zu 字节)\n", asIndex ? "索引" : "顶点", b->size);
            return;
        }
    }
    void* p = nullptr;
    HRESULT hr = asIndex ? b->ib->Lock(0, 0, &p, D3DLOCK_DISCARD)
                         : b->vb->Lock(0, 0, &p, D3DLOCK_DISCARD);
    if (FAILED(hr)) {
        // 设备丢过（Reset/全屏切换）时 D3D9 资源已失效，重建一次再试。
        if (!CreateGpuBuffer(*b, asIndex)) return;
        hr = asIndex ? b->ib->Lock(0, 0, &p, D3DLOCK_DISCARD)
                     : b->vb->Lock(0, 0, &p, D3DLOCK_DISCARD);
        if (FAILED(hr)) return;
    }
    memcpy(p, b->cpu.data(), b->cpu.size());
    if (asIndex) b->ib->Unlock(); else b->vb->Unlock();
    lastFrame = g_frameSerial;
    b->uploaded = true;
}

std::string ShaderPath(const std::string& dir, const std::string& base, const char* suffix) {
    std::string p = dir + "/hlsl9/" + base + suffix + ".hlsl";
    if (!vkutil::readFile(p).empty()) return p;
    return std::string("shaders/hlsl9/") + base + suffix + ".hlsl";
}

ID3D10Blob* CompileShader(const std::string& path, const char* entry, const char* target) {
    auto src = vkutil::readFile(path);
    if (src.empty()) { fprintf(stderr, "[d3d9] 找不到着色器 %s\n", path.c_str()); return nullptr; }
    ID3D10Blob* code = nullptr;
    ID3D10Blob* error = nullptr;
    HRESULT hr = g_compile(src.data(), src.size(), path.c_str(), nullptr, nullptr,
                           entry, target, 0, 0, &code, &error);
    if (FAILED(hr)) {
        if (error) {
            fprintf(stderr, "[d3d9] %s 编译失败: %s\n", path.c_str(), (const char*)error->GetBufferPointer());
            error->Release();
        }
        if (code) code->Release();
        return nullptr;
    }
    if (error) {
        const char* msg = (const char*)error->GetBufferPointer();
        if (*msg) fprintf(stderr, "[d3d9] %s 警告: %s\n", path.c_str(), msg);
        error->Release();
    }
    return code;
}

int ClassifyShader(const std::string& base) {
    if (base.find("terrain") != std::string::npos || base.find("water") != std::string::npos ||
        base.find("entity") != std::string::npos) return 1;
    if (base.find("ui") != std::string::npos || base.find("menu") != std::string::npos) return 2;
    return 0;
}

const D3DVERTEXELEMENT9 kDeclInt[] = {
    {0, 0, D3DDECLTYPE_SHORT4, 0, D3DDECLUSAGE_POSITION, 0},
    {0, 8, D3DDECLTYPE_UBYTE4, 0, D3DDECLUSAGE_TEXCOORD, 0},
    D3DDECL_END()
};
const D3DVERTEXELEMENT9 kDeclUI[] = {
    {0, 0, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_POSITION, 0},
    {0, 8, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0},
    {0, 16, D3DDECLTYPE_FLOAT4, 0, D3DDECLUSAGE_COLOR, 0},
    D3DDECL_END()
};
const D3DVERTEXELEMENT9 kDeclSky[] = {
    {0, 0, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_POSITION, 0},
    {0, 8, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0},
    D3DDECL_END()
};

void ApplyStates(const PipelineRec& p) {
    g_device->SetVertexDeclaration(p.decl);
    g_device->SetVertexShader(p.vs);
    g_device->SetPixelShader(p.ps);
    g_device->SetRenderState(D3DRS_LIGHTING, FALSE);
    g_device->SetRenderState(D3DRS_SPECULARENABLE, FALSE);
    // D3D11 档用 FrontCounterClockwise=TRUE，正面是 CCW；这里的顶点着色器把
    // 裁剪空间 y 取反（补 Mat4::perspective 的 Vulkan 补偿），绕序跟着翻成 CW，
    // 所以"剔除背面"对应剔除 CCW。
    g_device->SetRenderState(D3DRS_CULLMODE, p.cullNone ? D3DCULL_NONE : D3DCULL_CW);
    g_device->SetRenderState(D3DRS_ALPHABLENDENABLE, p.blend ? TRUE : FALSE);
    g_device->SetRenderState(D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
    g_device->SetRenderState(D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
    g_device->SetRenderState(D3DRS_BLENDOP, D3DBLENDOP_ADD);
    g_device->SetRenderState(D3DRS_ZENABLE, p.depthTest ? TRUE : FALSE);
    g_device->SetRenderState(D3DRS_ZWRITEENABLE, p.depthWrite ? TRUE : FALSE);
    g_device->SetRenderState(D3DRS_ZFUNC, D3DCMP_LESSEQUAL);
}

void ApplySampler(UINT stage, const SamplerRec* s, bool srgb) {
    g_device->SetSamplerState(stage, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
    g_device->SetSamplerState(stage, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
    g_device->SetSamplerState(stage, D3DSAMP_ADDRESSW, D3DTADDRESS_CLAMP);
    // 图集是 sRGB 存储，打开 SRGBTEXTURE 让硬件解码成线性，和 Vulkan/D3D11 一致。
    g_device->SetSamplerState(stage, D3DSAMP_SRGBTEXTURE, srgb ? TRUE : FALSE);
    if (!s) {
        g_device->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
        g_device->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        g_device->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
        g_device->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, 1);
        return;
    }
    if (s->aniso) {
        g_device->SetSamplerState(stage, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC);
        g_device->SetSamplerState(stage, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR);
        g_device->SetSamplerState(stage, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
        g_device->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, (DWORD)std::max(1, s->maxAniso));
    } else {
        D3DTEXTUREFILTERTYPE f = s->point ? D3DTEXF_POINT : D3DTEXF_LINEAR;
        g_device->SetSamplerState(stage, D3DSAMP_MINFILTER, f);
        g_device->SetSamplerState(stage, D3DSAMP_MAGFILTER, f);
        g_device->SetSamplerState(stage, D3DSAMP_MIPFILTER, s->mipLinear ? D3DTEXF_LINEAR : D3DTEXF_POINT);
        g_device->SetSamplerState(stage, D3DSAMP_MAXANISOTROPY, 1);
    }
}

// 把 b0 的前 144 字节按 c0..c8 交给 VS/PS；tileRect（146 字节起，2048 字节）
// 交给 128x1 查找纹理。
void UploadTileTable(const uint8_t* ubo, size_t size) {
    if (!g_tileTex || size < 144 + 2048) return;
    if (g_tableCopy.size() != 2048) g_tableCopy.assign(2048, 0);
    if (memcmp(g_tableCopy.data(), ubo + 144, 2048) == 0) return;
    memcpy(g_tableCopy.data(), ubo + 144, 2048);
    D3DLOCKED_RECT lr = {};
    if (FAILED(g_tileTex->LockRect(0, &lr, nullptr, D3DLOCK_DISCARD))) return;
    memcpy(lr.pBits, g_tableCopy.data(), 2048);
    g_tileTex->UnlockRect(0);
}

void ApplyDescriptorSet() {
    PipelineRec* pipe = Find(g_pipelines, (uint64_t)g_boundPipeline);
    DescSetRec* set = Find(g_sets, (uint64_t)g_boundSet);
    if (!pipe || !set) return;
    auto b0 = set->buffers.find(0);
    if (b0 != set->buffers.end()) {
        BufferRec* br = Find(g_buffers, (uint64_t)b0->second);
        if (br && br->cpu.size() >= 16) {
            UINT n = (UINT)std::min<size_t>(br->cpu.size() / 16, 9);
            const float* f = (const float*)br->cpu.data();
            g_device->SetVertexShaderConstantF(0, f, n);
            g_device->SetPixelShaderConstantF(0, f, n);
            if (pipe->kind == 1) UploadTileTable(br->cpu.data(), br->cpu.size());
        }
    }
    int count = pipe->kind == 1 ? 2 : (pipe->kind == 2 ? 1 : 0);
    int baseBinding = pipe->kind == 1 ? 1 : 0;
    for (int i = 0; i < count; i++) {
        auto im = set->images.find((uint32_t)(baseBinding + i));
        ViewRec* view = im == set->images.end() ? nullptr : Find(g_views, (uint64_t)im->second);
        ImageRec* image = view ? Find(g_images, (uint64_t)view->image) : nullptr;
        g_device->SetTexture((DWORD)i, image ? image->tex : nullptr);
        auto sm = set->samplers.find((uint32_t)(baseBinding + i));
        SamplerRec* sampler = sm == set->samplers.end() ? nullptr : Find(g_samplers, (uint64_t)sm->second);
        ApplySampler((UINT)i, sampler, image ? image->srgb : false);
    }
    // 地形/水面/实体都靠 t2 查 tileRect。
    if (pipe->kind == 1) {
        g_device->SetTexture(2, g_tileTex);
        g_device->SetSamplerState(2, D3DSAMP_MINFILTER, D3DTEXF_POINT);
        g_device->SetSamplerState(2, D3DSAMP_MAGFILTER, D3DTEXF_POINT);
        g_device->SetSamplerState(2, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
        g_device->SetSamplerState(2, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP);
        g_device->SetSamplerState(2, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
        g_device->SetSamplerState(2, D3DSAMP_SRGBTEXTURE, FALSE);
    }
}

bool InitTargets() {
    const float sky[12] = {0, 0, 0, 0, 2, 0, 2, 0, 0, 2, 0, 2};
    if (FAILED(g_device->CreateVertexBuffer(sizeof(sky), D3DUSAGE_WRITEONLY, 0,
                                            D3DPOOL_MANAGED, &g_skyVB, nullptr))) return false;
    void* p = nullptr;
    if (FAILED(g_skyVB->Lock(0, 0, &p, 0))) return false;
    memcpy(p, sky, sizeof(sky));
    g_skyVB->Unlock();
    if (FAILED(g_device->CreateVertexDeclaration(kDeclSky, &g_skyDecl))) return false;
    if (FAILED(g_device->CreateTexture(128, 1, 1, D3DUSAGE_DYNAMIC, D3DFMT_A32B32G32R32F,
                                       D3DPOOL_DEFAULT, &g_tileTex, nullptr))) {
        g_tileTex = nullptr;
        fprintf(stderr, "[d3d9] 显卡不支持 A32B32G32R32F 查找纹理，tileRect 查表会失效\n");
    }
    // 最终 sRGB 编码 pass 的声明与着色器。
    const D3DVERTEXELEMENT9 encDecl[] = {
        {0, 0, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_POSITION, 0},
        {0, 8, D3DDECLTYPE_FLOAT2, 0, D3DDECLUSAGE_TEXCOORD, 0},
        D3DDECL_END()
    };
    if (FAILED(g_device->CreateVertexDeclaration(encDecl, &g_encodeDecl))) return false;
    ID3D10Blob* vsBlob = CompileShader(ShaderPath("shaders", "encode", "_VS"), "VSMain", "vs_3_0");
    ID3D10Blob* psBlob = CompileShader(ShaderPath("shaders", "encode", "_PS"), "PSMain", "ps_3_0");
    if (!vsBlob || !psBlob) return false;
    HRESULT h1 = g_device->CreateVertexShader((const DWORD*)vsBlob->GetBufferPointer(), &g_encodeVS);
    HRESULT h2 = g_device->CreatePixelShader((const DWORD*)psBlob->GetBufferPointer(), &g_encodePS);
    vsBlob->Release();
    psBlob->Release();
    if (FAILED(h1) || FAILED(h2)) {
        fprintf(stderr, "[d3d9] 编码着色器创建失败 0x%x/0x%x\n", (unsigned)h1, (unsigned)h2);
        return false;
    }
    return CreateTargets((int)g_ctx->extent.width, (int)g_ctx->extent.height);
}

// gfx* 实现：签名与 gfx_shim.hpp 一一对应。
VkResult CreateImage(VkDevice, const VkImageCreateInfo* ci, const VkAllocationCallbacks*, VkImage* out) {
    ImageRec rec;
    rec.w = (int)ci->extent.width;
    rec.h = (int)ci->extent.height;
    rec.mips = ci->mipLevels ? ci->mipLevels : 1;
    unsigned maxMips = 1;
    while ((1u << maxMips) <= (unsigned)std::max(rec.w, rec.h)) maxMips++;
    rec.mips = std::min(rec.mips, maxMips);
    rec.srgb = ci->format == VK_FORMAT_R8G8B8A8_SRGB || ci->format == VK_FORMAT_B8G8R8A8_SRGB;
    HRESULT hr = g_device->CreateTexture((UINT)rec.w, (UINT)rec.h, rec.mips, 0,
                                         D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &rec.tex, nullptr);
    if (FAILED(hr)) {
        fprintf(stderr, "[d3d9] 纹理创建失败: 0x%x (%dx%d mips=%u)\n", (unsigned)hr, rec.w, rec.h, rec.mips);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    rec.shadow.resize(rec.mips);
    rec.sw.resize(rec.mips);
    rec.sh.resize(rec.mips);
    for (uint32_t m = 0; m < rec.mips; m++) {
        int w = std::max(1, rec.w >> m), h = std::max(1, rec.h >> m);
        rec.sw[m] = w;
        rec.sh[m] = h;
        rec.shadow[m].assign((size_t)w * h * 4, 0);
    }
    *out = (VkImage)NextHandle();
    g_images[(uint64_t)*out] = rec;
    return VK_SUCCESS;
}
void DestroyBuffer(VkDevice, VkBuffer b, const VkAllocationCallbacks*) {
    BufferRec* r = Find(g_buffers, (uint64_t)b);
    if (r) {
        if (r->vb) r->vb->Release();
        if (r->ib) r->ib->Release();
    }
    g_buffers.erase((uint64_t)b);
}
void DestroyImage(VkDevice, VkImage i, const VkAllocationCallbacks*) {
    ImageRec* r = Find(g_images, (uint64_t)i);
    if (r && r->tex) r->tex->Release();
    g_images.erase((uint64_t)i);
}
void GetImageMemoryRequirements(VkDevice, VkImage i, VkMemoryRequirements* mr) {
    ImageRec* r = Find(g_images, (uint64_t)i);
    *mr = {};
    mr->size = r ? (size_t)r->w * r->h * 4 : 4;
    mr->alignment = 4;
}
VkResult AllocateMemory(VkDevice, const VkMemoryAllocateInfo* ai, const VkAllocationCallbacks*, VkDeviceMemory* out) {
    MemRec rec;
    rec.size = (size_t)ai->allocationSize;
    *out = (VkDeviceMemory)NextHandle();
    g_mems[(uint64_t)*out] = rec;
    return VK_SUCCESS;
}
void FreeMemory(VkDevice, VkDeviceMemory m, const VkAllocationCallbacks*) { g_mems.erase((uint64_t)m); }
VkResult BindImageMemory(VkDevice, VkImage i, VkDeviceMemory m, VkDeviceSize) {
    MemRec* mr = Find(g_mems, (uint64_t)m);
    if (mr) mr->image = i;
    return VK_SUCCESS;
}
VkResult MapMemory(VkDevice, VkDeviceMemory m, VkDeviceSize off, VkDeviceSize size, VkMemoryMapFlags, void** out) {
    MemRec* mr = Find(g_mems, (uint64_t)m);
    if (!mr) return VK_ERROR_MEMORY_MAP_FAILED;
    if (mr->buffer) {
        BufferRec* br = Find(g_buffers, (uint64_t)mr->buffer);
        if (br && br->cpu.size() >= off) { *out = br->cpu.data() + off; return VK_SUCCESS; }
    }
    size_t need = (size_t)((size == VK_WHOLE_SIZE) ? mr->size : (off + size));
    if (mr->cpu.size() < need) mr->cpu.resize(need);
    *out = need ? mr->cpu.data() + off : nullptr;
    return VK_SUCCESS;
}
void UnmapMemory(VkDevice, VkDeviceMemory m) {
    MemRec* mr = Find(g_mems, (uint64_t)m);
    if (mr && mr->buffer) {
        BufferRec* br = Find(g_buffers, (uint64_t)mr->buffer);
        if (br) br->uploaded = false;
    }
}
VkResult CreateDescriptorSetLayout(VkDevice, const VkDescriptorSetLayoutCreateInfo*, const VkAllocationCallbacks*, VkDescriptorSetLayout* out) {
    *out = (VkDescriptorSetLayout)NextHandle(); return VK_SUCCESS;
}
void DestroyDescriptorSetLayout(VkDevice, VkDescriptorSetLayout, const VkAllocationCallbacks*) {}
VkResult CreateDescriptorPool(VkDevice, const VkDescriptorPoolCreateInfo*, const VkAllocationCallbacks*, VkDescriptorPool* out) {
    *out = (VkDescriptorPool)NextHandle(); return VK_SUCCESS;
}
void DestroyDescriptorPool(VkDevice, VkDescriptorPool, const VkAllocationCallbacks*) {}
VkResult AllocateDescriptorSets(VkDevice, const VkDescriptorSetAllocateInfo* ai, VkDescriptorSet* out) {
    for (uint32_t i = 0; i < ai->descriptorSetCount; i++) out[i] = (VkDescriptorSet)NextHandle();
    g_sets[(uint64_t)out[0]] = DescSetRec();
    return VK_SUCCESS;
}
void UpdateDescriptorSets(VkDevice, uint32_t n, const VkWriteDescriptorSet* writes, uint32_t, const VkCopyDescriptorSet*) {
    for (uint32_t i = 0; i < n; i++) {
        const VkWriteDescriptorSet& w = writes[i];
        DescSetRec* set = Find(g_sets, (uint64_t)w.dstSet);
        if (!set) continue;
        if (w.descriptorType == VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER && w.pBufferInfo)
            set->buffers[w.dstBinding] = w.pBufferInfo->buffer;
        if ((w.descriptorType == VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER ||
             w.descriptorType == VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE) && w.pImageInfo) {
            set->images[w.dstBinding] = w.pImageInfo->imageView;
            set->samplers[w.dstBinding] = w.pImageInfo->sampler;
        }
    }
}
VkResult CreatePipelineLayout(VkDevice, const VkPipelineLayoutCreateInfo*, const VkAllocationCallbacks*, VkPipelineLayout* out) {
    *out = (VkPipelineLayout)NextHandle(); return VK_SUCCESS;
}
void DestroyPipelineLayout(VkDevice, VkPipelineLayout, const VkAllocationCallbacks*) {}
void DestroyPipeline(VkDevice, VkPipeline p, const VkAllocationCallbacks*) {
    PipelineRec* r = Find(g_pipelines, (uint64_t)p);
    if (r) {
        if (r->vs) r->vs->Release();
        if (r->ps) r->ps->Release();
        if (r->decl) r->decl->Release();
    }
    g_pipelines.erase((uint64_t)p);
}
VkResult CreateSampler(VkDevice, const VkSamplerCreateInfo* ci, const VkAllocationCallbacks*, VkSampler* out) {
    SamplerRec rec;
    rec.aniso = ci->anisotropyEnable != VK_FALSE && ci->maxAnisotropy > 1.0f;
    rec.point = ci->magFilter == VK_FILTER_NEAREST;
    rec.mipLinear = ci->mipmapMode != VK_SAMPLER_MIPMAP_MODE_NEAREST;
    rec.minLod = ci->minLod;
    rec.maxLod = ci->maxLod;
    rec.maxAniso = (int)(ci->maxAnisotropy < 16.0f ? ci->maxAnisotropy : 16.0f);
    if (rec.maxAniso < 1) rec.maxAniso = 1;
    *out = (VkSampler)NextHandle();
    g_samplers[(uint64_t)*out] = rec;
    return VK_SUCCESS;
}
void DestroySampler(VkDevice, VkSampler s, const VkAllocationCallbacks*) { g_samplers.erase((uint64_t)s); }
VkResult CreateImageView(VkDevice, const VkImageViewCreateInfo* ci, const VkAllocationCallbacks*, VkImageView* out) {
    ViewRec rec;
    rec.image = ci->image;
    *out = (VkImageView)NextHandle();
    g_views[(uint64_t)*out] = rec;
    return VK_SUCCESS;
}
void DestroyImageView(VkDevice, VkImageView v, const VkAllocationCallbacks*) { g_views.erase((uint64_t)v); }
VkResult ResetCommandBuffer(VkCommandBuffer, VkCommandBufferResetFlags) { return VK_SUCCESS; }
VkResult BeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo*) { g_firstFrameDone = true; return VK_SUCCESS; }
VkResult EndCommandBuffer(VkCommandBuffer) { return VK_SUCCESS; }
void CmdPipelineBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
                        uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
                        uint32_t, const VkImageMemoryBarrier*) {}
void CmdCopyBufferToImage(VkCommandBuffer, VkBuffer src, VkImage img, VkImageLayout,
                          uint32_t n, const VkBufferImageCopy* copies) {
    BufferRec* br = Find(g_buffers, (uint64_t)src);
    ImageRec* ir = Find(g_images, (uint64_t)img);
    if (!br || !ir || !ir->tex || !br->cpu.size()) return;
    // 渲染层用 staging 一次传整张 mip0（imageOffset 为 0，imageExtent 为全尺寸），
    // 所以这里按 copies 顺序连续切片就够。
    size_t offset = 0;
    for (uint32_t i = 0; i < n; i++) {
        const VkBufferImageCopy& c = copies[i];
        UINT mip = c.imageSubresource.mipLevel;
        int w = (int)c.imageExtent.width, h = (int)c.imageExtent.height;
        size_t bytes = (size_t)w * h * 4;
        if (mip >= ir->mips || mip >= ir->shadow.size() || offset + bytes > br->cpu.size()) break;
        if (c.imageOffset.x == 0 && c.imageOffset.y == 0 && (int)c.imageExtent.width == ir->w &&
            (int)c.imageExtent.height == ir->h) {
            memcpy(ir->shadow[mip].data(), br->cpu.data() + offset, bytes);
        } else {
            // 局部更新：按行搬进影子，再整级上传。
            for (int y = 0; y < h; y++) {
                int dy = (int)c.imageOffset.y + y;
                if (dy < 0 || dy >= ir->sh[mip]) continue;
                int dx = (int)c.imageOffset.x;
                if (dx < 0 || dx + w > ir->sw[mip]) continue;
                memcpy(ir->shadow[mip].data() + ((size_t)dy * ir->sw[mip] + dx) * 4,
                       br->cpu.data() + offset + (size_t)y * w * 4, (size_t)w * 4);
            }
        }
        UploadLevel(ir->tex, mip, ir->shadow[mip].data(), ir->sw[mip], ir->sh[mip]);
        offset += bytes;
    }
}
// 编码 + 回读：一张明显慢的操作，只在截图那一帧做，不放到每帧的 Present 路径里。
// 调用前必须已经 EndScene。
void FlushPendingShot() {
    if (!g_pendingShotBuf) return;
    VkBuffer dst = g_pendingShotBuf;
    g_pendingShotBuf = VK_NULL_HANDLE;
    BufferRec* br = Find(g_buffers, (uint64_t)dst);
    if (!br || !g_sysmem || !g_encodeSurf) return;
    // UI 段已经把世界编码 + UI 合成写进 g_encodeSurf，这里不能再编一次覆盖掉。
    if (!g_uiDrawn) EncodeTo(g_encodeSurf, g_rtW, g_rtH);
    if (FAILED(g_device->GetRenderTargetData(g_encodeSurf, g_sysmem))) return;
    D3DLOCKED_RECT lr = {};
    if (FAILED(g_sysmem->LockRect(&lr, nullptr, D3DLOCK_READONLY))) return;
    const int w = g_rtW, h = g_rtH;
    if (br->cpu.size() < (size_t)w * h * 4) br->cpu.resize((size_t)w * h * 4);
    // A8R8G8B8 在内存里就是 BGRA，shim 约定也是 BGRA，直接按行拷。
    for (int y = 0; y < h; y++) {
        memcpy(br->cpu.data() + (size_t)y * w * 4,
               (const uint8_t*)lr.pBits + (size_t)y * (size_t)lr.Pitch, (size_t)w * 4);
    }
    g_sysmem->UnlockRect();
}

void CmdCopyImageToBuffer(VkCommandBuffer, VkImage img, VkImageLayout, VkBuffer dst,
                          uint32_t n, const VkBufferImageCopy*) {
    // 渲染目标这时还没画完，真正的编码与回读挂在 QueueWaitIdle/Swap 里。
    if (!n || img != g_swapImageHandle) return;
    g_pendingShotBuf = dst;
}
static void BlitLevel(const uint8_t* src, int sw, int sh, uint8_t* dst, int dw, int dh, bool srgb) {
    for (int y = 0; y < dh; y++) {
        float fy = ((float)y + 0.5f) * (float)sh / (float)dh - 0.5f;
        int y0 = (int)floorf(fy);
        float ty = fy - (float)y0;
        int y1 = std::min(sh - 1, std::max(0, y0 + 1));
        y0 = std::min(sh - 1, std::max(0, y0));
        for (int x = 0; x < dw; x++) {
            float fx = ((float)x + 0.5f) * (float)sw / (float)dw - 0.5f;
            int x0 = (int)floorf(fx);
            float tx = fx - (float)x0;
            int x1 = std::min(sw - 1, std::max(0, x0 + 1));
            x0 = std::min(sw - 1, std::max(0, x0));
            const uint8_t* p00 = src + ((size_t)y0 * sw + x0) * 4;
            const uint8_t* p10 = src + ((size_t)y0 * sw + x1) * 4;
            const uint8_t* p01 = src + ((size_t)y1 * sw + x0) * 4;
            const uint8_t* p11 = src + ((size_t)y1 * sw + x1) * 4;
            uint8_t* d = dst + ((size_t)y * dw + x) * 4;
            for (int c = 0; c < 3; c++) {
                float a = (float)p00[c], b = (float)p10[c], e = (float)p01[c], f = (float)p11[c];
                if (srgb) { a = SrgbToLin(a / 255.0f); b = SrgbToLin(b / 255.0f);
                            e = SrgbToLin(e / 255.0f); f = SrgbToLin(f / 255.0f); }
                float v = (a * (1 - tx) + b * tx) * (1 - ty) + (e * (1 - tx) + f * tx) * ty;
                d[c] = srgb ? LinToSrgbByte(v) : (uint8_t)std::min(255.0f, std::max(0.0f, v + 0.5f));
            }
            float av = (float)p00[3] * (1 - tx) + (float)p10[3] * tx;
            float bv = (float)p01[3] * (1 - tx) + (float)p11[3] * tx;
            d[3] = (uint8_t)std::min(255.0f, std::max(0.0f, av * (1 - ty) + bv * ty + 0.5f));
        }
    }
}
void CmdBlitImage(VkCommandBuffer, VkImage src, VkImageLayout, VkImage dst, VkImageLayout,
                  uint32_t n, const VkImageBlit* blits, VkFilter) {
    ImageRec* ir = Find(g_images, (uint64_t)src);
    if (!ir || !ir->tex || src != dst || !blits || !n) return;
    // 渲染层把图集 mip 链一级一级 blit 出来，这里在 CPU 上缩，缩完逐级上传。
    for (uint32_t i = 0; i < n; i++) {
        uint32_t sm = blits[i].srcSubresource.mipLevel, dm = blits[i].dstSubresource.mipLevel;
        if (sm >= ir->mips || dm >= ir->mips || ir->shadow[sm].empty()) continue;
        BlitLevel(ir->shadow[sm].data(), ir->sw[sm], ir->sh[sm],
                  ir->shadow[dm].data(), ir->sw[dm], ir->sh[dm], ir->srgb);
        UploadLevel(ir->tex, dm, ir->shadow[dm].data(), ir->sw[dm], ir->sh[dm]);
    }
}
void CmdBeginRenderPass(VkCommandBuffer, const VkRenderPassBeginInfo* rp, VkSubpassContents) {
    if (!g_rtSurf || !g_depth) return;
    // 每次 render pass 递增帧号：顶点/索引缓冲按帧号判断本帧是否已上传，
    // 不递增的话逐帧改写的实体缓冲和 UI 缓冲永远停在第一帧的内容。
    g_frameSerial++;
    g_device->SetRenderTarget(0, g_rtSurf);
    g_device->SetDepthStencilSurface(g_depth);
    float c[4] = {0, 0, 0, 1};
    if (rp->clearValueCount > 0) memcpy(c, rp->pClearValues[0].color.float32, sizeof(c));
    // D3D11 的 sRGB 视图清屏会把线性值编成 sRGB 存进去，D3D9 没有这层硬件转换，手动编。
    D3DCOLOR col = D3DCOLOR_ARGB(LinToSrgbByte(c[3]), LinToSrgbByte(c[0]),
                                 LinToSrgbByte(c[1]), LinToSrgbByte(c[2]));
    float depth = rp->clearValueCount > 1 ? rp->pClearValues[1].depthStencil.depth : 1.0f;
    g_device->Clear(0, nullptr, D3DCLEAR_TARGET | D3DCLEAR_ZBUFFER, col, depth, 0);
    if (!g_inScene) { g_device->BeginScene(); g_inScene = true; }
}
void CmdEndRenderPass(VkCommandBuffer) {}
void CmdSetViewport(VkCommandBuffer, uint32_t, uint32_t, const VkViewport* vp) {
    D3DVIEWPORT9 d3dvp = {};
    d3dvp.X = (DWORD)vp->x;
    d3dvp.Y = (DWORD)vp->y;
    d3dvp.Width = (DWORD)vp->width;
    d3dvp.Height = (DWORD)vp->height;
    d3dvp.MinZ = vp->minDepth;
    d3dvp.MaxZ = vp->maxDepth;
    g_device->SetViewport(&d3dvp);
    // D3D9 的采样点比 D3D10+ 偏半个像素，UI 顶点在 c10 里补回来（1 像素在 NDC 里是 2/w，
    // 半像素就是 1/w），否则文字会整体糊一层。
    float off[4] = {vp->width > 0 ? 1.0f / vp->width : 0.0f,
                    vp->height > 0 ? -1.0f / vp->height : 0.0f, 0.0f, 0.0f};
    g_device->SetVertexShaderConstantF(10, off, 1);
}
void CmdSetScissor(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D*) {}
void CmdBindPipeline(VkCommandBuffer, VkPipelineBindPoint, VkPipeline p) {
    g_boundPipeline = p;
    PipelineRec* rec = Find(g_pipelines, (uint64_t)p);
    if (rec) {
        ApplyStates(*rec);
        if (rec->kind == 0) {
            g_device->SetVertexDeclaration(g_skyDecl);
            g_device->SetStreamSource(0, g_skyVB, 0, 16);
        }
    }
}
void CmdBindDescriptorSets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout,
                           uint32_t, uint32_t, const VkDescriptorSet* sets, uint32_t, const uint32_t*) {
    if (!sets || !sets[0]) return;
    g_boundSet = sets[0];
    ApplyDescriptorSet();
}
void CmdBindVertexBuffers(VkCommandBuffer, uint32_t first, uint32_t n, const VkBuffer* bs, const VkDeviceSize* offs) {
    if (!n || !bs) return;
    UploadBuffer(bs[0], false);
    g_boundVBHandle = bs[0];
    BufferRec* br = Find(g_buffers, (uint64_t)bs[0]);
    if (!br || !br->vb) return;
    PipelineRec* pipe = Find(g_pipelines, (uint64_t)g_boundPipeline);
    UINT stride = pipe && pipe->kind == 2 ? 32 : 12;
    g_boundVBVertices = (UINT)(br->size / (stride ? stride : 1));
    if (g_boundVBVertices == 0) g_boundVBVertices = 1;
    g_device->SetStreamSource(first, br->vb, offs ? (UINT)offs[0] : 0, stride);
}
void CmdBindIndexBuffer(VkCommandBuffer, VkBuffer b, VkDeviceSize byteOff, VkIndexType) {
    BufferRec* br = Find(g_buffers, (uint64_t)b);
    if (!br) return;
    // 渲染层把顶点和索引放在同一块缓冲里，索引起点是 byteOff。D3D9 的 SetIndices
    // 没有字节偏移，所以索引要单独拷一份到自己的索引缓冲，从 0 开始。
    const size_t off = (size_t)byteOff;
    if (off >= br->size) return;
    const size_t bytes = br->size - off;
    if (br->ib && br->indexOff == off && br->lastUploadFrameIB == g_frameSerial) {
        g_boundIBHandle = b;
        g_device->SetIndices(br->ib);
        return;
    }
    if (br->gen != g_devGen || !br->ib || br->ibBytes < bytes) {
        if (br->ib) { br->ib->Release(); br->ib = nullptr; }
        UINT len = (UINT)std::max<size_t>(16, bytes);
        if (FAILED(g_device->CreateIndexBuffer(len, 0,
                                               D3DFMT_INDEX32, D3DPOOL_MANAGED, &br->ib, nullptr))) {
            fprintf(stderr, "[d3d9] 索引缓冲创建失败 (%zu 字节)\n", bytes);
            br->ib = nullptr;
            return;
        }
        br->gen = g_devGen;
        br->ibBytes = bytes;
    }
    void* p = nullptr;
    if (FAILED(br->ib->Lock(0, 0, &p, 0)) || !p) return;
    memcpy(p, br->cpu.data() + off, bytes);
    br->ib->Unlock();
    br->indexOff = off;
    br->lastUploadFrameIB = g_frameSerial;
    g_boundIBHandle = b;
    g_device->SetIndices(br->ib);
    // 顶点区就在索引区之前：顶点数 = byteOff / 顶点步长，索引范围只会落在这段里。
    {
        PipelineRec* pipe = Find(g_pipelines, (uint64_t)g_boundPipeline);
        UINT stride = pipe && pipe->kind == 2 ? 32 : 12;
        if (off / stride > 0) g_boundVBVertices = (UINT)(off / stride);
    }
}
void CmdPushConstants(VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t size, const void* data) {
    if (!data || size < 16) return;
    // 区块原点：每次 push 立刻写 c9。渲染层是"push → 绑缓冲 → 画"的顺序，
    // 缓存起来等下一次 draw 再写会拿到最后一个区块的原点。
    g_device->SetVertexShaderConstantF(9, (const float*)data, 1);
}
void CmdDraw(VkCommandBuffer, uint32_t vc, uint32_t, uint32_t first, uint32_t) {
    PipelineRec* pipe = Find(g_pipelines, (uint64_t)g_boundPipeline);
    if (pipe && pipe->kind == 0) { g_device->DrawPrimitive(D3DPT_TRIANGLELIST, 0, 1); return; }
    g_device->DrawPrimitive(D3DPT_TRIANGLELIST, first, vc / 3);
}
void CmdDrawIndexed(VkCommandBuffer, uint32_t ic, uint32_t, uint32_t first, int32_t, uint32_t) {
    // MinVertexIndex/NumVertices 在绑了顶点着色器时只做合法性校验，给个宽松上界即可。
    g_device->DrawIndexedPrimitive(D3DPT_TRIANGLELIST, 0, 0, g_boundVBVertices, first, ic / 3);
}
VkResult QueueSubmit(VkQueue, uint32_t, const VkSubmitInfo*, VkFence) { return VK_SUCCESS; }
VkResult QueueWaitIdle(VkQueue) {
    if (g_device) {
        if (g_inScene) { g_device->EndScene(); g_inScene = false; }
        FlushPendingShot();
    }
    return VK_SUCCESS;
}
VkResult WaitForFences(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) { return VK_SUCCESS; }
void DeviceWaitIdle(VkDevice) {
    if (g_device) {
        if (g_inScene) { g_device->EndScene(); g_inScene = false; }
        FlushPendingShot();
    }
}
void GetPhysicalDeviceFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures* f) { if (f) f->samplerAnisotropy = VK_TRUE; }

std::vector<char> ReadFileShim(const std::string& path) { return vkutil::readFile(path); }
bool CreateBuffer(VkCtx&, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags, Buffer2& out) {
    BufferRec rec;
    rec.size = (size_t)size;
    rec.cpu.assign(rec.size, 0);
    rec.usage = usage;
    rec.dynamic = (usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) != 0 || !g_firstFrameDone;
    // D3D9 的 GPU 缓冲在第一次绑定时才建（常量缓冲根本不需要建）。
    out.b = (VkBuffer)NextHandle();
    out.m = (VkDeviceMemory)NextHandle();
    g_buffers[(uint64_t)out.b] = rec;
    MemRec mem;
    mem.size = rec.size;
    mem.buffer = out.b;
    g_mems[(uint64_t)out.m] = mem;
    return true;
}
bool CreateImageUtil(VkCtx& ctx, uint32_t w, uint32_t h, VkFormat fmt, VkImageUsageFlags,
                     VkMemoryPropertyFlags, VkImage& image, VkDeviceMemory& mem) {
    VkImageCreateInfo ci = {};
    ci.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    ci.extent = {w, h, 1};
    ci.format = fmt;
    ci.mipLevels = 1;
    if (CreateImage(VK_NULL_HANDLE, &ci, nullptr, &image) != VK_SUCCESS) return false;
    VkMemoryRequirements mr = {};
    GetImageMemoryRequirements(VK_NULL_HANDLE, image, &mr);
    VkMemoryAllocateInfo ai = {};
    ai.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    ai.allocationSize = mr.size;
    if (AllocateMemory(VK_NULL_HANDLE, &ai, nullptr, &mem) != VK_SUCCESS) return false;
    BindImageMemory(VK_NULL_HANDLE, image, mem, 0);
    (void)ctx;
    return true;
}
VkImageView Create2DView(VkDevice, VkImage image, VkFormat) {
    VkImageViewCreateInfo ci = {};
    ci.image = image;
    ci.viewType = VK_IMAGE_VIEW_TYPE_2D;
    VkImageView out;
    CreateImageView(VK_NULL_HANDLE, &ci, nullptr, &out);
    return out;
}
VkPipeline MakePipeline(VkCtx&, VkRenderPass, VkPipelineLayout,
                        const std::string& shaderDir, const char* vsName, const char* fsName,
                        const VkVertexInputBindingDescription*, const VkVertexInputAttributeDescription*,
                        uint32_t, uint32_t, VkPrimitiveTopology, VkCullModeFlags cull,
                        bool blend, bool depthTest, bool depthWrite) {
    std::string vbase(vsName), fbase(fsName);
    for (auto* s : {&vbase, &fbase}) {
        size_t dot = s->find('.');
        if (dot != std::string::npos) s->resize(dot);
    }
    ID3D10Blob* vsBlob = CompileShader(ShaderPath(shaderDir, vbase, "_VS"), "VSMain", "vs_3_0");
    ID3D10Blob* psBlob = CompileShader(ShaderPath(shaderDir, fbase, "_PS"), "PSMain", "ps_3_0");
    if (!vsBlob || !psBlob) {
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
        return VK_NULL_HANDLE;
    }
    PipelineRec rec;
    rec.kind = ClassifyShader(vbase);
    rec.name = vbase;
    rec.blend = blend;
    rec.depthTest = depthTest;
    rec.depthWrite = depthWrite;
    rec.cullNone = (cull == VK_CULL_MODE_NONE);
    if (FAILED(g_device->CreateVertexShader((const DWORD*)vsBlob->GetBufferPointer(), &rec.vs)) ||
        FAILED(g_device->CreatePixelShader((const DWORD*)psBlob->GetBufferPointer(), &rec.ps))) {
        vsBlob->Release();
        psBlob->Release();
        if (rec.vs) rec.vs->Release();
        if (rec.ps) rec.ps->Release();
        return VK_NULL_HANDLE;
    }
    vsBlob->Release();
    psBlob->Release();
    const D3DVERTEXELEMENT9* decl = rec.kind == 1 ? kDeclInt : (rec.kind == 2 ? kDeclUI : kDeclSky);
    if (FAILED(g_device->CreateVertexDeclaration(decl, &rec.decl))) {
        if (rec.vs) rec.vs->Release();
        if (rec.ps) rec.ps->Release();
        return VK_NULL_HANDLE;
    }
    VkPipeline out = (VkPipeline)NextHandle();
    g_pipelines[(uint64_t)out] = rec;
    return out;
}

void RegisterTable() {
    g_gfxD3D9Table.createImage = &CreateImage;
    g_gfxD3D9Table.destroyBuffer = &DestroyBuffer;
    g_gfxD3D9Table.destroyImage = &DestroyImage;
    g_gfxD3D9Table.getImageMemoryRequirements = &GetImageMemoryRequirements;
    g_gfxD3D9Table.allocateMemory = &AllocateMemory;
    g_gfxD3D9Table.freeMemory = &FreeMemory;
    g_gfxD3D9Table.bindImageMemory = &BindImageMemory;
    g_gfxD3D9Table.mapMemory = &MapMemory;
    g_gfxD3D9Table.unmapMemory = &UnmapMemory;
    g_gfxD3D9Table.createDescriptorSetLayout = &CreateDescriptorSetLayout;
    g_gfxD3D9Table.destroyDescriptorSetLayout = &DestroyDescriptorSetLayout;
    g_gfxD3D9Table.createDescriptorPool = &CreateDescriptorPool;
    g_gfxD3D9Table.destroyDescriptorPool = &DestroyDescriptorPool;
    g_gfxD3D9Table.allocateDescriptorSets = &AllocateDescriptorSets;
    g_gfxD3D9Table.updateDescriptorSets = &UpdateDescriptorSets;
    g_gfxD3D9Table.createPipelineLayout = &CreatePipelineLayout;
    g_gfxD3D9Table.destroyPipelineLayout = &DestroyPipelineLayout;
    g_gfxD3D9Table.destroyPipeline = &DestroyPipeline;
    g_gfxD3D9Table.createSampler = &CreateSampler;
    g_gfxD3D9Table.destroySampler = &DestroySampler;
    g_gfxD3D9Table.createImageView = &CreateImageView;
    g_gfxD3D9Table.destroyImageView = &DestroyImageView;
    g_gfxD3D9Table.resetCommandBuffer = &ResetCommandBuffer;
    g_gfxD3D9Table.beginCommandBuffer = &BeginCommandBuffer;
    g_gfxD3D9Table.endCommandBuffer = &EndCommandBuffer;
    g_gfxD3D9Table.cmdPipelineBarrier = &CmdPipelineBarrier;
    g_gfxD3D9Table.cmdCopyBufferToImage = &CmdCopyBufferToImage;
    g_gfxD3D9Table.cmdCopyImageToBuffer = &CmdCopyImageToBuffer;
    g_gfxD3D9Table.cmdBlitImage = &CmdBlitImage;
    g_gfxD3D9Table.cmdBeginRenderPass = &CmdBeginRenderPass;
    g_gfxD3D9Table.cmdEndRenderPass = &CmdEndRenderPass;
    g_gfxD3D9Table.cmdSetViewport = &CmdSetViewport;
    g_gfxD3D9Table.cmdSetScissor = &CmdSetScissor;
    g_gfxD3D9Table.cmdBindPipeline = &CmdBindPipeline;
    g_gfxD3D9Table.cmdBindDescriptorSets = &CmdBindDescriptorSets;
    g_gfxD3D9Table.cmdBindVertexBuffers = &CmdBindVertexBuffers;
    g_gfxD3D9Table.cmdBindIndexBuffer = &CmdBindIndexBuffer;
    g_gfxD3D9Table.cmdPushConstants = &CmdPushConstants;
    g_gfxD3D9Table.cmdDraw = &CmdDraw;
    g_gfxD3D9Table.cmdDrawIndexed = &CmdDrawIndexed;
    g_gfxD3D9Table.queueSubmit = &QueueSubmit;
    g_gfxD3D9Table.queueWaitIdle = &QueueWaitIdle;
    g_gfxD3D9Table.waitForFences = &WaitForFences;
    g_gfxD3D9Table.deviceWaitIdle = &DeviceWaitIdle;
    g_gfxD3D9Table.getPhysicalDeviceFeatures = &GetPhysicalDeviceFeatures;
    g_gfxD3D9Table.utilReadFile = &ReadFileShim;
    g_gfxD3D9Table.utilCreateBuffer = &CreateBuffer;
    g_gfxD3D9Table.utilCreateImage = &CreateImageUtil;
    g_gfxD3D9Table.utilCreate2DView = &Create2DView;
    g_gfxD3D9Table.utilMakePipeline = &MakePipeline;
}

bool SetupContext(VkCtx& ctx, Window& win, int w, int h, UINT adapterIndex) {
    D3DPRESENT_PARAMETERS pp = {};
    pp.Windowed = TRUE;
    pp.hDeviceWindow = (HWND)win.hwnd();
    pp.SwapEffect = D3DSWAPEFFECT_DISCARD;
    pp.BackBufferFormat = D3DFMT_A8R8G8B8;
    pp.BackBufferWidth = (UINT)w;
    pp.BackBufferHeight = (UINT)h;
    pp.BackBufferCount = 1;
    pp.MultiSampleType = D3DMULTISAMPLE_NONE;
    pp.MultiSampleQuality = 0;
    pp.EnableAutoDepthStencil = FALSE;
    pp.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
    pp.Flags = 0;
    g_pp = pp;
    DWORD flags = D3DCREATE_HARDWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
    HRESULT hr = g_d3d->CreateDevice(adapterIndex, D3DDEVTYPE_HAL, pp.hDeviceWindow, flags,
                                     &g_pp, &g_device);
    if (FAILED(hr)) {
        // 软件顶点处理是最后一条退路（有些虚拟显卡不给硬件 T&L）。
        flags = D3DCREATE_SOFTWARE_VERTEXPROCESSING | D3DCREATE_FPU_PRESERVE;
        hr = g_d3d->CreateDevice(adapterIndex, D3DDEVTYPE_HAL, pp.hDeviceWindow, flags, &g_pp, &g_device);
    }
    if (FAILED(hr)) {
        fprintf(stderr, "[d3d9] 设备创建失败: 0x%x\n", (unsigned)hr);
        return false;
    }
    g_ctx = &ctx;
    ctx.extent = {(uint32_t)w, (uint32_t)h};
    ctx.props.limits.maxSamplerAnisotropy = 16.0f;
    if (!InitTargets()) return false;
    ctx.useGL = true;
    ctx.ok = true;
    ctx.frames.resize(VkCtx::MAX_FRAMES_IN_FLIGHT);
    ctx.cmds.assign(VkCtx::MAX_FRAMES_IN_FLIGHT, (VkCommandBuffer)(uintptr_t)0x100);
    ctx.framebuffers.assign(1, (VkFramebuffer)(uintptr_t)0x100);
    g_swapImageHandle = (VkImage)NextHandle();
    ctx.swapImages.assign(1, g_swapImageHandle);
    ctx.swapViews.assign(1, (VkImageView)(uintptr_t)0x100);
    g_gfxUseGL = true;
    g_gfxBackend = GfxBackend::D3D9;
    printf("[d3d9] 使用独立 D3D9 后端（SM3.0，手动 sRGB 编码）\n");
    return true;
}

} // namespace

// UI 的显示空间段：世界已经画在线性浮点目标里，先编一次写进 8 位中转表面，
// UI 接着在这张 8 位表面上按显示值混色（和 D3D11 的 UNORM 视图、Vulkan 的 uiImage 等价）。
bool gfxD3D9UISpaceActive() { return g_initialized && g_encodeSurf != nullptr; }

bool gfxD3D9UISpaceBegin() {
    if (!gfxD3D9UISpaceActive()) return false;
    if (g_inScene) { g_device->EndScene(); g_inScene = false; }
    EncodeTo(g_encodeSurf, g_rtW, g_rtH);
    g_device->SetRenderTarget(0, g_encodeSurf);
    g_device->SetDepthStencilSurface(nullptr);
    D3DVIEWPORT9 vp = {0, 0, (DWORD)g_rtW, (DWORD)g_rtH, 0.0f, 1.0f};
    g_device->SetViewport(&vp);
    g_device->BeginScene();
    g_inScene = true;
    g_uiDrawn = true;
    g_boundPipeline = VK_NULL_HANDLE;
    return true;
}

void gfxD3D9UISpaceEnd() {
    if (g_inScene) { g_device->EndScene(); g_inScene = false; }
}

bool gfxD3D9Init(VkCtx& ctx, Window& win, int w, int h) {
    if (!LoadProcs()) return false;
    g_d3d = g_create9(D3D_SDK_VERSION);
    if (!g_d3d) {
        fprintf(stderr, "[d3d9] Direct3DCreate9 失败\n");
        return false;
    }
    UINT count = g_d3d->GetAdapterCount();
    D3DCAPS9 caps = {};
    if (FAILED(g_d3d->GetDeviceCaps(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, &caps)) ||
        caps.VertexShaderVersion < D3DVS_VERSION(3, 0) || caps.PixelShaderVersion < D3DPS_VERSION(3, 0)) {
        fprintf(stderr, "[d3d9] 显卡不支持 SM3.0（vs 0x%x / ps 0x%x）\n",
                (unsigned)caps.VertexShaderVersion, (unsigned)caps.PixelShaderVersion);
        g_d3d->Release();
        g_d3d = nullptr;
        return false;
    }
    ctx.gpus.clear();
    UINT chosen = D3DADAPTER_DEFAULT;
    for (UINT i = 0; i < count; i++) {
        D3DADAPTER_IDENTIFIER9 id = {};
        if (FAILED(g_d3d->GetAdapterIdentifier(i, 0, &id))) continue;
        GpuInfo info;
        info.name = id.Description;
        info.usable = true;
        info.discrete = true;
        info.vramMB = 0;
        ctx.gpus.push_back(info);
        if (ctx.desiredGpuIndex == (int)i) chosen = i;
    }
    if (ctx.desiredGpuIndex >= (int)count) chosen = D3DADAPTER_DEFAULT;
    ctx.activeGpuIndex = (int)chosen;
    if (!SetupContext(ctx, win, w, h, chosen)) {
        gfxD3D9Shutdown(ctx);
        return false;
    }
    RegisterTable();
    g_initialized = true;
    return true;
}

void gfxD3D9Resize(int w, int h) {
    if (!g_initialized || !g_device) return;
    if (g_ctx && (int)g_ctx->extent.width == w && (int)g_ctx->extent.height == h) return;
    if (g_inScene) { g_device->EndScene(); g_inScene = false; }
    // D3D9 的 Reset 要求释放所有 DEFAULT 池资源；MANAGED 的纹理能自己重建。
    ReleaseTargets();
    if (g_tileTex) { g_tileTex->Release(); g_tileTex = nullptr; }
    g_pp.BackBufferWidth = (UINT)std::max(1, w);
    g_pp.BackBufferHeight = (UINT)std::max(1, h);
    if (FAILED(g_device->Reset(&g_pp))) {
        fprintf(stderr, "[d3d9] 设备 Reset 失败 (%dx%d)\n", w, h);
        return;
    }
    g_devGen++;
    g_initialized = false;
    if (FAILED(g_device->CreateTexture(128, 1, 1, D3DUSAGE_DYNAMIC, D3DFMT_A32B32G32R32F,
                                       D3DPOOL_DEFAULT, &g_tileTex, nullptr))) {
        g_tileTex = nullptr;
    }
    g_tableCopy.clear();
    CreateTargets(w, h);
    if (g_ctx) g_ctx->extent = {(uint32_t)w, (uint32_t)h};
    g_initialized = true;
}

void gfxD3D9Swap() {
    if (!g_initialized || !g_device || !g_rtSurf) return;
    if (g_inScene) { g_device->EndScene(); g_inScene = false; }
    FlushPendingShot();
    IDirect3DSurface9* back = nullptr;
    if (SUCCEEDED(g_device->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &back)) && back) {
        if (g_uiDrawn) {
            // UI 段已经在 8 位表面上合成了完整一帧，直接搬过去（同格式同尺寸，不缩放）。
            g_device->StretchRect(g_encodeSurf, nullptr, back, nullptr, D3DTEXF_NONE);
        } else {
            // 离屏目标是线性浮点，不能直接搬；用全屏 quad 编一次 sRGB 写进后台缓冲。
            EncodeTo(back, g_rtW, g_rtH);
        }
        back->Release();
    }
    g_device->Present(nullptr, nullptr, nullptr, nullptr);
    g_uiDrawn = false;
}

void gfxD3D9Shutdown(VkCtx& ctx) {
    if (!g_device && !g_d3d) return;
    g_inScene = false;
    g_pendingShotBuf = VK_NULL_HANDLE;
    for (auto& kv : g_buffers) {
        if (kv.second.vb) kv.second.vb->Release();
        if (kv.second.ib) kv.second.ib->Release();
    }
    for (auto& kv : g_images) if (kv.second.tex) kv.second.tex->Release();
    for (auto& kv : g_pipelines) {
        PipelineRec& p = kv.second;
        if (p.vs) p.vs->Release();
        if (p.ps) p.ps->Release();
        if (p.decl) p.decl->Release();
    }
    g_buffers.clear(); g_mems.clear(); g_images.clear(); g_samplers.clear();
    g_sets.clear(); g_pipelines.clear(); g_views.clear();
    ReleaseTargets();
    if (g_tileTex) { g_tileTex->Release(); g_tileTex = nullptr; }
    if (g_skyVB) { g_skyVB->Release(); g_skyVB = nullptr; }
    if (g_skyDecl) { g_skyDecl->Release(); g_skyDecl = nullptr; }
    if (g_encodeVS) { g_encodeVS->Release(); g_encodeVS = nullptr; }
    if (g_encodePS) { g_encodePS->Release(); g_encodePS = nullptr; }
    if (g_encodeDecl) { g_encodeDecl->Release(); g_encodeDecl = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
    if (g_d3d) { g_d3d->Release(); g_d3d = nullptr; }
    if (g_d3d9Module) FreeLibrary(g_d3d9Module);
    if (g_compilerModule) FreeLibrary(g_compilerModule);
    g_d3d9Module = g_compilerModule = nullptr;
    g_initialized = false;
    ctx.ok = false;
    ctx.useGL = false;
    g_gfxUseGL = false;
    g_gfxBackend = GfxBackend::Vulkan;
}


