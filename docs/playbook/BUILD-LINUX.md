# Linux x64 构建

构建基线为 Ubuntu 24.04、Clang 18 与系统 libstdc++ 13；目标 glibc ≥ 2.38。
OGPlay 与 prebuilt 使用同一基线，不随包携带 libstdc++。桌面启动器使用 GTK3 与 WebKitGTK 4.1。
guest WebView 也依赖 GTK3 与 WebKitGTK 4.1，关闭启动器构建时仍须安装。

SDL3 从 third_party/SDL 源码构建。以下开发包覆盖 X11、Wayland/libdecor、PipeWire/ALSA、
D-Bus 与 udev；不要求同时安装 PulseAudio 开发包：

```bash
sudo apt-get install -y clang-18 libstdc++-13-dev cmake ninja-build pkg-config \
  libx11-dev libxext-dev libxrandr-dev libxcursor-dev libxi-dev libxss-dev libxtst-dev \
  libxkbcommon-dev libxkbcommon-x11-dev libwayland-dev wayland-protocols libdecor-0-dev \
  libpipewire-0.3-dev libasound2-dev libdbus-1-dev libudev-dev libgtk-3-dev libwebkit2gtk-4.1-dev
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
预设启用 RelWithDebInfo 与 warnings-as-errors。需要显示服务；无显示时安装 xvfb，
用 `xvfb-run -a <定向测试命令>`。HAL 音频与窗口测试自行选择 dummy 驱动，
不要全局设置 SDL_AUDIODRIVER，以免阻止测试通过 SDL hint 选择驱动。

RuntimePackaging 将 FFmpeg、ANGLE EGL/GLESv2、libvulkan.so.1、SwiftShader 库与 ICD JSON
复制到构建目标旁，ELF 通过 `$ORIGIN` 查找，无需 LD_LIBRARY_PATH。
ANGLE 沿用 Linux Vulkan hardware → Vulkan SwiftShader 候选顺序：硬件路径由随包 loader
按系统 ICD 搜索规则发现 GPU；软件候选初始化期间临时把 VK_DRIVER_FILES 与
VK_ICD_FILENAMES 指向可执行文件旁的 SwiftShader JSON，结束后恢复环境。
无需用全局 ICD 覆盖屏蔽系统驱动，SwiftShader 作为显式软件候选可达。
