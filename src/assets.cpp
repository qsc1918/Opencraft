// assets.cpp — 内置资源提取器：直接解析 jar（zip）的中央目录，只解压清单里需要的文件。
// 旧实现靠外部 tar.exe 整目录解压：Win7 没有 bsdtar 会直接失败，而且会先把几千个
// 无关贴图写到临时目录，老旧电脑上耗时 5~10 分钟还没有任何输出。这里全程内存操作、
// 不依赖外部命令，每项输出进度，并兼容 1.20~26.2 之间改过名的贴图路径。
#include "assets.hpp"
#include "png.hpp"
#include "platform.hpp"
#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <unordered_map>

#ifdef _WIN32
#include <windows.h>
#include <commdlg.h>
#endif

namespace fs = std::filesystem;

namespace assets {
namespace {

struct AssetRule {
    std::string dst;
    std::vector<std::string> srcs;
    bool optional = false;
};

std::string TexPath(const char* sub, const std::string& file) {
    return std::string("assets/minecraft/textures/") + sub + "/" + file;
}

std::vector<AssetRule> BuildManifest() {
    std::vector<AssetRule> rules;
    auto add = [&](const std::string& dst, std::vector<std::string> srcs, bool optional = false) {
        rules.push_back({dst, std::move(srcs), optional});
    };
    auto addBlock = [&](const std::string& dst, const std::string& file) {
        add("block/" + dst, {TexPath("block", file)});
    };

    // 方块贴图（assets/block）
    addBlock("grass_block_top.png", "grass_block_top.png");
    addBlock("grass_block_side.png", "grass_block_side.png");
    addBlock("dirt.png", "dirt.png");
    addBlock("stone.png", "stone.png");
    addBlock("bedrock.png", "bedrock.png");
    addBlock("cobblestone.png", "cobblestone.png");
    addBlock("oak_planks.png", "oak_planks.png");
    addBlock("oak_log.png", "oak_log.png");
    addBlock("oak_log_top.png", "oak_log_top.png");
    addBlock("oak_leaves.png", "oak_leaves.png");
    addBlock("sand.png", "sand.png");
    addBlock("gravel.png", "gravel.png");
    addBlock("coal_ore.png", "coal_ore.png");
    addBlock("iron_ore.png", "iron_ore.png");
    addBlock("gold_ore.png", "gold_ore.png");
    addBlock("diamond_ore.png", "diamond_ore.png");
    addBlock("redstone_ore.png", "redstone_ore.png");
    addBlock("water_still.png", "water_still.png");
    addBlock("snow.png", "snow.png");
    addBlock("glass.png", "glass.png");
    addBlock("white_concrete.png", "white_concrete.png");
    addBlock("netherrack.png", "netherrack.png");
    addBlock("soul_sand.png", "soul_sand.png");
    addBlock("glowstone.png", "glowstone.png");
    addBlock("nether_brick.png", "nether_bricks.png");
    addBlock("obsidian.png", "obsidian.png");
    addBlock("lava_still.png", "lava_still.png");
    addBlock("nether_portal.png", "nether_portal.png");
    addBlock("end_stone.png", "end_stone.png");
    addBlock("end_portal_frame.png", "end_portal_frame_top.png");
    addBlock("end_portal_frame_side.png", "end_portal_frame_side.png");
    addBlock("end_portal_frame_eye.png", "end_portal_frame_eye.png");
    addBlock("dragon_egg.png", "dragon_egg.png");
    addBlock("fire_0.png", "fire_0.png");
    addBlock("chorus_plant.png", "chorus_plant.png");
    addBlock("chorus_flower.png", "chorus_flower.png");
    addBlock("chorus_flower_dead.png", "chorus_flower_dead.png");
    addBlock("iron_bars.png", "iron_bars.png");
    addBlock("torch.png", "torch.png");
    // 26.2 把末地传送门星空贴图挪进了 entity/end_portal/ 子目录，旧版在 entity/ 根下；
    // 只写旧路径会导致 26.2 提取不到 end_portal，末地门整体渲染错误。
    add("block/end_portal.png", {TexPath("entity", "end_portal/end_portal.png"),
                                 TexPath("entity", "end_portal.png")});
    add("block/end_sky.png", {TexPath("environment", "end_sky.png")});

    // GUI 贴图（assets/gui）
    const char* kWidgets[] = {
        "button.png", "button_highlighted.png", "text_field.png", "slider.png",
        "slider_highlighted.png", "slider_handle.png", "slider_handle_highlighted.png",
    };
    for (const char* name : kWidgets) {
        std::vector<std::string> srcs = {TexPath("gui/sprites/widget", name)};
        if (std::string(name) == "text_field.png")
            srcs.push_back(TexPath("gui", "text_field.png"));   // 1.20 及以前在 gui 根下
        add(std::string("gui/") + name, std::move(srcs));
    }

    // 实体贴图（assets/entity）：1.21.11 用 temperate_pig.png，26.2 又改成 pig_temperate.png，
    // 1.21.4 及以前是 pig/pig.png / chicken.png / blaze.png，候选按新到旧排列。
    auto addEntity = [&](const std::string& dst, std::vector<std::string> srcs) {
        add("entity/" + dst, std::move(srcs));
    };
    addEntity("pig.png", {TexPath("entity", "pig/pig_temperate.png"),
                          TexPath("entity", "pig/temperate_pig.png"),
                          TexPath("entity", "pig/pig.png"),
                          TexPath("entity", "pig.png")});
    addEntity("cow.png", {TexPath("entity", "cow/cow_temperate.png"),
                          TexPath("entity", "cow/temperate_cow.png"),
                          TexPath("entity", "cow/cow.png"),
                          TexPath("entity", "cow.png")});
    addEntity("sheep.png", {TexPath("entity", "sheep/sheep.png"),
                            TexPath("entity", "sheep.png")});
    addEntity("chicken.png", {TexPath("entity", "chicken/chicken_temperate.png"),
                              TexPath("entity", "chicken/temperate_chicken.png"),
                              TexPath("entity", "chicken/chicken.png"),
                              TexPath("entity", "chicken.png")});
    addEntity("zombie.png", {TexPath("entity", "zombie/zombie.png"),
                             TexPath("entity", "zombie.png")});
    addEntity("skeleton.png", {TexPath("entity", "skeleton/skeleton.png"),
                               TexPath("entity", "skeleton.png")});
    addEntity("creeper.png", {TexPath("entity", "creeper/creeper.png"),
                              TexPath("entity", "creeper.png")});
    addEntity("spider.png", {TexPath("entity", "spider/spider.png"),
                             TexPath("entity", "spider.png")});
    addEntity("blaze.png", {TexPath("entity", "blaze/blaze.png"),
                            TexPath("entity", "blaze.png")});
    addEntity("enderman.png", {TexPath("entity", "enderman/enderman.png"),
                               TexPath("entity", "enderman.png")});
    addEntity("steve.png", {TexPath("entity", "player/wide/steve.png"),
                            TexPath("entity", "player/steve.png")});
    addEntity("arrow.png", {TexPath("entity", "projectiles/arrow.png"),
                            TexPath("entity", "arrow.png")});
    addEntity("sheep_wool.png", {TexPath("entity", "sheep/sheep_wool.png"),
                                 TexPath("entity", "sheep/sheep_fur.png")});

    // 物品贴图（assets/item）
    const char* kToolTiers[] = {"wooden", "stone", "iron", "golden", "diamond"};
    const char* kToolKinds[] = {"pickaxe", "axe", "shovel", "sword"};
    const char* kArmorMats[] = {"leather", "iron", "golden", "diamond"};
    const char* kArmorParts[] = {"helmet", "chestplate", "leggings", "boots"};
    const char* kMiscItems[] = {"flint_and_steel", "ender_pearl", "ender_eye"};
    auto addItem = [&](const std::string& name) {
        add("item/" + name, {TexPath("item", name), TexPath("items", name)});
    };
    for (const char* tier : kToolTiers)
        for (const char* kind : kToolKinds)
            addItem(std::string(tier) + "_" + kind + ".png");
    for (const char* mat : kArmorMats)
        for (const char* part : kArmorParts)
            addItem(std::string(mat) + "_" + part + ".png");
    for (const char* name : kMiscItems)
        addItem(std::string(name) + ".png");

    // 原版位图字体（assets/font/vanilla）：字体贴图与字形映射。
    // 原版 jar 里没有中文字形（unifont 已不在客户端内），中文仍走开源像素字体兜底。
    add("font/vanilla/ascii.png", {TexPath("font", "ascii.png")});
    add("font/vanilla/nonlatin_european.png", {TexPath("font", "nonlatin_european.png")}, true);
    add("font/vanilla/accented.png", {TexPath("font", "accented.png")}, true);
    add("font/vanilla/default.json",
        {"assets/minecraft/font/include/default.json", "assets/minecraft/font/default.json"}, true);

    return rules;
}

const std::vector<AssetRule>& Manifest() {
    static const std::vector<AssetRule> rules = BuildManifest();
    return rules;
}

bool FileNonEmpty(const std::string& path) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    return f.good() && f.tellg() > 0;
}

uint32_t Crc32(const uint8_t* data, size_t len) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;
            for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
            table[i] = c;
        }
        ready = true;
    }
    uint32_t crc = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) crc = table[(crc ^ data[i]) & 0xFF] ^ (crc >> 8);
    return crc ^ 0xFFFFFFFFu;
}

uint16_t ReadU16(const uint8_t* p) { return (uint16_t)(p[0] | (p[1] << 8)); }
uint32_t ReadU32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

struct ZipEntry {
    uint16_t flags = 0;
    uint16_t method = 0;
    uint32_t crc = 0;
    uint32_t csize = 0;
    uint32_t usize = 0;
    uint32_t local_off = 0;
};

class ZipArchive {
public:
    bool Open(const std::string& path, std::string& error) {
        entries_.clear();
        file_.open(path, std::ios::binary);
        if (!file_) { error = "无法打开 jar 文件"; return false; }
        file_.seekg(0, std::ios::end);
        std::streamoff size = file_.tellg();
        if (size < 22) { error = "jar 文件过小，不是有效的 zip"; return false; }
        // EOCD 在文件末尾，最长 22 + 65535 字节注释。
        std::streamoff tail_len = std::min<std::streamoff>(size, 22 + 65535);
        std::vector<uint8_t> tail((size_t)tail_len);
        file_.seekg(size - tail_len, std::ios::beg);
        if (!file_.read((char*)tail.data(), (std::streamsize)tail.size())) {
            error = "读取 jar 尾部失败";
            return false;
        }
        size_t eocd = (size_t)-1;
        for (size_t i = tail.size(); i >= 22; i--) {
            size_t pos = i - 22;
            if (ReadU32(&tail[pos]) != 0x06054b50u) continue;
            uint16_t comment_len = ReadU16(&tail[pos + 20]);
            if (pos + 22 + comment_len <= tail.size()) { eocd = pos; break; }
        }
        if (eocd == (size_t)-1) { error = "找不到 zip 中央目录（不是有效的 jar）"; return false; }
        uint16_t disk = ReadU16(&tail[eocd + 4]);
        uint16_t cd_disk = ReadU16(&tail[eocd + 6]);
        uint16_t count_here = ReadU16(&tail[eocd + 8]);
        uint16_t count_total = ReadU16(&tail[eocd + 10]);
        uint32_t cd_size = ReadU32(&tail[eocd + 12]);
        uint32_t cd_off = ReadU32(&tail[eocd + 16]);
        if (disk != 0 || cd_disk != 0 || count_here != count_total ||
            count_total == 0xFFFF || cd_off == 0xFFFFFFFFu || cd_size == 0xFFFFFFFFu) {
            error = "暂不支持分卷或 Zip64 格式的 jar";
            return false;
        }
        if ((std::streamoff)cd_off + (std::streamoff)cd_size > size) {
            error = "zip 中央目录越界";
            return false;
        }
        std::vector<uint8_t> cd(cd_size);
        file_.seekg((std::streamoff)cd_off, std::ios::beg);
        if (!file_.read((char*)cd.data(), (std::streamsize)cd.size())) {
            error = "读取 zip 中央目录失败";
            return false;
        }
        size_t p = 0;
        for (uint16_t i = 0; i < count_total; i++) {
            if (p + 46 > cd.size() || ReadU32(&cd[p]) != 0x02014b50u) break;
            ZipEntry e;
            e.flags = ReadU16(&cd[p + 8]);
            e.method = ReadU16(&cd[p + 10]);
            e.crc = ReadU32(&cd[p + 16]);
            e.csize = ReadU32(&cd[p + 20]);
            e.usize = ReadU32(&cd[p + 24]);
            uint16_t name_len = ReadU16(&cd[p + 28]);
            uint16_t extra_len = ReadU16(&cd[p + 30]);
            uint16_t comment_len = ReadU16(&cd[p + 32]);
            e.local_off = ReadU32(&cd[p + 42]);
            if (p + 46 + name_len > cd.size()) break;
            std::string name((const char*)&cd[p + 46], name_len);
            entries_[std::move(name)] = e;
            p += 46 + name_len + extra_len + comment_len;
        }
        if (entries_.empty()) { error = "jar 里没有可用文件"; return false; }
        return true;
    }

    const ZipEntry* Find(const std::string& name) const {
        auto it = entries_.find(name);
        return it == entries_.end() ? nullptr : &it->second;
    }

    bool Read(const ZipEntry& e, std::vector<uint8_t>& out, std::string& error) {
        if (e.flags & 1) { error = "条目已加密"; return false; }
        if (e.usize > 128u * 1024 * 1024) { error = "条目解压后过大"; return false; }
        file_.clear();
        file_.seekg((std::streamoff)e.local_off, std::ios::beg);
        uint8_t lh[30];
        if (!file_.read((char*)lh, 30) || ReadU32(lh) != 0x04034b50u) {
            error = "zip 本地文件头损坏";
            return false;
        }
        uint16_t name_len = ReadU16(lh + 26);
        uint16_t extra_len = ReadU16(lh + 28);
        std::streamoff data_off = (std::streamoff)e.local_off + 30 + name_len + extra_len;
        file_.seekg(data_off, std::ios::beg);
        std::vector<uint8_t> comp(e.csize);
        if (e.csize && !file_.read((char*)comp.data(), (std::streamsize)comp.size())) {
            error = "读取压缩数据失败";
            return false;
        }
        if (e.method == 0) {
            if (e.csize != e.usize) { error = "存储条目的长度不一致"; return false; }
            out = std::move(comp);
        } else if (e.method == 8) {
            if (!inflateRaw(comp.data(), comp.size(), out, e.usize)) {
                error = "DEFLATE 解压失败";
                return false;
            }
            if (out.size() != e.usize) { error = "解压长度与目录记录不一致"; return false; }
        } else {
            error = "不支持的压缩方式 " + std::to_string(e.method);
            return false;
        }
        if (Crc32(out.data(), out.size()) != e.crc) { error = "CRC 校验失败"; return false; }
        return true;
    }

private:
    std::ifstream file_;
    std::unordered_map<std::string, ZipEntry> entries_;
};

std::string ToLower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool LooksModdedVersion(const std::string& name) {
    std::string low = ToLower(name);
    static const char* kModded[] = {"fabric", "forge", "neoforge", "optifine",
                                    "liteloader", "quilt", "lunar", "badlion"};
    for (const char* tag : kModded)
        if (low.find(tag) != std::string::npos) return true;
    return false;
}

bool JarLooksUsable(const std::string& path) {
    ZipArchive zip;
    std::string err;
    if (!zip.Open(path, err)) return false;
    return zip.Find("assets/minecraft/textures/block/dirt.png") != nullptr ||
           zip.Find("assets/minecraft/textures/blocks/dirt.png") != nullptr;
}

void CollectVersionJars(const fs::path& versions_dir, std::vector<fs::path>& out) {
    std::error_code ec;
    if (!fs::is_directory(versions_dir, ec)) return;
    fs::directory_iterator it(versions_dir, ec), end;
    if (ec) return;
    for (; it != end; it.increment(ec)) {
        if (ec) break;
        std::error_code entry_ec;
        if (!it->is_directory(entry_ec)) continue;
        std::string ver_name = it->path().filename().string();
        fs::path jar = it->path() / (ver_name + ".jar");
        // 单独用局部 ec：版本目录里没有同名 jar 属于常态，不能让它污染迭代状态。
        std::error_code file_ec;
        if (fs::is_regular_file(jar, file_ec)) out.push_back(jar);
    }
}

} // 匿名命名空间

const std::vector<std::string>& CriticalFiles() {
    static const std::vector<std::string> files = {
        "block/dirt.png",
        "gui/button.png",
        "gui/button_highlighted.png",
        "gui/text_field.png",
        "gui/slider.png",
        "gui/slider_handle.png",
        "gui/slider_handle_highlighted.png",
    };
    return files;
}

std::vector<std::string> FindMissingCritical(const std::string& asset_dir) {
    std::vector<std::string> missing;
    for (const std::string& rel : CriticalFiles()) {
        if (!FileNonEmpty(platform::join(asset_dir, rel))) missing.push_back(rel);
    }
    return missing;
}

bool HasVanillaFont(const std::string& asset_dir) {
    return FileNonEmpty(platform::join(asset_dir, "font/vanilla/ascii.png"));
}

std::string FindMinecraftJar() {
    std::vector<fs::path> exact;
    std::error_code ec;
    const std::string exe_dir = platform::exeDir();
    for (const char* name : {"minecraft.jar", "mc.jar"}) {
        fs::path p = fs::path(exe_dir) / name;
        if (fs::is_regular_file(p, ec)) exact.push_back(p);
    }

    std::vector<fs::path> version_jars;
    auto scan_versions = [&](const fs::path& base) {
        CollectVersionJars(base / ".minecraft" / "versions", version_jars);
        CollectVersionJars(base / "versions", version_jars);
    };
    scan_versions(fs::path(exe_dir));
    const char* env_names[] = {"APPDATA", "USERPROFILE", "HOME"};
    for (const char* env_name : env_names) {
        const char* v = std::getenv(env_name);
        if (v && *v) scan_versions(fs::path(v));
    }

    auto by_mtime = [&](const fs::path& a, const fs::path& b) {
        std::error_code ec1, ec2;
        auto ta = fs::last_write_time(a, ec1);
        auto tb = fs::last_write_time(b, ec2);
        if (ec1 || ec2) return a.string() > b.string();
        return ta > tb;
    };
    std::sort(version_jars.begin(), version_jars.end(), by_mtime);

    auto try_list = [&](const std::vector<fs::path>& list) -> std::string {
        for (const fs::path& p : list) {
            std::string s = p.string();
            if (JarLooksUsable(s)) return s;
        }
        return "";
    };

    // 优先非模组加载器的原版版本目录，再退回 exe 旁指定的 jar。
    std::vector<fs::path> vanilla_jars;
    for (const fs::path& p : version_jars) {
        if (!LooksModdedVersion(p.parent_path().filename().string())) vanilla_jars.push_back(p);
    }
    std::string found = try_list(vanilla_jars);
    if (!found.empty()) return found;
    found = try_list(exact);
    if (!found.empty()) return found;
    return try_list(version_jars);
}

ExtractResult ExtractFromJar(const std::string& jar_path, const std::string& asset_dir) {
    ExtractResult result;
    auto t0 = std::chrono::steady_clock::now();
    ZipArchive zip;
    std::string open_err;
    if (!zip.Open(jar_path, open_err)) {
        result.message = "无法读取 jar（" + open_err + "）：" + jar_path;
        printf("[extract] %s\n", result.message.c_str());
        fflush(stdout);
        return result;
    }
    const auto& rules = Manifest();
    printf("[extract] 开始从 %s 提取 %zu 项资源到 %s\n",
           jar_path.c_str(), rules.size(), asset_dir.c_str());
    fflush(stdout);

    int index = 0;
    for (const AssetRule& rule : rules) {
        index++;
        const ZipEntry* entry = nullptr;
        for (const std::string& src : rule.srcs) {
            entry = zip.Find(src);
            if (entry) break;
        }
        if (!entry) {
            result.missing++;
            if (!rule.optional) {
                printf("[extract] (%d/%zu) 缺失: %s（当前游戏版本没有这个资源）\n",
                       index, rules.size(), rule.dst.c_str());
                fflush(stdout);
            }
            continue;
        }
        std::vector<uint8_t> data;
        std::string read_err;
        if (!zip.Read(*entry, data, read_err)) {
            result.failed++;
            printf("[extract] (%d/%zu) 失败: %s（%s）\n", index, rules.size(),
                   rule.dst.c_str(), read_err.c_str());
            fflush(stdout);
            continue;
        }
        std::string dst_path = platform::join(asset_dir, rule.dst);
        fs::path parent = fs::path(dst_path).parent_path();
        std::error_code ec;
        if (!parent.empty()) fs::create_directories(parent, ec);
        FILE* f = fopen(dst_path.c_str(), "wb");
        bool wrote = f && fwrite(data.data(), 1, data.size(), f) == data.size();
        if (f) fclose(f);
        if (!wrote) {
            result.failed++;
            printf("[extract] (%d/%zu) 写入失败: %s\n", index, rules.size(), dst_path.c_str());
            fflush(stdout);
            continue;
        }
        result.extracted++;
        printf("[extract] (%d/%zu) %s\n", index, rules.size(), rule.dst.c_str());
        fflush(stdout);
    }

    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0).count();
    std::vector<std::string> missing_critical = FindMissingCritical(asset_dir);
    result.ok = result.failed == 0 && result.extracted > 0 && missing_critical.empty();
    char summary[512];
    snprintf(summary, sizeof(summary), "提取完成：成功 %d 项，跳过 %d 项，失败 %d 项，耗时 %lld ms。",
             result.extracted, result.missing, result.failed, (long long)elapsed_ms);
    result.message = summary;
    if (!missing_critical.empty()) {
        result.message += " 仍缺少基础资源（" + std::to_string(missing_critical.size()) +
                          " 项，可能是该版本路径不匹配）。";
    }
    printf("[extract] %s\n", result.message.c_str());
    fflush(stdout);
    return result;
}

std::string PickJarDialog(const std::string& initial_path) {
#ifdef _WIN32
    char file_buf[MAX_PATH] = {0};
    std::string initial_dir;
    if (!initial_path.empty()) {
        fs::path p(initial_path);
        std::string name = p.filename().string();
        if (name.size() < MAX_PATH) snprintf(file_buf, sizeof(file_buf), "%s", name.c_str());
        initial_dir = p.parent_path().string();
    }
    OPENFILENAMEA ofn = {};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = GetActiveWindow();
    ofn.lpstrFilter = "Minecraft 客户端 (*.jar)\0*.jar\0所有文件 (*.*)\0*.*\0";
    ofn.lpstrFile = file_buf;
    ofn.nMaxFile = MAX_PATH;
    if (!initial_dir.empty()) ofn.lpstrInitialDir = initial_dir.c_str();
    ofn.lpstrTitle = "选择 Minecraft 客户端 jar";
    ofn.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST | OFN_HIDEREADONLY | OFN_NOCHANGEDIR;
    if (!GetOpenFileNameA(&ofn)) return "";
    return std::string(file_buf);
#else
    (void)initial_path;
    return "";
#endif
}

std::vector<std::string> ManifestTargets() {
    std::vector<std::string> out;
    for (const AssetRule& r : Manifest()) out.push_back(r.dst);
    return out;
}

} // namespace assets