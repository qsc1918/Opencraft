#include "camera.hpp"
#include "assets.hpp"
#include "endgen.hpp"
#include "entities.hpp"
#include "mctick.hpp"
#include "mobs.hpp"
#include "mobmodel.hpp"
#include "mobspawn.hpp"
#include "player.hpp"
#include "portal.hpp"
#include "raycast.hpp"
#include "renderer.hpp"
#include "gfx_shim.hpp"
#include "save.hpp"
#include "menu.hpp"
#include "vk.hpp"
#include "window.hpp"
#include "world.hpp"
#include "version.hpp"
#include "platform.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <thread>
#include <vector>
#include <memory>

struct Args {
    uint32_t seed = 1337;
    std::string screenshot;
    std::string posStr;
    std::string breakBlock;
    std::vector<std::string> placeBlocks; // --place x,y,z,id（调试，可多次）
    std::vector<std::string> useEyes;     // --use-eye x,y,z（调试：对末地门框架用末影之眼）
    std::vector<std::string> lightPortals; // --light-portal x,y,z（调试：点燃下界门）
    float yaw = 0.0f, pitch = -0.35f;
    float timeArg = -1.0f;
    int renderDist = 8;
    int threads = 0;
    int frames = 0;
    bool renderDistSet = false;
    bool noUI = false;
    bool drive = false;
    bool noVsync = false;
    bool invStart = false;
    int invPage = 0;
    int gpuIndex = -1;
    std::string rendererArg = "auto"; // vulkan=只用主后端；opengl=诊断回退；auto=主后端失败再回退
    bool forceLegacyGL = false;       // 强制 OpenGL 2.1 老设备档（诊断用）
    std::string crystalPos;
    std::string dimArg;
    std::string menuShot;
    int menuScreen = 1; // 默认主菜单（Menuscreen::MainMenu）
    bool spawnPortal = false; // 调试：在出生点生成已点燃的下界门
    std::string tpDim;        // 调试：--tp-dim 进入世界后立即传送到该维度
    std::vector<std::string> summons;  // 调试：--summon <种类>（可多次）
    bool zoo = false;         // 调试：--zoo 在面前摆一排所有生物（截图用）
    bool testbed = false;     // 调试：--testbed 在空中搭一个石台（生物测试用）
    bool thirdPersonArg = false;  // 调试：--third-person 启动即第三人称背视
    bool frontViewArg = false;    // 调试：--front-view 启动即第三人称前视
    bool showVersion = false; // --version：打印版本号后退出
    bool extractAssets = false;   // --extract-assets [jar]：只执行资源提取后退出
    std::string extractAssetsJar;
};

// 调试参数的 "x,y,z[,id]" 解析：凑不齐字段返回 false，调用方跳过该条。
static bool parseXYZ(const std::string& s, int& x, int& y, int& z) {
    return sscanf(s.c_str(), "%d,%d,%d", &x, &y, &z) == 3;
}

static bool parseXYZId(const std::string& s, int& x, int& y, int& z, int& id) {
    return sscanf(s.c_str(), "%d,%d,%d,%d", &x, &y, &z, &id) == 4;
}

// --pos 覆盖出生点：没给或格式不对时用 fallback。
static Vec3 parsePosOr(const std::string& s, const Vec3& fallback) {
    if (s.empty()) return fallback;
    float x = 0, y = 80, z = 0;
    if (sscanf(s.c_str(), "%f,%f,%f", &x, &y, &z) < 1) return fallback;
    return Vec3(x, y, z);
}

static Args parseArgs(int argc, char** argv) {
    Args a;
    // 留一个核给主线程，否则生成/构网格会把渲染线程挤掉（进新维度时卡顿）
    a.threads = (int)std::thread::hardware_concurrency() - 1;
    if (a.threads < 1) a.threads = 1;
    for (int i = 1; i < argc; i++) {
        std::string arg = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : std::string(); };
        if (arg == "--seed") a.seed = (uint32_t)std::stoul(next());
        else if (arg == "--screenshot") a.screenshot = next();
        else if (arg == "--pos") a.posStr = next();
        else if (arg == "--yaw") a.yaw = std::stof(next());
        else if (arg == "--pitch") a.pitch = std::stof(next());
        else if (arg == "--render-dist") { a.renderDist = std::stoi(next()); a.renderDistSet = true; }
        else if (arg == "--threads") a.threads = std::stoi(next());
        else if (arg == "--frames") a.frames = std::stoi(next());
        else if (arg == "--no-ui") a.noUI = true;
        else if (arg == "--break") a.breakBlock = next();
        else if (arg == "--place") a.placeBlocks.push_back(next());
        else if (arg == "--use-eye") a.useEyes.push_back(next());
        else if (arg == "--light-portal") a.lightPortals.push_back(next());
        else if (arg == "--time") a.timeArg = std::stof(next());
        else if (arg == "--drive") a.drive = true;
        else if (arg == "--no-vsync") a.noVsync = true;
        else if (arg == "--inventory") a.invStart = true;
        else if (arg == "--inv-page") a.invPage = std::stoi(next());
        else if (arg == "--crystal") a.crystalPos = next();
        else if (arg == "--dim") a.dimArg = next();
        else if (arg == "--gpu-index") a.gpuIndex = std::stoi(next());
        else if (arg == "--renderer") a.rendererArg = next();
        else if (arg == "--gl-legacy") a.forceLegacyGL = true;
        else if (arg == "--menu-shot") a.menuShot = next();
        else if (arg == "--menu-screen") a.menuScreen = std::stoi(next());
        else if (arg == "--spawn-portal") a.spawnPortal = true;
        else if (arg == "--tp-dim") a.tpDim = next();
        else if (arg == "--summon") a.summons.push_back(next());
        else if (arg == "--zoo") a.zoo = true;
        else if (arg == "--testbed") a.testbed = true;
        else if (arg == "--third-person") a.thirdPersonArg = true;
        else if (arg == "--front-view") a.frontViewArg = true;
        else if (arg == "--version") a.showVersion = true;
        else if (arg == "--extract-assets") {
            a.extractAssets = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') a.extractAssetsJar = argv[++i];
        }
        else if (arg == "--help") {
            printf("Usage: opencraft [--seed N] [--render-dist N] [--threads N] [--pos x,y,z]\n"
                   "  [--screenshot out.png] [--frames N] [--no-vsync] [--no-ui]\n"
                   "  [--time f] [--drive] [--break x,y,z] [--inventory] [--gpu-index N]\n"
                   "  [--renderer vulkan|opengl|angle|d3d11|d3d12|d3d9|auto]（默认 auto：Vulkan→GL→ANGLE）\n"
                   "  [--gl-legacy] 诊断用：强制走 OpenGL 2.1 老设备档\n"
                   "  [--place x,y,z,id] [--use-eye x,y,z] [--spawn-portal]\n"
                   "  [--tp-dim overworld|nether|end] 进入世界后立刻切维度（调试）\n"
                   "  [--extract-assets [jar]] 从 Minecraft 客户端 jar 提取原版资源后退出\n"
                   "  [--version] 打印版本号后退出\n");
        }
    }
    return a;
}

static std::string exeDir() { return platform::exeDir(); }

// 缺失资源摘要：最多列 4 项，其余用"等 N 项"概括，避免提示页一行放不下。
static std::string FormatMissingList(const std::vector<std::string>& missing) {
    std::string out;
    for (size_t i = 0; i < missing.size() && i < 4; i++) {
        if (i) out += "、";
        out += missing[i];
    }
    if (missing.size() > 4) out += " 等 " + std::to_string(missing.size()) + " 项";
    return out;
}

// 持久化设置：保存到 exe 同目录的 options.txt。
struct Options {
    bool vsync = false;       // 默认关闭垂直同步
    int renderDist = 8;       // 默认渲染距离（区块）
    int gpuIndex = -1;        // 显卡选择：-1=自动（独显优先），>=0 为物理设备序号
    int texSharp = 16;        // 近景清晰距离（格）：内锁 mip0 不糊；0=关闭
};

static std::string optionsPath() { return platform::join(exeDir(), "options.txt"); }

static Options loadOptions() {
    Options o;
    std::ifstream f(optionsPath());
    std::string line;
    while (std::getline(f, line)) {
        if (line.rfind("vsync:", 0) == 0) {
            o.vsync = (line.substr(6) == "on");
        } else if (line.rfind("renderDist:", 0) == 0) {
            int v = std::atoi(line.c_str() + 11);
            if (v >= 2 && v <= 32) o.renderDist = v;
        } else if (line.rfind("gpuIndex:", 0) == 0) {
            int v = std::atoi(line.c_str() + 9);
            if (v >= -1) o.gpuIndex = v;
        } else if (line.rfind("texSharp:", 0) == 0) {
            int v = std::atoi(line.c_str() + 9);
            if (v >= 0 && v <= 64) o.texSharp = v;
        }
    }
    return o;
}

static void saveOptions(const Options& o) {
    std::ofstream f(optionsPath(), std::ios::trunc);
    if (!f) return;
    f << "vsync:" << (o.vsync ? "on" : "off") << "\n";
    f << "renderDist:" << o.renderDist << "\n";
    f << "gpuIndex:" << o.gpuIndex << "\n";
    f << "texSharp:" << o.texSharp << "\n";
}

int main(int argc, char** argv) {
    // MinGW 的 stderr 默认无缓冲且逐字节 WriteFile，重定向到文件时一条着色器警告
    // 能写十几秒，窗口看起来像卡死；改为整块缓冲并在主循环按帧刷新，避免启动被拖慢。
    setvbuf(stderr, nullptr, _IOFBF, 4096);
    Args a = parseArgs(argc, argv);
#ifdef _WIN32
    SetProcessDPIAware();   // Windows 上别让系统缩放弄糊界面
    // 源码与字面量都是 UTF-8，控制台默认代码页是 GBK，会把中文输出弄乱。
    SetConsoleOutputCP(CP_UTF8);
    SetConsoleCP(CP_UTF8);
#endif

    if (a.showVersion) {
        printf("Opencraft %s\n", version::full().c_str());
        return 0;
    }

    const std::string assetDir = platform::join(exeDir(), "assets");
    if (a.extractAssets) {
        // 命令行直接提取（CI/脚本/无界面环境）：opencraft --extract-assets [jar]
        std::string jar = a.extractAssetsJar;
        if (jar.empty()) jar = assets::FindMinecraftJar();
        if (jar.empty()) {
            printf("[extract] 未自动找到 Minecraft 客户端 jar，请用 --extract-assets <jar 路径> 指定\n");
            return 1;
        }
        assets::ExtractResult res = assets::ExtractFromJar(jar, assetDir);
        return res.ok ? 0 : 1;
    }

    std::vector<std::string> missing_assets = assets::FindMissingCritical(assetDir);
    if (!missing_assets.empty()) {
        fprintf(stderr, "[assets] 缺少 %zu 项基础资源（%s）\n",
                missing_assets.size(), FormatMissingList(missing_assets).c_str());
    }

    // 先读设置再建 Vulkan 上下文：vsync 会影响交换链。
    Options opts = loadOptions();

    Window win;
    std::string title = "Opencraft " + version::full();
    if (!win.init(1280, 720, title.c_str())) { return 1; }

    VkCtx ctx;
    ctx.vsync = a.noVsync ? false : opts.vsync;
    // 显卡选择优先级：命令行 --gpu-index > options.txt > 自动（独显优先）
    ctx.desiredGpuIndex = a.gpuIndex >= 0 ? a.gpuIndex : opts.gpuIndex;
    // 主后端永远是 Vulkan；D3D / OpenGL / ANGLE 只在显式指定或 Vulkan 失败时启用。
    const bool isD3D = a.rendererArg == "d3d11" || a.rendererArg == "d3d12" || a.rendererArg == "d3d9";
    bool vulkanTried = !isD3D && (a.rendererArg == "auto" || a.rendererArg == "vulkan");
    if (vulkanTried && ctx.init(win, 1280, 720)) {
        printf("[main] 使用 Vulkan 主后端\n");
        g_gfxBackend = GfxBackend::Vulkan;
    } else {
        if (vulkanTried) printf("Vulkan init failed: %s\n", ctx.lastError.c_str());
        if (a.rendererArg == "vulkan") return 1;
        // Vulkan 初始化可能已留下实例/表面，先清掉再建其他上下文。
        if (ctx.instance) {
            if (ctx.surface) vkDestroySurfaceKHR(ctx.instance, ctx.surface, nullptr);
            vkDestroyInstance(ctx.instance, nullptr);
        }
        ctx.instance = VK_NULL_HANDLE;
        ctx.surface = VK_NULL_HANDLE;
        bool gfxOk = false;
        if (a.rendererArg == "d3d11") gfxOk = gfxD3D11Init(ctx, win, 1280, 720);
        else if (a.rendererArg == "d3d12") gfxOk = gfxD3D12Init(ctx, win, 1280, 720);
        else if (a.rendererArg == "d3d9") gfxOk = gfxD3D9Init(ctx, win, 1280, 720);
        else {
            bool glOk = a.rendererArg != "angle" && gfxGLInit(ctx, win, 1280, 720, a.forceLegacyGL);
            if (!glOk && a.rendererArg != "opengl") {
                printf("[main] 尝试 ANGLE / GLES2 兜底\n");
                glOk = gfxAngleInit(ctx, win, 1280, 720);
            }
            gfxOk = glOk;
            if (!glOk) printf("OpenGL fallback failed: 本机没有可用的 GL/ANGLE 上下文\n");
        }
        if (!gfxOk) return 1;
    }

    Menu menu;
    if (!menu.init(ctx, win, assetDir)) { printf("Menu init failed\n"); ctx.shutdown(); win.shutdown(); return 1; }

    // 游戏状态枚举提前：首次启动缺资源时要在建渲染器之前插入提取提示流程。
    enum class GS { MainMenu, SaveSelect, NewWorld, Options, Video, Pause, Play };
    // 像素字体菜单在所有平台可用；只有调试参数才跳过菜单直接进世界。
    const bool startDirect = !a.screenshot.empty() || a.drive || !a.breakBlock.empty()
                             || a.frames > 0 || !a.posStr.empty() || a.invStart;

    // 首次启动检测到关键资源缺失：先弹提示，用户可选提取原版资源或跳过。
    // 跳过/取消/提取失败时界面上已经是缺失纹理兜底，渲染器随后按兜底资源初始化。
    bool prompt_aborted = false;
    if (!missing_assets.empty() && !startDirect && a.menuShot.empty()) {
        printf("[assets] 缺少 %zu 项基础资源，等待选择是否提取原版资源\n", missing_assets.size());
        fflush(stdout);
        std::string status;
        int prompt_w = 0, prompt_h = 0;
        bool done = false;
        while (!done && !prompt_aborted) {
            if (!win.pump()) { prompt_aborted = true; break; }
            int cw = win.width(), ch = win.height();
            if (cw <= 0 || ch <= 0) {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                continue;
            }
            if (cw != prompt_w || ch != prompt_h) {
                if (ctx.recreateSwapchain(cw, ch)) menu.onResize(ctx, cw, ch);
                prompt_w = cw; prompt_h = ch;
            }
            Input& in = win.input();
            float cx, cy;
            win.cursorPos(cx, cy);
            MenuData md;
            md.missingAssetCount = (int)missing_assets.size();
            md.missingAssets = FormatMissingList(missing_assets);
            md.assetStatus = status;
            int clicked = menu.renderMenu(ctx, Menuscreen::AssetMissing, md, cx, cy, in.mouse[0]);
            win.endFrame();
            if (clicked == MENU_SKIP_ASSETS) {
                printf("[assets] 已跳过提取，使用原版缺失纹理兜底\n");
                fflush(stdout);
                done = true;
            } else if (clicked == MENU_EXTRACT_ASSETS) {
                std::string auto_jar = assets::FindMinecraftJar();
                std::string jar = assets::PickJarDialog(auto_jar);
#ifndef _WIN32
                if (jar.empty()) jar = auto_jar;
#endif
                if (jar.empty()) {
                    printf("[assets] 已取消提取，使用原版缺失纹理兜底\n");
                    fflush(stdout);
                    status = "已取消，使用缺失贴图。";
                    done = true;
                    continue;
                }
                printf("[assets] 开始提取: %s\n", jar.c_str());
                fflush(stdout);
                assets::ExtractResult res = assets::ExtractFromJar(jar, assetDir);
                missing_assets = assets::FindMissingCritical(assetDir);
                if (res.ok && missing_assets.empty()) {
                    menu.ReloadAssets(assetDir);
                    printf("[assets] 原版资源提取完成，已重新加载界面贴图与字体\n");
                    fflush(stdout);
                    done = true;
                } else {
                    // 留在提示页，允许换一个 jar 重试或直接跳过。
                    // 界面文案只能用像素字体里收录的字，详细原因打印在控制台。
                    if (!missing_assets.empty()) {
                        status = "读取完成，还缺少 " + std::to_string(missing_assets.size()) + " 项资源。";
                    } else {
                        status = "读取失败，可再试或取消。";
                    }
                }
            }
        }
    }
    if (prompt_aborted) {
        menu.shutdown(ctx);
        ctx.shutdown();
        win.shutdown();
        return 0;
    }

    Renderer renderer;
    if (!renderer.init(ctx, win, assetDir, platform::join(exeDir(), "shaders"))) {
        printf("Renderer init failed\n");
        menu.shutdown(ctx);
        ctx.shutdown();
        win.shutdown();
        return 1;
    }

    GS gs = startDirect ? GS::Play : GS::MainMenu;

    std::unique_ptr<World> world;
    Player player;
    std::string worldName;
    std::string seedText;
    std::vector<WorldSave> saves;
    Menuscreen optionsReturnTo = Menuscreen::MainMenu;
    int frame = 0;
    int lastW = 0, lastH = 0;
    int renderDist = (a.renderDistSet ? a.renderDist : opts.renderDist); // 视频设置里可运行时调整
    int gpuSel = opts.gpuIndex; // 显卡选择：-1=自动；菜单里循环切换并保存，重启生效
    int texSharp = opts.texSharp; // 近景清晰距离（格），视频设置里可运行时调整
    renderer.setTexSharp((float)texSharp);

    // 控制台指令输入线程（tp / where / help）
    platform::ConsoleInput consoleInput;
    consoleInput.start();
    printf("[cmd] 控制台指令已启用：输入 help 查看用法\n");
    bool escPrev = false, ePrev = false, in_prevL = false, in_prevR = false;
    int thirdPerson = 0;               // F5 循环：0=第一人称 1=背视 2=前视
    double lastAttack = -10.0;         // 上次攻击时间（秒）
    double nowSeconds = 0.0;           // 累计游戏时间（秒）
    auto last = std::chrono::steady_clock::now();

    auto screenFromGS = [](GS g) -> Menuscreen {
        switch (g) {
            case GS::MainMenu: return Menuscreen::MainMenu;
            case GS::SaveSelect: return Menuscreen::SaveSelect;
            case GS::NewWorld: return Menuscreen::NewWorld;
            case GS::Options: return Menuscreen::Options;
            case GS::Video: return Menuscreen::VideoSettings;
            case GS::Pause: return Menuscreen::Pause;
            default: return Menuscreen::None;
        }
    };

    auto applyFirst = [&]() {
        if (a.timeArg >= 0.0f) renderer.setTimeOfDay(a.timeArg);
        if (a.invStart) renderer.setInventoryOpen(true);
        renderer.setInventoryPage(a.invPage);
    };
    applyFirst();

    // 进入世界。loadFrom 是存档名，空表示新建世界。
    auto enterWorld = [&](uint32_t seed, const std::string& name, const std::string& loadFrom) {
        world = std::make_unique<World>(seed);
        // 改动区块落盘目录：卸载时写、重新生成时读回，内存不再随探索距离增长。
        world->setEditsDir(platform::join(platform::join(savesDir(), name), "chunks"));
        world->startWorkers(a.threads);
        renderer.setWorld(*world);
        worldName = name;
        player = Player();
        // 玩家也是一个实体（MC Player extends LivingEntity）：注册进 World，
        // 生物才能找到它、攻击它，射线也能打中它。
        player.ent = static_cast<PlayerEntity*>(
            world->spawnEntity(std::make_unique<PlayerEntity>()));
        if (a.dimArg == "nether") { player.dim = DIM_NETHER; world->setDimension(DIM_NETHER); }
        else if (a.dimArg == "end") { player.dim = DIM_END; world->setDimension(DIM_END); }
        player.cam.yaw = a.yaw;
        player.cam.pitch = a.pitch;
        player.cam.markDirty();

        if (!loadFrom.empty()) {
            // 从磁盘载入已保存区块（二进制格式：各维度分别一段）。
            float savedSpawnX = 8.5f, savedSpawnY = 80.0f, savedSpawnZ = 8.5f;
            float savedYaw = 0.0f, savedPitch = -0.1f;
            bool savedFlying = false;
            DimensionId savedDim = DIM_OVERWORLD;
            loadWorld(*world, seed, savedSpawnX, savedSpawnY, savedSpawnZ,
                      savedYaw, savedPitch, savedFlying, savedDim, loadFrom, savesDir());
            // 网格不持久化（只存方块数据），载入后必须重建全部已载入区块，
            // 否则残留网格与邻块边界面会不一致。要逐维度重建。
            for (int d = 0; d < DIM_COUNT; d++) {
                world->setDimension((DimensionId)d);
                std::vector<std::pair<int,int>> loadedChunks;
                world->forEachChunk([&](std::shared_ptr<Chunk>& c, int cx, int cz) {
                    if (c->state.load() >= 1) loadedChunks.push_back({cx, cz});
                });
                for (auto& [cx, cz] : loadedChunks) {
                    world->forceMeshChunk(cx, cz);
                    world->forceMeshChunk(cx + 1, cz);
                    world->forceMeshChunk(cx - 1, cz);
                    world->forceMeshChunk(cx, cz + 1);
                    world->forceMeshChunk(cx, cz - 1);
                }
            }
            // 恢复存档里玩家所在的维度（否则会站在主世界看下界的区块）
            player.dim = savedDim;
            world->setDimension(savedDim);
            player.cam.pos = parsePosOr(a.posStr, Vec3(savedSpawnX, savedSpawnY, savedSpawnZ));
            // 恢复存档的视角与飞行状态，避免读档后朝向默认或从空中坠落。
            player.cam.yaw = savedYaw;
            player.cam.pitch = savedPitch;
            player.cam.markDirty();
            player.flying = savedFlying;
        } else {
            // 新世界：围绕出生点生成区块。
            player.cam.pos = parsePosOr(a.posStr, Vec3(0, 80, 0));
            // 只有没给 --pos 时才做出生点搜索；给了就以 --pos 为准。
            if (a.posStr.empty()) {
                auto hasHeadroom = [&](int x, int z, int surfaceY, int needed) {
                    for (int y = surfaceY + 1; y <= surfaceY + needed; y++) {
                        if (y >= WORLD_HEIGHT) return false;
                        uint8_t b = world->getBlock(x, y, z);
                        if (b != B_AIR && b != B_WATER) return false;
                    }
                    return true;
                };
                // 区块坐标换算统一走 specs.hpp（floor 语义，负坐标正确）
                // 出生锚点：区块 (0,0) 中心方块，与 MC 出生搜索一致。
                const int anchor = CHUNK_SIZE / 2;
                int spawnX = anchor, spawnZ = anchor, spawnTopY = 0;
                bool found = false;
                auto columnTop = [&](int x, int z, bool groundOnly, int& yOut) {
                    for (int y = WORLD_HEIGHT - 1; y >= 0; y--) {
                        uint8_t b = world->getBlock(x, y, z);
                        if (b == B_AIR || b == B_WATER) continue;
                        if (groundOnly && (b == B_LEAVES || b == B_LOG)) continue;
                        yOut = y;
                        return b;
                    }
                    return (uint8_t)0;
                };
                for (int radius = 0; radius <= 128 && !found; radius++) {
                    for (int dx = -radius; dx <= radius && !found; dx++) {
                        for (int dz = -radius; dz <= radius && !found; dz++) {
                            if (radius > 0 && std::abs(dx) != radius && std::abs(dz) != radius) continue;
                            int x = anchor + dx, z = anchor + dz;
                            world->forceGenerateChunk(blockToChunkCoord(x), blockToChunkCoord(z));
                            int sY = -1;
                            uint8_t topBlock = columnTop(x, z, true, sY);
                            if (sY < 0) continue;
                            if (topBlock == B_WATER) continue;
                            if (sY < SEA_LEVEL - 1) continue;
                            int checkFrom = sY;
                            for (int y = sY + 1; y < WORLD_HEIGHT; y++) {
                                uint8_t b = world->getBlock(x, y, z);
                                if (b == B_AIR) { checkFrom = y; break; }
                                if (b != B_WATER && b != B_LEAVES && b != B_LOG) { checkFrom = y; break; }
                            }
                            if (!hasHeadroom(x, z, checkFrom, 3)) continue;
                            spawnX = x; spawnZ = z; spawnTopY = sY;
                            found = true;
                        }
                    }
                }
                if (!found) {
                    int bestFloor = -1, bestX = anchor, bestZ = anchor;
                    for (int radius = 0; radius <= 12; radius++) {
                        for (int dx = -radius; dx <= radius; dx++) {
                            for (int dz = -radius; dz <= radius; dz++) {
                                if (radius > 0 && std::abs(dx) != radius && std::abs(dz) != radius) continue;
                                int x = anchor + dx, z = anchor + dz;
                                world->forceGenerateChunk(blockToChunkCoord(x), blockToChunkCoord(z));
                                int sY = -1;
                                columnTop(x, z, false, sY);
                                if (sY < 0) continue;
                                if (sY > bestFloor) { bestFloor = sY; bestX = x; bestZ = z; }
                            }
                        }
                        if (bestFloor > SEA_LEVEL - 12) break;
                    }
                    spawnX = bestX; spawnZ = bestZ; spawnTopY = bestFloor > 0 ? bestFloor : 0;
                    found = true;
                    if (spawnTopY <= 0) { spawnX = anchor; spawnZ = anchor; }
                }
                if (spawnTopY <= 0) player.cam.pos = Vec3(anchor + 0.5f, 80.0f, anchor + 0.5f);
                else player.cam.pos = Vec3((float)spawnX + 0.5f, (float)spawnTopY + 1.0f + player.eyeHeight,
                                           (float)spawnZ + 0.5f);
            }
        }
        // 记住出生点（死亡后回这里）
        player.spawnPos = player.cam.pos;

        // 调试：--testbed 搭一个空中石台，免得生物掉进海里/地形里没法看
        if (a.testbed) {
            const int bedY = 120, R = 12;   // 高于树冠但低于 WORLD_HEIGHT(128)，避免镜头扎进树叶
            int cx0 = (int)std::floor(player.cam.pos.x), cz0 = (int)std::floor(player.cam.pos.z);
            for (int dx = -R; dx <= R; dx++)
                for (int dz = -R; dz <= R; dz++) {
                    int bx = cx0 + dx, bz = cz0 + dz;
                    world->forceGenerateChunk(blockToChunkCoord(bx), blockToChunkCoord(bz));
                    world->setBlock(bx, bedY, bz, B_STONE, bu::U_NO_ALL);
                }
            player.cam.pos = Vec3(player.cam.pos.x, bedY + 1.0f + player.eyeHeight, player.cam.pos.z);
            player.vel = Vec3(0, 0, 0);
            fprintf(stderr, "[main] testbed: 石台 y=%d %dx%d, 相机所在方块=%d\n", bedY, R * 2 + 1, R * 2 + 1,
                    world->getBlock((int)player.cam.pos.x, (int)player.cam.pos.y, (int)player.cam.pos.z));
        }

        // 调试：--summon <种类> / --zoo（截图与测试用）
        if (!a.summons.empty() || a.zoo) {
            static const char* kZoo[] = {"pig", "cow", "sheep", "chicken",
                                         "zombie", "skeleton", "creeper", "spider",
                                         "blaze", "enderman"};
            int n = a.zoo ? (int)(sizeof(kZoo) / sizeof(kZoo[0])) : (int)a.summons.size();
            Vec3 fwd = player.cam.forward();
            Vec3 rt = player.cam.right();
            for (int i = 0; i < n; i++) {
                const char* name = a.zoo ? kZoo[i] : a.summons[i].c_str();
                EntityKind k;
                if (!mobspawn::kindByName(name, k)) {
                    fprintf(stderr, "[main] 未知生物：%s\n", name);
                    continue;
                }
                // 在玩家面前 6 格横向摆开，别叠在一起。
                float t = ((float)i - (n - 1) * 0.5f) * 1.8f;
                Vec3 at = player.cam.pos + fwd * 6.0f + rt * t;
                // 从脚部高度生成，脚下没地面就让它自己掉下去（原版 summon 同理）
                at.y = player.cam.pos.y - player.eyeHeight;
                mobspawn::summon(*world, k, Vec3(at.x, std::floor(at.y), at.z));
            }
        }

        // 调试/演示：在玩家前方 3 格生成并点燃一个竖直下界门（两种出生路径都可用）
        if (a.spawnPortal) {
            int pxi = (int)std::floor(player.cam.pos.x);
            int pzi = (int)std::floor(player.cam.pos.z) + 3;
            int baseY = (int)std::floor(player.cam.pos.y - player.eyeHeight);
            if (baseY < 4) baseY = 4;
            // 门洞对准玩家 x：覆盖 pxi..pxi+1，往前走即可触发
            int fx0 = pxi - 1;
            for (int x = fx0; x <= fx0 + 3; x++) {
                world->forceGenerateChunk(blockToChunkCoord(x), blockToChunkCoord(pzi));
                world->setBlock(x, baseY - 1, pzi, B_OBSIDIAN);
                world->setBlock(x, baseY + 3, pzi, B_OBSIDIAN);
            }
            for (int y = baseY - 1; y <= baseY + 3; y++) {
                world->setBlock(fx0, y, pzi, B_OBSIDIAN);
                world->setBlock(fx0 + 3, y, pzi, B_OBSIDIAN);
            }
            // 清空门洞（玩家实际建造时也是先挖空再点火）
            for (int x = fx0 + 1; x <= fx0 + 2; x++)
                for (int y = baseY; y <= baseY + 2; y++)
                    world->setBlock(x, y, pzi, B_AIR);
            // 用打火石那套逻辑点燃（顺便实测点燃逻辑）
            bool lit = portal::tryLightNetherPortal(*world, fx0 + 1, baseY, pzi);
            fprintf(stderr, "[main] demo nether portal at (%d,%d) lit=%d\n", pxi, pzi, (int)lit);
        }
        if (!a.invStart) renderer.setInventoryOpen(false);
        win.setCapture(true);
        platform::showCursor(false);
        gs = GS::Play;
    };

    // 等玩家周围区块就绪，保证开局流畅。
    auto settle = [&]() {
        auto t0 = std::chrono::steady_clock::now();
        while (true) {
            renderer.gpuSync(ctx);
            world->update(player.cam.pos.x, player.cam.pos.z, renderDist);
            int ready = 0;
            world->forEachChunk([&](std::shared_ptr<Chunk>& c, int, int) { if (c->state.load() >= 2) ready++; });
            if (ready >= (2 * renderDist + 1) * (2 * renderDist + 1)) break;
            if (std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0).count() > 20000) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    };

    // 维度传送：切 player.dim 与 world 维度，再设玩家位置
    // 下界门：主世界与下界互传，坐标按下界缩放系数 8.0 换算；目的地按原版
    //   PortalForcer 那套处理（先找已有门，找不到就螺旋选址造一扇新门），
    //   落点在门内，因此不会把玩家丢进岩浆或方块里
    // 末地门：主世界与末地互传（进末地落在中央黑曜石平台上）
    // srcX/srcY/srcZ 是源门方块坐标（INT_MIN 表示没有源门，如调试传送）。
    float portalCooldown = 0.0f; // 传送后的短冷却，防止落点也在门里时立刻传回来
    bool portalArmed = true;     // 离开门后重新武装；站在门里期间只触发一次
    auto performTeleport = [&](DimensionId toDim, int srcX, int srcY, int srcZ) {
        DimensionId fromDim = player.dim;
        if (toDim == fromDim) return;
        const float scale = getDimensionType(toDim).coordinateScale;
        const float inv = 1.0f / scale;
        float px = player.cam.pos.x, py = player.cam.pos.y, pz = player.cam.pos.z;
        // 源门的横向轴要在切维度之前推断（新门沿用源门的轴，原版行为）
        int srcAxis = 0;
        if (srcX != INT_MIN) {
            int a = portal::inferPortalAxis(*world, srcX, srcY, srcZ);
            if (a >= 0) srcAxis = a;
        }
        if (toDim == DIM_NETHER) { px *= inv; pz *= inv; }
        else if (fromDim == DIM_NETHER) { px *= scale; pz *= scale; }

        player.dim = toDim;
        world->setDimension(toDim);

        // 安全落点：目标列及其 4 格邻域里找"两格净空、脚下实心、且不泡岩浆"的位置
        // （原版 PortalShape.findCollisionFreePosition 的等价简化；邻域搜索半径小是
        //   为了避免为找落点生成一大片区块）
        auto safeGroundY = [&](int bx, int bz, int startY) {
            auto passable = [&](uint8_t b) {
                return b == B_AIR || b == B_WATER || b == B_NETHER_PORTAL || b == B_END_PORTAL;
            };
            auto okAt = [&](int x, int y, int z) {
                if (y < 1 || y >= WORLD_HEIGHT - 1) return false;
                if (!passable(world->getBlock(x, y, z))) return false;
                if (!passable(world->getBlock(x, y + 1, z))) return false;
                uint8_t below = world->getBlock(x, y - 1, z);
                if (below == B_LAVA || below == B_FIRE) return false;
                return blockIsSolid(below);
            };
            int sy = startY;
            if (sy < 1) sy = 1;
            if (sy > WORLD_HEIGHT - 2) sy = WORLD_HEIGHT - 2;
            auto tryColumn = [&](int x, int z) -> int {
                world->forceGenerateChunk(blockToChunkCoord(x), blockToChunkCoord(z));
                for (int d = 0; d < WORLD_HEIGHT; d++) {
                    if (okAt(x, sy - d, z)) return sy - d;
                    if (okAt(x, sy + d, z)) return sy + d;
                }
                return -1;
            };
            int y = tryColumn(bx, bz);
            if (y >= 0) return y;
            for (int r = 1; r <= 4; r++) {
                for (int i = -r; i <= r; i++) {
                    const int cand[4][2] = {{bx + i, bz - r}, {bx + i, bz + r},
                                            {bx - r, bz + i}, {bx + r, bz + i}};
                    for (const auto& c : cand) {
                        y = tryColumn(c[0], c[1]);
                        if (y >= 0) return y;
                    }
                }
            }
            // 实在没有空腔：落在目标列最高的实心方块上
            for (int yy = WORLD_HEIGHT - 2; yy >= 1; yy--)
                if (blockIsSolid(world->getBlock(bx, yy, bz))) return yy + 1;
            return WORLD_HEIGHT / 2;
        };

        if (toDim == DIM_END) {
            // 原版进末地一律落在中央的 obsidian 平台上（return portal 留着以后做）
            world->forceGenerateChunk(blockToChunkCoord(endgen::END_PLATFORM_X),
                                      blockToChunkCoord(endgen::END_PLATFORM_Z));
            px = endgen::END_SPAWN_X;
            py = endgen::END_SPAWN_Y;
            pz = endgen::END_SPAWN_Z;
            // 原版进末地朝向 WEST（本工程 yaw=+π/2 看 +X，西是 -π/2）
            player.cam.yaw = -1.5707963f;
            player.cam.pitch = 0.0f;
        } else if (toDim == DIM_NETHER || fromDim == DIM_NETHER) {
            int tx = (int)std::floor(px), ty = (int)std::floor(py), tz = (int)std::floor(pz);
            // 新门选址最多离线 16 格，3×3 区块足以覆盖。
            for (int cx = blockToChunkCoord(tx) - 1; cx <= blockToChunkCoord(tx) + 1; cx++)
                for (int cz = blockToChunkCoord(tz) - 1; cz <= blockToChunkCoord(tz) + 1; cz++)
                    world->forceGenerateChunk(cx, cz);
            // 原版搜索半径：去下界 16 格、回主世界 128 格（方形）
            const int radius = toDim == DIM_NETHER ? 16 : 128;
            Vec3 land;
            // 走门与调试传送都走这套：找不到已有门就按原版造一扇，
            // 落点必然在门内（调试传送也顺带留一扇回程门）
            if (portal::findOrCreateNetherPortal(*world, tx, ty, tz, srcAxis, radius, land)) {
                px = land.x;
                py = land.y;
                pz = land.z;
                int ta = portal::inferPortalAxis(*world, (int)std::floor(px), (int)std::floor(py),
                                                 (int)std::floor(pz));
                if (srcX != INT_MIN && ta >= 0 && ta != srcAxis)
                    player.cam.yaw -= 1.5707963f;   // 原版：轴不同转 90°
            } else {
                px = tx + 0.5f;
                pz = tz + 0.5f;
                py = (float)safeGroundY(tx, tz, ty);
            }
        } else {
            // 从末地回主世界：同一 X/Z 上找安全落点
            int tx = (int)std::floor(px), tz = (int)std::floor(pz);
            py = (float)safeGroundY(tx, tz, (int)std::floor(py));
            px = tx + 0.5f;
            pz = tz + 0.5f;
        }
        player.cam.pos = Vec3(px, py, pz);
        player.cam.markDirty();
        player.vel = Vec3(0, 0, 0);
        portalCooldown = 1.5f;
        fprintf(stderr, "[main] teleport %d -> %d at (%.2f, %.2f, %.2f)\n", (int)fromDim,
                (int)toDim, px, py, pz);
    };

    // 每帧检测：实体 AABB 与传送门方块形状相交才算在门内（原版
    // Entity.checkInsideBlocks 用 getEntityInsideCollisionShape 做同样的判断）。
    // 门是 4/16 厚的居中薄板，不能只按"脚下方块 id 是门"来判断。
    // 另外原版是"离开门再进入"才触发下一次（portalEntrancePos 语义）：
    // 一直站在门里只传送一次，仅靠冷却会在归零后反复来回传送。
    auto checkTeleport = [&]() {
        const float hw = player.halfWidth, hh = player.height;
        const float feetY = player.cam.pos.y - player.eyeHeight;
        const float px = player.cam.pos.x, pz = player.cam.pos.z;
        const float k = 1.0f / 16.0f;
        uint8_t pb = B_AIR;
        int hitX = (int)std::floor(px), hitY = (int)std::floor(feetY), hitZ = (int)std::floor(pz);
        for (int by = (int)std::floor(feetY); by <= (int)std::floor(feetY + hh) && pb == B_AIR; by++)
            for (int bz = (int)std::floor(pz - hw); bz <= (int)std::floor(pz + hw) && pb == B_AIR; bz++)
                for (int bx = (int)std::floor(px - hw); bx <= (int)std::floor(px + hw) && pb == B_AIR; bx++) {
                    uint8_t b = world->getBlock(bx, by, bz);
                    if (!portal::isPortalBlock(b)) continue;
                    int axis = 0;
                    if (b == B_NETHER_PORTAL) {
                        bool xSide = world->getBlock(bx + 1, by, bz) == B_NETHER_PORTAL ||
                                     world->getBlock(bx - 1, by, bz) == B_NETHER_PORTAL;
                        bool zSide = world->getBlock(bx, by, bz + 1) == B_NETHER_PORTAL ||
                                     world->getBlock(bx, by, bz - 1) == B_NETHER_PORTAL;
                        axis = (xSide == zSide) ? 0 : (xSide ? 0 : 1);
                    }
                    BlockBox16 s = blockShape16(b, axis);
                    bool overlap = px + hw > bx + s.x0 * k && px - hw < bx + s.x1 * k &&
                                   feetY + hh > by + s.y0 * k && feetY < by + s.y1 * k &&
                                   pz + hw > bz + s.z0 * k && pz - hw < bz + s.z1 * k;
                    if (overlap) { pb = b; hitX = bx; hitY = by; hitZ = bz; }
                }
        if (!portal::isPortalBlock(pb)) {
            portalArmed = true;   // 已经离开门，重新武装
            return;
        }
        if (portalCooldown > 0.0f) { portalCooldown -= 1.0f / 60.0f; return; }
        if (!portalArmed) return;
        DimensionId curDim = world->getDimension();
        DimensionId toDim = curDim;
        if (pb == B_NETHER_PORTAL) {
            // 下界门：主世界与下界双向
            toDim = (curDim == DIM_NETHER) ? DIM_OVERWORLD : DIM_NETHER;
        } else if (pb == B_END_PORTAL) {
            // 末地门：主世界与末地双向
            toDim = (curDim == DIM_END) ? DIM_OVERWORLD : DIM_END;
        }
        if (toDim == curDim) return;
        portalArmed = false;   // 这次机会已用掉，直到离开门才重置
        performTeleport(toDim, hitX, hitY, hitZ);
    };

    // 维度名 → DimensionId（--tp-dim 用）
    auto dimFromName = [](const std::string& s, DimensionId& out) {
        if (s == "overworld" || s == "主世界") { out = DIM_OVERWORLD; return true; }
        if (s == "nether" || s == "下界") { out = DIM_NETHER; return true; }
        if (s == "end" || s == "末地") { out = DIM_END; return true; }
        return false;
    };

    // 控制台指令
    auto dimToName = [](DimensionId d) -> const char* {
        switch (d) {
        case DIM_NETHER: return "下界";
        case DIM_END:    return "末地";
        default:         return "主世界";
        }
    };
    auto runConsoleCommand = [&](const std::string& line) {
        std::vector<std::string> tok;
        {
            std::string cur;
            for (char c : line) {
                if (c == ' ') { if (!cur.empty()) { tok.push_back(cur); cur.clear(); } }
                else cur += c;
            }
            if (!cur.empty()) tok.push_back(cur);
        }
        if (tok.empty()) return;
        const std::string& cmd = tok[0];
        if (cmd == "help") {
            printf("[cmd] 可用指令:\n"
                   "  tp <x> <y> <z>             传送到本维度坐标（y 为脚底高度，支持小数）\n"
                   "  tp <overworld|nether|end>  跨维度传送（也可写 主世界/下界/末地）\n"
                   "  where                      显示当前坐标与维度\n"
                   "  summon <种类> [数量]        在面前生成生物（猪/牛/羊/鸡/僵尸/骷髅/苦力怕/蜘蛛/烈焰人/末影人）\n"
                   "  kill                       清掉附近 32 格内的所有生物\n");
        } else if (cmd == "tp") {
            if (!world) { printf("[cmd] 尚未进入世界\n"); return; }
            if (tok.size() == 2) {
                DimensionId d;
                if (dimFromName(tok[1], d)) {
                    printf("[cmd] tp -> %s\n", dimToName(d));
                    performTeleport(d, INT_MIN, 0, 0);
                } else {
                    printf("[cmd] 用法: tp <x> <y> <z> 或 tp <overworld|nether|end>\n");
                }
            } else if (tok.size() == 4) {
                try {
                    float x = std::stof(tok[1]), y = std::stof(tok[2]), z = std::stof(tok[3]);
                    player.cam.pos = Vec3(x, y + player.eyeHeight, z);
                    player.cam.markDirty();
                    player.vel = Vec3(0, 0, 0);
                    printf("[cmd] 已传送到 (%.2f, %.2f, %.2f) @ %s\n",
                           x, y, z, dimToName(world->getDimension()));
                } catch (...) {
                    printf("[cmd] 坐标解析失败，用法: tp <x> <y> <z>\n");
                }
            } else {
                printf("[cmd] 用法: tp <x> <y> <z> 或 tp <overworld|nether|end>\n");
            }
        } else if (cmd == "summon") {
            if (!world) { printf("[cmd] 尚未进入世界\n"); return; }
            if (tok.size() < 2) { printf("[cmd] 用法: summon <种类> [数量]\n"); return; }
            EntityKind k;
            if (!mobspawn::kindByName(tok[1].c_str(), k)) {
                printf("[cmd] 未知生物: %s（help 看列表）\n", tok[1].c_str());
                return;
            }
            int n = 1;
            if (tok.size() >= 3) { try { n = std::max(1, std::stoi(tok[2])); } catch (...) {} }
            // 生成在玩家面前 3 格、脚部高度。
            Vec3 fwd = player.cam.forward();
            Vec3 at = player.cam.pos + fwd * 3.0f;
            at.y = player.cam.pos.y - player.eyeHeight;
            mobspawn::summon(*world, k, Vec3(at.x, std::floor(at.y), at.z), n);
            printf("[cmd] 已在面前生成 %d 只 %s\n", n, tok[1].c_str());
        } else if (cmd == "kill") {
            if (!world) { printf("[cmd] 尚未进入世界\n"); return; }
            int killed = 0;
            for (auto& e : world->entities()) {
                if (!e || e->dead) continue;
                if (isMobKind(e->kind)) {
                    Vec3 d = e->pos - player.cam.pos;
                    if (std::fabs(d.x) < 32 && std::fabs(d.y) < 16 && std::fabs(d.z) < 32) {
                        e->dead = true;
                        killed++;
                    }
                }
            }
            printf("[cmd] 清掉 %d 只生物\n", killed);
        } else if (cmd == "where") {
            if (!world) { printf("[cmd] 尚未进入世界\n"); return; }
            printf("[cmd] 位置: x=%.2f y=%.2f z=%.2f (脚底 y=%.2f)  方块: (%d, %d, %d)  维度: %s\n",
                   player.cam.pos.x, player.cam.pos.y, player.cam.pos.z,
                   player.cam.pos.y - player.eyeHeight,
                   (int)std::floor(player.cam.pos.x),
                   (int)std::floor(player.cam.pos.y - player.eyeHeight),
                   (int)std::floor(player.cam.pos.z),
                   dimToName(world->getDimension()));
        } else {
            printf("[cmd] 未知指令: %s（输入 help 查看可用指令）\n", cmd.c_str());
        }
    };

    bool quitRequested = false;
    if (a.thirdPersonArg) { thirdPerson = 1; renderer.setThirdPerson(true); }
    if (a.frontViewArg) { thirdPerson = 2; renderer.setThirdPerson(true); }

    // 死亡处理：血空就回出生点（原版保留物品栏，这里不做经验与掉落）
    auto checkPlayerDeath = [&]() {
        if (!player.ent || player.ent->health > 0.0f) return;
        fprintf(stderr, "[main] 你死了，回到出生点\n");
        player.ent->health = player.ent->maxHealth;
        player.ent->dead = false;
        player.ent->fireTicks = 0;
        player.ent->hurtTime = 0;
        player.cam.pos = player.spawnPos;
        player.cam.markDirty();
        player.vel = Vec3(0, 0, 0);
    };

    // 第三人称相机：0=第一人称 1=背视（相机在身后看背影）2=前视（相机在面前看脸）
    // 沿视线移 4 格，撞墙时贴到墙前（原版 F5 循环）
    // 截图循环与主循环都要用，所以放外面。
    auto makeViewCam = [&]() {
        Camera c = player.cam;
        if (thirdPerson == 0) return c;
        Vec3 fwd = player.cam.forward();
        Vec3 dir = (thirdPerson == 2) ? fwd : -fwd;   // 前视：相机放到面前
        RayHit back = raycastWorld(*world, player.cam.pos, dir, 4.0f);
        float dist = 4.0f;
        if (back.hit)
            dist = std::max(0.6f, length(player.cam.pos -
                                          Vec3(back.x + 0.5f, back.y + 0.5f, back.z + 0.5f)) - 0.35f);
        c.pos = player.cam.pos + dir * dist;
        if (thirdPerson == 2) {
            c.yaw = player.cam.yaw + 3.14159265f;   // 掉头看向玩家
            c.pitch = -player.cam.pitch;
        }
        c.markDirty();
        return c;
    };

    if (gs == GS::Play) {
        enterWorld(a.seed, "world", std::string());
        
        settle();

        // 调试：--tp-dim 进入世界后立刻切维度（快速在主世界/下界/末地之间穿越）
        if (!a.tpDim.empty()) {
            DimensionId d = DIM_OVERWORLD;
            if (dimFromName(a.tpDim, d)) {
                fprintf(stderr, "[main] debug teleport -> %s\n", a.tpDim.c_str());
                performTeleport(d, INT_MIN, 0, 0);
                settle();
            } else {
                fprintf(stderr, "[main] 未知维度: %s\n", a.tpDim.c_str());
            }
        }
        
        if (!a.breakBlock.empty()) {
            int bx = 0, by = 0, bz = 0;
            if (parseXYZ(a.breakBlock, bx, by, bz)) {
                fprintf(stderr, "[main] break (%d,%d,%d)\n", bx, by, bz);
                uint8_t old = world->getBlock(bx, by, bz);
                portal::onBlockRemoved(*world, bx, by, bz, old);
                world->setBlock(bx, by, bz, B_AIR);
            }
        }
        // 调试：放置方块，格式 x,y,z,id（可多次）
        for (const std::string& p : a.placeBlocks) {
            int px = 0, py = 0, pz = 0, pid = 0;
            if (parseXYZId(p, px, py, pz, pid)) {
                world->forceGenerateChunk(blockToChunkCoord(px), blockToChunkCoord(pz));
                world->setBlock(px, py, pz, (uint8_t)pid);
                fprintf(stderr, "[main] place (%d,%d,%d)=%d\n", px, py, pz, pid);
            }
        }
        // 调试：模拟对末地门框架用末影之眼（x,y,z，可多次），用来验证激活链路。
        for (const std::string& e : a.useEyes) {
            int ex = 0, ey = 0, ez = 0;
            if (parseXYZ(e, ex, ey, ez)) {
                world->forceGenerateChunk(blockToChunkCoord(ex), blockToChunkCoord(ez));
                bool lit = portal::tryPlaceEyeOfEnder(*world, ex, ey, ez);
                fprintf(stderr, "[main] use eye (%d,%d,%d) activated=%d\n", ex, ey, ez, (int)lit);
            }
        }
        // 调试：模拟用打火石点燃下界门（x,y,z 指向门洞内任意空位）
        for (const std::string& e : a.lightPortals) {
            int ex = 0, ey = 0, ez = 0;
            if (parseXYZ(e, ex, ey, ez)) {
                world->forceGenerateChunk(blockToChunkCoord(ex), blockToChunkCoord(ez));
                bool lit = portal::tryLightNetherPortal(*world, ex, ey, ez);
                fprintf(stderr, "[main] light portal (%d,%d,%d) lit=%d\n", ex, ey, ez, (int)lit);
            }
        }
        if (!a.crystalPos.empty()) {
            float x = 12.5f, y = 72.0f, z = 8.5f;
            if (sscanf(a.crystalPos.c_str(), "%f,%f,%f", &x, &y, &z) >= 1) {
                auto crystal = std::make_unique<EndCrystal>();
                crystal->pos = Vec3(x, y, z);
                world->spawnEntity(std::move(crystal));
                fprintf(stderr, "[main] spawned EndCrystal at (%.1f, %.1f, %.1f)\n", x, y, z);
            }
        }
        if (!a.screenshot.empty()) {
            // --frames 也控制截图模式的帧数：下界/末地生成慢，30 帧常常还没加载完
            int totalFrames = a.frames > 0 ? a.frames : (a.drive ? 400 : 30);
            // 截图放在最后：世界要等生成/构网格跑完，拍早了画面会缺区块
            int shotAt = a.frames > 0 ? totalFrames - 10 : (a.drive ? 380 : 20);
            for (int i = 0; i < totalFrames && win.pump(); i++) {
                if (i == shotAt) renderer.requestScreenshot(a.screenshot);
                Input& in = win.input();
                if (a.drive) { in.keys['W'] = true; player.cam.pitch = -0.1f; player.cam.markDirty(); }
                // 截图分支也处理控制台指令：调试时可以先 tp 再截图。
                {
                    std::string cmdline;
                    for (int ci = 0; ci < 8 && consoleInput.poll(cmdline); ci++)
                        runConsoleCommand(cmdline);
                }
                player.update(in, *world, 1.0f / 60.0f);
                {
                    float tod = renderer.timeOfDay();
                    mobs::setDayLight(std::max(0.0f, std::cos((tod - 0.25f) * 6.2831853f)));
                    mobs::setDimension(player.dim);
                }
                world->tickEntities(1.0f / 60.0f);
                mobspawn::tick(*world, player.cam.pos, renderDist * CHUNK_SIZE, 1.0f / 60.0f);
                mctick::tickRandomBlocks(*world, player.cam.pos.x, player.cam.pos.z, 1.0f / 60.0f);
                world->update(player.cam.pos.x, player.cam.pos.z, renderDist);
                checkPlayerDeath();
                checkTeleport();
                renderer.render(ctx, makeViewCam(), player, in, 1.0f / 60.0f, (float)renderDist, !a.noUI);
                win.endFrame();
                fflush(stderr);
            }
            {
                int ready = 0;
                size_t verts = 0, tris = 0;
                world->forEachChunk([&](std::shared_ptr<Chunk>& c, int, int) {
                    if (c->state.load() < 2) return;
                    ready++;
                    verts += (c->opaqueVertBytes + c->waterVertBytes) / sizeof(TerrainVertex);
                    tris += (c->opaqueCount + c->waterCount) / 3;
                });
                // 顶点/三角形总数是"GPU 上要处理多少几何"的直接指标，
                // draws 是最后一帧真正提交的不透明绘制次数（剔除效果的体现）
                // 顺带报一下实体统计与玩家位置（截图调试时最常问的两个问题）
                int nMob = 0, nPassive = 0;
                for (auto& up : world->entities()) {
                    if (!up || up->dead) continue;
                    if (isMobKind(up->kind)) {
                        nMob++;
                        if (!isHostileKind(up->kind)) nPassive++;
                    }
                }
                fprintf(stderr, "[main] screenshot: %d chunks meshed, %zu verts, %zu tris, %d draws"
                        " | 实体 %d（被动 %d）掉落方块 %d | 玩家 (%.1f,%.1f,%.1f) 血量 %.0f\n",
                        ready, verts, tris, renderer.debugDraws(), nMob, nPassive,
                        (int)std::count_if(world->entities().begin(), world->entities().end(),
                                           [](const std::unique_ptr<Entity>& e) {
                                               return e && !e->dead && e->kind == EntityKind::FallingBlock;
                                           }),
                        player.cam.pos.x, player.cam.pos.y, player.cam.pos.z,
                        player.ent ? player.ent->health : -1.0f);
            }
            menu.shutdown(ctx);
            renderer.shutdown(ctx);
            world->stopWorkers();
            ctx.shutdown();
            win.shutdown();
            return 0;
        }
    }

    // 种子输入解析。
    auto seedFromText = [&]() -> uint32_t {
        if (seedText.empty()) return (uint32_t)std::chrono::steady_clock::now().time_since_epoch().count();
        try {
            size_t pos;
            unsigned long long v = std::stoull(seedText, &pos);
            if (pos == seedText.size()) return (uint32_t)v;
        } catch (...) {}
        // 非纯数字：哈希成种子。
        uint32_t h = 2166136261u;
        for (char ch : seedText) { h ^= (uint8_t)ch; h *= 16777619u; }
        return h;
    };

    // 生成不重名的世界名。
    int saveSeq = 0;
    auto newWorldName = [&]() -> std::string {
        std::string n = "世界" + std::to_string(++saveSeq);
        for (auto& s : saves) if (s.name == n) n = "世界" + std::to_string(++saveSeq);
        return n;
    };

#ifdef _WIN32
    if (!a.menuShot.empty()) {
        Menuscreen ms = (Menuscreen)a.menuScreen;
        MenuData md;
        md.saves = listSaves(savesDir());
        md.vsync = ctx.vsync;
        md.renderDist = renderDist;
        md.renderDistPtr = &renderDist;
        md.texSharp = texSharp;
        md.texSharpPtr = &texSharp;
        md.seedText = "123456";
        for (const GpuInfo& g : ctx.gpus) md.gpuNames.push_back(g.name);
        md.gpuIndex = gpuSel;
        md.gpuActive = ctx.activeGpuIndex;
        md.missingAssetCount = (int)missing_assets.size();
        md.missingAssets = FormatMissingList(missing_assets);
        menu.renderMenu(ctx, ms, md, 640.0f, 300.0f, false);
        menu.debugSaveMenu(a.menuShot);
        menu.shutdown(ctx);
        renderer.shutdown(ctx);
        ctx.shutdown();
        win.shutdown();
        return 0;
    }
#endif

    while (true) {
        if (!win.pump()) break;
        if (quitRequested) break;
        int cw = win.width(), ch = win.height();
        if (cw <= 0 || ch <= 0) { std::this_thread::sleep_for(std::chrono::milliseconds(16)); continue; }
        if (cw != lastW || ch != lastH) {
            if (ctx.recreateSwapchain(cw, ch)) menu.onResize(ctx, cw, ch);
            lastW = cw; lastH = ch;
        }

        Input& in = win.input();
        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last).count();
        last = now;
        if (dt > 0.1f) dt = 0.1f;
        nowSeconds += dt;   // 攻击冷却等按秒计时的量共用它

        bool esc = in.keys[KEY_ESCAPE], escEdge = esc && !escPrev;
        bool eKey = in.keys['E'], eEdge = eKey && !ePrev;
        escPrev = esc;
        ePrev = eKey;

        // 控制台指令：每帧最多处理 8 条，防止刷屏卡帧。
        {
            std::string cmdline;
            for (int ci = 0; ci < 8 && consoleInput.poll(cmdline); ci++)
                runConsoleCommand(cmdline);
        }

        if (gs == GS::Play) {
            if (escEdge) {
                if (renderer.inventoryOpen()) { renderer.setInventoryOpen(false); win.setCapture(true); platform::showCursor(false); }
                else { gs = GS::Pause; win.setCapture(false); platform::showCursor(true); }
            }
            if (eEdge) {
                bool o = !renderer.inventoryOpen();
                renderer.setInventoryOpen(o);
                if (o) { win.setCapture(false); platform::showCursor(true); }
                else { win.setCapture(true); platform::showCursor(false); }
            }
            if (a.drive) { in.keys['W'] = true; player.cam.pitch = -0.1f; player.cam.markDirty(); }

            // F5 第三人称（原版同键位）：相机往后拉 4 格，撞墙就拉近。
            if (in.pressed[KEY_F5]) {
                thirdPerson = (thirdPerson + 1) % 3;
                renderer.setThirdPerson(thirdPerson != 0);
                fprintf(stderr, "[main] 视角：%s\n",
                        thirdPerson == 0 ? "第一人称" : (thirdPerson == 1 ? "第三人称背视" : "第三人称前视"));
            }

            // 调试：F7 顺序切维度、F6 反向切，快速在主世界/下界/末地之间穿越
            if (in.pressed[KEY_F7] || in.pressed[KEY_F6]) {
                int step = in.pressed[KEY_F7] ? 1 : -1;
                int d = ((int)player.dim + step + DIM_COUNT) % DIM_COUNT;
                fprintf(stderr, "[main] debug teleport (F%d) -> dim %d\n",
                        in.pressed[KEY_F7] ? 7 : 6, d);
                performTeleport((DimensionId)d, INT_MIN, 0, 0);
            }

            if (renderer.inventoryOpen()) {
                float ccx, ccy; win.cursorPos(ccx, ccy); renderer.setCursor(ccx, ccy);
            } else {
                float mx, my;
                win.pollMouse(mx, my);
                player.cam.addYaw(-mx * 0.003f);
                player.cam.addPitch(-my * 0.003f);
                
                player.update(in, *world, dt);
                // 生物要知道昼夜（僵尸/骷髅白天燃烧）与当前维度
                float tod = renderer.timeOfDay();
                // 0=正午 0.5=午夜；日照 = cos((tod-0.25)*2π) 的正值部分
                float sunAngle = (tod - 0.25f) * 6.2831853f;
                mobs::setDayLight(std::max(0.0f, std::cos(sunAngle)));
                mobs::setDimension(player.dim);
                world->tickEntities(dt);
                // 生物刷新（内部按 20 TPS 累积，每秒试几次）
                mobspawn::tick(*world, player.cam.pos, renderDist * CHUNK_SIZE, dt);
                // 方块随机刻（紫颂花长成植株等）
                mctick::tickRandomBlocks(*world, player.cam.pos.x, player.cam.pos.z, dt);

                // 死亡回出生点（原版：保留物品栏，扣经验；这里只做回血+传送）
                checkPlayerDeath();

                // 传送检测：脚下方块是传送门就切维度
                checkTeleport();

                RayHit hit = raycastWorld(*world, player.cam.pos, player.cam.forward(), 6.0f);
                if (in.mouse[0] && !in_prevL) {
                    // 先测实体（生物/龙/水晶），再测方块
                    // 射线起点在玩家自己的碰撞箱里，会先"命中"自己 —— 必须排除，
                    // 否则 !entHit 永远不成立，一个方块都挖不掉。
                    Vec3 entityHit;
                    Entity* entHit = world->raycastEntity(player.cam.pos, player.cam.forward(), 4.0f, &entityHit);
                    if (entHit && entHit->kind == EntityKind::Player) entHit = nullptr;
                    // 攻击冷却 0.5 秒（原版）；打的是玩家自己就当没打中
                    if (entHit && entHit->kind != EntityKind::Player &&
                        nowSeconds - lastAttack > 0.5) {
                        lastAttack = nowSeconds;
                        entHit->hurt(entHit->kind == EntityKind::EndCrystal ? 10.0f : 4.0f);
                        mobs::knockback(*entHit, player.cam.pos, 0.35f);
                    } else if (!entHit && hit.hit) {
                        uint8_t t = world->getBlock(hit.x, hit.y, hit.z);
                        // 水与岩浆不可挖（原版流体不可破坏）
                        if (t != B_AIR && t != B_WATER && t != B_LAVA) {
                            // 先处理传送门破碎，再真正挖掉（否则门方块已被空气替换）
                            portal::onBlockRemoved(*world, hit.x, hit.y, hit.z, t);
                            world->setBlock(hit.x, hit.y, hit.z, B_AIR);
                        }
                    }
                }
                if (in.mouse[1] && !in_prevR) {
                    uint16_t held = renderer.heldMiscItem();
                    if (held == I_FLINT_AND_STEEL) {
                        // 打火石：先试着点燃下界门，点不着就在点击面的空位放火。
                        int tx = hit.hit ? hit.px : (int)std::floor(player.cam.pos.x);
                        int ty = hit.hit ? hit.py : ((int)std::floor(player.cam.pos.y) - 1);
                        int tz = hit.hit ? hit.pz : (int)std::floor(player.cam.pos.z);
                        if (!portal::tryLightNetherPortal(*world, tx, ty, tz) && hit.hit) {
                            if (world->getBlock(tx, ty, tz) == B_AIR)
                                world->setBlock(tx, ty, tz, B_FIRE);
                        }
                    } else if (held == I_EYE_OF_ENDER && hit.hit) {
                        // 末影之眼：用在末地传送门框架上（空框架才吃眼）。
                        uint8_t bt = world->getBlock(hit.x, hit.y, hit.z);
                        if (blockIsPortalFrame(bt))
                            portal::tryPlaceEyeOfEnder(*world, hit.x, hit.y, hit.z);
                    } else if (hit.hit) {
                        int px = hit.px, py = hit.py, pz = hit.pz;
                        uint8_t b = renderer.selectedBlock();
                        // 末地传送门框架：按玩家水平朝向取反决定 facing（原版一致）
                        if (blockIsPortalFrame(b))
                            b = portal::frameIdForPlacement(player.cam.yaw);
                        // 火把按点击面选形态：顶面=地面火把；侧面=墙上火把，
                        // 头朝面法线方向；底面不放置（原版火把不能朝下挂）
                        if (b == B_TORCH && hit.hit) {
                            int nx = px - hit.x, ny = py - hit.y, nz = pz - hit.z;
                            if (ny == 1)      b = B_TORCH;
                            else if (ny == -1) b = B_AIR;
                            else               b = wallTorchId(nx, nz);
                        }
                        float feet = player.cam.pos.y - player.eyeHeight;
                        bool inside = !(px + 1 <= player.cam.pos.x - player.halfWidth ||
                                        px >= player.cam.pos.x + player.halfWidth ||
                                        py + 1 <= feet || py >= feet + player.height ||
                                        pz + 1 <= player.cam.pos.z - player.halfWidth ||
                                        pz >= player.cam.pos.z + player.halfWidth);
                        if (!inside && b != B_AIR) world->setBlock(px, py, pz, b);
                    }
                }
                in_prevL = in.mouse[0];
                in_prevR = in.mouse[1];
            }

            renderer.gpuSync(ctx);
            world->update(player.cam.pos.x, player.cam.pos.z, renderDist);
            renderer.render(ctx, makeViewCam(), player, in, dt, (float)renderDist, !a.noUI);
        } else {
            // 菜单界面
            if (escEdge) {
                switch (gs) {
                    case GS::SaveSelect: gs = GS::MainMenu; break;
                    case GS::NewWorld: gs = GS::SaveSelect; break;
                    case GS::Options: gs = optionsReturnTo == Menuscreen::Pause ? GS::Pause : GS::MainMenu; break;
                    case GS::Video: gs = GS::Options; break;
                    case GS::Pause: win.setCapture(true); platform::showCursor(false); gs = GS::Play; break;
                    case GS::MainMenu: default: break;
                }
            }

            // 种子输入：边沿触发，一次按键输入一个字符（只有 Windows 菜单用得到）
            if (gs == GS::NewWorld) {
                for (int k : {'0','1','2','3','4','5','6','7','8','9','A','B','C','D','E','F'})
                    if (in.pressed[k]) seedText += (char)k;
                if (in.pressed[KEY_SPACE]) seedText += ' ';
                if (in.pressed['-']) seedText += '-';
                if (in.pressed[KEY_BACKSPACE] && !seedText.empty()) seedText.pop_back();
            }

            float cx, cy; win.cursorPos(cx, cy);
            MenuData md;
            md.saves = saves;
            md.seedText = seedText;
            md.vsync = ctx.vsync;
            md.renderDist = renderDist;
            md.renderDistPtr = &renderDist;
            md.texSharp = texSharp;
            md.texSharpPtr = &texSharp;
            md.titleText = "新建世界";
            for (const GpuInfo& g : ctx.gpus) md.gpuNames.push_back(g.name);
            md.gpuIndex = gpuSel;
            md.gpuActive = ctx.activeGpuIndex;
            int clicked = menu.renderMenu(ctx, screenFromGS(gs), md, cx, cy, in.mouse[0]);

            switch (clicked) {
                case MENU_SINGLEPLAYER: saves = listSaves(savesDir()); gs = GS::SaveSelect; break;
                case MENU_QUIT: goto shutdown_all;
                case MENU_OPTIONS:
                    optionsReturnTo = (gs == GS::Pause) ? Menuscreen::Pause : Menuscreen::MainMenu;
                    gs = GS::Options; break;
                case MENU_NEWWORLD: seedText.clear(); gs = GS::NewWorld; break;
                case MENU_SAVEANDTITLE:
                    saveWorld(*world, player, worldName, savesDir());
                    world->stopWorkers();
                    world.reset();
                    gs = GS::MainMenu; win.setCapture(false); platform::showCursor(true);
                    break;
                case MENU_CREATE: {
                    uint32_t seed = seedFromText();
                    std::string name = newWorldName();
                    enterWorld(seed, name, std::string());
                    settle();
                    saveWorld(*world, player, name, savesDir()); // 写入存档条目
                    break;
                }
                case MENU_CANCEL: gs = GS::SaveSelect; break;
                case MENU_VIDEO: gs = GS::Video; break;
                case MENU_BACK:
                    if (gs == GS::SaveSelect) gs = GS::MainMenu;
                    else if (gs == GS::Options) gs = optionsReturnTo == Menuscreen::Pause ? GS::Pause : GS::MainMenu;
                    else if (gs == GS::Video) gs = GS::Options;
                    break;
                case MENU_VSYNC:
                    ctx.vsync = !ctx.vsync;
                    ctx.recreateSwapchain(cw, ch);
                    saveOptions(Options{ctx.vsync, renderDist, gpuSel, texSharp});
                    break;
                case MENU_RENDERDIST:
                    // 滑块已把新值写入 renderDist，这里只需保存。
                    saveOptions(Options{ctx.vsync, renderDist, gpuSel, texSharp});
                    break;
                case MENU_TEXSHARP:
                    // 滑块已把新值写入 texSharp；立即生效并保存。
                    renderer.setTexSharp((float)texSharp);
                    saveOptions(Options{ctx.vsync, renderDist, gpuSel, texSharp});
                    break;
                case MENU_GPU:
                    // 在"自动 → 设备0 → 设备1 → … → 自动"间循环；切换设备
                    // 要重建整个 Vulkan 上下文，这里只保存，重启后生效。
                    gpuSel = (gpuSel + 1 > (int)ctx.gpus.size() - 1) ? -1 : gpuSel + 1;
                    saveOptions(Options{ctx.vsync, renderDist, gpuSel, texSharp});
                    break;
                default:
                    // 存档列表按钮。
                    if (clicked >= MENU_SAVE_FIRST && clicked < MENU_SAVE_FIRST + (int)saves.size() && gs == GS::SaveSelect) {
                        int i = clicked - MENU_SAVE_FIRST;
                        enterWorld(saves[i].seed, saves[i].name, saves[i].name);
                        settle();
                    }
                    break;
            }
        }

        if (frame % 10 == 0) {
            // 标题栏显示模式与 FPS（X11 后端用 UTF-8 字符串，Win32 走宽字符）
            int ifps = (int)(renderer.fps() + 0.5f);
            char buf[128];
            snprintf(buf, sizeof(buf), "Opencraft - %s - FPS: %d",
                     gs == GS::Play ? "Game" : "Menu", ifps);
            win.setTitle(buf);
        }
        win.endFrame();
        fflush(stderr);
        if (a.frames > 0 && ++frame >= a.frames) break;
    }

shutdown_all:
    win.setCapture(false);
    if (world) {
        world->stopWorkers();
        // 原版关服会 saveAllChunks。直接关窗口时保住没手动保存过的改动，
        // 否则只留在内存/增量文件里，下次读档看不到。
        if (!worldName.empty()) saveWorld(*world, player, worldName, savesDir());
    }
    menu.shutdown(ctx);
    renderer.shutdown(ctx);
    ctx.shutdown();
    win.shutdown();
    return 0;
}
