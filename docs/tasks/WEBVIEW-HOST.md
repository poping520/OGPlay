# 任务：宿主系统 guest WebView

目标：ROM WebView 原样运行，经 WebEngine 与 HAL 离屏网页接口，逐步对齐 API19 系统 WebView。
依赖：src/guest/webview/MODULE.md、src/hal/MODULE.md、src/hal/macos/MODULE.md；既有 VFS、Skia Canvas、ROM Looper。
范围决定已经批准，见 AGENTS.md；不新增 ADR。现代引擎不等于 Chromium 30 行为完全一致。

## 阶段与验收

- W1 macOS 核心：每 View 实例、释放、离屏 RGBA 与失效、密度/viewport、触摸滚动焦点、导航/历史/Bundle、页面/标题/进度/错误回调、evaluateJavascript JSON 返回、JS/DOM storage/UA 设置、背景、本地协议/相对资源/XHR/localStorage。先验证隐藏降频与 SDL 主线程派发。验收用本地 HTML 的定向单元测试及 Island 1.5、Inotia3 原 APK reached-fault；不作为 title gate。
- W2 交互桥接：依赖 W1；同步 JavaBridge（注解/targetSdk/线程）、JS 弹框/console/新窗/全屏、intercept/resource 回调、IMMS 文本输入、hit test/尺寸/缩放/查找/Picture。验收覆盖同步返回与线程、对话框和输入实际效果。
- W3 网络数据：依赖 W1；network_policy 全请求约束、TLS/HTTP auth、下载、定位拒绝、Cookie 双向同步、沙盒持久化/缓存清理。验收用隔离本地服务及独立沙盒，覆盖离线子资源阻断与重启持久化。
- W4 平台：依赖稳定 HAL 接口；Windows WebView2、Android 宿主 WebView。各自验证合成、输入、生命周期与隔离；Linux 暂缓并继续回退 NoWebEngine。

## 第三轮状态（macOS）

W1、W2、W3 都是 **部分完成**；没有将接线或现代 WebKit 自带行为视为 API19 完成。
无提交。第三轮证据目录 `.local/webview-host-proxy/`；前两轮证据保留在 `.local/webview-host-w2w3/`、`.local/webview-host-engine/`。

### W1 遗留

| 项目 | 状态 | 已交付及缺口 |
| --- | --- | --- |
| 1 承载窗口 | 部分完成 | 原 APK 在本机 Retina 下缩放窗口、进入/退出全屏后 SDL 渲染和鼠标分类命中正常；全屏 MCP 分类切换及 Play Now 到船只开场通过。保留容器承载，未发现需要替换的层级故障。完全遮挡仍暂停；跨显示器/Retina 配置与完整动画计时矩阵未验。 |
| 2 空闲轮询 | 完成 | 空转非空时经 Looper scheduler 代际事件唤醒，弱 Runnable 排空，移除16ms循环；定向检查无周期 Poll 消息。原 Looper 和 GC owner 路径保持线程归属。 |
| 3 线程安全 | 完成 | owner/callback 表共用锁，命令持共享实例租约；GC sweep 在发起收集的宿主线程、VM execution lock 内退役，UI 释放派发到主队列。销毁后的迟到 IO/Bridge 回复丢弃。 |
| 4 像素传输 | 完成 | 同尺寸 guest int[] 复用，有对象身份断言；宿主 vector 回收。仍保留必须的宿主→guest→Bitmap像素复制，无零拷贝承诺。 |
| 5 历史 | 部分完成 | back/forward/reload 使用引擎列表，snapshot/Bundle 带真实列表与 interactionState；实际恢复至加载完成/标题已验证。clearHistory、same-document、取消/重定向、bfcache/表单完整矩阵未齐。 |
| 6 viewport/背景 | 部分完成 | 基础 wide/overview、meta width/initial-scale 和初始缩放有断言；非完整 C30 算法。公开 snapshot 不能保持透明背景，已明确 UI 降级记账，未采用私有 API。 |
| 7 资源线程 | 完成（macOS 14+ 定向边界） | 本地及 HTTP(S) 拦截在 guest IO HandlerThread，onLoadResource 回 View Looper；线程、顺序及按需16 KiB拦截流/关闭断言通过。13.x远程拦截仍缺。 |

### W2 交互桥接

| 项目 | 状态 | 已交付及缺口 |
| --- | --- | --- |
| 1 JavaBridge | 部分完成 | target>=17 的注解正例/负例、C30 标量窄化、primitive/String 数组与 array-like、Java 对象身份/返回对象、null/undefined 有回归；低 target 的 Object/getClass 按 C30 可见。返回数组不执行、String null 为 undefined 等 quirks 按源码。页面代际/瞬态对象 GC、重载同参数数目顺序及完全转换矩阵仍缺。 |
| 2 Chrome/UI | 部分完成 | ROM JsDialogHelper/JsPromptResult 默认与接管路径、console回退、实际popup+WebViewTransport/关闭、favicon接线；默认ROM alert实际弹出/点按钮返回、prompt接管/新窗有回归。beforeunload、全屏视频未做；favicon缺失记账。 |
| 3 触摸 | 部分完成 | 单指、防默认、cancel/嵌套拖动及页面双指 pinch→实际缩放有回归；原 APK 全屏 MCP 触摸和缩放后宿主鼠标命中通过。完整多触点 MotionEvent、硬件双指及长时惯性边界未验。 |
| 4 滚动 | 部分完成 | 页面/ROM View scroll双向、基础范围/尺寸、pageUp/down/fling接线；nested滚动/原协议页实测。完整物理像素缩放、滚动条/computeScroll组合未齐。 |
| 5 输入 | 部分完成 | InputConnection 提交、composing 替换、selection、contenteditable 文本区间与 composition 事件有定向回归。富文本跨块/反向选择、全部按键默认行为和完整 IME 查询仍缺。 |
| 6 查询 | 部分完成 | 基础hit、FindListener、尺寸/缩放有回归；node href/image/hasImages、Picture视口像素、WebArchive接线未逐项验收；save/restorePicture明确失败记账。 |
| 7 生命周期 | 部分完成 | 每实例媒体/JS动画暂停、全局timer暂停、destroy/finalizer清理、freeMemory接线；无宿主回复的storage查询在VM退出取消、GC已退役Bitmap后finalizer不重复recycle均有回归。媒体/动画跨页及新实例暂停矩阵未验，页面音频不经guest mixer。 |

### W3 网络数据

| 项目 | 状态 | 已交付及缺口 |
| --- | --- | --- |
| 1 代理/全请求拦截 | 完成（macOS 14+ 定向边界） | 生产认证回环 CONNECT、HTTP/HTTPS、OpenSSL BIO MITM、runtime/net 出口、逐请求 IO 拦截、确定性 View 归属已接入。隔离服务覆盖主/子资源替换、null 上游、XHR/fetch/iframe、chunked/keep-alive、ws/wss、未认证拒绝和 VM 停止取消。上游/拦截流均有背压；13.x 仍直连且远程拦截缺失。完整协议兼容/长期压力仍未验。 |
| 2 离线 | 部分完成 | 原全请求内容规则保留，生产代理也拒绝离线认证隧道；主框架 ERROR_HOST_LOOKUP、子资源阻断有回归。原 APK Inotia3 离线卡在 news 前的 PeppermintUtil.macAddress 重试，故“news 离线且游戏不阻塞”未验收，不处理非 WebView 阻塞。13.x/完整绕过矩阵未验。 |
| 3 HTTP认证 | 部分完成 | 401/407 字段不改写，WK challenge→guest HttpAuthHandler；代理下 Basic 接管与 attachment 下载回归通过。Database 凭据仍进程内，Digest/retry/上游407完整矩阵未验。 |
| 4 SSL | 部分完成 | 上游宿主根与主机名校验，自签 cancel/proceed 隔离探针通过；WebKit 只精确批准代理叶 DER。接受缓存限 View/host/port/证书，clearSslPreferences 已接线；guest SSL Handler cancel/proceed 及证书查询正负例已通过；全部 SSL 错误位与完整查询矩阵未齐。 |
| 5 下载 | 完成（定向边界） | 不可显示响应或attachment取消导航、发5字段DownloadListener事件；隔离HTTP attachment测试通过。复杂重定向/下载边界未扩大验收。 |
| 6 定位 | 部分完成 | origin权限回调/进程内记忆，授权仍POSITION_UNAVAILABLE，不访问宿主；有回归。权限持久化/全部watch时序未验。 |
| 7 Cookie | 部分完成 | CookieManager 与 store 同源；代理 HTTP/HTTPS Set-Cookie→document.cookie 有回归，401/407与 Cookie 字段原样转发。第三方/file Cookie、完整 Cookie 矩阵与13.x开关降级仍缺。 |
| 8 持久化 | 部分完成 | 注册表改用 HostUserDataDirectory，空则不写；旧 store 删除成功才移除记录，失败保留重试。隔离目录跨进程 write/read/删沙盒重建探针通过，旧 UUID 已移除、真实注册表未修改。外部删除即时无文件残余仍不保证；13.x/临时沙盒只内存，origin/用量/配额/表单/认证持久化未做。 |

W4 Windows/Android 后端未做，Linux继续回退NoWebEngine，范围不变。

## 第三轮验收与下一边界

- A 已交付 macOS 14+ 生产路径；W1/W2/W3 整体仍 partial。上游 TLS 只在 guest proceed 后继续，
  系统根不接受测试 CA；没有生产信任锚注入、私有 API 或最低版本变化。
- 定向 threaded WebView 集合、代理/HAL/guest IO/流关闭与 VM stop、隔离 SSL/WS 探针见证据目录；
  BootDex build/check、Release CLI 和 capabilities check 的实际结果见本地 CONCLUSION。
- Island 1.5：cp-cR 独立存档；原 APK 本机 Retina、缩放窗口、全屏进出、鼠标分类、
  全屏分类触摸和 Play Now→船只开场均已实测，MCP shutdown 退出0。全屏 xpromo 原星标闪烁有连续帧像素差证据；完整动画计时与跨显示器未验。
  窗口控制用本地 .app 包装完全相同的 Release CLI 字节，不改 APK、CLI 或生产 UI。
- Inotia3 allow：远程新闻实际显示，runtime.net 明确记录该 news 域名及子资源的代理出口，
  关闭 overlay 后回游戏，MCP shutdown 退出0；既有 AES/SDK 日志仍在。
- Inotia3 disabled：未请求 news 即停在游戏 SDK PeppermintUtil.macAddress 的重试，WebView IO 空闲、
  guestFault=null；MCP shutdown 最终报 ROM Activity Clock deadline。属于非 WebView 的验收阻塞，未修。
- 两款都只是 reached-fault，不是 title gate/golden；完整玩法/声音/长时仍未验。
- B2 注册表路径与重试已完成；B3 注解/类型转换按 C30 源码推进，完整矩阵仍 partial；
  B4 beforeunload 默认/接管与全屏视频 custom View 仍未做，pinch 与 contenteditable 有定向进展。

不建议立即将 W4 作为下一轮主线：先闭合 beforeunload/视频、代理剩余边界和原 APK 离线验收阻塞，
再冻结 HAL 接口接 Windows/Android。没有需要用户批准的提版本或私有 API 决定。

## 验证入口

- `python3 tools/bootdex/build_bootdex.py build` 与 `check`
- build/dev `ogplay_tests -tc='*WebView*'`，仅threaded
- 网络/重启探针按 `tests/dexvm/android_webview_network_tests.cpp` 指定的隔离目录/端口环境变量运行
- release原APK，MCP截图/点击/状态与shutdown；完整身份和命令在证据reproduction.json
- `python3 tools/capabilities.py check`
