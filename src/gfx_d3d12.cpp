// 独立 D3D12 后端：不经过 Vulkan/GL/ANGLE/D3D11On12，直接把 gfx* 语义映射到 D3D12。
// 运行库按需加载（d3d12.dll / dxgi.dll / d3dcompiler_47.dll），显式 --renderer d3d12
// 才初始化，其他档位的启动路径不受影响。
//
// 这一档的几条硬约束：
// 1) 顶点/索引/常量缓冲全部放在 UPLOAD 堆里并由 CPU 直接写（资源一直处于 COMMON
//    状态，可以直接当 VB/IB/CBV 用，不需要每帧做屏障）。代价是不能在上一次提交
//    还没跑完时改写，所以每帧录制前等一次栅栏，等于固定一帧在飞。
// 2) 本机没有 DXC，着色器复用 shaders/hlsl11/*.hlsl，用 d3dcompiler_47 编到
//    vs_5_0/ps_5_0 的 DXBC（D3D12 接受 SM5.0 字节码，寄存器按根签名声明顺序绑定）。
// 3) D3D12 没有 GenerateMips，图集的 mip 链是渲染层用 vkCmdBlitImage 逐级要的，
//    这里在 CPU 侧按双线性（sRGB 图先解码）缩出每一级再上传。
// 4) 离屏颜色目标建成 TYPELESS：同一条纹理挂 sRGB 与 UNORM 两个 RTV，
//    UI 段换 UNORM 视图就在显示空间混合（和 D3D11 的 UI 段等价，不用拷来拷去）。
#define GFX_SHIM_IMPL
#include "gfx_shim.hpp"
#include "vk.hpp"
#include "window.hpp"
#include "platform.hpp"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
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

using CreateFactory1Fn = HRESULT (WINAPI_CC *)(REFIID, void**);
using CreateDeviceFn = HRESULT (WINAPI_CC *)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using SerializeRootSigFn = HRESULT (WINAPI_CC *)(const D3D12_ROOT_SIGNATURE_DESC*,
                                                 D3D_ROOT_SIGNATURE_VERSION, ID3DBlob**, ID3DBlob**);
using CompileFn = HRESULT (WINAPI_CC *)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO*,
    ID3DInclude*, LPCSTR, LPCSTR, UINT, UINT, ID3D10Blob**, ID3D10Blob**);

// 自己写 IID，避免链接 dxgi/uuid 库，也避免 Vulkan 档被 D3D 导入表拖住。
const GUID kIidFactory2 = {0x50c83a1c, 0xe072, 0x4c48, {0x87,0xb0,0x36,0x30,0xfa,0x36,0xa6,0xd0}};
const GUID kIidDevice   = {0x189819f1, 0x1db6, 0x4b57, {0xbe,0x54,0x18,0x21,0x33,0x9b,0x85,0xf7}};
const GUID kIidResource = {0x696442be, 0xa72e, 0x4059, {0xbc,0x79,0x5b,0x5c,0x98,0x04,0x0f,0xad}};
const GUID kIidQueue    = {0x0ec870a6, 0x5d7e, 0x4c22, {0x8c,0xfc,0x5b,0xaa,0xe0,0x76,0x16,0xed}};
const GUID kIidAlloc    = {0x6102dee4, 0xaf59, 0x4b09, {0xb9,0x99,0xb4,0x4d,0x73,0xf0,0x9b,0x24}};
const GUID kIidList     = {0x5b160d0f, 0xac1b, 0x4185, {0x8b,0xa8,0xb3,0xae,0x42,0xa5,0xa4,0x55}};
const GUID kIidRootSig  = {0xc54a6b66, 0x72df, 0x4ee8, {0x8b,0xe5,0xa9,0x46,0xa1,0x42,0x92,0x14}};
const GUID kIidPso      = {0x765a30f3, 0xf624, 0x4c6f, {0xa8,0x28,0xac,0xe9,0x48,0x62,0x24,0x45}};
const GUID kIidHeap     = {0x8efb471d, 0x616c, 0x4f49, {0x90,0xf7,0x12,0x7b,0xb7,0x63,0xfa,0x51}};
const GUID kIidFence    = {0x0a753dcf, 0xc4d8, 0x4b91, {0xad,0xf6,0xbe,0x5a,0x60,0xd9,0x5a,0x76}};
const GUID kIidSwap3    = {0x94d99bdb, 0xf1f8, 0x4ab0, {0xb2,0x36,0x7d,0xa0,0x17,0x0e,0xda,0xb1}};

HMODULE g_d3d12Module = nullptr;
HMODULE g_dxgiModule = nullptr;
HMODULE g_compilerModule = nullptr;
CreateFactory1Fn g_createFactory = nullptr;
CreateDeviceFn g_createDevice = nullptr;
SerializeRootSigFn g_serializeRootSig = nullptr;
CompileFn g_compile = nullptr;

ID3D12Device* g_device = nullptr;
ID3D12CommandQueue* g_queue = nullptr;
ID3D12CommandAllocator* g_alloc = nullptr;
ID3D12GraphicsCommandList* g_list = nullptr;
ID3D12Fence* g_fence = nullptr;
UINT64 g_fenceValue = 0;      // 已提交到的栅栏值
UINT64 g_fenceDone = 0;       // 已确认完成的值
HANDLE g_fenceEvent = nullptr;
ID3D12RootSignature* g_rootSig = nullptr;

ID3D12DescriptorHeap* g_rtvHeap = nullptr;
UINT g_rtvSize = 0;
ID3D12DescriptorHeap* g_dsvHeap = nullptr;
UINT g_dsvSize = 0;
ID3D12DescriptorHeap* g_srvHeap = nullptr;
UINT g_srvSize = 0;
UINT g_srvCursor = 0;
ID3D12DescriptorHeap* g_sampHeap = nullptr;
UINT g_sampSize = 0;
UINT g_sampNext = 1;          // 0 号槽留作默认采样器（线性+clamp）
// SRV 堆 0 号槽写成空描述符：某个 draw 没绑某张图时表里也有个合法句柄，
// 否则根参数里留着未初始化的表会让 GPU 读到垃圾描述符。
UINT g_srvFirst = 1;

IDXGISwapChain3* g_swap = nullptr;
ID3D12Resource* g_back[4] = {};
D3D12_RESOURCE_STATES g_backState[4] = {};
UINT g_backCount = 0;
// 后台缓冲的实际格式：翻转模型在某些环境只接受 BGRA，这里跟着交换链走。
DXGI_FORMAT g_backFormat = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
ID3D12Resource* g_color = nullptr;   // 离屏颜色（TYPELESS）
// 截图中转：D3D12 不允许拿 TYPELESS 资源当 CopyTextureRegion 的源，只能先"画"进
// 这张类型化的图再拷。也是后台缓冲的中间站。
ID3D12Resource* g_shotTex = nullptr;
D3D12_RESOURCE_STATES g_shotTexState = D3D12_RESOURCE_STATE_COMMON;
ID3D12PipelineState* g_blitPsoRgba = nullptr;  // 搬到 R8G8B8A8_UNORM 目标
ID3D12PipelineState* g_blitPsoSrgb = nullptr;  // 搬到 R8G8B8A8_UNORM_SRGB 目标
ID3D12PipelineState* g_blitPsoBgra = nullptr;  // 搬到 B8G8R8A8_UNORM 目标
UINT g_blitSampler = 0;                         // 采样器堆里的点采样槽
ID3D12Resource* g_depth = nullptr;
ID3D12Resource* g_readback = nullptr;
D3D12_RESOURCE_STATES g_colorState = D3D12_RESOURCE_STATE_COMMON;
D3D12_RESOURCE_STATES g_depthState = D3D12_RESOURCE_STATE_COMMON;

// 推送常量用的环形缓冲：每个 draw 的 pcOrigin 独占 256 字节，帧内不复用。
ID3D12Resource* g_pushRing = nullptr;
uint8_t* g_pushCpu = nullptr;
UINT64 g_pushVA = 0;
size_t g_pushCursor = 0;
size_t g_pushSize = 4u << 20;
UINT64 g_pushVAOfDraw = 0;

VkCtx* g_ctx = nullptr;
bool g_initialized = false;
bool g_firstFrameDone = false;
bool g_listOpen = false;
bool g_uiActive = false;
bool g_unormTarget = false;  // 当前绑的 RTV 是 UNORM 视图（UI 显示空间段），PSO 要换 UNORM 版
int g_frameSerial = 0;
uint64_t g_nextHandle = 0x1000;
VkImage g_swapImageHandle = VK_NULL_HANDLE;
VkPipeline g_boundPipeline = VK_NULL_HANDLE;
UINT g_boundStride = 12;
VkDescriptorSet g_boundSet = VK_NULL_HANDLE;
VkBuffer g_boundVB = VK_NULL_HANDLE;
VkBuffer g_boundIB = VK_NULL_HANDLE;
bool g_shotPending = false;
VkBuffer g_shotBuffer = VK_NULL_HANDLE;
int g_shotW = 0, g_shotH = 0;
UINT g_shotPitch = 0;

std::vector<ID3D12Resource*> g_deferred;   // 等 GPU 追平后再 Release 的资源

uint64_t NextHandle() { return g_nextHandle++; }

template<typename T> T* Find(std::unordered_map<uint64_t, T>& map, uint64_t key) {
    auto it = map.find(key);
    return it == map.end() ? nullptr : &it->second;
}

struct BufferRec {
    size_t size = 0;
    std::vector<uint8_t> cpu;
    ID3D12Resource* res = nullptr;
    VkBufferUsageFlags usage = 0;
    bool uploaded = false;
    bool dynamic = false;
    int lastUploadFrame = -1;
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
    bool mipsReady = false;
    ID3D12Resource* res = nullptr;
    D3D12_RESOURCE_STATES state = D3D12_RESOURCE_STATE_COMMON;
    std::vector<std::vector<uint8_t>> shadow;   // 每级 CPU 副本，用于 CPU 侧 mip 生成
};
struct SamplerRec { UINT index = 0; };
struct ViewRec { VkImage image = VK_NULL_HANDLE; };
struct DescSetRec {
    std::unordered_map<uint32_t, VkBuffer> buffers;
    std::unordered_map<uint32_t, VkImageView> images;
    std::unordered_map<uint32_t, VkSampler> samplers;
};
struct PipelineRec {
    ID3D12PipelineState* pso = nullptr;
    ID3D12PipelineState* psoUnorm = nullptr; // UI 显示空间段用（RTV 格式是 UNORM）
    int kind = 0;
    UINT stride = 12;
    std::string name;
};

std::unordered_map<uint64_t, BufferRec> g_buffers;
std::unordered_map<uint64_t, MemRec> g_mems;
std::unordered_map<uint64_t, ImageRec> g_images;
std::unordered_map<uint64_t, SamplerRec> g_samplers;
std::unordered_map<uint64_t, DescSetRec> g_sets;
std::unordered_map<uint64_t, PipelineRec> g_pipelines;
std::unordered_map<uint64_t, ViewRec> g_views;

D3D12_CPU_DESCRIPTOR_HANDLE RtvCpu(int i) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_rtvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)i * g_rtvSize;
    return h;
}
D3D12_CPU_DESCRIPTOR_HANDLE DsvCpu() { return g_dsvHeap->GetCPUDescriptorHandleForHeapStart(); }
D3D12_CPU_DESCRIPTOR_HANDLE SrvCpu(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_srvHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)i * g_srvSize;
    return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE SrvGpu(UINT i) {
    D3D12_GPU_DESCRIPTOR_HANDLE h = g_srvHeap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += (UINT64)i * g_srvSize;
    return h;
}
D3D12_CPU_DESCRIPTOR_HANDLE SampCpu(UINT i) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = g_sampHeap->GetCPUDescriptorHandleForHeapStart();
    h.ptr += (SIZE_T)i * g_sampSize;
    return h;
}
D3D12_GPU_DESCRIPTOR_HANDLE SampGpu(UINT i) {
    D3D12_GPU_DESCRIPTOR_HANDLE h = g_sampHeap->GetGPUDescriptorHandleForHeapStart();
    h.ptr += (UINT64)i * g_sampSize;
    return h;
}

bool LoadProcs() {
    g_d3d12Module = LoadLibraryA("d3d12.dll");
    g_dxgiModule = LoadLibraryA("dxgi.dll");
    g_compilerModule = LoadLibraryA("d3dcompiler_47.dll");
    if (!g_d3d12Module || !g_dxgiModule || !g_compilerModule) {
        fprintf(stderr, "[d3d12] 系统缺少 d3d12.dll / dxgi.dll / d3dcompiler_47.dll\n");
        return false;
    }
    g_createFactory = (CreateFactory1Fn)(void*)GetProcAddress(g_dxgiModule, "CreateDXGIFactory1");
    g_createDevice = (CreateDeviceFn)(void*)GetProcAddress(g_d3d12Module, "D3D12CreateDevice");
    g_serializeRootSig = (SerializeRootSigFn)(void*)GetProcAddress(g_d3d12Module, "D3D12SerializeRootSignature");
    g_compile = (CompileFn)(void*)GetProcAddress(g_compilerModule, "D3DCompile");
    if (!g_createFactory || !g_createDevice || !g_serializeRootSig || !g_compile) {
        fprintf(stderr, "[d3d12] 无法解析 D3D12 / DXGI / HLSL 编译入口\n");
        return false;
    }
    return true;
}

void DeferRelease(IUnknown* o) {
    if (!o) return;
    g_deferred.push_back((ID3D12Resource*)o);
}
void DrainDeferred() {
    for (auto* r : g_deferred) if (r) r->Release();
    g_deferred.clear();
}

void WaitFence(UINT64 value) {
    if (!g_fence || g_fenceDone >= value) return;
    if (SUCCEEDED(g_fence->SetEventOnCompletion(value, g_fenceEvent))) {
        WaitForSingleObject(g_fenceEvent, INFINITE);
    }
    g_fenceDone = value;
}

// 开始录制：先把上一次提交等完（UPLOAD 堆里的数据随后会被原地改写）。
void BeginRecording() {
    if (g_listOpen) return;
    WaitFence(g_fenceValue);
    DrainDeferred();
    g_alloc->Reset();
    g_list->Reset(g_alloc, nullptr);
    g_srvCursor = g_srvFirst;
    g_pushCursor = 0;
    g_boundPipeline = VK_NULL_HANDLE;
    g_boundSet = VK_NULL_HANDLE;
    g_boundVB = VK_NULL_HANDLE;
    g_boundIB = VK_NULL_HANDLE;
    g_listOpen = true;
}
void EnsureRecording() { if (!g_listOpen) BeginRecording(); }

// 诊断用：GPU 侧出错只会让后续调用静默失败，这里在每段提交后主动问一次设备状态。
void ReportRemoved(const char* tag) {
    if (!g_device) return;
    HRESULT rr = g_device->GetDeviceRemovedReason();
    fprintf(stderr, "[d3d12] %s 后设备状态 0x%x\n", tag, (unsigned)rr);
}

void EndAndExecute(bool wait) {
    if (!g_listOpen) return;
    g_list->Close();
    ID3D12CommandList* lists[1] = {g_list};
    g_queue->ExecuteCommandLists(1, lists);
    g_fenceValue++;
    g_queue->Signal(g_fence, g_fenceValue);
    g_listOpen = false;
    if (wait) WaitFence(g_fenceValue);
}

void Transition(ID3D12Resource* res, D3D12_RESOURCE_STATES& cur, D3D12_RESOURCE_STATES next) {
    if (!res || cur == next) return;
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
    b.Transition.pResource = res;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = cur;
    b.Transition.StateAfter = next;
    g_list->ResourceBarrier(1, &b);
    cur = next;
}

// ---- 全屏 blit：TYPELESS 离屏色的唯一出口 ----
// D3D12 不允许拿 TYPELESS 资源当 CopyTextureRegion 的源（会直接判非法调用并把设备
// 弄成"已移除"），所以呈现与截图都得先"画"进一张类型化的图。
static const char* kBlitHLSL =
    "struct VSOut { float2 uv : TEXCOORD0; float4 pos : SV_Position; };\n"
    "VSOut VSMain(uint id : SV_VertexID) {\n"
    "    VSOut o;\n"
    "    float2 p = float2(float((id << 1) & 2), float(id & 2));\n"
    "    o.uv = p;\n"
    "    o.pos = float4(p * float2(2.0, -2.0) + float2(-1.0, 1.0), 0.0, 1.0);\n"
    "    return o;\n"
    "}\n"
    "Texture2D<float4> blitSrc : register(t0);\n"
    "SamplerState blitSamp : register(s0);\n"
    "float4 PSMain(VSOut i) : SV_Target { return blitSrc.SampleLevel(blitSamp, i.uv, 0); }\n";

bool EnsureBlitPso(DXGI_FORMAT fmt, ID3D12PipelineState** slot) {
    if (*slot) return true;
    ID3D10Blob* vs = nullptr;
    ID3D10Blob* ps = nullptr;
    const SIZE_T len = strlen(kBlitHLSL);
    g_compile(kBlitHLSL, len, "blit.hlsl", nullptr, nullptr, "VSMain", "vs_5_0", 0, 0, &vs, nullptr);
    g_compile(kBlitHLSL, len, "blit.hlsl", nullptr, nullptr, "PSMain", "ps_5_0", 0, 0, &ps, nullptr);
    if (!vs || !ps) {
        if (vs) vs->Release();
        if (ps) ps->Release();
        return false;
    }
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_rootSig;
    pd.VS.pShaderBytecode = vs->GetBufferPointer();
    pd.VS.BytecodeLength = vs->GetBufferSize();
    pd.PS.pShaderBytecode = ps->GetBufferPointer();
    pd.PS.BytecodeLength = ps->GetBufferSize();
    pd.BlendState.RenderTarget[0].BlendEnable = FALSE;
    pd.BlendState.RenderTarget[0].LogicOpEnable = FALSE;
    pd.BlendState.RenderTarget[0].SrcBlend = D3D12_BLEND_ONE;
    pd.BlendState.RenderTarget[0].DestBlend = D3D12_BLEND_ZERO;
    pd.BlendState.RenderTarget[0].BlendOp = D3D12_BLEND_OP_ADD;
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xffffffff;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.RasterizerState.DepthClipEnable = FALSE;
    pd.DepthStencilState.DepthEnable = FALSE;
    pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = fmt;
    pd.DSVFormat = DXGI_FORMAT_UNKNOWN;
    pd.SampleDesc.Count = 1;
    HRESULT hr = g_device->CreateGraphicsPipelineState(&pd, kIidPso, (void**)slot);
    vs->Release();
    ps->Release();
    if (FAILED(hr) || !*slot) {
        fprintf(stderr, "[d3d12] blit 管线创建失败 0x%x（目标格式 %d）\n", (unsigned)hr, (int)fmt);
        return false;
    }
    return true;
}

// 把离屏色按字节原样搬到类型化目标（RTV 必须是 fmt 对应的视图）。
void BlitColorTo(D3D12_CPU_DESCRIPTOR_HANDLE rtv, DXGI_FORMAT fmt, int w, int h) {
    ID3D12PipelineState** slot = fmt == DXGI_FORMAT_B8G8R8A8_UNORM ? &g_blitPsoBgra
                              : (fmt == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ? &g_blitPsoSrgb : &g_blitPsoRgba);
    if (!EnsureBlitPso(fmt, slot)) return;
    Transition(g_color, g_colorState, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    if (g_srvCursor + 1 > 4096) g_srvCursor = g_srvFirst;
    UINT s = g_srvCursor++;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    // 按 UNORM 取：不解码，字节原样进目标，等价于一次拷贝。
    sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    g_device->CreateShaderResourceView(g_color, &sd, SrvCpu(s));
    ID3D12DescriptorHeap* heaps[2] = {g_srvHeap, g_sampHeap};
    g_list->SetDescriptorHeaps(2, heaps);
    g_list->SetGraphicsRootSignature(g_rootSig);
    g_list->SetPipelineState(*slot);
    g_list->SetGraphicsRootDescriptorTable(2, SrvGpu(s));
    g_list->SetGraphicsRootDescriptorTable(4, SampGpu(g_blitSampler));
    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp = {0.0f, 0.0f, (float)w, (float)h, 0.0f, 1.0f};
    D3D12_RECT sc = {0, 0, w, h};
    g_list->RSSetViewports(1, &vp);
    g_list->RSSetScissorRects(1, &sc);
    g_list->DrawInstanced(3, 1, 0, 0);
}

DXGI_FORMAT ToDxgi(VkFormat f, bool srgb) {    if (f == VK_FORMAT_D32_SFLOAT) return DXGI_FORMAT_D32_FLOAT;
    if (srgb) return DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    return DXGI_FORMAT_R8G8B8A8_UNORM;
}

// ---- sRGB 曲线（CPU 侧 mip 生成用，和硬件 SRGB 视图一致）----
float SrgbToLinear(float c) {
    return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
}
float LinearToSrgb(float c) {
    if (c <= 0.0f) return 0.0f;
    if (c >= 1.0f) return 1.0f;
    return c <= 0.0031308f ? c * 12.92f : 1.055f * std::pow(c, 1.0f / 2.4f) - 0.055f;
}

// 把一行 RGBA8 数据以 256 对齐的行距拷进 staging，并记录纹理拷贝位置。
struct Staging {
    ID3D12Resource* res = nullptr;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT foot = {};
};

bool MakeStaging(const uint8_t* pixels, UINT w, UINT h, bool srgb, Staging& out) {
    UINT pitch = (w * 4 + (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    UINT64 total = (UINT64)pitch * h;
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = total;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, kIidResource, (void**)&out.res))) {
        out.res = nullptr;
        return false;
    }
    void* mapped = nullptr;
    D3D12_RANGE range = {0, (SIZE_T)total};
    if (FAILED(out.res->Map(0, &range, &mapped))) {
        out.res->Release();
        out.res = nullptr;
        return false;
    }
    uint8_t* dst = (uint8_t*)mapped;
    for (UINT y = 0; y < h; y++) memcpy(dst + (size_t)y * pitch, pixels + (size_t)y * w * 4, (size_t)w * 4);
    out.res->Unmap(0, nullptr);
    out.foot.Offset = 0;
    out.foot.Footprint.Format = srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
    out.foot.Footprint.Width = w;
    out.foot.Footprint.Height = h;
    out.foot.Footprint.Depth = 1;
    out.foot.Footprint.RowPitch = pitch;
    return true;
}

// 把一块 CPU 像素贴到纹理的某个 mip 的 (dx,dy) 处（记录一条 CopyTextureRegion）。
bool UploadTexturePixels(ImageRec& ir, UINT dx, UINT dy, UINT w, UINT h, UINT mip, const uint8_t* pixels) {
    if (!ir.res || !pixels || !w || !h) return false;
    Staging st;
    if (!MakeStaging(pixels, w, h, ir.srgb, st)) return false;
    Transition(ir.res, ir.state, D3D12_RESOURCE_STATE_COPY_DEST);
    D3D12_TEXTURE_COPY_LOCATION dstl = {};
    dstl.pResource = ir.res;
    dstl.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dstl.SubresourceIndex = mip;
    D3D12_TEXTURE_COPY_LOCATION srcl = {};
    srcl.pResource = st.res;
    srcl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    srcl.PlacedFootprint = st.foot;
    g_list->CopyTextureRegion(&dstl, dx, dy, 0, &srcl, nullptr);
    DeferRelease(st.res);
    return true;
}

void UploadBuffer(VkBuffer handle) {
    BufferRec* b = Find(g_buffers, (uint64_t)handle);
    if (!b || !b->res || b->cpu.empty()) return;
    // 顶点/索引缓冲会被对象池复用并原地改写，渲染层不会通知后端，
    // 所以不能按"已上传"跳过，否则复用后画的是上一块区块的几何。
    bool per_frame = (b->usage & (VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_INDEX_BUFFER_BIT)) != 0;
    if (per_frame) {
        if (b->lastUploadFrame == g_frameSerial) return;
        b->lastUploadFrame = g_frameSerial;
    } else if (b->uploaded && !b->dynamic) {
        return;
    }
    void* mapped = nullptr;
    D3D12_RANGE range = {0, b->size};
    if (FAILED(b->res->Map(0, &range, &mapped))) return;
    memcpy(mapped, b->cpu.data(), b->size);
    b->res->Unmap(0, nullptr);
    b->uploaded = true;
}

bool CreateUploadBuffer(size_t bytes, ID3D12Resource** out) {
    size_t alloc = (bytes + 511) & ~(size_t)511;
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_UPLOAD;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rd.Width = alloc;
    rd.Height = 1;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_UNKNOWN;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    HRESULT hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, kIidResource, (void**)out);
    if (FAILED(hr)) fprintf(stderr, "[d3d12] CreateCommittedResource 失败 %zu 字节: 0x%x\n", alloc, (unsigned)hr);
    return SUCCEEDED(hr);
}

std::string ShaderPath(const std::string& dir, const std::string& base, const char* suffix) {
    std::string p = dir + "/hlsl11/" + base + suffix + ".hlsl";
    if (!vkutil::readFile(p).empty()) return p;
    return std::string("shaders/hlsl11/") + base + suffix + ".hlsl";
}

ID3D10Blob* CompileShader(const std::string& path, const char* entry, const char* target) {
    auto src = vkutil::readFile(path);
    if (src.empty()) { fprintf(stderr, "[d3d12] 找不到着色器 %s\n", path.c_str()); return nullptr; }
    ID3D10Blob* code = nullptr;
    ID3D10Blob* error = nullptr;
    HRESULT hr = g_compile(src.data(), src.size(), path.c_str(), nullptr, nullptr,
                           entry, target, 0, 0, &code, &error);
    if (FAILED(hr)) {
        if (error) {
            fprintf(stderr, "[d3d12] %s 编译失败: %s\n", path.c_str(), (const char*)error->GetBufferPointer());
            error->Release();
        }
        if (code) code->Release();
        return nullptr;
    }
    if (error) {
        const char* msg = (const char*)error->GetBufferPointer();
        if (*msg) fprintf(stderr, "[d3d12] %s 警告: %s\n", path.c_str(), msg);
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

bool BuildRootSignature() {
    D3D12_DESCRIPTOR_RANGE srvRange[2] = {};
    D3D12_DESCRIPTOR_RANGE sampRange[2] = {};
    for (int i = 0; i < 2; i++) {
        srvRange[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        srvRange[i].NumDescriptors = 1;
        srvRange[i].BaseShaderRegister = (UINT)i;
        srvRange[i].RegisterSpace = 0;
        srvRange[i].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
        sampRange[i].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
        sampRange[i].NumDescriptors = 1;
        sampRange[i].BaseShaderRegister = (UINT)i;
        sampRange[i].RegisterSpace = 0;
        sampRange[i].OffsetInDescriptorsFromTableStart = D3D12_DESCRIPTOR_RANGE_OFFSET_APPEND;
    }
    D3D12_ROOT_PARAMETER p[6] = {};
    p[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[0].Descriptor.ShaderRegister = 0;
    p[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    p[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    p[1].Descriptor.ShaderRegister = 1;
    p[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    for (int i = 0; i < 2; i++) {
        p[2 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[2 + i].DescriptorTable.NumDescriptorRanges = 1;
        p[2 + i].DescriptorTable.pDescriptorRanges = &srvRange[i];
        p[2 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        p[4 + i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        p[4 + i].DescriptorTable.NumDescriptorRanges = 1;
        p[4 + i].DescriptorTable.pDescriptorRanges = &sampRange[i];
        p[4 + i].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    rsd.NumParameters = 6;
    rsd.pParameters = p;
    rsd.NumStaticSamplers = 0;
    rsd.pStaticSamplers = nullptr;
    rsd.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    ID3DBlob* blob = nullptr;
    ID3DBlob* err = nullptr;
    if (FAILED(g_serializeRootSig(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) {
        if (err) { fprintf(stderr, "[d3d12] 根签名序列化失败: %s\n", (const char*)err->GetBufferPointer()); err->Release(); }
        return false;
    }
    HRESULT hr = g_device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                              kIidRootSig, (void**)&g_rootSig);
    blob->Release();
    if (FAILED(hr)) { fprintf(stderr, "[d3d12] CreateRootSignature 失败: 0x%x\n", (unsigned)hr); return false; }
    return true;
}

void ReleaseTargets() {
    for (UINT i = 0; i < g_backCount; i++) {
        if (g_back[i]) { DeferRelease(g_back[i]); g_back[i] = nullptr; }
        g_backState[i] = D3D12_RESOURCE_STATE_COMMON;
    }
    g_backCount = 0;
    if (g_color) { DeferRelease(g_color); g_color = nullptr; }
    if (g_shotTex) { DeferRelease(g_shotTex); g_shotTex = nullptr; }
    if (g_depth) { DeferRelease(g_depth); g_depth = nullptr; }
    g_colorState = D3D12_RESOURCE_STATE_COMMON;
    g_shotTexState = D3D12_RESOURCE_STATE_COMMON;
    g_depthState = D3D12_RESOURCE_STATE_COMMON;
}

bool CreateTargets(int w, int h) {
    if (w <= 0 || h <= 0) return false;
    // 离屏颜色：TYPELESS，挂 sRGB（场景）和 UNORM（UI 显示空间段）两个 RTV。
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = (UINT64)w;
    rd.Height = (UINT)h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    D3D12_CLEAR_VALUE cv = {};
    cv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    cv.Color[3] = 1.0f;
    if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
            D3D12_RESOURCE_STATE_COMMON, &cv, kIidResource, (void**)&g_color))) {
        fprintf(stderr, "[d3d12] 离屏颜色目标创建失败 %dx%d\n", w, h);
        return false;
    }
    g_colorState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    rtv.Texture2D.MipSlice = 0;
    rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    g_device->CreateRenderTargetView(g_color, &rtv, RtvCpu(0));
    rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    g_device->CreateRenderTargetView(g_color, &rtv, RtvCpu(1));

    D3D12_RESOURCE_DESC dd = rd;
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE dcv = {};
    dcv.Format = DXGI_FORMAT_D32_FLOAT;
    dcv.DepthStencil.Depth = 1.0f;
    if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &dd,
            D3D12_RESOURCE_STATE_COMMON, &dcv, kIidResource, (void**)&g_depth))) {
        fprintf(stderr, "[d3d12] 深度目标创建失败 %dx%d\n", w, h);
        return false;
    }
    g_depthState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
    dsv.Format = DXGI_FORMAT_D32_FLOAT;
    dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    g_device->CreateDepthStencilView(g_depth, &dsv, DsvCpu());
    // 交换链后台缓冲的 RTV（RTV 堆 2、3 号槽）
    for (UINT i = 0; i < g_backCount; i++) {
        D3D12_RENDER_TARGET_VIEW_DESC brtv = {};
        brtv.Format = g_backFormat;
        brtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        g_device->CreateRenderTargetView(g_back[i], &brtv, RtvCpu(2 + i));
    }
    // 截图/呈现的中转图：类型化 R8G8B8A8_UNORM，可直接当拷贝源。
    D3D12_RESOURCE_DESC srd = rd;
    srd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    if (FAILED(g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &srd,
            D3D12_RESOURCE_STATE_COMMON, nullptr, kIidResource, (void**)&g_shotTex))) {
        fprintf(stderr, "[d3d12] 中转图创建失败 %dx%d\n", w, h);
        return false;
    }
    g_shotTexState = D3D12_RESOURCE_STATE_COMMON;
    D3D12_RENDER_TARGET_VIEW_DESC srtv = {};
    srtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    srtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    g_device->CreateRenderTargetView(g_shotTex, &srtv, RtvCpu(4));
    // 截图回读缓冲
    UINT pitch = ((UINT)w * 4 + (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    D3D12_HEAP_PROPERTIES rhp = {};
    rhp.Type = D3D12_HEAP_TYPE_READBACK;
    rhp.CreationNodeMask = 1;
    rhp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rrd = {};
    rrd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    rrd.Width = (UINT64)pitch * (UINT)h;
    rrd.Height = 1;
    rrd.DepthOrArraySize = 1;
    rrd.MipLevels = 1;
    rrd.Format = DXGI_FORMAT_UNKNOWN;
    rrd.SampleDesc.Count = 1;
    rrd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(g_device->CreateCommittedResource(&rhp, D3D12_HEAP_FLAG_NONE, &rrd,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, kIidResource, (void**)&g_readback))) {
        fprintf(stderr, "[d3d12] 回读缓冲创建失败 %dx%d\n", w, h);
        return false;
    }
    g_shotPitch = pitch;
    return true;
}

bool InitTargets() {
    // 推送常量环
    if (!CreateUploadBuffer(g_pushSize, &g_pushRing)) return false;
    void* mapped = nullptr;
    if (FAILED(g_pushRing->Map(0, nullptr, &mapped))) return false;
    g_pushCpu = (uint8_t*)mapped;
    g_pushVA = g_pushRing->GetGPUVirtualAddress();
    // 默认采样器（0 号槽）：线性 + clamp
    {
        D3D12_SAMPLER_DESC sd = {};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sd.MinLOD = 0.0f;
        sd.MaxLOD = 1000.0f;
        sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sd.MaxAnisotropy = 1;
        g_device->CreateSampler(&sd, SampCpu(0));
    }
    // 全屏 blit 用的点采样槽：1:1 搬像素，绝不能插值。
    {
        g_blitSampler = g_sampNext++;
        D3D12_SAMPLER_DESC sd = {};
        sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        sd.MaxLOD = 1000.0f;
        sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
        sd.MaxAnisotropy = 1;
        g_device->CreateSampler(&sd, SampCpu(g_blitSampler));
    }
    // SRV 堆 0 号槽：空描述符（pResource = nullptr 是合法的 null descriptor）
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;
        g_device->CreateShaderResourceView(nullptr, &sd, SrvCpu(0));
    }
    return true;
}

bool SetupDevice(VkCtx& ctx, IDXGIAdapter* adapter) {
    HRESULT hr = g_createDevice(adapter, D3D_FEATURE_LEVEL_11_0, kIidDevice, (void**)&g_device);
    if (FAILED(hr) || !g_device) {
        fprintf(stderr, "[d3d12] D3D12CreateDevice 失败: 0x%x\n", (unsigned)hr);
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(g_device->CreateCommandQueue(&qd, kIidQueue, (void**)&g_queue))) return false;
    if (FAILED(g_device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, kIidAlloc, (void**)&g_alloc))) return false;
    if (FAILED(g_device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, g_alloc, nullptr,
                                           kIidList, (void**)&g_list))) return false;
    g_list->Close();   // 先关掉，第一帧 BeginRecording 会 Reset
    if (FAILED(g_device->CreateFence(0, D3D12_FENCE_FLAG_NONE, kIidFence, (void**)&g_fence))) return false;
    g_fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (!g_fenceEvent) return false;

    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.NumDescriptors = 8;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
    if (FAILED(g_device->CreateDescriptorHeap(&hd, kIidHeap, (void**)&g_rtvHeap))) return false;
    g_rtvSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    hd.NumDescriptors = 1;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
    if (FAILED(g_device->CreateDescriptorHeap(&hd, kIidHeap, (void**)&g_dsvHeap))) return false;
    g_dsvSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV);
    hd.NumDescriptors = 4096;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_device->CreateDescriptorHeap(&hd, kIidHeap, (void**)&g_srvHeap))) return false;
    g_srvSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    hd.NumDescriptors = 64;
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(g_device->CreateDescriptorHeap(&hd, kIidHeap, (void**)&g_sampHeap))) return false;
    g_sampSize = g_device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);

    if (!BuildRootSignature()) return false;
    if (!InitTargets()) return false;
    ctx.props.limits.maxSamplerAnisotropy = 16.0f;
    return true;
}

bool CreateSwapChain(Window& win, int w, int h) {
    IDXGIFactory2* factory = nullptr;
    if (FAILED(g_createFactory(kIidFactory2, (void**)&factory))) return false;
    DXGI_SWAP_CHAIN_DESC1 scd = {};
    scd.Width = (UINT)w;
    scd.Height = (UINT)h;
    scd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    IDXGISwapChain1* swap1 = nullptr;
    // 翻转模型在非交互窗口站、远程桌面、老驱动上会直接给 DXGI_ERROR_INVALID_CALL。
    // 按 sRGB 丢弃 → BGRA 丢弃 → sRGB 顺序 → BGRA 顺序 逐档降级，成功哪档用哪档。
    struct Variant { DXGI_FORMAT fmt; DXGI_SWAP_EFFECT effect; const char* name; };
    const Variant variants[] = {
        {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_SWAP_EFFECT_FLIP_DISCARD, "R8G8B8A8_SRGB/FLIP_DISCARD"},
        {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_EFFECT_FLIP_DISCARD, "B8G8R8A8_UNORM/FLIP_DISCARD"},
        {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, "R8G8B8A8_SRGB/FLIP_SEQUENTIAL"},
        {DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL, "B8G8R8A8_UNORM/FLIP_SEQUENTIAL"},
    };
    HRESULT hr = E_FAIL;
    const char* used = "";
    for (const Variant& v : variants) {
        scd.Format = v.fmt;
        scd.SwapEffect = v.effect;
        hr = factory->CreateSwapChainForHwnd((IUnknown*)g_queue, (HWND)win.hwnd(),
                                            &scd, nullptr, nullptr, &swap1);
        if (SUCCEEDED(hr)) { g_backFormat = v.fmt; used = v.name; break; }
        fprintf(stderr, "[d3d12] 交换链 %s 失败: 0x%x\n", v.name, (unsigned)hr);
        swap1 = nullptr;
    }
    if (!swap1) {
        fprintf(stderr, "[d3d12] CreateSwapChainForHwnd 全部失败（最后 0x%x，窗口 %dx%d）\n",
                (unsigned)hr, w, h);
        factory->Release();
        return false;
    }
    fprintf(stderr, "[d3d12] 交换链格式 %s\n", used);
    hr = swap1->QueryInterface(kIidSwap3, (void**)&g_swap);
    swap1->Release();
    factory->Release();
    if (FAILED(hr) || !g_swap) { fprintf(stderr, "[d3d12] 取不到 IDXGISwapChain3\n"); return false; }
    g_backCount = scd.BufferCount;
    for (UINT i = 0; i < g_backCount; i++) {
        if (FAILED(g_swap->GetBuffer(i, kIidResource, (void**)&g_back[i]))) return false;
        g_backState[i] = D3D12_RESOURCE_STATE_COMMON;
    }
    return true;
}

// ---- gfx* 实现 ----
VkResult CreateImage(VkDevice, const VkImageCreateInfo* ci, const VkAllocationCallbacks*, VkImage* out) {
    ImageRec rec;
    rec.w = (int)ci->extent.width;
    rec.h = (int)ci->extent.height;
    rec.mips = ci->mipLevels ? ci->mipLevels : 1;
    unsigned maxMips = 1;
    while ((1u << maxMips) <= (unsigned)std::max(rec.w, rec.h)) maxMips++;
    rec.mips = std::min(rec.mips, maxMips);
    rec.srgb = ci->format == VK_FORMAT_R8G8B8A8_SRGB || ci->format == VK_FORMAT_B8G8R8A8_SRGB;
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;
    hp.CreationNodeMask = 1;
    hp.VisibleNodeMask = 1;
    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = (UINT64)rec.w;
    rd.Height = (UINT)rec.h;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = (UINT16)rec.mips;
    rd.Format = ToDxgi(ci->format, rec.srgb);
    rd.SampleDesc.Count = 1;
    rd.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    rd.Flags = D3D12_RESOURCE_FLAG_NONE;
    HRESULT hr = g_device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
        D3D12_RESOURCE_STATE_COMMON, nullptr, kIidResource, (void**)&rec.res);
    if (FAILED(hr)) {
        fprintf(stderr, "[d3d12] 纹理创建失败: 0x%x (%dx%d mips=%u)\n", (unsigned)hr, rec.w, rec.h, rec.mips);
        return VK_ERROR_OUT_OF_HOST_MEMORY;
    }
    rec.state = D3D12_RESOURCE_STATE_COMMON;
    // CPU 影子：mip 0 用来贴图，其余级在 blit 时按需生成。
    rec.shadow.resize(rec.mips);
    for (uint32_t m = 0; m < rec.mips; m++) {
        int lw = std::max(1, rec.w >> m), lh = std::max(1, rec.h >> m);
        rec.shadow[m].assign((size_t)lw * lh * 4, 0);
    }
    *out = (VkImage)NextHandle();
    g_images[(uint64_t)*out] = rec;
    return VK_SUCCESS;
}
void DestroyBuffer(VkDevice, VkBuffer b, const VkAllocationCallbacks*) {
    BufferRec* r = Find(g_buffers, (uint64_t)b);
    if (r && r->res) DeferRelease(r->res);
    g_buffers.erase((uint64_t)b);
}
void DestroyImage(VkDevice, VkImage i, const VkAllocationCallbacks*) {
    ImageRec* r = Find(g_images, (uint64_t)i);
    if (r && r->res) DeferRelease(r->res);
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
    if (r && r->pso) DeferRelease(r->pso);
    if (r && r->psoUnorm) DeferRelease(r->psoUnorm);
    g_pipelines.erase((uint64_t)p);
}
VkResult CreateSampler(VkDevice, const VkSamplerCreateInfo* ci, const VkAllocationCallbacks*, VkSampler* out) {
    D3D12_SAMPLER_DESC sd = {};
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    // 各向异性与 Vulkan 侧对齐，否则斜视的大片水面会挑到不同 mip，两档差十来个色阶。
    const bool aniso = ci->anisotropyEnable != VK_FALSE && ci->maxAnisotropy > 1.0f;
    if (aniso) {
        sd.Filter = D3D12_FILTER_ANISOTROPIC;
        sd.MaxAnisotropy = (UINT)(ci->maxAnisotropy < 16.0f ? ci->maxAnisotropy : 16.0f);
        if (sd.MaxAnisotropy < 2) sd.MaxAnisotropy = 2;
    } else {
        sd.Filter = ci->magFilter == VK_FILTER_NEAREST ? D3D12_FILTER_MIN_MAG_MIP_POINT
                                                      : D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        if (ci->magFilter == VK_FILTER_NEAREST && ci->minFilter == VK_FILTER_LINEAR)
            sd.Filter = D3D12_FILTER_MIN_LINEAR_MAG_MIP_POINT;
        if (ci->minFilter == VK_FILTER_NEAREST && ci->mipmapMode == VK_SAMPLER_MIPMAP_MODE_LINEAR)
            sd.Filter = D3D12_FILTER_MIN_MAG_POINT_MIP_LINEAR;
        sd.MaxAnisotropy = 1;
    }
    sd.MinLOD = ci->minLod;
    sd.MaxLOD = ci->maxLod > 0.0f ? ci->maxLod : 1000.0f;
    sd.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    if (g_sampNext >= 64) g_sampNext = 1;
    UINT idx = g_sampNext++;
    g_device->CreateSampler(&sd, SampCpu(idx));
    SamplerRec rec;
    rec.index = idx;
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
VkResult BeginCommandBuffer(VkCommandBuffer, const VkCommandBufferBeginInfo*) {
    BeginRecording();
    g_firstFrameDone = true;
    return VK_SUCCESS;
}
VkResult EndCommandBuffer(VkCommandBuffer) { return VK_SUCCESS; }
void CmdPipelineBarrier(VkCommandBuffer, VkPipelineStageFlags, VkPipelineStageFlags, VkDependencyFlags,
                        uint32_t, const VkMemoryBarrier*, uint32_t, const VkBufferMemoryBarrier*,
                        uint32_t, const VkImageMemoryBarrier*) {}

void CmdCopyBufferToImage(VkCommandBuffer, VkBuffer src, VkImage img, VkImageLayout,
                          uint32_t n, const VkBufferImageCopy* copies) {
    BufferRec* br = Find(g_buffers, (uint64_t)src);
    ImageRec* ir = Find(g_images, (uint64_t)img);
    if (!br || !ir || !ir->res) return;
    EnsureRecording();
    size_t offset = 0;
    for (uint32_t i = 0; i < n; i++) {
        UINT w = copies[i].imageExtent.width, h = copies[i].imageExtent.height;
        UINT dx = copies[i].imageOffset.x, dy = copies[i].imageOffset.y;
        UINT mip = copies[i].imageSubresource.mipLevel;
        if (offset + (size_t)w * h * 4 > br->cpu.size()) break;
        // CPU 影子（mip 生成与回读都靠它）
        if (mip < ir->shadow.size()) {
            int lw = std::max(1, ir->w >> mip), lh = std::max(1, ir->h >> mip);
            for (UINT y = 0; y < h; y++) {
                int ty = (int)(dy + y);
                if (ty >= lh) break;
                size_t dstOff = ((size_t)ty * lw + dx) * 4;
                if (dstOff + (size_t)w * 4 > ir->shadow[mip].size()) break;
                memcpy(ir->shadow[mip].data() + dstOff, br->cpu.data() + offset + (size_t)y * w * 4, (size_t)w * 4);
            }
        }
        UploadTexturePixels(*ir, dx, dy, w, h, mip, br->cpu.data() + offset);
        offset += (size_t)w * h * 4;
    }
}

void CmdCopyImageToBuffer(VkCommandBuffer, VkImage img, VkImageLayout, VkBuffer dst,
                          uint32_t n, const VkBufferImageCopy* copies) {
    BufferRec* br = Find(g_buffers, (uint64_t)dst);
    if (!br || !n || !g_readback || img != g_swapImageHandle) {
        fprintf(stderr, "[d3d12] 截图拷贝被跳过：buffer=%p n=%u readback=%p swap=%s\n",
                (void*)br, n, (void*)g_readback, img == g_swapImageHandle ? "同" : "不同");
        return;
    }
    EnsureRecording();
    int w = (int)copies[0].imageExtent.width, h = (int)copies[0].imageExtent.height;
    UINT pitch = ((UINT)w * 4 + (D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1)) & ~(D3D12_TEXTURE_DATA_PITCH_ALIGNMENT - 1);
    if (pitch != g_shotPitch || (int)g_ctx->extent.width != w || (int)g_ctx->extent.height != h) {
        fprintf(stderr, "[d3d12] 截图拷贝被跳过：pitch=%u/%u 尺寸=%dx%d/%ux%u\n",
                pitch, g_shotPitch, w, h, g_ctx->extent.width, g_ctx->extent.height);
        return;
    }
    // 真正的拷贝推到 Swap 里做：那张 TYPELESS 色图要先经 blit 画进类型化中转，
    // 才能当 CopyTextureRegion 的源。
    g_shotPending = true;
    g_shotBuffer = dst;
    g_shotW = w;
    g_shotH = h;
}

// 图集 mip：D3D12 没有 GenerateMips，这里按渲染层要的那一级在 CPU 上缩出来再上传。
// 双线性采样点与 vkCmdBlitImage 的 VK_FILTER_LINEAR 一致；sRGB 图先解码再滤再编码。
void CmdBlitImage(VkCommandBuffer, VkImage src, VkImageLayout, VkImage dst, VkImageLayout,
                  uint32_t n, const VkImageBlit* blits, VkFilter) {
    if (src != dst) return;
    ImageRec* ir = Find(g_images, (uint64_t)src);
    if (!ir || !ir->res || ir->mips < 2 || n == 0) return;
    EnsureRecording();
    for (uint32_t i = 0; i < n; i++) {
        uint32_t sm = blits[i].srcSubresource.mipLevel;
        uint32_t dm = blits[i].dstSubresource.mipLevel;
        if (sm >= ir->mips || dm >= ir->mips || dm <= sm) continue;
        int sw = std::max(1, ir->w >> sm), sh = std::max(1, ir->h >> sm);
        int dw = std::max(1, ir->w >> dm), dh = std::max(1, ir->h >> dm);
        const std::vector<uint8_t>& sbuf = ir->shadow[sm];
        std::vector<uint8_t>& dbuf = ir->shadow[dm];
        if (sbuf.empty()) continue;
        dbuf.assign((size_t)dw * dh * 4, 0);
        for (int y = 0; y < dh; y++) {
            float sy = ((float)y + 0.5f) * (float)sh / (float)dh - 0.5f;
            int y0 = (int)std::floor(sy);
            float fy = sy - (float)y0;
            int y1 = std::min(sh - 1, std::max(0, y0 + 1));
            y0 = std::min(sh - 1, std::max(0, y0));
            for (int x = 0; x < dw; x++) {
                float sx = ((float)x + 0.5f) * (float)sw / (float)dw - 0.5f;
                int x0 = (int)std::floor(sx);
                float fx = sx - (float)x0;
                int x1 = std::min(sw - 1, std::max(0, x0 + 1));
                x0 = std::min(sw - 1, std::max(0, x0));
                for (int c = 0; c < 4; c++) {
                    float v[4];
                    const int xs[2] = {x0, x1};
                    const int ys[2] = {y0, y1};
                    const float wx[2] = {1.0f - fx, fx};
                    const float wy[2] = {1.0f - fy, fy};
                    for (int k = 0; k < 4; k++) {
                        float acc = 0.0f, wsum = 0.0f;
                        for (int by = 0; by < 2; by++) {
                            for (int bx = 0; bx < 2; bx++) {
                                size_t o = ((size_t)ys[by] * sw + xs[bx]) * 4 + c;
                                float s = (float)sbuf[o] / 255.0f;
                                if (ir->srgb && c < 3) s = SrgbToLinear(s);
                                acc += s * wx[bx] * wy[by];
                                wsum += wx[bx] * wy[by];
                            }
                        }
                        acc = wsum > 0.0f ? acc / wsum : 0.0f;
                        if (ir->srgb && c < 3) acc = LinearToSrgb(acc);
                        v[k] = acc;
                    }
                    dbuf[((size_t)y * dw + x) * 4 + c] = (uint8_t)(std::min(1.0f, std::max(0.0f, v[c])) * 255.0f + 0.5f);
                }
            }
        }
        UploadTexturePixels(*ir, 0, 0, (UINT)dw, (UINT)dh, dm, dbuf.data());
    }
    ir->mipsReady = true;
}

void CmdBeginRenderPass(VkCommandBuffer, const VkRenderPassBeginInfo* rp, VkSubpassContents) {
    if (!g_color || !g_depth) return;
    EnsureRecording();
    g_frameSerial++;
    Transition(g_color, g_colorState, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Transition(g_depth, g_depthState, D3D12_RESOURCE_STATE_DEPTH_WRITE);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = RtvCpu(0);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = DsvCpu();
    g_list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    g_unormTarget = false;
    float clear[4] = {0, 0, 0, 1};
    if (rp->clearValueCount > 0) memcpy(clear, rp->pClearValues[0].color.float32, sizeof(clear));
    g_list->ClearRenderTargetView(rtv, clear, 0, nullptr);
    if (rp->clearValueCount > 1)
        g_list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, rp->pClearValues[1].depthStencil.depth, 0, 0, nullptr);
    g_list->SetGraphicsRootSignature(g_rootSig);
    ID3D12DescriptorHeap* heaps[2] = {g_srvHeap, g_sampHeap};
    g_list->SetDescriptorHeaps(2, heaps);
    g_list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
}
void CmdEndRenderPass(VkCommandBuffer) {}
void CmdSetViewport(VkCommandBuffer, uint32_t, uint32_t, const VkViewport* vp) {
    D3D12_VIEWPORT v = {};
    v.TopLeftX = vp->x;
    v.TopLeftY = vp->y;
    v.Width = vp->width;
    v.Height = vp->height;
    v.MinDepth = vp->minDepth;
    v.MaxDepth = vp->maxDepth;
    g_list->RSSetViewports(1, &v);
}
void CmdSetScissor(VkCommandBuffer, uint32_t, uint32_t, const VkRect2D* r) {
    D3D12_RECT rect = {};
    rect.left = r->offset.x;
    rect.top = r->offset.y;
    rect.right = r->offset.x + (LONG)r->extent.width;
    rect.bottom = r->offset.y + (LONG)r->extent.height;
    g_list->RSSetScissorRects(1, &rect);
}
void CmdBindPipeline(VkCommandBuffer, VkPipelineBindPoint, VkPipeline p) {
    EnsureRecording();
    g_boundPipeline = p;
    PipelineRec* rec = Find(g_pipelines, (uint64_t)p);
    if (!rec || !rec->pso) return;
    ID3D12PipelineState* use = (g_unormTarget && rec->psoUnorm) ? rec->psoUnorm : rec->pso;
    g_list->SetPipelineState(use);
    g_boundStride = rec->stride;
}
void CmdBindDescriptorSets(VkCommandBuffer, VkPipelineBindPoint, VkPipelineLayout,
                           uint32_t, uint32_t, const VkDescriptorSet* sets, uint32_t, const uint32_t*) {
    if (!sets || !sets[0]) return;
    EnsureRecording();
    g_boundSet = sets[0];
    PipelineRec* pipe = Find(g_pipelines, (uint64_t)g_boundPipeline);
    DescSetRec* set = Find(g_sets, (uint64_t)g_boundSet);
    if (!pipe || !set) return;
    auto b0 = set->buffers.find(0);
    if (b0 != set->buffers.end()) {
        UploadBuffer(b0->second);
        BufferRec* br = Find(g_buffers, (uint64_t)b0->second);
        if (br && br->res) g_list->SetGraphicsRootConstantBufferView(0, br->res->GetGPUVirtualAddress());
    }
    // 区块原点：顶点着色器里是 b1，只有地形/水面/实体用。
    if (pipe->kind != 0) g_list->SetGraphicsRootConstantBufferView(1, g_pushVAOfDraw ? g_pushVAOfDraw : g_pushVA);
    int count = pipe->kind == 1 ? 2 : (pipe->kind == 2 ? 1 : 0);
    int base = pipe->kind == 1 ? 1 : 0;
    for (int i = 0; i < count; i++) {
        ImageRec* image = nullptr;
        auto im = set->images.find((uint32_t)(base + i));
        if (im != set->images.end()) {
            ViewRec* view = Find(g_views, (uint64_t)im->second);
            if (view) image = Find(g_images, (uint64_t)view->image);
        }
        if (image && image->res) {
            Transition(image->res, image->state, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
            if (g_srvCursor + 1 > 4096) g_srvCursor = g_srvFirst;
            UINT slot = g_srvCursor++;
            D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
            sd.Format = image->srgb ? DXGI_FORMAT_R8G8B8A8_UNORM_SRGB : DXGI_FORMAT_R8G8B8A8_UNORM;
            sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            sd.Texture2D.MostDetailedMip = 0;
            sd.Texture2D.MipLevels = image->mips;
            g_device->CreateShaderResourceView(image->res, &sd, SrvCpu(slot));
            g_list->SetGraphicsRootDescriptorTable(2 + i, SrvGpu(slot));
        } else {
            // 这一档管线没有这张图（比如水面只用 t0）：给个空描述符，别留悬空表。
            g_list->SetGraphicsRootDescriptorTable(2 + i, SrvGpu(0));
        }
        auto sm = set->samplers.find((uint32_t)(base + i));
        SamplerRec* sampler = sm == set->samplers.end() ? nullptr : Find(g_samplers, (uint64_t)sm->second);
        g_list->SetGraphicsRootDescriptorTable(4 + i, SampGpu(sampler ? sampler->index : 0));
    }
}
void CmdBindVertexBuffers(VkCommandBuffer, uint32_t first, uint32_t n, const VkBuffer* bs, const VkDeviceSize* offs) {
    if (!n || !bs) return;
    EnsureRecording();
    g_boundVB = bs[0];
    UploadBuffer(bs[0]);
    BufferRec* br = Find(g_buffers, (uint64_t)bs[0]);
    if (!br || !br->res) return;
    D3D12_VERTEX_BUFFER_VIEW vbv = {};
    vbv.BufferLocation = br->res->GetGPUVirtualAddress() + (offs ? offs[0] : 0);
    vbv.SizeInBytes = (UINT)br->size;
    vbv.StrideInBytes = g_boundStride;
    g_list->IASetVertexBuffers(first, 1, &vbv);
}
void CmdBindIndexBuffer(VkCommandBuffer, VkBuffer b, VkDeviceSize off, VkIndexType t) {
    EnsureRecording();
    UploadBuffer(b);
    BufferRec* br = Find(g_buffers, (uint64_t)b);
    if (!br || !br->res) return;
    g_boundIB = b;
    D3D12_INDEX_BUFFER_VIEW ibv = {};
    ibv.BufferLocation = br->res->GetGPUVirtualAddress() + off;
    ibv.SizeInBytes = (UINT)(br->size - off);
    ibv.Format = t == VK_INDEX_TYPE_UINT16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    g_list->IASetIndexBuffer(&ibv);
}
void CmdPushConstants(VkCommandBuffer, VkPipelineLayout, VkShaderStageFlags, uint32_t, uint32_t size, const void* data) {
    if (!g_pushCpu || !data || size < 16) return;
    EnsureRecording();
    // 每个 draw 独占一段 256 字节，否则同一帧里所有区块都会拿到最后一次写的原点。
    if (g_pushCursor + 256 > g_pushSize) g_pushCursor = 0;
    uint8_t* dst = g_pushCpu + g_pushCursor;
    memcpy(dst, data, 16);
    g_pushVAOfDraw = g_pushVA + g_pushCursor;
    g_pushCursor += 256;
    // 每个区块的原点各不相同，必须在推送时就把 b1 指到这一份上：
    // D3D12 的根参数是录制期状态，等到 draw 时再统一设就只剩最后一次的值了。
    g_list->SetGraphicsRootConstantBufferView(1, g_pushVAOfDraw);
}
void CmdDraw(VkCommandBuffer, uint32_t vc, uint32_t, uint32_t first, uint32_t) {
    EnsureRecording();
    g_list->DrawInstanced(vc, 1, first, 0);
}
void CmdDrawIndexed(VkCommandBuffer, uint32_t ic, uint32_t, uint32_t first, int32_t, uint32_t) {
    EnsureRecording();
    g_list->DrawIndexedInstanced(ic, 1, first, 0, 0);
}
VkResult QueueSubmit(VkQueue, uint32_t, const VkSubmitInfo*, VkFence) {
    EndAndExecute(true);
    return VK_SUCCESS;
}
VkResult QueueWaitIdle(VkQueue) { EndAndExecute(true); return VK_SUCCESS; }
VkResult WaitForFences(VkDevice, uint32_t, const VkFence*, VkBool32, uint64_t) { return VK_SUCCESS; }
void DeviceWaitIdle(VkDevice) { EndAndExecute(true); }
void GetPhysicalDeviceFeatures(VkPhysicalDevice, VkPhysicalDeviceFeatures* f) { if (f) f->samplerAnisotropy = VK_TRUE; }

std::vector<char> ReadFileShim(const std::string& path) { return vkutil::readFile(path); }
bool CreateBuffer(VkCtx&, VkDeviceSize size, VkBufferUsageFlags usage, VkMemoryPropertyFlags, Buffer2& out) {
    BufferRec rec;
    rec.size = (size_t)size;
    rec.cpu.assign(rec.size, 0);
    rec.usage = usage;
    rec.dynamic = (usage & VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT) != 0 || !g_firstFrameDone;
    if (!CreateUploadBuffer(std::max<size_t>(rec.size, 16), &rec.res)) {
        fprintf(stderr, "[d3d12] 缓冲创建失败 %zu 字节\n", rec.size);
        return false;
    }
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
    ID3D10Blob* vsBlob = CompileShader(ShaderPath(shaderDir, vbase, "_VS"), "VSMain", "vs_5_0");
    ID3D10Blob* psBlob = CompileShader(ShaderPath(shaderDir, fbase, "_PS"), "PSMain", "ps_5_0");
    if (!vsBlob || !psBlob) {
        if (vsBlob) vsBlob->Release();
        if (psBlob) psBlob->Release();
        return VK_NULL_HANDLE;
    }
    PipelineRec rec;
    rec.kind = ClassifyShader(vbase);
    rec.name = vbase;
    rec.stride = rec.kind == 2 ? 32 : 12;

    D3D12_INPUT_ELEMENT_DESC elems[3] = {};
    UINT elemCount = 0;
    if (rec.kind == 1) {
        // TerrainVertex：int16 x,y,z,w（8 字节）+ u,v,tex,shade（4 字节）
        elems[0] = {"POSITION", 0, DXGI_FORMAT_R16G16B16A16_SINT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        elems[1] = {"TEXCOORD", 0, DXGI_FORMAT_R8G8B8A8_UINT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        elemCount = 2;
    } else if (rec.kind == 2) {
        elems[0] = {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        elems[1] = {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        elems[2] = {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0};
        elemCount = 3;
    }

    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = g_rootSig;
    pd.VS.pShaderBytecode = vsBlob->GetBufferPointer();
    pd.VS.BytecodeLength = vsBlob->GetBufferSize();
    pd.PS.pShaderBytecode = psBlob->GetBufferPointer();
    pd.PS.BytecodeLength = psBlob->GetBufferSize();
    pd.BlendState.AlphaToCoverageEnable = FALSE;
    pd.BlendState.IndependentBlendEnable = FALSE;
    D3D12_RENDER_TARGET_BLEND_DESC& bt = pd.BlendState.RenderTarget[0];
    bt.BlendEnable = blend ? TRUE : FALSE;
    bt.LogicOpEnable = FALSE;
    bt.SrcBlend = D3D12_BLEND_SRC_ALPHA;
    bt.DestBlend = D3D12_BLEND_INV_SRC_ALPHA;
    bt.BlendOp = D3D12_BLEND_OP_ADD;
    bt.SrcBlendAlpha = D3D12_BLEND_SRC_ALPHA;
    bt.DestBlendAlpha = D3D12_BLEND_INV_SRC_ALPHA;
    bt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    bt.LogicOp = D3D12_LOGIC_OP_NOOP;
    bt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pd.SampleMask = 0xffffffff;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = cull == VK_CULL_MODE_NONE ? D3D12_CULL_MODE_NONE : D3D12_CULL_MODE_BACK;
    pd.RasterizerState.FrontCounterClockwise = TRUE;
    pd.RasterizerState.DepthBias = 0;
    pd.RasterizerState.DepthBiasClamp = 0.0f;
    pd.RasterizerState.SlopeScaledDepthBias = 0.0f;
    pd.RasterizerState.DepthClipEnable = TRUE;
    pd.RasterizerState.MultisampleEnable = FALSE;
    pd.RasterizerState.AntialiasedLineEnable = FALSE;
    pd.DepthStencilState.DepthEnable = depthTest ? TRUE : FALSE;
    pd.DepthStencilState.DepthWriteMask = depthWrite ? D3D12_DEPTH_WRITE_MASK_ALL : D3D12_DEPTH_WRITE_MASK_ZERO;
    pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
    pd.DepthStencilState.StencilEnable = FALSE;
    pd.InputLayout.pInputElementDescs = elemCount ? elems : nullptr;
    pd.InputLayout.NumElements = elemCount;
    pd.IBStripCutValue = D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_DISABLED;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
    pd.DSVFormat = DXGI_FORMAT_D32_FLOAT;
    pd.SampleDesc.Count = 1;
    pd.NodeMask = 0;
    pd.CachedPSO.pCachedBlob = nullptr;
    pd.Flags = D3D12_PIPELINE_STATE_FLAG_NONE;
    HRESULT hr = g_device->CreateGraphicsPipelineState(&pd, kIidPso, (void**)&rec.pso);
    // UI 显示空间段绑的是同一张 TYPELESS 资源的 UNORM 视图，PSO 的 RTV 格式必须跟着换，
    // 格式对不上属于非法绑定；这里同时建一份 UNORM 目标的 PSO。
    if (SUCCEEDED(hr)) {
        pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
        if (FAILED(g_device->CreateGraphicsPipelineState(&pd, kIidPso, (void**)&rec.psoUnorm)))
            rec.psoUnorm = nullptr;
    }
    vsBlob->Release();
    psBlob->Release();
    if (FAILED(hr) || !rec.pso) {
        fprintf(stderr, "[d3d12] 管线创建失败 %s: 0x%x\n", vbase.c_str(), (unsigned)hr);
        return VK_NULL_HANDLE;
    }
    VkPipeline out = (VkPipeline)NextHandle();
    g_pipelines[(uint64_t)out] = rec;
    return out;
}

void RegisterTable() {
    g_gfxD3D12Table.createImage = &CreateImage;
    g_gfxD3D12Table.destroyBuffer = &DestroyBuffer;
    g_gfxD3D12Table.destroyImage = &DestroyImage;
    g_gfxD3D12Table.getImageMemoryRequirements = &GetImageMemoryRequirements;
    g_gfxD3D12Table.allocateMemory = &AllocateMemory;
    g_gfxD3D12Table.freeMemory = &FreeMemory;
    g_gfxD3D12Table.bindImageMemory = &BindImageMemory;
    g_gfxD3D12Table.mapMemory = &MapMemory;
    g_gfxD3D12Table.unmapMemory = &UnmapMemory;
    g_gfxD3D12Table.createDescriptorSetLayout = &CreateDescriptorSetLayout;
    g_gfxD3D12Table.destroyDescriptorSetLayout = &DestroyDescriptorSetLayout;
    g_gfxD3D12Table.createDescriptorPool = &CreateDescriptorPool;
    g_gfxD3D12Table.destroyDescriptorPool = &DestroyDescriptorPool;
    g_gfxD3D12Table.allocateDescriptorSets = &AllocateDescriptorSets;
    g_gfxD3D12Table.updateDescriptorSets = &UpdateDescriptorSets;
    g_gfxD3D12Table.createPipelineLayout = &CreatePipelineLayout;
    g_gfxD3D12Table.destroyPipelineLayout = &DestroyPipelineLayout;
    g_gfxD3D12Table.destroyPipeline = &DestroyPipeline;
    g_gfxD3D12Table.createSampler = &CreateSampler;
    g_gfxD3D12Table.destroySampler = &DestroySampler;
    g_gfxD3D12Table.createImageView = &CreateImageView;
    g_gfxD3D12Table.destroyImageView = &DestroyImageView;
    g_gfxD3D12Table.resetCommandBuffer = &ResetCommandBuffer;
    g_gfxD3D12Table.beginCommandBuffer = &BeginCommandBuffer;
    g_gfxD3D12Table.endCommandBuffer = &EndCommandBuffer;
    g_gfxD3D12Table.cmdPipelineBarrier = &CmdPipelineBarrier;
    g_gfxD3D12Table.cmdCopyBufferToImage = &CmdCopyBufferToImage;
    g_gfxD3D12Table.cmdCopyImageToBuffer = &CmdCopyImageToBuffer;
    g_gfxD3D12Table.cmdBlitImage = &CmdBlitImage;
    g_gfxD3D12Table.cmdBeginRenderPass = &CmdBeginRenderPass;
    g_gfxD3D12Table.cmdEndRenderPass = &CmdEndRenderPass;
    g_gfxD3D12Table.cmdSetViewport = &CmdSetViewport;
    g_gfxD3D12Table.cmdSetScissor = &CmdSetScissor;
    g_gfxD3D12Table.cmdBindPipeline = &CmdBindPipeline;
    g_gfxD3D12Table.cmdBindDescriptorSets = &CmdBindDescriptorSets;
    g_gfxD3D12Table.cmdBindVertexBuffers = &CmdBindVertexBuffers;
    g_gfxD3D12Table.cmdBindIndexBuffer = &CmdBindIndexBuffer;
    g_gfxD3D12Table.cmdPushConstants = &CmdPushConstants;
    g_gfxD3D12Table.cmdDraw = &CmdDraw;
    g_gfxD3D12Table.cmdDrawIndexed = &CmdDrawIndexed;
    g_gfxD3D12Table.queueSubmit = &QueueSubmit;
    g_gfxD3D12Table.queueWaitIdle = &QueueWaitIdle;
    g_gfxD3D12Table.waitForFences = &WaitForFences;
    g_gfxD3D12Table.deviceWaitIdle = &DeviceWaitIdle;
    g_gfxD3D12Table.getPhysicalDeviceFeatures = &GetPhysicalDeviceFeatures;
    g_gfxD3D12Table.utilReadFile = &ReadFileShim;
    g_gfxD3D12Table.utilCreateBuffer = &CreateBuffer;
    g_gfxD3D12Table.utilCreateImage = &CreateImageUtil;
    g_gfxD3D12Table.utilCreate2DView = &Create2DView;
    g_gfxD3D12Table.utilMakePipeline = &MakePipeline;
}

} // namespace

// UI 的显示空间段：同一条 TYPELESS 纹理换 UNORM 视图接着画，画完换回 sRGB 视图。
// 段里不动深度（UI 不测深度），视口与裁剪范围沿用主 pass 的。
bool gfxD3D12UISpaceActive() { return g_initialized && g_uiActive; }
bool gfxD3D12UISpaceBegin() {
    if (!gfxD3D12UISpaceActive()) return false;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = RtvCpu(1);
    g_list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    g_unormTarget = true;
    return true;
}
void gfxD3D12UISpaceEnd() {
    if (!gfxD3D12UISpaceActive()) return;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = RtvCpu(0);
    D3D12_CPU_DESCRIPTOR_HANDLE dsv = DsvCpu();
    g_list->OMSetRenderTargets(1, &rtv, FALSE, &dsv);
    g_unormTarget = false;
}

static bool D3D12InitNative(VkCtx& ctx, Window& win, int w, int h) {
    if (!LoadProcs()) return false;
    IDXGIFactory1* factory = nullptr;
    if (FAILED(g_createFactory(kIidFactory2, (void**)&factory))) {
        fprintf(stderr, "[d3d12] CreateDXGIFactory 失败\n");
        return false;
    }
    IDXGIAdapter1* chosen = nullptr;
    IDXGIAdapter1* adapter = nullptr;
    SIZE_T bestVram = 0;
    ctx.gpus.clear();
    for (UINT i = 0; factory->EnumAdapters1(i, &adapter) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 desc = {};
        adapter->GetDesc1(&desc);
        GpuInfo info;
        info.name = "DXGI adapter";
        info.usable = !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE);
        info.discrete = info.usable;
        info.vramMB = desc.DedicatedVideoMemory >> 20;
        ctx.gpus.push_back(info);
        bool want = ctx.desiredGpuIndex == (int)i ||
                    (ctx.desiredGpuIndex < 0 && info.usable && desc.DedicatedVideoMemory > bestVram);
        if (want) {
            if (chosen) chosen->Release();
            chosen = adapter;
            bestVram = desc.DedicatedVideoMemory;
            ctx.activeGpuIndex = (int)i;
        } else adapter->Release();
        adapter = nullptr;
    }
    factory->Release();
    if (!chosen) { fprintf(stderr, "[d3d12] 找不到可用显卡\n"); return false; }
    bool ok = SetupDevice(ctx, chosen);
    chosen->Release();
    if (!ok) return false;
    if (!CreateSwapChain(win, w, h)) return false;
    g_ctx = &ctx;
    ctx.extent = {(uint32_t)w, (uint32_t)h};
    ctx.useGL = true;
    ctx.ok = true;
    ctx.frames.resize(VkCtx::MAX_FRAMES_IN_FLIGHT);
    ctx.cmds.assign(VkCtx::MAX_FRAMES_IN_FLIGHT, (VkCommandBuffer)(uintptr_t)0x100);
    ctx.framebuffers.assign(1, (VkFramebuffer)(uintptr_t)0x100);
    g_swapImageHandle = (VkImage)NextHandle();
    ctx.swapImages.assign(1, g_swapImageHandle);
    ctx.swapViews.assign(1, (VkImageView)(uintptr_t)0x100);
    if (!CreateTargets(w, h)) { fprintf(stderr, "[d3d12] 渲染目标创建失败\n"); return false; }
    g_uiActive = true;
    RegisterTable();
    g_gfxUseGL = true;
    g_gfxBackend = GfxBackend::D3D12;
    g_initialized = true;
    printf("[d3d12] 使用独立 D3D12 后端（SM5.0 DXBC，UPLOAD 堆直写）\n");
    return true;
}

void gfxD3D12Resize(int w, int h) {
    if (!g_initialized) return;
    if ((int)g_ctx->extent.width == w && (int)g_ctx->extent.height == h) return;
    EndAndExecute(true);
    ReleaseTargets();
    DrainDeferred();
    if (g_readback) { g_readback->Release(); g_readback = nullptr; }
    if (FAILED(g_swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, 0))) {
        fprintf(stderr, "[d3d12] ResizeBuffers 失败\n");
        return;
    }
    g_ctx->extent = {(uint32_t)w, (uint32_t)h};
    g_backCount = 2;
    for (UINT i = 0; i < g_backCount; i++) {
        g_swap->GetBuffer(i, kIidResource, (void**)&g_back[i]);
        g_backState[i] = D3D12_RESOURCE_STATE_COMMON;
    }
    CreateTargets(w, h);
}

void gfxD3D12Swap() {
    if (!g_initialized) return;
    EndAndExecute(true);
    if (g_shotPending) {
        BufferRec* br = Find(g_buffers, (uint64_t)g_shotBuffer);
        // 离屏色 → 类型化中转 → 回读缓冲。TYPELESS 资源不能直接当拷贝源。
        BeginRecording();
        Transition(g_shotTex, g_shotTexState, D3D12_RESOURCE_STATE_RENDER_TARGET);
        BlitColorTo(RtvCpu(4), DXGI_FORMAT_R8G8B8A8_UNORM, g_shotW, g_shotH);
        Transition(g_shotTex, g_shotTexState, D3D12_RESOURCE_STATE_COPY_SOURCE);
        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = g_shotTex;
        src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        src.SubresourceIndex = 0;
        D3D12_TEXTURE_COPY_LOCATION dstl = {};
        dstl.pResource = g_readback;
        dstl.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        dstl.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dstl.PlacedFootprint.Footprint.Width = (UINT)g_shotW;
        dstl.PlacedFootprint.Footprint.Height = (UINT)g_shotH;
        dstl.PlacedFootprint.Footprint.Depth = 1;
        dstl.PlacedFootprint.Footprint.RowPitch = g_shotPitch;
        g_list->CopyTextureRegion(&dstl, 0, 0, 0, &src, nullptr);
        EndAndExecute(true);
        if (br && g_readback) {
            void* mapped = nullptr;
            D3D12_RANGE range = {0, (SIZE_T)g_shotPitch * g_shotH};
            if (SUCCEEDED(g_readback->Map(0, &range, &mapped)) && mapped) {
                const uint8_t* src2 = (const uint8_t*)mapped;
                for (int y = 0; y < g_shotH; y++) {
                    const uint8_t* row = src2 + (size_t)y * g_shotPitch;
                    uint8_t* d = br->cpu.data() + (size_t)y * g_shotW * 4;
                    for (int x = 0; x < g_shotW; x++) {
                        // 纹理是 RGBA，读取方按 BGRA 用（和 Vulkan 交换链格式一致）
                        d[x * 4 + 0] = row[x * 4 + 2];
                        d[x * 4 + 1] = row[x * 4 + 1];
                        d[x * 4 + 2] = row[x * 4 + 0];
                        d[x * 4 + 3] = row[x * 4 + 3];
                    }
                }
                D3D12_RANGE written = {0, 0};
                g_readback->Unmap(0, &written);
            }
        }
        g_shotPending = false;
    }
    UINT idx = g_swap->GetCurrentBackBufferIndex();
    if (idx >= g_backCount) idx = 0;
    BeginRecording();
    // 后台缓冲也是类型化的，走同一条 blit 路。
    Transition(g_back[idx], g_backState[idx], D3D12_RESOURCE_STATE_RENDER_TARGET);
    BlitColorTo(RtvCpu(2 + idx), g_backFormat, (int)g_ctx->extent.width, (int)g_ctx->extent.height);
    Transition(g_back[idx], g_backState[idx], D3D12_RESOURCE_STATE_PRESENT);
    EndAndExecute(true);
    DrainDeferred();
    g_swap->Present(g_ctx && g_ctx->vsync ? 1 : 0, 0);
    // 设备被移除（GPU 页错误/TDR）时后续所有调用都会静默失败，必须马上报出来，
    // 否则表现成"能跑但截不出图"。
    static int s_frameNo = 0;
    static bool logged = false;
    s_frameNo++;
    HRESULT removed = g_device->GetDeviceRemovedReason();
    if (FAILED(removed) && !logged) {
        logged = true;
        fprintf(stderr, "[d3d12] 设备已移除：原因 0x%x（第 %d 帧）\n", (unsigned)removed, s_frameNo);
    }
}

void gfxD3D12Shutdown(VkCtx& ctx) {
    if (!g_initialized) return;
    EndAndExecute(true);
    for (auto& kv : g_buffers) if (kv.second.res) kv.second.res->Release();
    for (auto& kv : g_images) if (kv.second.res) kv.second.res->Release();
    for (auto& kv : g_pipelines) {
        if (kv.second.pso) kv.second.pso->Release();
        if (kv.second.psoUnorm) kv.second.psoUnorm->Release();
    }
    g_buffers.clear(); g_mems.clear(); g_images.clear(); g_samplers.clear();
    g_sets.clear(); g_pipelines.clear(); g_views.clear();
    DrainDeferred();
    ReleaseTargets();
    DrainDeferred();
    if (g_readback) { g_readback->Release(); g_readback = nullptr; }
    if (g_pushRing) { g_pushRing->Release(); g_pushRing = nullptr; }
    g_pushCpu = nullptr;
    if (g_rtvHeap) { g_rtvHeap->Release(); g_rtvHeap = nullptr; }
    if (g_dsvHeap) { g_dsvHeap->Release(); g_dsvHeap = nullptr; }
    if (g_srvHeap) { g_srvHeap->Release(); g_srvHeap = nullptr; }
    if (g_sampHeap) { g_sampHeap->Release(); g_sampHeap = nullptr; }
    if (g_rootSig) { g_rootSig->Release(); g_rootSig = nullptr; }
    if (g_swap) { g_swap->Release(); g_swap = nullptr; }
    if (g_fence) { g_fence->Release(); g_fence = nullptr; }
    if (g_fenceEvent) { CloseHandle(g_fenceEvent); g_fenceEvent = nullptr; }
    if (g_list) { g_list->Release(); g_list = nullptr; }
    if (g_alloc) { g_alloc->Release(); g_alloc = nullptr; }
    if (g_queue) { g_queue->Release(); g_queue = nullptr; }
    if (g_device) { g_device->Release(); g_device = nullptr; }
    if (g_d3d12Module) { FreeLibrary(g_d3d12Module); g_d3d12Module = nullptr; }
    if (g_dxgiModule) { FreeLibrary(g_dxgiModule); g_dxgiModule = nullptr; }
    if (g_compilerModule) { FreeLibrary(g_compilerModule); g_compilerModule = nullptr; }
    g_fenceValue = g_fenceDone = 0;
    g_initialized = false;
    g_listOpen = false;
    g_uiActive = false;
    ctx.ok = false;
    ctx.useGL = false;
    g_gfxUseGL = false;
    g_gfxBackend = GfxBackend::Vulkan;
}

// 对外入口：D3D12 起不来就直接失败（没有 D3D11On12 这类兜底，避免把别的后端
// 伪装成 D3D12）。main 会打印失败原因并退出。
bool gfxD3D12Init(VkCtx& ctx, Window& win, int w, int h) {
    if (D3D12InitNative(ctx, win, w, h)) return true;
    gfxD3D12Shutdown(ctx);
    fprintf(stderr, "[d3d12] 原生后端初始化失败（这台机器/驱动不支持 D3D12 或缺少运行库）\n");
    return false;
}
