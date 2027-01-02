# 模块：guest WebView provider

API 19 ROM 的 `WebViewFactory` 通过固定类名加载 OGPlay 的 Java provider。工厂入口转发到
`org.ogplay.webview.WebServices`，由它创建每个 View 的 provider 并持有进程内 WebKit 服务。
`android.webkit` 公共 API 和线程检查由原版 ROM 执行。BootDex 的编译期声明来自 API 19 ROM
接口，构建时剔除。

`Provider` 经 `WebView.PrivateAccess` 接入 ROM View 协议，持有设置、客户端、JS 接口登记、
缩放和查找状态。所有引擎操作通过 `WebEngine`，事件在 View 所属 Looper 交付。

## 支持边界

目标是对齐 Android 4.4 系统 WebView（Chromium 30 内核）的 `android.webkit` 行为，作为通用能力，
不按单个游戏裁剪。页面由宿主系统 WebView 引擎执行（`HostWebEngine`）：macOS/iOS WKWebView、
Windows WebView2、Android 宿主 WebView、Linux WebKitGTK。宿主引擎创建失败时使用 `NoWebEngine`，
日志注明所选引擎。Android 的 private/临时沙盒按下文边界回退。

iOS 的 WKWebView 位于 SDL 视图下方，使用快照和脚本点击。离线时阻断远程请求。
iOS 14–16 只用内存存储，在线时由引擎直连，不能拦截远程请求。iOS 17 起具备与 macOS 14 相同的公开代理和标识符存储接口。

Linux 使用 GTK3 离屏窗口，持久沙盒独享数据目录，临时存储使用 ephemeral context。
加载须等待同一 context 的隐藏页面完成代理预认证。预认证失败不直连。
NetworkProcess 崩溃时在途请求可失败，恢复前发起的 WebSocket 可收到 onerror。
代理收到缺少有效认证的 CONNECT 或 WebSocket Upgrade 时触发重新预认证，恢复后由页面重新连接。
Linux 暂不支持 WebArchive 与直接携带 POST 数据的导航。

## 宿主引擎不变量

- ROM `WebView` 与应用类原样运行；宿主引擎只经 `WebEngine` 接缝和 HAL 离屏网页接口接入，
  不暴露 native handle，HAL 不含 Android 语义。
- 画面：宿主引擎离屏渲染，像素在 `onDraw` 经 Canvas 绘入 guest 合成，不把原生视图叠在宿主窗口上。
  CSS 尺寸按 Android 4.4 规则换算（`devicePixelRatio` 为 density），viewport 遵循 `WebSettings`。
- 内容：`file:///android_asset/`、`file:///android_res/`、本地文件、`content://`、`data:`、
  `loadDataWithBaseURL` 和 `shouldInterceptRequest` 的数据只经 guest VFS 或 guest 回调提供，不暴露宿主文件系统；
  交给应用的 URL 还原为 guest 原写法。
- 网络：跟随 `network_policy`。离线时拦截全部远程请求并报 `ERROR_HOST_LOOKUP`；macOS 14+ 的 HTTP(S)/ws/wss 经共享进程内认证代理，
  上游由 `runtime/net` 出口与宿主 OpenSSL 根/主机名校验；13.x 仍由引擎直连并处理 TLS。
  例外：WKWebView 联网时对 localhost/127.0.0.1 直接连接宿主回环，不经代理和拦截回调，因此到不了 guest 进程内的监听者。
- 存储目标：localStorage、IndexedDB、Cookie 和缓存按沙盒隔离；当前 macOS 14+ 的持久数据在
  WebKit 标识符 store 中，13.x 只用内存 store。具体生命周期及尚未闭合的删除边界见下文。
- 线程：引擎调用在宿主 UI 线程执行，事件投递到 View 所属 Looper；JS 接口方法按 Android 语义在
  JavaBridge 线程调用。
- 时间：页面内 JS 计时使用引擎自身时钟，不经统一 Clock；manual-step 下网页内容不保证可复现。

## 离线引擎

`NoWebEngine` 维护页面生命周期和历史，网络导航产生 DNS 失败，本地导航检查 guest 内容并在
成功时记录显示降级。绘制仅填充背景色。JS 请求记账，页面和脚本均不执行。销毁取消待交付
的加载和查找，释放客户端及 JS 接口引用。Cookie、存储配额、地理权限和认证数据仅存在于 guest
进程内，不引入宿主浏览器、网络或存储服务。

## 当前宿主接入范围

`HostWebEngine` 每 View 拥有一个 HAL `WebContent`，native 只绑定 provider 自己声明的 native 方法。
宿主事件空队列变为非空时，经 `SetEventWake` 排入原 Looper scheduler；队列只携带不重用的代际令牌，
不在宿主回调中读取 guest 对象或调用 Java。Looper 的 native poll 边界解析仍存活的 owner，再运行弱引用
Runnable；空闲时不再安排 16 ms 消息。owner 表、回调登记和清扫共用锁，每次命令持有宿主实例租约。
GC owner sweep 在发起收集的 guest 对应宿主线程、持 VM execution lock 时执行；原生对象退役排到宿主主队列。
guest finalizer/显式 destroy 还会退出各实例的 IO 与 JavaBridge HandlerThread。显式 destroy 可 recycle
仍存活的 Bitmap；finalizer 只清除引用，不能重入可能已被 GC owner sweep 退役的图形 peer。
轮询 Runnable 的弱引用同时登记在静态 engines 表，引擎被判不可达的那次 GC 即清除它；只经引擎自身可达的弱引用会随
终结链复活而保留 referent，宿主事件就会进入 Bitmap 已先被终结的引擎。

HAL ARGB 帧经复用的 guest int[] 转入 Bitmap，在 ViewDelegate.onDraw 经 Canvas/Skia 合成；
同尺寸不再每帧分配 int[]，宿主像素 vector 也回收复用。快照仍需宿主到 guest 及 Bitmap 像素复制，
不是 GPU 零拷贝。WKWebView 在 SDL 游戏窗口内容视图下面承载，不另建透明窗口；无 SDL 窗口时离屏快照可用，
rAF 可暂停，manual-step 下页面仍不确定。原型的全屏 Space 可以推进 rAF，但完全遮挡仍会降频/暂停。
透明页面 snapshot 的背景仍被 WebKit 合成为不透明色，`setBackgroundColor` 的 alpha 记
`RecordUiDegraded(WebView.transparentSnapshot)`，不宣称透明已支持。

本地协议、相对资源/XHR、页面事件和 JSON JS 求值已经接入；file/content 只从 guest Context/VFS 取内容，
宿主 file 协议始终阻断。shouldInterceptRequest 与资源读取在独立 guest IO HandlerThread；
onLoadResource 在 View Looper 交付。macOS 14+ 的远程 HTTP(S) 主框架、子资源、XHR/fetch/iframe
及 ws/wss upgrade 前的请求均经过这两个回调；null 继续上游，API19 响应只有 MIME、编码及数据。
13.x 远程拦截仍缺。共享 data store 的公开代理配置不能逐 View 设置端口/凭据，故由 runtime/webview
按主框架完整 URL、Referer 完整 URL、Origin（缺席时 Referer origin）匹配，最后取最早创建的存活
View；多候选同样取最早并记显示降级。匹配规范化默认端口与 origin 大小写；主框架回调保留调用方
原始 URL 写法，其他请求保留 HTTP 请求中的编码路径，不解码/改写 URL。复杂引擎规范化的原始拼写无法恢复。
同步 JavaBridge 用 WKUIDelegate prompt 的异步完成回调承接，宿主 UI 线程不等待 guest；
方法在另一个 guest JavaBridge HandlerThread 执行。注入登记只影响后续文档；targetSdk>=17 过滤
JavascriptInterface，较低 target 暴露继承的 public/Object 方法（含 getClass，采用 Chromium 30，
不套用 Chromium 33/Android 4.4.3 后的屏蔽）。注解正负例、标量/窄化、primitive/String 一维数组及
array-like 入参、普通 JS 对象转 null、Java 对象身份/返回对象方法均有回归。按 C30：对象/多维数组
入参为 null；声明返回数组的方法不调用并返回 undefined；String null 返回 undefined；double 转
char 为 0；String[] 元素不做隐式字符串化。数组桥接最多 1,048,576 元素，超限明确失败。
页面代际/瞬态对象仍在引擎 destroy 时统一回收，未实现 JS GC 驱动释放；同参数数目的重载按反射首项，
不保证与 C30 内部顺序一致。反射仍检查 Java 引用类型，不复刻旧 JNI 对不兼容引用的未定义行为。

JS alert/confirm/prompt 经 ROM JsDialogHelper/JsResult，console 经 WebChromeClient 后回退日志；
新窗口先由 WKWebView 创建实际窗口对象，再由 WebViewTransport 绑定到应用提供的 HostWebEngine，
保留 opener 关系；其 scheme handler 按来源视图弱路由，未绑定/销毁时取消。favicon 能通过页面同源 Canvas
读取时回传，否则记账不可用。

beforeunload 按 Chromium 30：在 shouldOverrideUrlLoading 放行后、主框架跨文档导航前询问页面，returnValue
非 null 即提示，不要求用户手势；经 `WebChromeClient.onJsBeforeUnload`，未接管时显示 ROM JsDialogHelper
UNLOAD 默认对话框（离开/留下）。url 参数：应用发起的加载为目标 URL，页面发起的导航为当前页 URL。
留下则取消导航、恢复已提交 URL；片段导航与子框架不询问。无 WebChromeClient 时与其他 JS 对话框一致显示
默认对话框。应用的 load/reload/goBack 同样询问；destroy 不询问（WebKit 无公开
beforeunload 接口，由页面 shim 实现，见 hal/macos）。

全屏视频：主框架 `<video>` 的 webkitEnterFullscreen/webkitRequestFullscreen 由页面内伪全屏承接，
provider 创建自定义 View（黑底、等比缩放绘制引擎帧、触摸反映射）交给 `onShowCustomView`；应用调用
CustomViewCallback、页面退出全屏或导航到新页面都会退出并回调 `onHideCustomView`。无 WebChromeClient
时立即退出全屏。非视频元素全屏、子框架视频全屏、系统原生全屏/画中画不支持，非视频请求记
`RecordUiDegraded(WebView.elementFullscreen)`；自定义 View 显示时页面仍按可见渲染，音频仍走宿主。
创建引擎时按 HAL 能力固定触摸路径，伪全屏视频先反映射到 WebView 坐标。macOS 走页面脚本，
处理触摸事件、preventDefault、嵌套拖动、取消与 pinch/fling；
单指点击按 API19 `ViewConfiguration` touch slop 自按下点累计判定，未越过 slop 不滚动且抬起仍合成点击。
页面滚动回写、软键盘输入连接与物理键事件沿用共同的页面接口。
已验证默认 ROM alert 与应用接管 prompt、单指/嵌套滚动、输入提交/替换 composing/删除、基本 hit test、查找。
contenteditable 的文本区间 composing 替换、selection/提交及页面缩放有定向回归；
富文本跨块/双向选择、完整多触点 MotionEvent、缩放边界、按键默认行为、滚动条与暂停恢复矩阵仍缺验收。

导航使用引擎 back-forward list；内联远程 baseURL 使用 simulated request，避免 loadData 不建立历史项。
copyBackForwardList 取引擎事件，Bundle 带公开 interactionState 的安全归档；恢复只允许当前引擎返回的
opaque state 类型。Bundle 恢复至文档加载完成与标题已有验证；表单现场、clearHistory、same-document/重定向/取消时序仍未验收。
viewport 支持基础 wide/overview、initialScale 和 meta width/initial-scale，尚非完整 API19 viewport 算法。
Picture 提供当前视口像素；save/restorePicture 明确返回失败并记账。WebArchive、内存/磁盘缓存清理、
媒体暂停和 timer/rAF/CSS animation 暂停已接线，尚未逐项验收；页面音频直接走宿主，不经 guest mixer。

## macOS 数据边界

普通 View 共用同一 VM/沙盒的 WKWebsiteDataStore，CookieManager 经该 store 的异步 Cookie API
读写；guest 线程等待时释放 VM execution lock，不阻塞宿主主队列。macOS 14+ 使用公开标识符 store：
沙盒根的 `.ogplay-webview-profile.plist` 绑定绝对路径与 UUID，宿主登记表位于 HAL HostUserDataDirectory，只记录 OGPlay 自己创建的 store；该目录为空时不写登记表。
实际数据在宿主 Library/WebKit，由引擎维护 localStorage、IndexedDB、Cookie 和缓存。
跨进程 localStorage/IndexedDB/持久 Cookie、sessionStorage 不跨进程、private store 不落这些数据均有定向探针。
旧 app_webview/localstorage.json 只作只读迁移，按实际 frame origin 提供种子，不再向页面注入全部 origin，
不再逐 setItem 重写镜像文件。

private browsing、未挂持久沙盒和 --ephemeral-sandbox 用非持久 store，不创建 profile；
VFS 的可信宿主存储路径接口对临时沙盒返回空。13.x 也只用内存 store，不提高最低系统版本；
Cookie 接受策略的宿主开关在 13.x 不可用。第三方/file Cookie 完整语义未验收。
删除后重建沙盒得到空的新 store；旧 profile 会在下一次持久 store 初始化时申请回收，
删除成功才从登记表移除，失败保留供下次重试；但未证明宿主文件无残余，也没有进程退出后的即时外部删除监听。复制沙盒到不同路径会新建 profile，
不会自动复制宿主 Library/WebKit 中的数据。两项仍是 W3 缺口。

macOS 14+ 的上游 SSL 校验由代理经 guest Handler 决策，WebKit 仅按 DER 精确批准内存代理证书，
不写钥匙串、不安装 CA；禁用信任校验的 AIA 远程抓取。HTTP auth/下载经公开
WKNavigationDelegate 与 guest Handler，13.x 的 SSL 也经该路径；默认取消 SSL/认证；SSL cancel 同时拒绝本 View 当前导航中等待/重试的错误证书请求，
直到下一次应用导航或 clearSslPreferences。
proceed 只记住该实例 host/port/证书组合，可 clearSslPreferences。ROM SslCertificate 的 DName 由与 framework 同版本的 API19 ROM 原版 bouncycastle.jar 依赖提供，不使用宿主 DN 解析替代。
SSL 错误目前归为 untrusted，
尚未对齐全部 API19 错误位与完整证书查询场景。定位脚本经 guest 权限回调并记忆 origin；
即使授权也返回 POSITION_UNAVAILABLE，不访问宿主定位。
WebStorage.deleteAllData 可清引擎类型；完整 origin 枚举/用量/配额、deleteOrigin、表单数据与认证凭据
持久化仍未实现，不能把现有进程内账本视为引擎数据查询结果。

## macOS 收口边界（W1–W3）

macOS 实现已收口，以下为明确的支持边界，不再作为在办任务；Windows/Android 后端与差异见下文。

- 承载：只保证游戏窗口同 Space（含全屏、缩放、Retina）下渲染与输入；窗口被完全遮挡或无 SDL 窗口时
  rAF 可能暂停，跨显示器与完整动画计时不保证。透明背景合成为不透明并降级记账。
- 历史：back/forward/reload/Bundle 恢复使用引擎列表与 interactionState；clearHistory、same-document、
  重定向/取消时序与表单现场按 WebKit 行为，不对齐 Chromium 30 细节。
- viewport：支持 wide/overview、initialScale 与 meta width/initial-scale；其余 meta 项与 C30 完整算法不实现。
- JavaBridge：页面代际与瞬态对象只在引擎 destroy 时回收；同参数数目重载按反射首项。
- 触摸/滚动/输入：单指、pinch、嵌套滚动、fling、InputConnection 提交/composing/selection 已验；
  三指及以上 MotionEvent、富文本跨块/反向选择、滚动条/computeScroll 组合与全部按键默认行为不保证。
- 查询与生命周期：node href/image、Picture 视口像素、WebArchive、缓存清理、暂停接线可用但未逐项验收；
  save/restorePicture 明确失败。页面音视频走宿主，不经 guest 混音器。
- 网络：远程拦截、代理与上游 SSL 决策只在 macOS 14+；13.x 由引擎直连，无远程拦截，Cookie 接受开关不可用。
  离线规则已验子资源/XHR/fetch/WebSocket 阻断；原 APK 的完整离线验收受非 WebView 阻塞影响（KNOWN-ISSUES）。
- HTTP auth 支持 Basic 接管与上游 401/407 原样转发，Digest/重试矩阵不保证；SSL 错误一律报 untrusted。
- 定位授权后仍报 POSITION_UNAVAILABLE；权限只在进程内记忆。
- 数据：Cookie 第三方/file 语义、WebStorage origin/用量/配额、表单与认证凭据持久化不实现；
  外部删除沙盒后旧 store 在下次初始化才回收且不保证无残余，复制沙盒不复制引擎数据。

## Windows 接入与差异（W4）

WebView2 使用系统 Evergreen Runtime，CompositionController/WGC 取像素，属于 HAL/core，CLI 与
游戏子进程均可使用。无 Runtime、交互式会话或创建失败时回退；具体系统/API 下限见 hal/windows。
共享 store 的认证代理在初始化前固定，HTTP absolute-form 与 CONNECT 都沿既有 IO/View/Bridge 接缝，
guest Java 与 ROM 不变。窗口最小化/隐藏或 guest View 不可见时不读回；静止页面不持续捕获。

Windows 把物理像素触点交给 WebView2，点击、拖动与惯性由 Chromium 判定，既不模拟 TouchEvent 也不补发点击。
第二指按下时同步 `supportZoom() && getBuiltInZoomControls()`。引擎自带的 pinch 关闭，
页面脚本只观察可信触摸，派发结束后检查 `defaultPrevented`。未被页面阻止且设置允许时，
按两指屏幕距离之比更新 controller 的 ZoomFactor，并沿用 scale 回报。

相对 macOS 的明确差异：WGC 保留透明 alpha；普通网页数据在沙盒内专用 WebView2 profile，复制沙盒
可携带 profile 文件，但热复制一致性不保证；临时/InPrivate 不保存网页存储，崩溃后的临时文件不保证即时清理。
WebView2 无公开 interactionState：Bundle 恢复只重载选中 URL，记录 historyRestoreCurrentEntry 降级，
不恢复完整多项历史/表单现场。HTTP(S)/自定义 scheme 的页面异步导航在资源请求处区分方法；
表单 POST 保留请求体，按 API19 不调用 shouldOverrideUrlLoading；GET 在资源 deferral 等待决策，
拒绝在出口前完成，放行后取消并走 beforeunload/GET 重放。非资源 scheme 取消后放行重放，
重定向/认证重试完整时序矩阵未验收。
beforeunload 与主框架 video 使用 Windows 页面 shim，对齐现有 API19 回调。
Cookie 接受开关与 WebArchive 暂不支持；WebStorage origin/配额等沿用上面的未实现边界。
基本布局、density、点击/拖动、编辑与 Bridge、弹框/伪全屏、Cookie/本地资源和代理均有 Windows 定向检查，
跨显示器与真实高 DPI 显示器、完整多指/IME/历史矩阵仍需专项验收。

## Android 接入与差异（W4）

宿主 android.webkit.WebView 只在 :game 进程的主 Looper 创建、操作和释放，沿原 HostWebEngine/HAL
值型事件、独立 IO/JavaBridge 线程接缝。像素由私有 VirtualDisplay + Presentation +
ImageReader 读回，最高 30 FPS，再经 guest Bitmap/Canvas 合成；没有物理显示器上的原生网页叠层。
透明 alpha 与 density 换算已接线；原型同时比较软件 View.draw，后者无法保留 WebGL，故未采用。
完全遮挡/后台时原型 GPU 画面仍能推进 rAF，正式后端在 Activity 后台停止读回并调用页面暂停 shim/宿主 onPause；
不承诺引擎后台音视频、计时和所有动画都立即停止。

Android 由 native 读取 ROM MotionEvent 的当前与历史采样，按物理像素交给宿主 WebView。
点击、按下态、聚焦、滚动和惯性由 Chromium 处理，不注入模拟触摸脚本，也不补 Pointer 点击。
DOWN 之后再查询 hit 并停止 `flingScroll` 发起的脚本惯性。长按由宿主消费，抬手不补点击，不支持长按选字；
多指按原触点交付，双指缩放与 scale 回报不支持。

HTTP(S)/ws/wss 经进程级 ProxyController（公开 AndroidX WebKit API）进入 runtime/webview：
每生命周期随机 127/8 地址（避开 127.0.0.0/24）、端口、realm 与凭据；取消回环隐式旁路且无 DIRECT 回退。
只有认证 host/realm 完全相等且本请求是 first attempt 才应答代理凭据；凭据被拒后的重试取消并记警告，
不同请求/profile 可各自认证，不写宿主 WebViewDatabase；
其他认证交 guest。监听地址的所有端口在宿主资源拦截与共享代理出口前拒绝，不调用 guest 回调。
内存代理叶证书通过公开 getX509Certificate/getEncoded 取 DER，完全一致才放行；取证书/编码失败转 guest，其他证书错误交 guest；上游 SSL 仍由代理经宿主根/主机名校验，
proceed/cancel 作用于代理持有的上游请求。WebView 本身不能提供 challenge 端口和代理/源站标识，
随机地址保留与自指向禁入共同构成代理身份绑定，不使用 host+固定 realm 守卫。

普通 View 共享本沙盒专用 MULTI_PROFILE，Cookie API 与页面读写同一 profile。
宿主 WebView 数据不能放入沙盒，实际写在应用私有 app_webview_ogplay-game；启动器用独立进程/默认数据目录。
沙盒中的 marker 与规范化绝对路径决定 profile，复制到不同路径不复制宿主存储。应用私有登记表记录 profile
与规范化路径/marker；下次 :game 冷启动首次加载 profile 前，清理沙盒路径消失或 marker 不符的已登记旧 profile，
当前 profile 永远受保护。未登记的旧 profile 在首次使用时补登记，从未再使用的保留；登记表损坏/缺失时保守少删。
删除失败记结构化警告，继续启动、本次不加载该项，不保证所有宿主文件即时无残余。
临时 profile 会短暂写入应用私有目录，没有内存存储模式；在 WebView 124 实测中，全部 View 销毁后
ProfileStore.deleteProfile 仍因已加载 profile 抛 IllegalStateException，只能在下次冷启动且加载前清理。
因此按准入条件，private View、无持久沙盒及临时沙盒明确回退 NoWebEngine 并记账，不创建新的临时磁盘数据。
启动初始化清理自有 ogplay-tmp-* 残留，失败不阻止其他 profile 使用；持久 localStorage/Cookie/IndexedDB 的隔离与保留、重启清理已用平台原型验证，
同进程会话结束删除这一条件未通过，不能宣称临时宿主存储可用。

本地导航映射到仅由宿主拦截处理的私有 https origin，再还原为 ogfile/ogcontent 交 guest 读取；
file/content 访问开关关闭，asset 不从宿主 APK 取。实际事件/历史由宿主 WebView 发布，Bundle 使用带版本前缀的
引擎 saveState/restoreState，不承诺完整表单现场与 API19 历史时序；同源判断使用宿主私有 origin，
localStorage 的 origin 与 macOS 自定义协议存在差异。宿主现代 viewport、点击延迟与输入行为不能完全等同 Chromium 30。
弹框、beforeunload、主框架视频伪全屏沿用页面 shim；物理键和编辑仍使用既有 guest PageScripts，
完整多指/IME/视频播放/新窗口/配置变化矩阵待验。WebArchive 明确返回失败并记降级。
指定 AVD 上已核验原 APK SHA-256：Island 离线 xpromo 名称/图标与 Play Now→船只开场，Inotia3 中文协议滚动/同意→代理新闻→标题均已达并正常退出。证据在 `.local/webview-host-android/`；这是 reached-fault，不代表完整游戏兼容验收。
