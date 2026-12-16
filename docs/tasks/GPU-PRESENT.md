# 任务：补齐 Linux x64 桌面端功能

目标：让 Linux x64 补上相对 Windows/macOS 落下的功能：启动器 GUI、GPU 直接呈现、guest WebView 与 JIT 读表直读，并恢复 HEAD 的构建和回归。
依赖：[BUILD-LINUX](../playbook/BUILD-LINUX.md)、[frontend/gui](../../src/frontend/gui/MODULE.md)、[hal/linux](../../src/hal/linux/MODULE.md)、
[gles](../../src/gles/MODULE.md)、[guest/webview](../../src/guest/webview/MODULE.md)、[GPU-PRESENT](GPU-PRESENT.md)。五个 prebuilt 均已带 linux-x64，不需要重编 SDK。
范围：Ubuntu 24.04 基线（Clang 18、系统 libstdc++ 13、glibc ≥ 2.38），X11 与 Wayland。
不含：版本发布、打包脚本与安装包、arm64、更低 glibc、系统托盘、应用内自动更新。

## 现状（2026-12-15，macOS 上静态核对，未在 Linux 编译）

- 第一阶段 `923a75db4`（12-05）：CLI 与单元测试可构建，HAL/ANGLE/SwiftShader/Conscrypt 定向通过，Temple Run Oz 在 Wayland
  呈现 600 帧。
- 此后有 49 个提交未在 Linux 编译过，含宿主 ICU51、宿主 zlib、HAL 按宿主拆分、GPU 呈现、内存映射与 x64 精确故障补丁。
- 已确认的缺口：

| 项 | 位置 | 现状 | 步骤 |
| --- | --- | --- | --- |
| CI | `.github/workflows/ci.yml` | 子模块清单缺必需的 `icu-prebuilt`，配置必失败 | L1 |
| 安装规则 | `cmake/RuntimePackaging.cmake` | 漏装 ANGLE `bin/` 的 SwiftShader 库与 ICD JSON；运行时在可执行文件旁查找 | L1 |
| JIT 读表 | `src/cpu/dynarmic.cpp`、`cmake/DynarmicPatches.cmake` | R/RX 页直读只对 ARM64 与 Windows x64 开启，Linux x64 走较慢的回调 | L2 |
| 启动器 GUI | `CMakeLists.txt` 的 `OGPLAY_BUILD_GUI`、`cmake/WebUi.cmake` | 非 Windows/macOS 直接 FATAL；无 Linux `WebViewHost` | L3 |
| GPU 直接呈现 | `sdl_window_input.cpp`、`egl_lifecycle.cpp` | Linux 返回 none，每帧读回 CPU 再上屏 | L4 |
| guest WebView | `src/hal/web_content.cpp` | 空实现，回退 `NoWebEngine` | L5 |

## 实施环境

全部步骤都在 VMware 虚拟机（Ubuntu 24.04）内实施和验收，没有 Linux 物理机（2026-12-15 确认），不为任何步骤设物理机前提。

- 第一阶段虚拟机的系统 Vulkan 是 llvmpipe（软件渲染）。开工时用 `vulkaninfo --summary` 记录实际设备。
- GPU 直接呈现同样可以在虚拟机开发：固定 SDK 的 ANGLE、Vulkan loader 与 SwiftShader 都含 xcb 和 Wayland surface 支持，
  窗口 surface、swap、代际退役与画面正确性都能实测。
- 性能只做同一虚拟机、同一 HEAD 的前后配对比较，不作为物理显卡的性能数据。物理 GPU 统一记为“未验”，不阻塞任务完成。

## 已确认的决定（2026-12-15）

新增系统依赖 WebKitGTK，固定 `webkit2gtk-4.1` + GTK3，为必需依赖，缺失即在配置期失败，不回退到 4.0 或 6.0。
L3 启动器经现有 `third_party/webview` 使用，L5 复用。选 GTK3 是因为它有 `GtkOffscreenWindow`，GTK4 已移除。

## 另一台电脑的准备

1. 拉取本仓库并 `git submodule update --init --recursive`，按 BUILD-LINUX 安装依赖；GUI 另需
   `libgtk-3-dev libwebkit2gtk-4.1-dev` 与 Node 24。
2. 从 Mac 复制 `data/android/19/framework/`（`bootdex.jar`、`framework-res.apk`）：该目录被 gitignore，拉代码得不到。
   同时使用与之配套的 `data/android/19/manifest.json`。
3. 准备 2～3 个画面较轻的测试 APK。虚拟机尽量多分 CPU 核心与内存，安装 `mesa-vulkan-drivers` 与 `vulkan-tools`；
   确认登录界面可分别选择 X11 与 Wayland 会话。

## 步骤（依次进行，L4、L5 各分两次会话，其余各一次）

### L1 恢复 HEAD 构建与基线
- 构建 release CLI 与 dev `ogplay_tests`/`ogplay_app_tests`，只修编译与可移植性问题；release 开启 warnings-as-errors。
- 定向测试：HAL、宿主 ICU、libz/Java ZIP、Conscrypt、内存映射、x64 精确数据故障与 SIGSEGV 投递、ANGLE/SwiftShader。
- 用同一 HEAD 的 macOS 结果对照 KNOWN-ISSUES 中“Field runtime marker annotations”断言失败，判定是否 Linux 特有。
- CI 子模块清单补 `icu-prebuilt`；安装规则把 SwiftShader 库与 ICD JSON 装到可执行文件旁。
- 判据：两个目标构建通过；Demo（sweetshop）与一个真实 APK 各呈现 600 帧、退出 0；`cmake --install` 到临时目录后，
  显式选择 SwiftShader 能启动 Demo。

### L2 Linux x64 读表直读
- 把 `DynarmicPatches.cmake` 与 `dynarmic.cpp` 中 Windows x64 的独立读表条件扩到 Linux x64；缓存统计扩展不动。
- 判据：`tests/cpu/dynarmic_tests.cpp` 的读表/权限用例与 L1 的精确故障用例通过；`tools/perf_bench.py` 选 CPU 受限场景前后交替各跑
  至少 4 次，配对差值不回退。
- 同步 `src/cpu/MODULE.md`。

### L3 启动器 GUI
- 新增 `src/hal/linux/webview_host.cpp` 与 `webview_backend.cpp`，实现 `WebViewHost` 全部接口，行为以 macOS/Windows 宿主为准：
  本地入口与回环窗口的导航白名单、`rpc` 只绑主窗口、按键设置令牌经文档脚本注入、100 ms 轮询、冒烟截图、
  `GtkFileChooserNative` 选择器、打开目录、最小化。
- `user_data_directory` 指向库根，便携模式随之生效。
- 启动器按登录会话单例，再次打开恢复已有窗口；无托盘，关闭主窗口即退出启动器，不结束游戏。
- CMake：放开 GUI 门槛；当前 `add_executable(ogplay …)` 的非 Windows 分支是 macOS bundle，需单列 Linux；
  `cmake/WebUi.cmake` 只用 `third_party/webview` 的头文件，Linux 分支需自行用 pkg-config 查找并链接 `webkit2gtk-4.1` 与 `gtk+-3.0`；
  `ogplay` 同样调用 `ogplay_stage_angle_runtime`/`ogplay_stage_ffmpeg_runtime`。
- `gui_dashboard_window_tests.cpp` 扩到 Linux；CI 加 WebKitGTK 开发包、`third_party/webview` 与 Node。
- 先验证的风险：
  - 页面从 `file://` 加载 ES module 可能被 WebKitGTK 拦截；被拦时改用只读自定义 scheme，不放宽到任意文件访问。
  - 进程全局符号表里已有 ANGLE 的 `egl*`，随包 `libvulkan.so.1` 与系统库同名；用 `LD_DEBUG=bindings,libs` 确认 GTK/WebKit 绑定系统 EGL。
  - 虚拟显卡下 WebKitGTK 白屏或闪烁：先用 `WEBKIT_DISABLE_DMABUF_RENDERER=1` 对照，区分虚拟机驱动问题与实现问题；
    不因虚拟机现象默认关闭硬件加速。
- 判据：`frontend.gui_smoke`、`frontend.gui_library_smoke`、`frontend.gui_dashboard_window`、GUI RPC 测试通过；
  X11 与 Wayland 各实测一次导入、启动、按键设置、退出回报。

### L4 GPU 直接呈现（X11、Wayland 各一次会话）
- 沿 [GPU-PRESENT](GPU-PRESENT.md) 已定架构接入，不新建呈现路径。
- 公共接缝：`NativeWindowPlatform`/`AngleNativePlatform` 增加 X11 与 Wayland；原生目标目前只带一个 handle、EGL display 传 nullptr，
  需要能带原生 display；`egl_lifecycle.cpp` 的 Vulkan window 模式写死 `EGL_PLATFORM_ANDROID_KHR`，改为按原生平台选择。
  异步读回 collector 必须继承同一 display 身份。
- X11：使用 SDL 窗口的 X11 display 与 window；确认 SDL renderer 释放后再交接，验证缩放、最小化、全屏与回 CPU 后重建 renderer。
- Wayland：使用 SDL 的 `wl_display` 与 `wl_egl_window`；重点验证缩放与 HiDPI、窗口隐藏时 swap 是否阻塞 guest GL 线程、跨线程提交。
- 系统 Vulkan（llvmpipe）与显式 SwiftShader 都要跑通；宿主资源出错或画面不合格时仍回 CPU 路径。
- 判据：
  - `*GPU present*` 定向测试扩到 Linux 并通过，含源帧比对、三轮 GPU→SDL→GPU 与代际退役。
  - X11 与 Wayland 各用一个真实 APK 运行 60 秒以上，完成缩放、最小化恢复、全屏与关闭，画面与 CPU 路径一致、退出 0。
  - 与 CPU 路径交替配对至少 4 次，记录 CPU 时间与实际 Present 帧率。若虚拟机内更慢，先定位开销；仍无法消除时列出数据，
    由用户决定是否默认启用。
- 同步 hal、gles、frontend/game MODULE 与 GPU-PRESENT。

### L5 guest WebView（原型、实现各一次会话）
- 原型：`GtkOffscreenWindow` + WebKitGTK 在游戏进程主线程取帧，GLib 主循环接入 `PumpWebContentEvents`/`WaitHostEvents`，确认帧率、透明、
  触摸注入，以及启动后 SDL 事件与帧节拍不受影响。
- 代理：确认 `WebKitNetworkProxySettings` 能让全部流量（含回环与 WebSocket）走 `runtime/webview` 认证代理且无直连回退；
  子资源的内存代理证书如何精确放行是最大未知项，未解决前不得以忽略全部 TLS 错误上线。
- 通过后实现 `src/hal/linux/web_content.cpp`，存储按沙盒隔离，临时沙盒用 ephemeral 上下文；复用 `android_webview_*_tests.cpp`。
- 判据：像素、输入、Bridge、SSL 与离线策略的定向测试通过；一个含网页的游戏实际显示并可点击。
  原型不成立则保留 `NoWebEngine`，把原因写入 guest/webview MODULE。

### L6 功能回归与收尾
- X11 与 Wayland 分别从 GUI 启动游戏，验证窗口缩放、全屏、HiDPI、键鼠、文本输入、音频输出与视频播放；手柄经 USB 直通，没有则记为未验。
- 2～3 个画面较轻的游戏各玩 15 分钟以上并复核存档，判断功能、稳定与退出。第一阶段的 Zenonia 0 帧超时复测一次并记录。
- 补跑账本与 KNOWN-ISSUES 中明确写着“Linux 未实跑/未验”的已有能力的定向测试（FBO 与深度纹理、压缩纹理、buffer 映射、视频）。
- 更新 BUILD-LINUX、CURRENT、KNOWN-ISSUES 与能力账本；README 的平台说明本次不改。

## 当前状态与下一步

Linux X11 和 Wayland 已接入既有 DirectPresentation。Xvfb 与 Sway 下 llvmpipe 和 SwiftShader
均通过 RGBA8888 呈现、代际退役与 SDL 回切。物理显卡未验。验证详情见
[Linux 桌面任务](LINUX-DESKTOP.md)。

## 验收边界

以 L1–L6 在虚拟机内的判据为准，X11 与 Wayland 分别取证、不互相外推。物理 GPU 兼容与性能记为未验，不因此保留本任务。
完成后按事实归属迁移结论并删除本文件。
