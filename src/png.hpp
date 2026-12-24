#pragma once
#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

// PNG 解码为紧凑排列的 8 位 RGBA；失败返回 false。
bool loadPNG(const char* path, std::vector<uint8_t>& rgba, int& w, int& h);

// 原始 DEFLATE 流解压（不含 zlib 头尾）。资源提取器从 jar 里读贴图时复用这份实现，
// 不再依赖系统的 tar.exe。失败（数据损坏或超过 maxOut）返回 false。
bool inflateRaw(const uint8_t* src, size_t n, std::vector<uint8_t>& out, size_t maxOut);

// 把紧凑排列的 32bpp BGRA 像素编码为 PNG 文件。
bool savePNG(const std::string& path, int w, int h, const std::vector<uint8_t>& bgra);
