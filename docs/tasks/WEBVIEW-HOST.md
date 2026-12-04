# 任务：宿主系统 guest WebView（W4 平台）

目标：ROM WebView 原样运行，经 WebEngine 与 HAL 离屏网页接口，在 Windows 与 Android 宿主上
接入系统 WebView 引擎，对齐 macOS 已收口的 API19 行为。
依赖：src/guest/webview/MODULE.md、src/hal/MODULE.md、src/runtime/webview/MODULE.md、src/runtime/net/MODULE.md；
既有 VFS、Skia Canvas、ROM Looper。范围决定已经批准，见 AGENTS.md；不新增 ADR。

macOS W1–W3 已收口：实现与明确的支持边界见 `src/guest/webview/MODULE.md` 的“macOS 收口边界”，
平台无关的遗留问题见 `docs/state/KNOWN-ISSUES.md`。

## W4 平台

- Windows 已接入系统 WebView2：CompositionController + Windows.UI.Composition visual + WGC 离屏像素，
  事件、输入、JS/同步 Bridge、弹框、beforeunload/视频伪全屏、沙盒存储与 Cookie 沿用 `HostWebEngine`。
  Release 定向与两款原 APK reached-fault 已有本机证据；具体边界见 guest/webview 与 hal/windows MODULE。
  剩余：Bundle 仅重载选中 URL、Cookie 接受开关与 WebArchive 不支持；真实高 DPI/跨显示器、完整历史/
  IME/多指矩阵待验。Island Windows 的 SQLite/退出写回问题已由 HAL 原子替换修复，同一副本 reached-fault 退出 0。
- 网络经 runtime/webview 认证 CONNECT/HTTP absolute-form 与 runtime/net 出口；Windows `HostWaiter`
  （WSAEventSelect）及认证、HTTP、跨源 keep-alive、拦截、ws/wss、上游 SSL 和离线 UDP 定向已通过。
- Android 宿主 WebView 尚待接入 HAL 离屏接口、输入/线程/存储与相同的认证代理出口；不修改 guest Java。
- 数据：按沙盒隔离各引擎的持久 store，private/临时沙盒用非持久 store。
- Linux 暂缓，继续回退 NoWebEngine。

## 验收

- 各平台：合成、输入、生命周期与隔离；`ogplay_tests -tc='*WebView*'`（仅 threaded）及
  `tests/runtime/webview_proxy_tests.cpp` 的 HAL 等待器用例在该平台通过。
- 原 APK reached-fault：Island 1.5 xpromo→Play Now 开场，Inotia3 `--network allow` 新闻经代理显示。
- `python3 tools/capabilities.py check`；`dexvm.webview_host_platforms` 按实际平台更新。
