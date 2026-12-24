# Opencraft

Opencraft 是一个用 C++20 写的类 Minecraft 体素沙盒游戏，自带手写 Vulkan 渲染器和多线程
区块生成/网格化。基础内容参考早期 Minecraft：草方块与矿石、橡树、海洋。下界与末地两个
维度按 Minecraft Java 版 26.2 的**原版机制**实现（密度函数、黑曜石柱、返回传送门、外岛、
紫颂植株等）；主世界地形仍是简易实现，后续计划翻新。

项目现状、文件职责与开发约定见 `PROJECT_STATE.md` 与 `AGENTS.md`。

## 编译

依赖：Vulkan SDK、CMake ≥ 3.20、Ninja、MinGW GCC 12+ 或 MSVC。

volk 已经自带在 `third_party/volk/`，**不依赖 SDK 里那份**（SDK 里是 `Include/Volk`，
大小写和不同装法都不一致，CI 上会找不到 `volk.h`）。所以仓库只从 SDK 取
`Include/vulkan`、`Include/vk_video` 和 `Bin/glslc.exe`。

```sh
cmake -G Ninja -S . -B build
cmake --build build
```

产物是 `build/opencraft.exe`；构建时会把 `assets/`、`shaders/*.spv`、`version.txt`
复制到它旁边。

> `assets/` 里的贴图从 Minecraft 官方 jar 提取，按 Mojang EULA 不随仓库分发。
> 提取器已内置在主程序：首次启动缺资源时会弹出“缺少资源”提示；
> 也可运行 `build/opencraft.exe --extract-assets [jar路径]`（不给 jar 就自动扫描 `.minecraft`）。

## Linux

Linux 版用 X11 + Vulkan（Xlib surface），Vulkan 不可用时可回退 OpenGL 3.3；
和 Windows 版共用同一份渲染/世界/生物/菜单代码：

```sh
sudo apt install cmake ninja-build libx11-dev libvulkan-dev libgl1-mesa-dev glslang-tools
cmake -G Ninja -S . -B build-linux -DOPENCRAFT_AUTO_PACKAGE=OFF
cmake --build build-linux
./build-linux/opencraft --extract-assets   # 从 jar 提取贴图；也可首次启动时按提示提取
./build-linux/opencraft --seed 12345 --render-dist 8
```

几点说明：

* 菜单不再依赖 GDI：在 CPU 画布上绘制。提取过原版资源时优先使用原版位图字体
  （`assets/font/vanilla/` 的 ascii/nonlatin/accented 贴图与 `default.json`）；
  没提取或原版缺字（例如中文，现代原版 jar 已不带中文字形）时回退到随包的开源
  像素字体（缝合像素 12px，OFL-1.1，`assets/font/`、`tools/bake_font.py`）。
  Windows/Linux 的菜单截图逐字节相同。`Esc` 在 Windows/Linux 都打开暂停菜单。
* 资源缺失兜底：主界面泥土背景或 GUI 贴图缺失时，首次启动会先弹提示让用户选择
  Minecraft jar 提取原版资源；取消、跳过或没有 jar 时使用原版黑紫棋盘格缺失纹理
  （missingno）继续运行，不会再因为缺 `gui/button.png` 直接退出。
* 渲染后端默认 Vulkan 优先；Vulkan 初始化失败才回退 OpenGL，完整档是 3.3，
  老设备自动退到 2.1，最后才试 ANGLE / GLES2。可用 `--renderer vulkan|opengl|angle|auto`
  与 `--gl-legacy` 显式指定（诊断用）；`OPENCRAFT_ANGLE_SWIFTSHADER=1` 强制软件渲染。
  ANGLE 运行库与许可证随包放在 `third_party/angle/`；Win7/8/8.1 会自动改用
  `angle-win7/` 里的 2023-02-12 旧版 ANGLE（新版 ANGLE 静态依赖 Win8 才有的
  `api-ms-win-core-synch-l1-2-0.dll`，在 Win7 上加载失败）。
  诊断可用 `OPENCRAFT_ANGLE_WIN7=1` 强制加载旧版。
* 着色器编译器优先 `glslc`（Vulkan SDK 自带），没有就退回 `glslangValidator`。
* 无头环境（CI / 服务器）可以用 `xvfb-run`；没有显卡时 Mesa 的 lavapipe
  （`mesa-vulkan-drivers`）也能跑，只是慢。
* 交叉编译 Windows 版（Linux 上编 exe）：

```sh
sudo apt install mingw-w64
cmake -G Ninja -S . -B build-mingw -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/mingw-w64.cmake
cmake --build build-mingw     # 产物 build-mingw/opencraft.exe
```

反过来在 Windows 上编 Linux 版需要额外的 Linux 交叉工具链（或走 WSL），
仓库里只提供了上面那份 mingw 工具链文件。

## 打包自解压安装包

用官方 7-Zip SFX 模块打包，需要仓库根目录有 `7-Zip\`（含 `7z.exe` 和 `7z.sfx`，
本地产物、不入库）。默认每次 `cmake --build build` 之后自动生成
`releases/Opencraft-Installer.exe`；没有 `7-Zip\` 时只警告并跳过，不影响构建。
不想要自动打包就关掉：

```sh
cmake -S . -B build -DOPENCRAFT_AUTO_PACKAGE=OFF
```

按需/手动打包：

```sh
cmake --build build --target package_7z    # releases/Opencraft-Installer.exe
powershell -File tools\pack_7z.ps1         # 也可以直接跑脚本，参数见脚本头部
```

## 自动发布（GitHub Actions）

推一个 `ci` 开头的 tag 就会在 GitHub 上自动构建并发布：

```sh
git tag ci0.4.0-snapshot-3
git push origin ci0.4.0-snapshot-3
```

workflow 在 `.github/workflows/release.yml`：在 `windows-latest` 上用 MSVC + Ninja +
Vulkan SDK 构建，跑 `package_7z` 打包，然后把 `releases/Opencraft-Installer.exe`
作为 Release 附件上传（安装包是自解压程序，里面已经含 exe、shaders、version.txt，
资源提取功能已内置在主程序里，所以发布只需要这一个文件）。也可以在 Actions 页面手动触发，
手动触发只构建验证、不发布。

Release 正文由 workflow 拼出来：第一行是固定的「此版本为CI自动发布」，接着写最近一次
提交的标题，后面再接 GitHub 自动生成的 Full Changelog（`generate_release_notes` 会把
自定义正文前置到自动生成的 notes 前面）。同一个 ref 有并发保护（`concurrency`），
一次推送同时动 main 和 tag 时只会保留最新一个 run，不会两个 run 抢着发布。

`assets/` 不入库，CI 上不存在，所以代码里避开它：CMakeLists 在 `assets/` 缺失时跳过
复制，构建和打包都照常成功。安装包本来也不含贴图，因此**玩家拿到安装包后首次运行
`opencraft.exe` 会看到“缺少资源”提示，按提示选择自己的 Minecraft jar 即可提取**；
取消提取或没有原版 jar 时程序仍可运行，缺失贴图按原版规则显示为黑紫棋盘格缺失纹理，
字体回退到随包的开源像素字体。这是遵守 Mojang EULA 的预期流程，不是 bug。

## 运行

```sh
build/opencraft.exe
```

## 版本号

`version.txt` 的 `[current]` 行是版本名（可手动改），编译时自动追加编译时间戳，
完整版本号形如 `0.4.0-snapshot-1-20260214-153012`，显示在主菜单右下角；
用 `opencraft.exe --version` 也可以直接打印。

## 操作

| 按键 | 说明 |
|------|------|
| W / A / S / D | 移动 |
| 鼠标 | 视角 |
| 空格 | 跳跃（飞行时上升）；双击切换飞行 |
| Shift | 飞行时下降 |
| E | 打开/关闭物品栏 |
| 左键 / 右键 | 挖掘 / 放置方块 |
| 1..9 / 滚轮 | 切换快捷栏 |
| T | 时间快进 |
| Esc | 暂停菜单；菜单中返回上一级 |

## 目录

- `src/` 源码：世界与区块、地形生成（`nethergen.cpp` / `endgen.cpp` / 原版噪声 `mcnoise.cpp`）、
  网格化、Vulkan 渲染、菜单、存档
- `shaders/` GLSL 着色器，构建时由 glslc 编译
- `tools/` 资源提取工具、自解压安装包脚本、开发自检工具（`endprobe`、`portalselftest`）
- `docs/` 项目说明；`PROJECT_STATE.md` 项目现状与文件职责

## 法律声明

- 本项目与 Mojang Studios、Microsoft均无官方隶属或认可关系。
- “Minecraft”及相关资产归其权利人所有。
- 本仓库不授予任何 Minecraft 或材质包的再分发权。
- 仓库不包含Minecraft原始 Java 二进制、专有资源或品牌资产。
- 使用者必须自行拥有合法的 Minecraft 资源来源并遵守相关许可和服务条款。
- 本软件官方渠道不付费。
- 本软件不构成对 Minecraft 的“实质性替代”
