#pragma once
#include <cstdint>
#include <vector>

// 生成原版"缺失纹理"（missingno）：16×16 黑紫棋盘格，每格 8×8 像素。
// 贴图读取失败且用户没有提取原版资源时，用它顶替，行为与原版资源缺失一致。
void FillMissingTexture(std::vector<uint8_t>& rgba, int& w, int& h);