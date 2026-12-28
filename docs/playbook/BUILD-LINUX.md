# Linux x64 构建

构建基线为 Ubuntu 24.04、Clang 18 与系统 libstdc++ 13；目标 glibc ≥ 2.38。
OGPlay 与 prebuilt 使用同一基线，不随包携带 libstdc++。桌面启动器使用 GTK3 与 WebKitGTK 4.1。
guest WebView 也依赖 GTK3 与 WebKitGTK 4.1，关闭启动器构建时仍须安装。
仅桌面启动器需要 libayatana-appindicator3-dev。运行时桌面须提供 StatusNotifier 托盘宿主
（如 Ubuntu 的 AppIndicator 扩展）才能关闭驻留；没有宿主时关闭即退出。

SDL3 从 third_party/SDL 源码构建。以下开发包覆盖 X11、Wayland/libdecor、PipeWire/ALSA、
D-Bus 与 udev；不要求同时安装 PulseAudio 开发包：

```bash
sudo apt-get install -y clang-18 libstdc++-13-dev cmake ninja-build pkg-config \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev \
  libxkbcommon-dev libxkbcommon-x11-dev libwayland-dev wayland-protocols libdecor-0-dev \
  libpipewire-0.3-dev libasound2-dev libdbus-1-dev libudev-dev \
  libgtk-3-dev libwebkit2gtk-4.1-dev libayatana-appindicator3-dev
```

先初始化仓库子模块（包括五个 prebuilt 和 webview）。GUI 默认开启，须有 Linux 版 Web UI 制品。
首次生成使用 Node 24 和 npm，配置时加 `-DOGPLAY_BUILD_WEBUI=ON`，后续使用现有制品可改回 OFF。
只构建 CLI 且无需启动器时可指定 `-DOGPLAY_BUILD_GUI=OFF`。

```bash
git submodule update --init --recursive
CC=clang-18 CXX=clang++-18 cmake --preset release -DOGPLAY_BUILD_GUI=ON -DOGPLAY_BUILD_WEBUI=ON
cmake --build --preset release --target ogplay ogplay-cli --parallel 2
CC=clang-18 CXX=clang++-18 cmake --preset dev -DOGPLAY_BUILD_GUI=ON
cmake --build --preset dev --target ogplay_tests ogplay_app_tests ogplay_desktop_integration_tests --parallel 2
```

测试过滤与验证范围遵守 [AGENTS.md](../../AGENTS.md)。`ci` 使用相同工具链，
预设启用 RelWithDebInfo 与 warnings-as-errors。需要显示服务；托盘回归 `frontend.gui_linux_tray` 使用 dbus-run-session 隔离桌面总线。无显示时安装 xvfb，
用 `xvfb-run -a <定向测试命令>`。HAL 音频与窗口测试自行选择 dummy 驱动，
不要全局设置 SDL_AUDIODRIVER，以免阻止测试通过 SDL hint 选择驱动。

RuntimePackaging 将 FFmpeg、ANGLE EGL/GLESv2、libvulkan.so.1、SwiftShader 库与 ICD JSON
复制到构建目标旁，ELF 通过 `$ORIGIN` 查找，无需 LD_LIBRARY_PATH。
ANGLE 沿用 Linux Vulkan hardware → Vulkan SwiftShader 候选顺序：硬件路径由随包 loader
按系统 ICD 搜索规则发现 GPU；软件候选初始化期间临时把 VK_DRIVER_FILES 与
VK_ICD_FILENAMES 指向可执行文件旁的 SwiftShader JSON，结束后恢复环境。
无需用全局 ICD 覆盖屏蔽系统驱动，SwiftShader 作为显式软件候选可达。

## Ubuntu 24.04 amd64 桌面安装包

在仓库根目录操作。打包机另装 `dpkg-dev desktop-file-utils python3-pil`。普通用户运行
[打包脚本](../../tools/package_linux.sh)，无需 sudo。系统运行库依赖由 dpkg-shlibdeps 扫描宿主程序和私有库，
另声明启动器动态加载的系统 EGL。不要把 guest ARM 库当作宿主依赖。

```bash
tools/package_linux.sh
# 已有最新 Release GUI、CLI 和 Web UI 制品时可跳过构建
tools/package_linux.sh --skip-build
```

CPack DEB 生成 `out/releases/ogplay_<构建版本>-<修订号>_amd64.deb` 和同名 `.sha256`。
构建版本来自 `version.properties` 与 git 标签，测试版形如 `0.7.0-dev.57+b5b82aa5f`（见 `cmake/BuildVersion.cmake`），DEB 中写作 `0.7.0~dev…`，使正式版能升级它，打包机须有完整仓库和标签。同一版本重发须递增修订号，例如 `OGPLAY_DEB_REVISION=2 tools/package_linux.sh`。
打包脚本校验 Web UI 清单、主要 Android 运行文件哈希和许可路径。发布前另用
`python3 tools/validate_android_payload.py --root data/android/19` 核验 ROM 来源，不能用打包成功代替。

在有显示的 Ubuntu 上验证（示例版本请替换为实际包名）：

```bash
deb=out/releases/ogplay_0.5.0-1_amd64.deb
apt-get -s install "./$deb"
tools/test_linux_deb.sh "$deb"
```

[验证脚本](../../tools/test_linux_deb.sh) 需要允许非特权用户命名空间。它在临时根中用 dpkg 安装旧版夹具，
升级到当前包，核对文件、桌面入口、GUI 冒烟、卸载及存档保留。另在 Ubuntu 应用中心手工验证双击安装和升级，
从应用列表启动，核对 Dock 图标与固定后的分组。升级前先退出游戏和托盘启动器，不必先卸载。
应用中心不能升级时可用 `sudo apt install "./$deb"`。卸载用 `sudo apt remove ogplay`，用户库与存档保留。

### 开发机应用入口

`python3 tools/linux_desktop.py --register` 为当前用户注册 `build/release/ogplay`，无需安装 DEB。
开发入口与系统入口同名，用户级优先。切换到系统安装包前执行 `python3 tools/linux_desktop.py --unregister`，
只移除带开发标记的入口。运行 OGPlay 本身不会注册或修改桌面文件。
