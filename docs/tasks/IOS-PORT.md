# 任务：iOS 宿主（TrollStore/越狱）

目标：一个 `OGPlay-v<versionName>-ios-arm64.ipa`，在 TrollStore 或越狱真机上从 webui 启动器导入并运行原 APK，
Dynarmic JIT 正常工作。
依赖：[ios 工程](../../ios/MODULE.md)、[hal](../../src/hal/MODULE.md)、[cpu](../../src/cpu/MODULE.md)、
[memory](../../src/memory/MODULE.md)、[frontend/android](../../src/frontend/android/MODULE.md)（启动器与游戏入口的对照实现）、
`third_party/angle-prebuilt/ios-arm64`。
范围：支持范围与单进程模型见 `ios/MODULE.md`。不含模拟器、App Store/普通侧载、外部调试器 JIT（含 iOS 26 TXM）、
`.deb`、MCP/Dashboard/按键编辑器、平板布局。

## 当前状态与下一步

P1 已通过，当前固定启动内置 Demo。P2 先验证音频与前后台恢复。
暂用 TrollStore 的 Open with JIT，应用内请求跳转到系统放大器的问题暂缓。

实现边界见 [iOS 前端](../../src/frontend/ios/MODULE.md) 和 [iOS HAL](../../src/hal/ios/MODULE.md)。

### 后续风险

- 进入后台前需要暂停 guest、Clock 和呈现，避免在后台提交 Metal 命令。
- guest WebView 的 `WKWebsiteDataStore.proxyConfigurations` 需要 iOS 17，14–16 的联网缺口待 P2 验证。

## 剩余阶段

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P2 宿主能力 | AVAudioSession 与中断；前后台生命周期；手柄与 SDL sensor；Metal 直接呈现；宿主 TLS（Security.framework）；离屏 WKWebView | Blockheads 或 Azkend 有声音；切后台再回来不崩溃、画面恢复；WebView 定向自检通过 |
| P3 启动器 | webui 新增 `build:ios`（复用手机布局，安全区用 `env(safe-area-inset-*)`）；WKWebView 启动器，用 `WKURLSchemeHandler` 只提供运行目录里的页面，`WKScriptMessageHandler` 桥接 rpc；UIDocumentPicker 和“用 OGPlay 打开”的导入；游戏结束后退出进程，last-run 回报 | 真机上导入、启动、退出、重开 App 看到运行结果，整条流程走通 |
| P4 交付 | IPA 加入发布流程；`capabilities.toml`、CURRENT、KNOWN-ISSUES 加 iOS 条目 | IPA 在 TrollStore 和越狱各一台真机上安装运行，至少一款 3D 游戏到达标题 |

## 验收边界

- 尚未验证 iOS 14 真机、越狱 rootful/rootless 差异及长期运行。
- 完成后，支持范围和结构写入 `ios/MODULE.md`、`src/frontend/ios/MODULE.md`、`src/hal/ios/MODULE.md`，缺口写入 KNOWN-ISSUES，然后删除本文件。
