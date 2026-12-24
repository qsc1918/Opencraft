#include "font.hpp"
#include "png.hpp"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>

namespace {

std::vector<uint32_t> DecodeUtf8(const std::string& text) {
    std::vector<uint32_t> out;
    size_t i = 0;
    while (i < text.size()) {
        uint8_t c = (uint8_t)text[i];
        uint32_t cp = c;
        int extra = 0;
        if (c >= 0xF0) { cp = c & 0x07; extra = 3; }
        else if (c >= 0xE0) { cp = c & 0x0F; extra = 2; }
        else if (c >= 0xC0) { cp = c & 0x1F; extra = 1; }
        for (int k = 0; k < extra && i + 1 < text.size(); k++) {
            cp = (cp << 6) | ((uint8_t)text[++i] & 0x3F);
        }
        out.push_back(cp);
        i++;
    }
    return out;
}

uint16_t ReadU16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t ReadU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

void BlendPixel(std::vector<uint8_t>& canvas, int w, int h, int x, int y,
                uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
    if (x < 0 || y < 0 || x >= w || y >= h || a == 0) return;
    uint8_t* dst = canvas.data() + ((size_t)y * w + x) * 4;
    if (a == 255) {
        dst[0] = r; dst[1] = g; dst[2] = b; dst[3] = 255;
        return;
    }
    int inv = 255 - a;
    dst[0] = (uint8_t)((dst[0] * inv + r * a) / 255);
    dst[1] = (uint8_t)((dst[1] * inv + g * a) / 255);
    dst[2] = (uint8_t)((dst[2] * inv + b * a) / 255);
    dst[3] = (uint8_t)std::min(255, dst[3] + a);
}

// 原版字体贴图是白色蒙版：覆盖度 = 亮度 × alpha（全透明像素为 0）。
uint8_t VanillaCoverage(const std::vector<uint8_t>& rgba, int w, int x, int y) {
    const uint8_t* p = rgba.data() + ((size_t)y * w + x) * 4;
    if (p[3] == 0) return 0;
    uint8_t lum = std::max(std::max(p[0], p[1]), p[2]);
    return (uint8_t)((int)lum * p[3] / 255);
}

void SkipWs(const std::string& s, size_t& p) {
    while (p < s.size() && std::isspace((unsigned char)s[p])) p++;
}

void AppendUtf8(std::string& out, uint32_t cp) {
    if (cp < 0x80) out += (char)cp;
    else if (cp < 0x800) {
        out += (char)(0xC0 | (cp >> 6));
        out += (char)(0x80 | (cp & 0x3F));
    } else if (cp < 0x10000) {
        out += (char)(0xE0 | (cp >> 12));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    } else {
        out += (char)(0xF0 | (cp >> 18));
        out += (char)(0x80 | ((cp >> 12) & 0x3F));
        out += (char)(0x80 | ((cp >> 6) & 0x3F));
        out += (char)(0x80 | (cp & 0x3F));
    }
}

bool ParseHex4(const std::string& s, size_t at, uint32_t& value) {
    if (at + 4 > s.size()) return false;
    value = 0;
    for (int i = 0; i < 4; i++) {
        char c = s[at + i];
        int d;
        if (c >= '0' && c <= '9') d = c - '0';
        else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
        else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
        else return false;
        value = (value << 4) | (uint32_t)d;
    }
    return true;
}

// 解析一个 JSON 字符串，同时输出码点数组和 UTF-8 文本（按需传 nullptr）。
bool ParseJsonString(const std::string& s, size_t& p, std::vector<uint32_t>* cps, std::string* text) {
    if (cps) cps->clear();
    if (text) text->clear();
    SkipWs(s, p);
    if (p >= s.size() || s[p] != '"') return false;
    p++;
    while (p < s.size()) {
        unsigned char c = (unsigned char)s[p++];
        if (c == '"') return true;
        uint32_t cp = 0;
        if (c == '\\') {
            if (p >= s.size()) return false;
            char e = s[p++];
            switch (e) {
            case '"': cp = '"'; break;
            case '\\': cp = '\\'; break;
            case '/': cp = '/'; break;
            case 'b': cp = '\b'; break;
            case 'f': cp = '\f'; break;
            case 'n': cp = '\n'; break;
            case 'r': cp = '\r'; break;
            case 't': cp = '\t'; break;
            case 'u': {
                uint32_t hi = 0;
                if (!ParseHex4(s, p, hi)) return false;
                p += 4;
                cp = hi;
                // UTF-16 代理对拼成完整码点，否则补充平面字符会变成两个无效码点。
                if (hi >= 0xD800 && hi <= 0xDBFF && p + 6 <= s.size() &&
                    s[p] == '\\' && s[p + 1] == 'u') {
                    uint32_t lo = 0;
                    if (ParseHex4(s, p + 2, lo) && lo >= 0xDC00 && lo <= 0xDFFF) {
                        p += 6;
                        cp = 0x10000 + ((hi - 0xD800) << 10) + (lo - 0xDC00);
                    }
                }
                break;
            }
            default: return false;
            }
        } else if (c < 0x80) {
            cp = c;
        } else {
            int extra = c >= 0xF0 ? 3 : (c >= 0xE0 ? 2 : 1);
            cp = c & (extra == 3 ? 0x07 : (extra == 2 ? 0x0F : 0x1F));
            if (p + (size_t)extra > s.size()) return false;
            for (int k = 0; k < extra; k++) {
                unsigned char cc = (unsigned char)s[p++];
                if ((cc & 0xC0) != 0x80) return false;
                cp = (cp << 6) | (cc & 0x3F);
            }
        }
        if (cps) cps->push_back(cp);
        if (text) AppendUtf8(*text, cp);
    }
    return false;
}

void SkipJsonValue(const std::string& s, size_t& p) {
    SkipWs(s, p);
    if (p >= s.size()) return;
    char c = s[p];
    if (c == '"') {
        ParseJsonString(s, p, nullptr, nullptr);
        return;
    }
    if (c == '[' || c == '{') {
        std::string stack;
        stack.push_back(c == '[' ? ']' : '}');
        p++;
        bool in_str = false, esc = false;
        while (p < s.size() && !stack.empty()) {
            char ch = s[p++];
            if (in_str) {
                if (esc) esc = false;
                else if (ch == '\\') esc = true;
                else if (ch == '"') in_str = false;
            } else if (ch == '"') {
                in_str = true;
            } else if (ch == '[') {
                stack.push_back(']');
            } else if (ch == '{') {
                stack.push_back('}');
            } else if (ch == ']' || ch == '}') {
                if (ch == stack.back()) stack.pop_back();
            }
        }
        return;
    }
    while (p < s.size() && s[p] != ',' && s[p] != '}' && s[p] != ']' &&
           !std::isspace((unsigned char)s[p])) p++;
}

struct RawProvider {
    std::string type;
    std::string file;
    int ascent = 7;
    int height = 8;
    std::vector<std::vector<uint32_t>> rows;
};

bool ParseProviderObject(const std::string& obj, RawProvider& out) {
    size_t p = 0;
    SkipWs(obj, p);
    if (p >= obj.size() || obj[p] != '{') return false;
    p++;
    while (p < obj.size()) {
        SkipWs(obj, p);
        if (p >= obj.size()) break;
        if (obj[p] == ',') { p++; continue; }
        if (obj[p] == '}') break;
        if (obj[p] != '"') { SkipJsonValue(obj, p); continue; }
        std::string key;
        if (!ParseJsonString(obj, p, nullptr, &key)) return false;
        SkipWs(obj, p);
        if (p < obj.size() && obj[p] == ':') p++;
        SkipWs(obj, p);
        if (key == "type" || key == "file") {
            std::string value;
            if (!ParseJsonString(obj, p, nullptr, &value)) return false;
            if (key == "type") out.type = value;
            else out.file = value;
        } else if (key == "ascent" || key == "height") {
            size_t start = p;
            if (p < obj.size() && (obj[p] == '-' || obj[p] == '+')) p++;
            while (p < obj.size() && std::isdigit((unsigned char)obj[p])) p++;
            int value = std::atoi(obj.substr(start, p - start).c_str());
            if (key == "ascent") out.ascent = value;
            else out.height = value;
        } else if (key == "chars") {
            if (p >= obj.size() || obj[p] != '[') { SkipJsonValue(obj, p); continue; }
            p++;
            while (p < obj.size()) {
                SkipWs(obj, p);
                if (p >= obj.size()) break;
                if (obj[p] == ']') { p++; break; }
                if (obj[p] == ',') { p++; continue; }
                if (obj[p] == '"') {
                    std::vector<uint32_t> cps;
                    if (!ParseJsonString(obj, p, &cps, nullptr)) return false;
                    out.rows.push_back(std::move(cps));
                } else {
                    SkipJsonValue(obj, p);
                }
            }
        } else {
            SkipJsonValue(obj, p);
        }
    }
    return true;
}

bool ReadTextFile(const std::string& path, std::string& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.assign((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    return !out.empty();
}

} // 匿名命名空间

bool Font::Load(const std::string& pngPath, const std::string& fntPath) {
    glyphs_.clear();
    atlas_.clear();
    atlasW_ = atlasH_ = ascent_ = descent_ = lineHeight_ = 0;

    std::vector<uint8_t> pngRGBA;
    int w = 0, h = 0;
    if (!loadPNG(pngPath.c_str(), pngRGBA, w, h)) {
        fprintf(stderr, "[font] PNG 读取失败: %s\n", pngPath.c_str());
        return false;
    }
    std::ifstream file(fntPath, std::ios::binary);
    if (!file) {
        fprintf(stderr, "[font] 码点表打开失败: %s\n", fntPath.c_str());
        return false;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    const size_t kHeaderSize = 30;
    const size_t kGlyphSize = 18;
    if (data.size() < kHeaderSize || ReadU32(data.data()) != 0x464E544F) return false;
    if (ReadU32(data.data() + 4) != 1) return false;
    atlasW_ = (int)ReadU32(data.data() + 8);
    atlasH_ = (int)ReadU32(data.data() + 12);
    ascent_ = ReadU16(data.data() + 20);
    descent_ = ReadU16(data.data() + 22);
    lineHeight_ = ReadU16(data.data() + 24);
    uint32_t count = ReadU32(data.data() + 26);
    if (data.size() < kHeaderSize + (size_t)count * kGlyphSize) return false;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* p = data.data() + kHeaderSize + (size_t)i * kGlyphSize;
        Glyph g;
        g.codepoint = ReadU32(p);
        g.x = ReadU16(p + 4);
        g.y = ReadU16(p + 6);
        g.w = ReadU16(p + 8);
        g.h = ReadU16(p + 10);
        g.bearingX = (int16_t)ReadU16(p + 12);
        g.bearingY = (int16_t)ReadU16(p + 14);
        g.advance = ReadU16(p + 16);
        glyphs_[g.codepoint] = g;
    }
    atlas_ = std::move(pngRGBA);
    return true;
}

bool Font::LoadVanilla(const std::string& vanillaDir) {
    vanillaGlyphs_.clear();
    vanillaLayers_.clear();

    struct PendingProvider {
        RawProvider raw;
        std::string base_name;
    };
    std::vector<PendingProvider> providers;
    std::string text;
    if (ReadTextFile(vanillaDir + "/default.json", text)) {
        size_t p = 0;
        while ((p = text.find("\"providers\"", p)) != std::string::npos) {
            p = text.find('[', p + 11);
            if (p == std::string::npos) break;
            p++;
            while (p < text.size()) {
                SkipWs(text, p);
                if (p >= text.size()) break;
                if (text[p] == ',') { p++; continue; }
                if (text[p] == ']') break;
                if (text[p] != '{') { p++; continue; }
                size_t start = p, q = p + 1;
                int depth = 1;
                bool in_str = false, esc = false;
                while (q < text.size() && depth > 0) {
                    char c = text[q++];
                    if (in_str) {
                        if (esc) esc = false;
                        else if (c == '\\') esc = true;
                        else if (c == '"') in_str = false;
                    } else {
                        if (c == '"') in_str = true;
                        else if (c == '{') depth++;
                        else if (c == '}') depth--;
                    }
                }
                if (depth != 0) break;
                RawProvider rp;
                if (ParseProviderObject(text.substr(start, q - start), rp) &&
                    rp.type == "bitmap" && !rp.file.empty() && !rp.rows.empty()) {
                    std::string base = rp.file;
                    size_t slash = base.find_last_of('/');
                    if (slash != std::string::npos) base = base.substr(slash + 1);
                    size_t colon = base.find(':');
                    if (colon != std::string::npos) base = base.substr(colon + 1);
                    providers.push_back({std::move(rp), base});
                }
                p = q;
            }
            break;
        }
    }

    auto add_layer = [&](const std::vector<uint8_t>& rgba, int img_w, int img_h,
                         const RawProvider& rp, const std::string& base_name) -> int {
        if (img_w <= 0 || img_h <= 0 || rp.rows.empty()) return -1;
        size_t cols = 0;
        for (const auto& row : rp.rows) cols = std::max(cols, row.size());
        if (cols == 0) return -1;
        int gw = img_w / (int)cols;
        int gh = img_h / (int)rp.rows.size();
        if (gw <= 0 || gh <= 0) {
            fprintf(stderr, "[font] 原版字体 %s 尺寸与字形表不匹配\n", base_name.c_str());
            return -1;
        }
        VanillaLayer layer;
        layer.rgba = rgba;
        layer.w = img_w;
        layer.h = img_h;
        int layer_index = (int)vanillaLayers_.size();
        vanillaLayers_.push_back(std::move(layer));
        const VanillaLayer& L = vanillaLayers_.back();
        int pixel_height = rp.height > 0 ? rp.height : gh;
        float pixel_scale = (float)pixel_height / (float)gh;
        for (size_t r = 0; r < rp.rows.size(); r++) {
            for (size_t c = 0; c < rp.rows[r].size(); c++) {
                uint32_t cp = rp.rows[r][c];
                if (cp == 0 || vanillaGlyphs_.count(cp)) continue;
                int gx = (int)c * gw, gy = (int)r * gh;
                // 原版 BitmapProvider：字形实际宽度 = 最右非透明像素列 + 1，再 +1 字距。
                int actual = 0;
                for (int col = gw - 1; col >= 0; col--) {
                    bool any = false;
                    for (int row = 0; row < gh && !any; row++)
                        if (VanillaCoverage(L.rgba, L.w, gx + col, gy + row) != 0) any = true;
                    if (any) { actual = col + 1; break; }
                }
                VanillaGlyph g;
                g.layer = layer_index;
                g.x = gx; g.y = gy; g.w = gw; g.h = gh;
                g.advance = (int)std::floor(0.5f + actual * pixel_scale) + 1;
                g.ascent = rp.ascent;
                vanillaGlyphs_[cp] = g;
            }
        }
        return layer_index;
    };

    for (const PendingProvider& pp : providers) {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        std::string path = vanillaDir + "/" + pp.base_name;
        if (!loadPNG(path.c_str(), rgba, w, h)) {
            fprintf(stderr, "[font] 原版字体贴图读取失败: %s\n", path.c_str());
            continue;
        }
        add_layer(rgba, w, h, pp.raw, pp.base_name);
    }

    // 1.12.2 等旧版没有 font/default.json，ascii.png 仍是 16×16 的 8px 网格，
    // 第 2 行第 0 列起是 0x20..0x7E，按同一套度量补出 ASCII 映射。
    if (vanillaGlyphs_.empty()) {
        std::vector<uint8_t> rgba;
        int w = 0, h = 0;
        std::string path = vanillaDir + "/ascii.png";
        if (loadPNG(path.c_str(), rgba, w, h) && w >= 16 && h >= 16) {
            RawProvider rp;
            rp.ascent = 7;
            rp.height = 8;
            rp.rows.resize(16);
            for (auto& row : rp.rows) row.assign(16, 0);
            for (uint32_t i = 0; i < 0x5F; i++) {
                uint32_t cp = 0x20 + i;
                rp.rows[2 + i / 16][i % 16] = cp;
            }
            add_layer(rgba, w, h, rp, "ascii.png");
        }
    }

    if (!vanillaGlyphs_.empty()) {
        printf("[font] 原版位图字体已加载：%zu 个字形，%zu 张贴图\n",
               vanillaGlyphs_.size(), vanillaLayers_.size());
        return true;
    }
    return false;
}

const Font::VanillaGlyph* Font::FindVanilla(uint32_t cp) const {
    auto it = vanillaGlyphs_.find(cp);
    return it == vanillaGlyphs_.end() ? nullptr : &it->second;
}

const Font::Glyph* Font::FindFallback(uint32_t cp) const {
    auto it = glyphs_.find(cp);
    return it == glyphs_.end() ? nullptr : &it->second;
}

Font::ResolvedGlyph Font::Resolve(uint32_t cp) const {
    ResolvedGlyph r;
    if (const VanillaGlyph* v = FindVanilla(cp)) { r.kind = 1; r.vanilla = v; return r; }
    if (const Glyph* f = FindFallback(cp)) { r.kind = 2; r.fallback = f; return r; }
    if (const VanillaGlyph* v = FindVanilla('?')) { r.kind = 1; r.vanilla = v; return r; }
    if (const Glyph* f = FindFallback('?')) { r.kind = 2; r.fallback = f; return r; }
    return r;
}

int Font::VanillaScale(int scale) {
    int s = (scale * 3) / 2;
    return s < 1 ? 1 : s;
}

int Font::BaselineOffset(int scale) const {
    // 混排时以开源字体的基线为准；只有原版字体时按 ascent 7 贴顶。
    if (HasFallback()) return ascent_ * scale;
    return 7 * VanillaScale(scale);
}

int Font::LineHeight(int scale) const {
    if (HasFallback()) return lineHeight_ * scale;
    if (HasVanilla()) return 9 * VanillaScale(scale);
    return 0;
}

float Font::Width(const std::string& utf8, int scale) const {
    float x = 0.0f;
    int vs = VanillaScale(scale);
    for (uint32_t cp : DecodeUtf8(utf8)) {
        if (cp == ' ') {
            x += HasVanilla() ? 4.0f * vs : 3.0f * scale;
            continue;
        }
        ResolvedGlyph r = Resolve(cp);
        if (r.kind == 1) x += (float)r.vanilla->advance * vs;
        else if (r.kind == 2) x += (float)r.fallback->advance * scale;
    }
    return x;
}

void Font::DrawString(std::vector<uint8_t>& canvas, int canvasW, int canvasH,
                      const std::string& utf8, int x, int y, uint32_t argb,
                      int scale, bool shadow) const {
    if (!IsLoaded() || scale < 1) return;
    int vs = VanillaScale(scale);
    int baseline = BaselineOffset(scale);
    auto paint = [&](int ox, int oy, uint8_t r, uint8_t g, uint8_t b, uint8_t a) {
        int penX = ox;
        for (uint32_t cp : DecodeUtf8(utf8)) {
            if (cp == ' ') {
                penX += HasVanilla() ? 4 * vs : 3 * scale;
                continue;
            }
            ResolvedGlyph res = Resolve(cp);
            if (res.kind == 1) {
                const VanillaGlyph& gl = *res.vanilla;
                const VanillaLayer& layer = vanillaLayers_[(size_t)gl.layer];
                int top = oy + baseline - gl.ascent * vs;
                for (int row = 0; row < gl.h; row++) {
                    for (int col = 0; col < gl.w; col++) {
                        uint8_t cov = VanillaCoverage(layer.rgba, layer.w, gl.x + col, gl.y + row);
                        if (!cov) continue;
                        for (int sy = 0; sy < vs; sy++) {
                            for (int sx = 0; sx < vs; sx++) {
                                BlendPixel(canvas, canvasW, canvasH,
                                           penX + col * vs + sx, top + row * vs + sy,
                                           r, g, b, (uint8_t)((cov * a) / 255));
                            }
                        }
                    }
                }
                penX += gl.advance * vs;
            } else if (res.kind == 2) {
                const Glyph& gl = *res.fallback;
                for (int row = 0; row < gl.h; row++) {
                    for (int col = 0; col < gl.w; col++) {
                        size_t src = ((size_t)(gl.y + row) * atlasW_ + gl.x + col) * 4 + 3;
                        uint8_t alpha = atlas_[src];
                        if (alpha) {
                            // 放大要画满 scale×scale 的实心块；只按间距摆放会留下空隙，
                            // 文字看起来发灰、笔画粘在一起。
                            for (int sy = 0; sy < scale; sy++) {
                                for (int sx = 0; sx < scale; sx++) {
                                    BlendPixel(canvas, canvasW, canvasH,
                                               penX + (gl.bearingX + col) * scale + sx,
                                               oy + (gl.bearingY + row) * scale + sy,
                                               r, g, b, (uint8_t)((alpha * a) / 255));
                                }
                            }
                        }
                    }
                }
                penX += gl.advance * scale;
            }
        }
    };
    uint8_t a = (uint8_t)(argb >> 24);
    uint8_t r = (uint8_t)(argb >> 16), g = (uint8_t)(argb >> 8), b = (uint8_t)argb;
    // 阴影只偏 1 个屏幕像素且很淡：否则会盖住 12px 点阵的笔画缝隙，字看着发灰。
    if (shadow) paint(x + 1, y + 1, r / 3, g / 3, b / 3, (uint8_t)(a / 3));
    paint(x, y, r, g, b, a);
}