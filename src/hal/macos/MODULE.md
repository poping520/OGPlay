# 模块：hal/macos

## 职责

实现 macOS 宿主专属 HAL 适配，仅处理 OS 资源与跨平台 HAL 类型之间的转换。

## 依赖与边界

- 文件、虚拟内存、宿主环境、解析、信任与事件等待见 [hal/darwin](../darwin/MODULE.md)。
- 可依赖公开 HAL 接口、SDL3 及 Apple 宿主框架。
- 不得被除 HAL 装配点之外的上层模块直接包含。
- 回调上层必须经过显式 HAL 接口，不包含 guest、游戏或 Android 语义。
- 游戏窗口边框由 `game_window.mm` 对 SDL 的 NSWindow 调用 `frameRectForContentRect:` 计算（SDL Cocoa
  后端不提供），供桌面窗口适配工作区；无 NSWindow 时按零。
- 关闭确认框由 `close_dialog.mm` 按启动器 console 皮肤（配色见 `../close_dialog_style.h`）自绘：
  遮罩是游戏 contentView 的子视图，卡片是依附游戏窗口的子窗口，卡片光色取自当前应用图标。默认焦点为取消，Esc 恒为取消，
  方向键/Tab 切换焦点，Enter/空格执行焦点项，忽略按住重复的按键。窗口过小时整卡缩小。
  模态循环自行取事件而不用 `runModalForWindow`（后者会抬高窗口层级，盖住其他应用），运行在公共 run-loop 模式，不阻断呈现 timer。

- `WebViewHost`（`webview_host.mm`）与 webview Cocoa 后端编入仅桌面链接的 ogplay_desktop_webview，
  不属于 ogplay_hal；guest WebView 的 WKWebView 离屏后端属于 ogplay_hal，与之分开。主窗口以限于 GUI 目录的读权限加载本地页面，精确地址导航委托取消其他导航，
  不打开新窗口；100ms 计时器在公共运行循环模式下轮询。主窗口关闭按钮只隐藏窗口，进程常驻，重新打开应用（Dock/Finder）
  再显示；窗口/应用委托以转发代理替换，其余消息交回 webview 原委托。主窗口失去时回收全部运行窗口并结束循环。
  Dashboard/按键设置窗口仅允许指定 loopback 地址、不绑定 rpc，令牌只经 sessionStorage 注入。
  文件/目录选择使用依附主窗口的 `NSOpenPanel`，异步完成 future；`OpenHostDirectory` 经 NSWorkspace。
  宿主建立应用/编辑/窗口菜单，退出菜单（⌘Q）回收运行窗口并正常结束运行循环；冒烟截图来自 WKWebView 快照。

## guest 离屏网页

`../darwin/web_content.mm` 直接使用系统 WKWebView，编入 ogplay_hal，不依赖启动器或 webview 第三方窗口外壳。
主队列创建/调用/销毁 WebKit；异步命令保持次序，JS 完成回调解除后续命令的等待。
`ogfile/ogcontent` 的 WKURLSchemeTask 只发资源请求事件，上层提供 MIME/编码/字节；取消后丢弃回复。
导航委托异步等待上层决定；网络策略通过内容规则和导航检查限制，内置 file 协议始终阻断。
普通 View 共享调用方持有的 store；14+ 用公开标识符 store，沙盒 marker 与宿主登记表绑定路径/UUID；
数据由 WebKit 放在 Library/WebKit。private/临时沙盒/13.x 使用 nonPersistentDataStore。
登记表通过 HostUserDataDirectory 定位，目录为空不写；测试使用隔离目录。
旧登记路径失效时，在下次持久 store 初始化申请删除；成功才移除登记，失败保留重试。
必须先创建本沙盒的 store 再申请删除，因为删除回调依赖创建 store 时初始化的 WebKit 主 RunLoop。
外部删沙盒后即时无残余尚不保证。
不使用 defaultDataStore 或用户浏览器资料，最低系统版本仍为 13.3，无私有 WebKit API。

WKWebView 挂在 SDL 窗口自己的容器中、SDL 内容视图下方；HAL 内取得窗口，不向上返回句柄。
该视图不参与 AppKit 命中测试，真实鼠标事件始终归 SDL；网页输入只由 guest 经 Pointer/脚本送入。
不再创建独立 alpha=0.01 窗口，随游戏进入同一全屏 Space，最小化时由 WebKit 暂停。
公开 API 原型：无遮挡约 166 次/3 秒，完全遮挡只增加 15 次后暂停，全屏 Space 继续增加约 210 次/4 秒。
无 SDL 窗口时不另开承载窗，快照可用但 rAF 可能暂停；manual-step 不承诺网页计时可复现。
快照来源是 WKWebView snapshot，ARGB vector 可回收；dirty/在途合并保留。公开 snapshot 会合成背景，
underPageBackgroundColor 不能提供页面透明 alpha，上层收到 degraded 事件。

事件队列空转非空时通知上层排队，不直接进入 guest；UI 决策/资源/Bridge 回复绕过普通 Script 排序，
避免同步 JS 等 guest 回复时反向等待。popup 保留 WebKit 返回的配置与窗口对象；scheme handler
不能替换，按来源 WKWebView 的弱映射路由到被采用的子实例。原窗口关闭仍可释放待采用窗口。
导航使用 back-forward list 与公开 interactionState；内联 URL 使用 loadSimulatedRequest。
SSL 挑战先由系统信任校验，失败经上层决定，接受记录限实例 host/port/证书；下载取消导航并发事件。
14+ 使用公开 proxyConfigurations/nw_proxy_config 的认证 CONNECT 配置，禁止 failover，
共享 store 只在代理身份变化时更新配置。WebKit 的认证质询只按传入 DER 精确批准代理叶证书；
HTTP/TLS 上游语义在 runtime/webview，HAL 不参与解析。13.x 仍直连；离线内容规则保留第二道阻断。
页面世界文档脚本前置两段 shim（只用公开 WKUserScript/evaluateJavaScript）：WKUIDelegate 没有公开 beforeunload
接口，shim 记录 `beforeunload` 监听器与 `onbeforeunload`；主框架跨文档导航决策时先求值，返回字符串则发
beforeunload 事件并等待上层回复，再允许或取消（片段导航、无当前 URL、子框架跳过）。上报 URL：应用发起为目标 URL，
页面发起为当前已提交 URL。视频全屏把 `webkitEnterFullscreen` 与视频元素的 `webkitRequestFullscreen` 改为页面内
固定定位伪全屏并发 fullscreen 交互事件；非视频元素或子框架请求发 fullscreen-unsupported，不进入系统全屏。
无 WindowServer 会话或 WKWebView 时 CreateWebContent 返回不可用。

## 测试

契约测试放在 `tests/hal/`；需要窗口服务器的测试必须提供 headless 跳过条件。

`HostUserDataDirectory()` 返回本平台的用户数据根（Windows `%APPDATA%\OGPlay`、
macOS `~/Library/Application Support/OGPlay`、Linux `$XDG_DATA_HOME/OGPlay` 或
`~/.local/share/OGPlay`）；宿主环境未声明时返回空，由调用方明确报错而不是猜测。

FillSecureRandom 使用系统 arc4random_buf 产生 CSPRNG 字节。

`HostExecutablePath` 返回宿主完整可执行路径，`HostExecutableDirectory` 由其父目录派生；共享库不作为宿主路径锚点。

## 游戏 GPU 目标

`game_window.mm` 在 AppKit 主线程承载独立 NSView/CAMetalLayer。SDL Metal renderer
销毁后仍保留带 tag 的 Metal view，交接时留在新 view 之上显示最后一幅 CPU 画面。网页容器会使它嵌套在
SDL 内容视图中，因此递归查找，新 view 加入它的同一父视图（SDL 内容视图自带不透明背景）；新 layer 首帧上屏后
才在局部 autorelease pool 内撤掉其 drawable pool 并移除，
不让枚举产生的临时 NSArray 延长旧 view 的会话内生命周期。首帧前收回窗口时由 SDL renderer 复用该 view。
ANGLE 使用新的 CAMetalLayer，
CPU 首帧准备好且 EGL attachment 已退役后才撤下该 view 并重建 SDL renderer。
view 不截取输入。主线程设置 layer 的 frame、contentsScale、drawableSize、maximumDrawableCount=2、
displaySyncEnabled=false 与超时策略，也执行 EGL surface 初始化。发布后 layer 几何冻结，
不由父 layer 自动缩放；缩放、全屏、换屏和 guest 方向调整引起的新尺寸/比例先非阻塞失效，
GL owner 退役 surface 后才销毁旧 layer 并发布下一代。最小化/隐藏同样退役，恢复重新发布。
遮挡不改变有效几何，允许继续呈现。关闭在 guest worker 与 surface 退役后销毁原生对象。

macOS 不使用 Android 的阻塞式 surfaceDestroyed 握手；普通 guest 等待可保留仍有效的
attachment，失效后在 GL 安全点退役，已挂起线程在唤醒/退出时释放，旧 layer 在此之前继续保活。
主线程公共 run-loop 模式的 timer 在 live resize 与原生对话框内服务代际和异步准备，
不等待 guest，不派发 guest 回调。GL 线程只读取固定几何并获取 drawable；interval 已在
主线程生效。layer 子类保持 nextDrawable 的 timeout 策略不被 ANGLE 的离线程重试改写，
不关闭超时作无限等待。drawable 获取时长经统一 Clock 计入窗口诊断；不参与 guest 时钟或节拍。
