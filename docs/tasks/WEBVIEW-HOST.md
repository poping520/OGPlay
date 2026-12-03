# 任务：宿主系统 guest WebView

目标：ROM WebView 原样运行，经 WebEngine 与 HAL 离屏网页接口，逐步对齐 API19 系统 WebView。
依赖：src/guest/webview/MODULE.md、src/hal/MODULE.md、src/hal/macos/MODULE.md；既有 VFS、Skia Canvas、ROM Looper。
范围决定已经批准，见 AGENTS.md；不新增 ADR。现代引擎不等于 Chromium 30 行为完全一致。

## 阶段与验收

- W1 macOS 核心：每 View 实例、释放、离屏 RGBA 与失效、密度/viewport、触摸滚动焦点、导航/历史/Bundle、页面/标题/进度/错误回调、evaluateJavascript JSON 返回、JS/DOM storage/UA 设置、背景、本地协议/相对资源/XHR/localStorage。先验证隐藏降频与 SDL 主线程派发。验收用本地 HTML 的定向单元测试及 Island 1.5、Inotia3 原 APK reached-fault；不作为 title gate。
- W2 交互桥接：依赖 W1；同步 JavaBridge（注解/targetSdk/线程）、JS 弹框/console/新窗/全屏、intercept/resource 回调、IMMS 文本输入、hit test/尺寸/缩放/查找/Picture。验收覆盖同步返回与线程、对话框和输入实际效果。
- W3 网络数据：依赖 W1；network_policy 全请求约束、TLS/HTTP auth、下载、定位拒绝、Cookie 双向同步、沙盒持久化/缓存清理。验收用隔离本地服务及独立沙盒，覆盖离线子资源阻断与重启持久化。
- W4 平台：依赖稳定 HAL 接口；Windows WebView2、Android 宿主 WebView。各自验证合成、输入、生命周期与隔离；Linux 暂缓并继续回退 NoWebEngine。

## 当前状态与下一步

W1 核心接缝已落地，阶段仍 partial。原型证据 `.local/webview-host-engine/`：隐藏可截图、主队列可派发，但 rAF 只执行一次；透明可见约 173 次/3 秒，完全遮挡仅 15 次后暂停。
当前透明低层级承载让本地页面/输入/合成工作，但未解决完全遮挡下动画节拍，不能宣称 W1 验收完成。
已接入本地 HTML/CSS/JS/XHR、原生 Storage 与 guest 文件恢复/保存、基本导航/Bundle、JSON JS 结果和点击。
Island 原 APK 已从页面 Play Now 进入游戏 EGL/船只开场，Inotia3 中文协议可见；均仅 reached-fault。

下一步优先收敛承载可见性与 API19 viewport/overview，再补透明背景、嵌套触摸滚动、导航取消/重定向和跨 View Storage 一致性验收。
资源回调当前在 View Looper；API19 IO 线程和完整拦截语义在 W2 收敛。W3 的 Cookie/IndexedDB/缓存持久化仍未实现。

## 验证入口

- `python3 tools/bootdex/build_bootdex.py build` 与 `check`
- build/dev 的 ogplay_tests，仅 WebView 相关 threaded 用例
- release ogplay-cli 原 APK，MCP 截帧/点击/状态与正常退出；独立克隆存档
- `python3 tools/capabilities.py check`

证据 `.local/webview-host-engine/`；未实现/未实测项保持 partial/planned。
