#pragma once
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// 菜单/游戏文字渲染。
// 字形来源有两层：
//   1. 原版位图字体（assets/font/vanilla/default.json + ascii/nonlatin/accented.png），
//      提取过原版资源时优先使用，字形、间距与原版一致；
//   2. 开源像素字体（assets/font/pixel.fnt/png），没提取原版资源或原版字体缺字
//      （比如中文，原版 jar 本身不带中文字形）时兜底。
class Font {
public:
    // 开源像素字体（兜底字形）。重复调用会清掉上一次加载的结果。
    bool Load(const std::string& pngPath, const std::string& fntPath);
    // 原版位图字体（vanillaDir 下有 default.json 与字体贴图）；解析失败返回 false。
    bool LoadVanilla(const std::string& vanillaDir);

    bool IsLoaded() const { return !glyphs_.empty() || !vanillaGlyphs_.empty(); }
    bool HasVanilla() const { return !vanillaGlyphs_.empty(); }
    bool HasFallback() const { return !glyphs_.empty(); }

    int LineHeight(int scale) const;
    float Width(const std::string& utf8, int scale) const;

    // 把文字画进自上而下的 RGBA 画布。x/y 是首行左上角，argb 为显示空间颜色。
    // 阴影偏移 1 个屏幕像素，RGB 与 alpha 都乘 1/3，避免盖住点阵笔画缝隙。
    void DrawString(std::vector<uint8_t>& canvas, int canvasW, int canvasH,
                    const std::string& utf8, int x, int y, uint32_t argb,
                    int scale, bool shadow = true) const;

private:
    struct Glyph {
        uint32_t codepoint = 0;
        uint16_t x = 0, y = 0, w = 0, h = 0;
        int16_t bearingX = 0, bearingY = 0;
        uint16_t advance = 0;
    };
    struct VanillaLayer {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
    };
    struct VanillaGlyph {
        int layer = 0;
        int x = 0, y = 0, w = 0, h = 0;   // 贴图上的字形格子
        int advance = 0;                  // 原版 GUI 单位（未乘缩放）
        int ascent = 7;
    };
    struct ResolvedGlyph {
        int kind = 0;   // 0=无，1=原版位图，2=开源像素字体
        const VanillaGlyph* vanilla = nullptr;
        const Glyph* fallback = nullptr;
    };

    const VanillaGlyph* FindVanilla(uint32_t cp) const;
    const Glyph* FindFallback(uint32_t cp) const;
    ResolvedGlyph Resolve(uint32_t cp) const;
    // 菜单把开源 12px 字放大 2 倍显示；原版 8px 字同样放大 3 倍（2×3/2），
    // 两种字混排时视觉高度一致，基线再由 BaselineOffset 对齐。
    static int VanillaScale(int scale);
    int BaselineOffset(int scale) const;

    std::unordered_map<uint32_t, Glyph> glyphs_;
    std::vector<uint8_t> atlas_;
    int atlasW_ = 0, atlasH_ = 0;
    int ascent_ = 0, descent_ = 0, lineHeight_ = 0;

    std::unordered_map<uint32_t, VanillaGlyph> vanillaGlyphs_;
    std::vector<VanillaLayer> vanillaLayers_;
};