# 任务：iOS 宿主（TrollStore/越狱）

目标：一个 `OGPlay-v<versionName>-ios-arm64.ipa`，在 TrollStore 或越狱真机上从 webui 启动器导入并运行原 APK，
Dynarmic JIT 正常工作。
依赖：[ios 工程](../../ios/MODULE.md)、[hal](../../src/hal/MODULE.md)、[cpu](../../src/cpu/MODULE.md)、
[memory](../../src/memory/MODULE.md)、[frontend/android](../../src/frontend/android/MODULE.md)（启动器与游戏入口的对照实现）、
`third_party/angle-prebuilt/ios-arm64`（已有，仅链接验证）。
范围：支持范围与单进程模型见 `ios/MODULE.md`。不含模拟器、App Store/普通侧载、外部调试器 JIT（含 iOS 26 TXM）、
`.deb`、MCP/Dashboard/按键编辑器、平板布局。

## 当前状态与下一步

已完成准备：Xcode 工程去掉 Scene/storyboard 模板，目标设置收进 `ios/Config/OGPlay.xcconfig`，手写 Info.plist、
图标、entitlements 与 `ios/scripts/package_ipa.sh`。无签名 Release 构建通过（arm64、minos 14.0、版本取自
`version.properties`）。ldid 打包产出 IPA，主程序签名标识为 bundle id 且含全部 entitlements；真机安装未验。

下一步：在开发机上完成“开发机准备”，然后做 P0。

### 开发机准备

1. Xcode 安装 iOS 平台组件（Settings → Components）；`brew install ldid cmake ninja`。
2. 真机：iOS 14.0–17.0 装 TrollStore，或已越狱并装 TrollStore/AppSync Unified；记下机型、系统、内存。
3. 用 `ios/scripts/package_ipa.sh` 打出 IPA，并经 TrollStore 安装到真机，能启动到黑屏且不闪退；再用 Xcode 自动签名装一次，确认 IDE 调试链路可用。

### 已知的移植风险点

- `CMakeLists.txt`/`cmake/ThirdParty.cmake` 有十余处 `if(APPLE)` 默认按 macOS 处理（AppKit、IOSurface、
  macOS 预编译目录、WebViewHost、打包）。iOS 也会命中 `APPLE`，需要逐处改为区分 macOS 和 iOS。
- 预编译库缺 `ios-arm64`：Skia、OpenSSL、FFmpeg、ICU51（各自 `third_party/*-prebuilt/tools`）。SDL3、zlib、7-Zip、
  Dynarmic、sqlite 从源码构建。7-Zip 在 iOS 上静态链接，不用动态库。
- oaknut 的 `CodeBlock` 在 iOS 上的做法是：先映射成 RX，每次编译时用 `mprotect` 把整块 64 MiB 缓存切成 RW 写入，再切回 RX。
  `DualCodeBlock` 是另一种做法：用 `vm_remap` 把同一块内存映射成可写、可执行两份地址，可以避免每次编译都调系统调用。
  要切换，需要通过 `cmake/DynarmicPatches.cmake` 让 arm64 后端分别使用写指针和执行指针。
- `AddressSpace` 每进程预留 4 GiB，每个 guest 线程还有 64 MiB 代码缓存（惰性提交），桌面实测占用约 950 MB。
  iOS 的虚拟地址上限和 jetsam 内存上限都要在真机上实测。
- 后台不能提交 Metal 命令。`willResignActive` 时要先暂停 guest、Clock 和呈现，再让出 GPU。
- guest WebView 的代理配置需要 iOS 17 才有的 `WKWebsiteDataStore.proxyConfigurations`。14–16 上的联网缺口写入 KNOWN-ISSUES。

## 阶段

每步应能在单次会话完成；完成一步就在上面“当前状态”覆盖更新。

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P0 可行性 | 不接 OGPlay 核心，单独写一个验证程序：SDL3 + ANGLE Metal 清屏；分别用 mprotect 切换、DualCodeBlock、`MAP_JIT` RWX 三种代码内存跑 Dynarmic A32 小程序；预留 4 GiB 再加 N×64 MiB | TrollStore 真机日志给出：三种代码内存各自能否执行、结果是否正确、每次编译的耗时；4 GiB 预留成功；内存加压到什么占用被系统杀掉。确定代码内存方案 |
| P1 构建链与首帧 | `CMakePresets.json` 加 `ios-arm64`（`CMAKE_SYSTEM_NAME=iOS`、部署目标 14.0、Ninja）；补齐预编译库；`if(APPLE)` 分支区分 macOS/iOS；从 `hal/macos` 拆出 `hal/darwin`；新增 `hal/ios`、`frontend/ios`（`OGPlayIosMain`）；Xcode 加 Run Script 调 CMake 并链接静态库；运行数据放进 `.app/data`。先硬编码 Documents 里的 Demo APK | 真机显示 Demo 标题画面，触摸有响应（对齐 Android AND-1） |
| P2 宿主能力 | AVAudioSession 与中断；前后台生命周期；手柄与 SDL sensor；Metal 直接呈现；宿主 TLS（Security.framework）；离屏 WKWebView | Blockheads 或 Azkend 有声音；切后台再回来不崩溃、画面恢复；WebView 定向自检通过 |
| P3 启动器 | webui 新增 `build:ios`（复用手机布局，安全区用 `env(safe-area-inset-*)`）；WKWebView 启动器，用 `WKURLSchemeHandler` 只提供运行目录里的页面，`WKScriptMessageHandler` 桥接 rpc；UIDocumentPicker 和“用 OGPlay 打开”的导入；游戏结束后退出进程，last-run 回报 | 真机上导入、启动、退出、重开 App 看到运行结果，整条流程走通 |
| P4 交付 | IPA 加入发布流程；`capabilities.toml`、CURRENT、KNOWN-ISSUES 加 iOS 条目 | IPA 在 TrollStore 和越狱各一台真机上安装运行，至少一款 3D 游戏到达标题 |

## 验收边界

- 每阶段证据放在 `.local/ios-<阶段>/`，包括真机日志、截图、机型和系统版本。
- 未验：iPad 布局、iOS 14 以外的最低系统边界、越狱 rootful/rootless 的差异。
- 完成后，支持范围和结构写入 `ios/MODULE.md`、`src/frontend/ios/MODULE.md`、`src/hal/ios/MODULE.md`，缺口写入 KNOWN-ISSUES，然后删除本文件。
