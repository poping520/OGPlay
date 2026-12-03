# 模块：guest WebView provider

API 19 ROM 的 `WebViewFactory` 通过固定类名加载 OGPlay 的 Java provider。工厂入口转发到
`org.ogplay.webview.WebServices`，由它创建每个 View 的 provider 并持有进程内 WebKit 服务。
`android.webkit` 公共 API 和线程检查由原版 ROM 执行。BootDex 的编译期声明来自 API 19 ROM
接口，构建时剔除。

`Provider` 经 `WebView.PrivateAccess` 接入 ROM View 协议，持有设置、客户端、JS 接口登记、
缩放和查找状态。所有引擎操作通过 `WebEngine`，事件在 View 所属 Looper 交付。

## 支持边界

目标是对齐 Android 4.4 系统 WebView（Chromium 30 内核）的 `android.webkit` 行为，作为通用能力，
不按单个游戏裁剪。页面由宿主系统 WebView 引擎执行（`HostWebEngine`）：macOS WKWebView、
Windows WebView2、Android 宿主 WebView。Linux 以及宿主无可用引擎时使用 `NoWebEngine`，并在日志中
注明所选引擎。目前 macOS 已接入 `HostWebEngine`；其余平台仍使用 `NoWebEngine`。

## 宿主引擎不变量

- ROM `WebView` 与应用类原样运行；宿主引擎只经 `WebEngine` 接缝和 HAL 离屏网页接口接入，
  不暴露 native handle，HAL 不含 Android 语义。
- 画面：宿主引擎离屏渲染，像素在 `onDraw` 经 Canvas 绘入 guest 合成，不把原生视图叠在宿主窗口上。
  CSS 尺寸按 Android 4.4 规则换算（`devicePixelRatio` 为 density），viewport 遵循 `WebSettings`。
- 内容：`file:///android_asset/`、`file:///android_res/`、本地文件、`content://`、`data:`、
  `loadDataWithBaseURL` 和 `shouldInterceptRequest` 的数据只经 guest VFS 或 guest 回调提供，不暴露宿主文件系统；
  交给应用的 URL 还原为 guest 原写法。
- 网络：跟随 `network_policy`。离线时拦截全部远程请求并报 `ERROR_HOST_LOOKUP`；`allow` 时由引擎直接联网，
  TLS 由引擎负责，不经 `runtime/net`。
- 存储：localStorage、IndexedDB、Cookie 和缓存按沙盒持久化（对应 Android 的 `app_webview`），
  guest `CookieManager` 与引擎 Cookie 存储一致。
- 线程：引擎调用在宿主 UI 线程执行，事件投递到 View 所属 Looper；JS 接口方法按 Android 语义在
  JavaBridge 线程调用。
- 时间：页面内 JS 计时使用引擎自身时钟，不经统一 Clock；manual-step 下网页内容不保证可复现。

## 离线引擎

`NoWebEngine` 维护页面生命周期和历史，网络导航产生 DNS 失败，本地导航检查 guest 内容并在
成功时记录显示降级。绘制仅填充背景色。JS 请求记账，页面和脚本均不执行。销毁取消待交付
的加载和查找，释放客户端及 JS 接口引用。Cookie、存储配额、地理权限和认证数据仅存在于 guest
进程内，不引入宿主浏览器、网络或存储服务。

## 当前宿主接入范围

`HostWebEngine` 每 View 拥有一个 HAL `WebContent`，native 只绑定该 guest 类声明的 native 方法。
宿主事件与资源请求进入线程安全队列，弱引用轮询任务在 View Looper 交付；native 不重入 guest。
销毁取消轮询并释放引擎，GC 的 owner sweep 同样释放宿主资源，原版 WebView/应用类不变。
HAL ARGB 像素转入 Bitmap，在 ViewDelegate.onDraw 经软件 Canvas/Skia 合成。

已接入本地协议、相对资源/XHR、页面事件、JSON JS 求值、点击、拖动滚动、焦点、基本历史与 Bundle、
loadData（含远程 baseURL）、JS/UA 配置及默认密度尺寸。file/content 入口只从 guest Context/VFS 取内容，
内置 file 协议被宿主规则阻断。localStorage 使用引擎原生 Storage；首次进入 origin 从 guest
app_webview/localstorage.json 恢复，修改结果回到 guest 文件；private browsing 不读写该文件。
引擎操作按序排队，JS 求值完成后才执行后续导航，避免页面切换丢失注入数据。

W1 仍为 partial：完整 API19 viewport/overview/缩放、嵌套元素触摸滚动、透明背景效果、跨 View Storage
一致性、资源回调的 IO 线程语义和完整导航取消/重定向时序尚未验收。历史恢复重新加载文档，
不恢复 JS 堆或表单现场。资源目前在 View Looper 读取；JavaBridge、完整 Chrome/IMMS、Cookie/IndexedDB/
缓存持久化及其他平台按任务单继续，不据宿主现代引擎推断 Chromium 30 等价。
