# OGPlay Web UI

GUI：Windows WebView2 游戏库、APK 导入、全局/实例设置、移除与独立 Dashboard 窗口。
DASH-03：浏览器 Dashboard 顶栏、拓扑、帧采样、线程/事件与联动焦点，复用 run-apk 服务。
支持原生文件/数据包目录选择及 APK 拖放，后台分析、确认新实例、原子入库；分包格式明确拒绝。
Linux 启动器使用 WebKitGTK，macOS 和 iOS 使用 WKWebView。

## 构建

需要 Node 24.x（`.nvmrc`）、npm、已初始化的 `third_party/webview` 子模块。
Windows 首次在仓库根运行 `./webui/prepare-sdk.ps1`，显式下载并校验固定 WebView2 SDK；
安装后的 WebView2 Runtime 由系统提供，不打包浏览器。CMake 配置期不访问网络。
固定 SDK 为 1.0.1661.34：guest 离屏后端需要公开的自定义 scheme、InPrivate profile 与
ServerCertificateErrorDetected（精确批准代理叶证书）；core/CLI 同样需要 SDK，静态链接 Loader。

安装依赖后用 `npm run build:android` 或 `npm run build:ios` 构建手机启动器，分别生成 `data/webui/android/gui/` 或 `data/webui/ios/gui/`，不覆盖桌面制品。

在本目录运行 `npm ci`、`npm run build`；生成 `data/webui/gui/`、`data/webui/dashboard/` 和
`data/webui/controls/`，不入库。
`npm run check` 执行 TypeScript、协议、库交互及分块上传测试。
也可配置 `-DOGPLAY_BUILD_WEBUI=ON` 后构建 `webui`，GUI 目标会先构建并校验制品。
默认关闭该选项时，GUI 构建消费已有制品，缺失或哈希不符明确失败。
GUI 制品按目标平台生成：Windows、Linux 与 Android 内嵌 SN Pro 字体，macOS 与 iOS 使用系统圆体；字体许可收录在全平台共用的 `data/credits.json`，仅展示时按平台筛选。
`npm run build` 默认使用构建主机的平台；跨平台准备制品时设置环境变量
`OGPLAY_WEBUI_PLATFORM=Windows|Darwin|Linux`。CMake 自动指定目标平台，并在打包前拒绝平台不匹配的 GUI 制品。

`cmake --build --preset windows-msvc --config Release --target ogplay ogplay_tests`
之后运行 `ctest --test-dir build/windows-msvc -C Release -R "^frontend.gui_" --output-on-failure`。

## 当前怎么用

已构建后，双击 `build/windows-msvc/Release/ogplay.exe` 打开启动器。
也可以在仓库根指定独立游戏库：

```powershell
./build/windows-msvc/Release/ogplay.exe --library-root .local/gui-library
```

1. 点击“导入 APK”选择单体 APK，查看分析结果并确认入库；需要外部数据包时选择对应目录。
2. 选中条目，在“游戏设置”修改并保存；标为预留的项目仅保存，不改变游戏运行。
3. 需要 Dashboard 时，先在全局设置或该实例的高级设置启用 MCP，设置空闲端口；再启动游戏。
   可在全局 MCP 设置开启 Dashboard 自动打开，也可待服务就绪后从详情/运行实例手动打开。
4. 游戏退出后可“移除库中实例”；库内 APK、设置与日志会删除，沙盒存档和外部数据保留。
   重新导入是新实例，不自动恢复旧实例存档。

GUI 页面依赖原生宿主 RPC，不能直接双击 `index.html` 作为完整启动器使用；无需 `npm run dev`。
关闭启动器不终止已运行的游戏。当前机型预设只有数据/校验，尚无列表选择或运行时应用。

## Dashboard

构建后运行 `ogplay-cli run-apk <apk> --mcp`，在浏览器打开终端输出的
`http://127.0.0.1:15971/dash/`。自定义端口沿用 `--mcp-port`。
页面只读；控制继续使用既有 MCP。无需启动 Node 服务或额外进程。

`ctest --test-dir build/windows-msvc -C Release -R "^frontend.dashboard_" --output-on-failure`
验证静态制品和 HTTP 路由。运行时来源和共享键面板已接通，支持范围与
首错/停滞取证流程见 [Dashboard 操作手册](../docs/playbook/DASHBOARD.md)。

## 按键设置

游戏运行中按 F1 显示/隐藏键位提示，按 F2 打开按键设置（ADR-0134）。从 GUI 启动时，F2 或
详情页“按键设置”打开独立窗口；命令行启动时 F2 用默认浏览器打开，也可直接打开终端输出的
`http://127.0.0.1:<端口>/controls/#token=…`。页面打开即暂停游戏：拖动区域、拖圆点缩放、选中后
按键绑定，“应用”立即生效并保存，“继续游戏”试玩，关闭页面自动恢复。

## 结构

- `apps/dashboard/`：HTTP JSON-RPC 客户端、限量 snapshot/selection store 和 uPlot 帧采样图。
- `apps/gui/`：Preact 视图及 JSON-RPC 客户端，只呈现宿主事实。
- `apps/controls/`：按键编辑器（ADR-0134），run-apk 以 `/controls/` 提供，令牌经 URL 片段传入。
- `packages/ui-kit/`：共享主题，Dashboard 可复用。
- `scripts/manifest.mjs`：源码提交、工作区状态、Node/npm、文件 SHA-256 清单。
- Vite 输出经典 IIFE，避免 `file://` 模块跨源限制；静态 CSP 禁止网络、子框架和表单提交。
- 宿主只允许当前本地入口导航，禁止新窗口；唯一 JS 绑定为 `rpc(string)`。

新增直接依赖限于 ADR-0072 允许的 Preact、uPlot、Vite、TypeScript、Vitest。
初始锁文件由精确版本生成；依赖安装一律 `npm ci`，不使用浮动版本。

## 依赖许可

| 依赖 | 版本 | 许可 |
| --- | --- | --- |
| webview | 0.12.0 | MIT，原文见 [LICENSE](../third_party/webview/LICENSE)，源码由子模块固定提交 |
| Microsoft.Web.WebView2 SDK | 1.0.1661.34 | Microsoft WebView2 SDK 许可，原文随 NuGet 包保存在 `.local/gui-v2/webview2/LICENSE.txt` |
| Preact | 10.29.8 | MIT |
| uPlot | 1.6.32 | MIT |
| Vite | 8.3.0 | MIT |
| TypeScript | 5.9.3 | Apache-2.0 |
| Vitest | 4.1.0 | MIT |

WebView2 是预编译 SDK/header 包，由 [prepare-sdk.ps1](prepare-sdk.ps1) 显式下载并校验
固定 SHA-256，不打包浏览器。npm 直接及传递依赖的版本、完整性哈希和许可元数据见
[package-lock.json](package-lock.json)，许可原文保留在安装后的 `node_modules` 中。
Node 仅用于构建。
