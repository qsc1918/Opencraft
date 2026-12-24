Opencraft 一键安装包说明

1. 双击运行本程序，文件会解压到旁边的 Opencraft\ 目录。
2. 首次使用运行 Opencraft\opencraft.exe 即可。程序会检测主界面背景（泥土图）和
   GUI 贴图等基础资源；缺失时会弹出“缺少资源”提示，点击“读取原版资源”，在文件
   对话框中选择你自己的 Minecraft jar 文件（通常在
   .minecraft\versions\<版本>\<版本>.jar，旧版是 .minecraft\bin\minecraft.jar，
   也可以把 jar 改名为 minecraft.jar 放到 Opencraft\ 目录旁）。程序内置的提取器
   会把方块/物品/实体贴图、界面贴图和原版字体提取到 Opencraft\assets\。
   也可以在命令行直接执行：
     opencraft.exe --extract-assets [jar路径]
   （不给 jar 路径时会自动扫描常见 .minecraft\versions 目录）。
3. 如果取消提取、没有原版资源可供提取，程序仍会继续启动：缺失贴图按原版规则显示
   为黑紫棋盘格缺失纹理（missingno），字体回退到随包附带的开源像素字体。

重要（法律说明）：
本安装包不包含、也不分发任何 Minecraft 资源文件（贴图/音效等）。所有游戏资源
均由玩家自行从自己拥有的 Minecraft 客户端中提取，仅供本地运行本程序使用。
Minecraft 是 Mojang Studios 的商标，本程序与之无隶属关系。

附带的命令行参数：
  opencraft.exe --help          查看全部参数
  opencraft.exe --version       打印版本号（版本名-编译时间戳）
  opencraft.exe --extract-assets [jar]  从 Minecraft jar 提取原版资源后退出
  opencraft.exe --frames 600    运行 600 帧后退出（基准测试）
  opencraft.exe --screenshot a.png --drive  自动行走并截图