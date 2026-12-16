# 任务：补齐 Linux x64 桌面端功能

目标：让 Linux x64 补上相对 Windows/macOS 落下的功能：启动器 GUI、GPU 直接呈现、guest WebView 与 JIT 读表直读，并恢复 HEAD 的构建和回归。
依赖：[BUILD-LINUX](../playbook/BUILD-LINUX.md)、[frontend/gui](../../src/frontend/gui/MODULE.md)、[hal/linux](../../src/hal/linux/MODULE.md)、
[gles](../../src/gles/MODULE.md)、[guest/webview](../../src/guest/webview/MODULE.md)、[GPU-PRESENT](GPU-PRESENT.md)。五个 prebuilt 均已带 linux-x64，不需要重编 SDK。
范围：Ubuntu 24.04 基线（Clang 18、系统 libstdc++ 13、glibc ≥ 2.38），X11 与 Wayland。
Ubuntu 24.04 amd64 已补充 [DEB 打包和验证](../playbook/BUILD-LINUX.md#ubuntu-2404-amd64-桌面安装包)。不含版本发布、arm64、更低 glibc、应用内自动更新。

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
| guest WebView | `src/hal/linux/web_content.cpp` | GTK3/WebKitGTK 离屏引擎与认证代理已接入 | L5 |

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
   `libgtk-3-dev libwebkit2gtk-4.1-dev libayatana-appindicator3-dev` 与 Node 24。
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
- 启动器按登录会话单例，再次打开恢复已有窗口；托盘可用时关闭主窗口隐藏，否则退出启动器。退出启动器不结束游戏。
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

### L5 guest WebView（2026-12-16 已接入）

- 原型在 Xvfb 与无头 Sway 下验证透明离屏取帧和触摸。60 Hz 目标下启动前 1 秒各 59 帧，
  启动后 4.5 秒各 269 次 SDL 提交及 269 个测试事件，不代表物理显示帧率。
- 同一 context 先经认证代理加载本地保留页，ws:// 仅放行 WebSocket Upgrade，CONNECT 返回 200 前逐主机登记代理叶证书。
  X11 与 Wayland 各完成 WS、WSS 主动恢复各 10 轮，逐轮核对随机消息与源站连接增量。
  两轮首次加载报告内部错误，原隐藏页延迟 50 ms 后恢复。两端也均通过缺失认证触发恢复的重连。
  NetworkProcess 崩溃时允许在途失败及恢复前的 onerror，恢复后由页面重连。
- 原型覆盖源站 407 同/异 realm、跨源 omit、离线和停代理零连接、多 context、IPv6、同名异证书、
  准备失败/超时/断开及非法请求。正式代理、沙盒回归及双后端像素、输入、Bridge、SSL cancel/proceed、
  离线、跨进程存储隔离定向通过。契约见 [guest WebView](../../src/guest/webview/MODULE.md#支持边界)。
- 《孤岛余生》1.3 原 APK 与 OBB 使用持久沙盒副本。X11（Xvfb，XTest）与 Wayland（无头 Sway，原生虚拟指针及 MCP 点击）
  均从离线 xpromo 网页点击 Play Now 进入海豚开场，窗口截图确认，退出 0。未验完整游戏和物理触屏。
  本机记录位于 `.local/linux-l5-recovery/`。

### L6 功能回归与收尾
- X11 与 Wayland 分别从 GUI 启动游戏，验证窗口缩放、全屏、HiDPI、键鼠、文本输入、音频输出与视频播放；手柄经 USB 直通，没有则记为未验。
- 2～3 个画面较轻的游戏各玩 15 分钟以上并复核存档，判断功能、稳定与退出。第一阶段的 Zenonia 0 帧超时复测一次并记录。
- 补跑账本与 KNOWN-ISSUES 中明确写着“Linux 未实跑/未验”的已有能力的定向测试（FBO 与深度纹理、压缩纹理、buffer 映射、视频）。
- 更新 BUILD-LINUX、CURRENT、KNOWN-ISSUES 与能力账本；README 的平台说明本次不改。

## 当前状态与下一步

2026-12-15，基于 `56929b3d` 的 L1 Linux 侧已验证（Ubuntu 24.04、Clang 18、Wayland、llvmpipe）。
Release CLI（warnings-as-errors）及 dev 两个测试目标构建通过。HAL、ICU、libz/Java ZIP、Conscrypt、
内存映射、精确数据故障与 SIGSEGV 定向通过。ANGLE 组唯一失败的 RGB565 用例修复后单测通过；
SwiftShader 不提供该 RGB565 surface，外部图像用例通过。Sweetshop 与 Temple Run Oz 各呈现 600 帧、
退出 0。临时安装后显式选择随包 ICD，loader 确认使用 SwiftShader，Sweetshop 呈现 30 帧、退出 0。
证据在 `.local/linux-l1/`，其中 `angle.log` 为修复前结果，`rgb.log` 为修复后结果。

待对照同一 HEAD 的 macOS 注解用例。Linux threaded 仍在 `reflection_tests.cpp:760` 收到
`NoClassDefFoundError: Lunavailable/JarFile;`，预期为 `JavaLinkageError`，尚不能判定是否 Linux 特有。

L2 已接入 Linux x64 独立读表，Windows 缓存统计扩展保持原范围。读表、权限、精确故障与信号投递
14 例通过。同一读表用例的 `MemoryRead32` 回调从 5 次降至 3 次。额外发现的跨页浮点回调问题
在改动前同样复现，见 [KNOWN-ISSUES](../state/KNOWN-ISSUES.md)。

同一虚拟机的 Release 版 Sweetshop（320×180，无帧率上限，固定单个虚拟核）用 `tools/perf_bench.py`
交替测 6 对，每次预热 5 秒、采样 15 秒。平均 458.97 → 463.84 FPS，配对均差 +4.87 FPS
（95% 置信区间 −8.34 至 +18.07），均值未回退，无法确认稳定提速。证据见 `.local/linux-l2/`
的 `tests.log`、`reads-{before,after}.log` 和 `pairs.json`。

L3 已接入 Linux 启动器。Release 严格构建、安装、两项 GUI 冒烟、入口与参数检查、Dashboard 窗口、
子进程生命周期和 GUI RPC 定向通过。随包入口使用普通脚本，`file://` 可加载，无需放宽文件访问。
`LD_DEBUG=bindings,libs` 确认启动器 GStreamer 绑定系统 EGL，游戏进程使用 ANGLE。
Wayland 与 X11（Xvfb）均通过 GTK 自动化夹具，原生选择器导入 Sweetshop 副本、启动、重复打开恢复、
按键设置连接并点击完成、游戏退出后收到 `ogplay-exit` 且退出码 0。独立 X11 登录会话和手工交互未验。
证据在 `.local/linux-l3/`，包括 `wayland2.log`、`x112.log`、`final-ld/`、`entry.log` 和 `rpc-final.log`。

L3 托盘补充：GNOME Wayland 经实际 AppIndicator 菜单验证隐藏、恢复、重复启动及退出。
Sweetshop 在启动器隐藏时退出仍回报 0，托盘退出启动器后游戏能继续运行。Xvfb 隔离总线验证无宿主、
拒绝注册、宿主消失与重新注册。Xvfb 连接 GNOME 托盘时有一次 D-Bus 连接断言、未注册图标，
后续独立启动 6 次均通过，原因未确认。证据见 `.local/linux-tray/`。

L4 X11 已接入。Xvfb + Openbox 下 `*GPU present*` 定向通过，llvmpipe 和显式 SwiftShader 均验证
RGBA8888 源帧、上下方向、黑边、异步读回、缩放退役和三轮 SDL 回切。当前驱动未提供独立 RGB888/RGB565
pbuffer。分别模拟 X11 display 和窗口 surface 创建失败，Sweetshop 均经 CPU 呈现 80 帧退出 0。
Temple Run Oz 的 CPU 与 GPU 版本分别运行 69.8、73.5 秒，均完成缩放、最小化恢复、全屏切换、
确认关闭并退出 0。六组同尺寸截图的 RGB 平均绝对差为 0.147～0.541（满量程 255）。
证据在 `.local/linux-l4-x11/`，见 `tests.log`、`fallback.txt`、`before-life.txt`、`after-life.txt` 和 `compare.txt`。

2026-12-16，X11 性能复测使用同一虚拟机的 llvmpipe、Release Sweetshop、1280×720、限 60 FPS。
以 L3 制品为 CPU 基线，每版独立启动，预热 5 秒后取 20 秒进程 CPU 时间及成功 Present 数，交替 4 对。
首轮 GPU 每帧 CPU 增加 6.92%。线程采样与着色器对照定位到 llvmpipe 上的空浮层计算。
无浮层且无需 RGB565 转换时直接返回源像素，复测如下。

| 指标均值 | CPU 读回 | X11 直接呈现 |
| --- | ---: | ---: |
| 进程 CPU 时间（秒） | 17.63 | 17.40 |
| 实际 Present FPS | 59.97 | 59.95 |
| 每帧 CPU（毫秒） | 14.67 | 14.48 |

每帧 CPU 配对降幅 1.27%（95% CI 0.46%～2.09%），帧率基本持平。四次 GPU 采样期均无读回或上传。
上述结论仅适用于 Sweetshop 限帧场景。证据见同目录的 `report.txt`、`pairs.json`、`threads.log` 和 `diag.txt`。

补测 `ogplay-probe.apk` 的 3D 性能测试（workload 1），同一 Xvfb、llvmpipe、1280×720，
默认超采样与 compact HUD，不传 `--max-fps`。先直接呈现再 CPU，每版独立启动一次，每轮 1800 帧，
首轮预热，取第 2、3 轮计分。此项未做交替多次启动。

| 指标 | CPU 读回 | X11 直接呈现 |
| --- | ---: | ---: |
| 两轮 OGBench FPS | 9.78 / 9.66 | 8.07 / 8.04 |
| 宿主实际 Present FPS | 9.72 | 8.05 |
| 进程 CPU 毫秒 / Present | 258.96 | 259.15 |
| 平均占用 CPU 核数 | 2.52 | 2.09 |
| 两轮帧耗时 p95 的均值（毫秒） | 147.17 | 170.11 |

直接呈现计分期间无读回或上传，八个镜头全部更慢，实际 Present FPS 降低 17.1%。
每帧 CPU 时间接近，平均并行度下降。另测首镜头 143 次窗口交换，耗时中位数 1.94 毫秒，
p95 为 11.88 毫秒，尚不能将差距归因于 swap。证据见 `.local/linux-l4-x11/probe3d/`
的 `before.json`、`after.json`、`results.txt` 与 `swap.log`。
当前符合认证的 X11 窗口默认直接呈现。需进一步定位不限帧回退，默认策略待用户决定。

L4 Wayland 已接入 SDL 的 `wl_display` 与 `wl_egl_window`。顶层定位由合成器负责，初始竖屏适配与横竖屏切换只调整尺寸。
在隔离的 Sway headless 桌面上，2 倍缩放下 `*GPU present*` 定向通过，覆盖 GL 工作线程提交、
隐藏时失效、源帧不变和三轮 GPU → SDL 回切。llvmpipe 和显式 SwiftShader 均能直接呈现。
模拟创建 display 和窗口 surface 失败均可回到 CPU。

Temple Run Oz 直接呈现运行 64.8 秒，缩放、移入暂存区隐藏 4 秒再恢复、全屏切换、2 倍缩放及退出均成功。
1215 次 swap 最长 43.2 毫秒，隐藏期间未见长阻塞。用同一 Release 强制 headless 回退复核，
四组对应窗口区域的 RGB 平均绝对差为 0.29～0.71（满量程 255）。两次均由 SIGINT 正常退出 0。
Sway 暂存区验证的是隐藏恢复，未覆盖 GNOME 最小化按钮、关窗确认或物理显卡。

按用户要求，Wayland Probe 3D 只取一轮（workload 1，1280×720，默认超采样和 HUD，不限帧）。
先前一次测试合成器在中途关闭，未计入。完整一轮 1800 帧耗时 230.868 秒，应用内 7.80 FPS，
宿主稳定采样 7.83 FPS，采样期无读回或上传。该轮标记 warmup，未作正式计分或 Probe 多轮对比。
证据见 `.local/linux-l4-wayland/` 的 `tests.log`、`probe.json`、`gpu-life.log`、`cpu-life.log` 和 `fallback.log`。

另用不限帧 Sweetshop 在同一 Sway、llvmpipe 上交替启动 4 对，预热 2 秒、采样 5 秒。
CPU 读回与直接呈现的进程 CPU 时间均值分别为 12.51、11.64 秒，实际 Present 为 160.66、171.81 FPS，
每帧 CPU 为 15.44、13.46 毫秒。短时样本只说明该场景，不能推断 Probe 的加速比。
详见同目录 `pairs.json`。符合认证的 Wayland 窗口默认启用直接呈现。

## 验收边界

以 L1–L6 在虚拟机内的判据为准，X11 与 Wayland 分别取证、不互相外推。物理 GPU 兼容与性能记为未验，不因此保留本任务。
完成后按事实归属迁移结论并删除本文件。
