#pragma once
#include <string>
#include <vector>

// 资源提取与缺失检测（内置在主程序里，不再需要单独的 extract_assets.exe）。
// 所有路径都相对于 assets/ 根目录，使用 '/' 分隔。
namespace assets {

struct ExtractResult {
    bool ok = false;        // 提取成功且关键资源已齐全
    int extracted = 0;      // 成功写出的条目数
    int missing = 0;        // jar 内找不到的条目数
    int failed = 0;         // 解压/写文件失败的条目数
    std::string message;    // 给界面/控制台显示的总结
};

// 主界面与 GUI 绘制必需的关键资源（相对 assets/ 的路径）。
const std::vector<std::string>& CriticalFiles();

// 返回缺失的关键资源列表；空表示资源齐全。
std::vector<std::string> FindMissingCritical(const std::string& asset_dir);

// 是否已提取出原版位图字体（至少 ascii.png 存在）。
bool HasVanillaFont(const std::string& asset_dir);

// 自动查找本机 Minecraft 客户端 jar（exe 旁的 minecraft.jar、常见 .minecraft/versions）。
// 找不到返回空串。
std::string FindMinecraftJar();

// 从 jar 按清单提取资源到 asset_dir，逐条打印进度；兼容各版本改名后的路径。
ExtractResult ExtractFromJar(const std::string& jar_path, const std::string& asset_dir);

// Windows 下弹出选择 jar 的文件对话框；取消或非 Windows 返回空串。
std::string PickJarDialog(const std::string& initial_path);

// 清单中所有目标相对路径（自检/文档核对用）。
std::vector<std::string> ManifestTargets();

} // namespace assets