# 任务：宿主系统 guest WebView（W4 平台）

目标：ROM WebView 原样运行，经 WebEngine 与 HAL 离屏网页接口，在 Windows 与 Android 宿主上
接入系统 WebView 引擎，对齐 macOS 已收口的 API19 行为。
依赖：src/guest/webview/MODULE.md、src/hal/MODULE.md、src/runtime/webview/MODULE.md、src/runtime/net/MODULE.md；
既有 VFS、Skia Canvas、ROM Looper。范围决定已经批准，见 AGENTS.md；不新增 ADR。

macOS W1–W3 已收口：实现与明确的支持边界见 `src/guest/webview/MODULE.md` 的“macOS 收口边界”，
平台无关的遗留问题见 `docs/state/KNOWN-ISSUES.md`。

## W4 平台

- Windows WebView2、Android 宿主 WebView：实现 HAL 离屏网页接口（WebContent 事件、快照、输入、
  导航/历史、JS 求值与桥接、页面 shim 的 beforeunload/视频伪全屏），沿用 `HostWebEngine`，不改 guest 侧语义。
- 网络：经 runtime/webview 认证代理与 runtime/net 出口；`HostWaiter` 的 Windows 实现（WSAEventSelect）
  尚无本地编译与运行证据，首个 Windows 构建需验证就绪/唤醒/超时定向测试。
- 数据：按沙盒隔离各引擎的持久 store，private/临时沙盒用非持久 store。
- Linux 暂缓，继续回退 NoWebEngine。

## 验收

- 各平台：合成、输入、生命周期与隔离；`ogplay_tests -tc='*WebView*'`（仅 threaded）及
  `tests/runtime/webview_proxy_tests.cpp` 的 HAL 等待器用例在该平台通过。
- 原 APK reached-fault：Island 1.5 xpromo→Play Now 开场，Inotia3 `--network allow` 新闻经代理显示。
- `python3 tools/capabilities.py check`；`dexvm.webview_host_platforms` 按实际平台更新。
