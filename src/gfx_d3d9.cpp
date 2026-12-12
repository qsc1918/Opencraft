// D3D9 后端（实现中）：当前仅提供入口占位，显式选择时返回失败。
// Window 在 window.hpp 里是 class，前置声明成 struct 会让 MSVC 生成不同修饰名
// 导致链接失败（MinGW 不区分 class/struct，本地发现不了）。
#include "vk.hpp"
#include "window.hpp"
#include <cstdio>

bool gfxD3D9Init(VkCtx&, Window&, int, int) {
    fprintf(stderr, "[d3d9] 后端尚未实现\n");
    return false;
}
void gfxD3D9Swap() {}
void gfxD3D9Shutdown(VkCtx&) {}
