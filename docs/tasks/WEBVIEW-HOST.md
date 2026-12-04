# 任务：宿主系统 guest WebView

目标：ROM WebView 原样运行，经 WebEngine 与 HAL 离屏网页接口，逐步对齐 API19 系统 WebView。
依赖：src/guest/webview/MODULE.md、src/hal/MODULE.md、src/hal/macos/MODULE.md；既有 VFS、Skia Canvas、ROM Looper。
范围决定已经批准，见 AGENTS.md；不新增 ADR。现代引擎不等于 Chromium 30 行为完全一致。

## 阶段与验收

- W1 macOS 核心：每 View 实例、释放、离屏 RGBA 与失效、密度/viewport、触摸滚动焦点、导航/历史/Bundle、页面/标题/进度/错误回调、evaluateJavascript JSON 返回、JS/DOM storage/UA 设置、背景、本地协议/相对资源/XHR/localStorage。先验证隐藏降频与 SDL 主线程派发。验收用本地 HTML 的定向单元测试及 Island 1.5、Inotia3 原 APK reached-fault；不作为 title gate。
- W2 交互桥接：依赖 W1；同步 JavaBridge（注解/targetSdk/线程）、JS 弹框/console/新窗/全屏、intercept/resource 回调、IMMS 文本输入、hit test/尺寸/缩放/查找/Picture。验收覆盖同步返回与线程、对话框和输入实际效果。
- W3 网络数据：依赖 W1；network_policy 全请求约束、TLS/HTTP auth、下载、定位拒绝、Cookie 双向同步、沙盒持久化/缓存清理。验收用隔离本地服务及独立沙盒，覆盖离线子资源阻断与重启持久化。
- W4 平台：依赖稳定 HAL 接口；Windows WebView2、Android 宿主 WebView。各自验证合成、输入、生命周期与隔离；Linux 暂缓并继续回退 NoWebEngine。

## 第二轮状态（macOS）

W1、W2、W3 都是 **部分完成**；没有将接线或现代 WebKit 自带行为视为 API19 完成。
无提交。证据目录 `.local/webview-host-w2w3/`；W1 历史证据保留在 `.local/webview-host-engine/`。

### W1 遗留

| 项目 | 状态 | 已交付及缺口 |
| --- | --- | --- |
| 1 承载窗口 | 部分完成 | WKWebView 在游戏 SDL 内容视图下承载，移除独立透明窗；原型无遮挡 166 次/3 秒，遮挡只增加15次后暂停，全屏 Space 继续推进。无 SDL 窗口只离屏快照，rAF 可能暂停；原 APK 全屏未实测。 |
| 2 空闲轮询 | 完成 | 空转非空时经 Looper scheduler 代际事件唤醒，弱 Runnable 排空，移除16ms循环；定向检查无周期 Poll 消息。原 Looper 和 GC owner 路径保持线程归属。 |
| 3 线程安全 | 完成 | owner/callback 表共用锁，命令持共享实例租约；GC sweep 在发起收集的宿主线程、VM execution lock 内退役，UI 释放派发到主队列。销毁后的迟到 IO/Bridge 回复丢弃。 |
| 4 像素传输 | 完成 | 同尺寸 guest int[] 复用，有对象身份断言；宿主 vector 回收。仍保留必须的宿主→guest→Bitmap像素复制，无零拷贝承诺。 |
| 5 历史 | 部分完成 | back/forward/reload 使用引擎列表，snapshot/Bundle 带真实列表与 interactionState；实际恢复至加载完成/标题已验证。clearHistory、same-document、取消/重定向、bfcache/表单完整矩阵未齐。 |
| 6 viewport/背景 | 部分完成 | 基础 wide/overview、meta width/initial-scale 和初始缩放有断言；非完整 C30 算法。公开 snapshot 不能保持透明背景，已明确 UI 降级记账，未采用私有 API。 |
| 7 资源线程 | 完成（本地路径） | shouldInterceptRequest/本地读取在独立 guest IO HandlerThread，onLoadResource回View Looper；线程断言通过。HTTP(S) 尚无回调，见 W3-1。 |

### W2 交互桥接

| 项目 | 状态 | 已交付及缺口 |
| --- | --- | --- |
| 1 JavaBridge | 部分完成 | prompt异步完成承接同步JS返回，独立Bridge guest线程、基础int/long/double/string/bool/null/undefined、异常、下次文档生效和target>=17过滤接入；同步标量/线程/异常/延迟remove/高target负例通过。注解正例、完整C30转换/对象数组/页面代际回收尚缺验收。 |
| 2 Chrome/UI | 部分完成 | ROM JsDialogHelper/JsPromptResult 默认与接管路径、console回退、实际popup+WebViewTransport/关闭、favicon接线；默认ROM alert实际弹出/点按钮返回、prompt接管/新窗有回归。beforeunload、全屏视频未做；favicon缺失记账。 |
| 3 触摸 | 部分完成 | 注入Touch/TouchEvent与鼠标click合成、单指顺序、防默认、cancel/嵌套拖动有回归；pinch/fling已接线，多指缩放和长时惯性边界未验。 |
| 4 滚动 | 部分完成 | 页面/ROM View scroll双向、基础范围/尺寸、pageUp/down/fling接线；nested滚动/原协议页实测。完整物理像素缩放、滚动条/computeScroll组合未齐。 |
| 5 输入 | 部分完成 | 焦点经本地IMMS，InputConnection提交/composing替换/删除有回归，物理KeyEvent路径已接。contenteditable composing、selection/按键默认行为矩阵未齐。 |
| 6 查询 | 部分完成 | 基础hit、FindListener、尺寸/缩放有回归；node href/image/hasImages、Picture视口像素、WebArchive接线未逐项验收；save/restorePicture明确失败记账。 |
| 7 生命周期 | 部分完成 | 每实例媒体/JS动画暂停、全局timer暂停、destroy/finalizer清理、freeMemory接线；无宿主回复的storage查询在VM退出取消、GC已退役Bitmap后finalizer不重复recycle均有回归。媒体/动画跨页及新实例暂停矩阵未验，页面音频不经guest mixer。 |

### W3 网络数据

| 项目 | 状态 | 已交付及缺口 |
| --- | --- | --- |
| 1 代理/全请求拦截 | 部分完成（评估），生产未做 | 隔离本地HTTP/HTTPS CONNECT与精确代理叶证书挑战原型通过；14+公开API可行，无需提版本。生产HAL回环入口、runtime/net上游、OpenSSL MITM/上游校验/逐请求IO回调未做；实际所有版本仍引擎直连。见PROXY-EVALUATION.md，不改写AGENTS现行网络契约。 |
| 2 离线 | 部分完成 | 本地服务验证子资源/XHR/fetch/WebSocket/EventSource/beacon/iframe均无连接，子资源不报client主错误；主框架ERROR_HOST_LOOKUP已有回归，navigator.onLine/设置跨文档接入。完整绕过矩阵与13.x未验。 |
| 3 HTTP认证 | 部分完成 | WK challenge→guest HttpAuthHandler，默认cancel、Basic隔离服务接管通过；Database凭据仍进程内，持久化/Digest/retry全矩阵未验。 |
| 4 SSL | 部分完成 | 隔离HTTPS自签cancel/proceed通过；实例host/port/证书接受缓存、clearSslPreferences、certificate接线。全部SSL错误位、guest证书查询及代理上游SSL仍缺。 |
| 5 下载 | 完成（定向边界） | 不可显示响应或attachment取消导航、发5字段DownloadListener事件；隔离HTTP attachment测试通过。复杂重定向/下载边界未扩大验收。 |
| 6 定位 | 部分完成 | origin权限回调/进程内记忆，授权仍POSITION_UNAVAILABLE，不访问宿主；有回归。权限持久化/全部watch时序未验。 |
| 7 Cookie | 部分完成 | 普通View与CookieManager共享WK store，set/get/移除、document.cookie双向有回归；14+accept策略接线。第三方/file、HTTP Set-Cookie全矩阵、13.xaccept开关降级未齐。 |
| 8 持久化 | 部分完成 | 14+标识store绑定沙盒，旧localStorage文件只读按origin迁移，无全origin注入/逐次镜像重写。独立进程验证localStorage/IndexedDB/持久Cookie、sessionStorage不跨进程、private空、删除沙盒重建空。13.x/临时沙盒只内存；旧外部store只下次初始化申请清理，无残余未证。WebStorage.deleteAllData/clearCache接线，其余origin/用量/配额/表单/认证持久化未做。 |

W4 Windows/Android 后端未做，Linux继续回退NoWebEngine，范围不变。

## 验收记录与下一边界

- build/dev ogplay_tests 仅WebView/新VFS边界及实际变更的定向用例，默认threaded；格式化后构建，
  首次回归的失败与后续针对性修正复测均保留，不重跑全量或双后端。
- BootDex build/check、release ogplay-cli、capabilities check有证据；详细日志及通过计数见本地CONCLUSION。
- Island 1.5：cp-cR独立沙盒，首页正常，MCP点击Play Now进入船只开场，shutdown退出0；
  原APK全屏动画未验，不以原型替代。
- Inotia3：启动等待增加宿主UI泵，storage shutdown查询可取消；协议可滚动，MCP同意后进入开场，
  关闭news overlay到Touch to Start标题，shutdown退出0。既有AES/SDK日志未处理，无新阻断首错。
- 两款仅reached-fault，未做title gate/golden三轮，原标题后玩法/声音不在本次结论内。

后续先做生产代理与请求归属/上游校验，解决外部store删除绑定，再收敛W2/W1未齐矩阵。
目前没有需要用户决定的提版本或私有API事项；未做项仍是工程缺口，不视为批准改变目标。

## 验证入口

- `python3 tools/bootdex/build_bootdex.py build` 与 `check`
- build/dev `ogplay_tests -tc='*WebView*,VFS sandbox host service*'`，仅threaded
- 网络/重启探针按 `tests/dexvm/android_webview_network_tests.cpp` 指定的隔离目录/端口环境变量运行
- release原APK，MCP截图/点击/状态与shutdown；完整身份和命令在证据reproduction.json
- `python3 tools/capabilities.py check`
