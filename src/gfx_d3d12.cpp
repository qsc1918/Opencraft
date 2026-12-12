// D3D12 后端（实现中）：当前仅提供入口占位，显式选择时返回失败。
// 必须包含 window.hpp：Window 在此是 class，前置声明成 struct 会让 MSVC 生成
// 另一个修饰名，链接时报 LNK2019（MinGW 不区分所以本地看不出来）。
#include "vk.hpp"
#include "window.hpp"
#include <cstdio>

bool gfxD3D12Init(VkCtx&, Window&, int, int) {
    fprintf(stderr, "[d3d12] 后端尚未实现\n");
    return false;
}
void gfxD3D12Swap() {}
void gfxD3D12Shutdown(VkCtx&) {}
