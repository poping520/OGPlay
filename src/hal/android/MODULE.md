# 模块：hal/android

## 职责

实现 Android 宿主专属 HAL 适配。POSIX 通用部分直接复用 `hal/linux`，这里只放 Android
与 Linux 行为不同的实现。

## 依赖与边界

- 可依赖公开 HAL 接口、SDL3、Bionic 与 NDK 宿主 API；`<android/*>` 只能出现在本目录及
  `frontend/android`。
- 不包含 guest、游戏语义。仅宿主 WebView 是调用 Android framework 运行 guest 内容的例外，限于 HAL 离屏网页接口；其他 guest 能力仍不走宿主 framework。
- `HostExecutableDirectory` 读取 Java 外壳发布的 `OGPLAY_ANDROID_RUNTIME_DIR`（其下有
  `data/`），未发布时明确失败；`/proc/self/exe` 在 Android 上指向 `app_process`，不可用。
- `HostExecutablePath` 由运行目录派生，不代表真实可执行文件；Android 不派生子进程。
- `HostUserDataDirectory` 读取 `OGPLAY_ANDROID_USER_DATA_DIR`，未发布时返回空。
- `HostPreferredLocale` 读取 `OGPLAY_ANDROID_LOCALE`（`language[-COUNTRY]`），未发布时返回空；
  启动器进程没有 SDLActivity，不能用 SDL 查询 locale。
- `host_resolver.cpp`：Bionic 没有 getaddrinfo_a，`ResolveCancellable` 在分离线程上解析，取消后调用方立即返回。

## 启动器切换

`close_dialog.cpp` 在 SDL 线程经 JNI 调用 `GameActivity.confirmClose` 并等待回答，对话框无法显示时抛错。
`host_text.cpp` 在 SDL 线程经 JNI 调用 `GameActivity.textMask`，由 `HostText.java` 用与对话框相同的字体绘制按键提示的文字。
`launcher_task.cpp` 经 JNI 调用 `GameActivity.showLibrary`，供关闭确认框的“回到游戏库”选项把启动器任务带到前台；
游戏随后按切到后台处理而暂停，失败时留在游戏内。SDL 窗口代码只包含它的平台无关声明，`<jni.h>` 不出现在 hal 根目录。

## 运动输入

`motion_sensors.cpp` 用 SDL Android sensor 后端读取用户运动输入，线程、快照、后台及按需启停规则见
[HAL 契约](../MODULE.md)。传感器数据与触摸同属输入，不接入模拟设备之外的系统服务；不含 guest 坐标换算。

## 离屏网页接口

Java 引擎只在 `android/app`，本模块通过 JNI 传递 UTF-8 命令、拥有型像素与值型事件；
不暴露平台句柄。创建与普通操作排到 Android 主 Looper，创建 View 的等待由上层释放 VM execution lock；
存储创建只异步排队，不在仍持 VM 锁的工厂中等待。宿主回调不进入 guest；空队列变非空只调用 SetEventWake。
JavaBridge 用 addJavascriptInterface 的宿主后台线程等待值型回复，回复、资源、导航决策与销毁绕过普通命令队列。
资源回包经 JNI Send→command→UI.post，在独立于 SDL 游戏线程的 Android 主 Looper 完成 shouldInterceptRequest 的 future；不经 SDL 帧节拍等待，因此 WaitHostEvents 保持 SleepPreciseNs。
JNI 回调按代际注册表找实例，销毁完成所有未决等待、移除脚本与接口，再释放 WebView/Presentation/VirtualDisplay/ImageReader。

`Touch` 在普通命令队列中向 WebView 派发触屏手指 MotionEvent，`Pointer` 复用同一派发入口。
首次按下用宿主 uptime 定基准，后续采样保留相对时间与触点身份。没有按下的后续事件丢弃；
新手势、暂停、隐藏、销毁或渲染进程退出时，向尚未结束的手势发送包含剩余触点的 CANCEL。
宿主消费长按并关闭触感反馈，隐藏的 Presentation 不提供长按选字或菜单。多指事件照常派发，双指缩放与比例回报不支持。

截图承载是私有 VirtualDisplay + 不可聚焦的 Presentation + RGBA ImageReader，不创建物理显示器上的网页叠层，
不抢 SDL 焦点。只在新图像到达且 View 可见/Activity 前台/未暂停时读回，上限 30 FPS；静止页面不轮询捕获。
帧按 stride 复制并反预乘为顶部起始 ARGB32，guest Bitmap/Canvas 负责最终合成。VirtualDisplay 仅在宽高变化时一并应用 density，
布局前的 1×1 占位配置仍更新可见性。仅改 density 的 resize 会让 Android 15 的显示变更过渡等待超时，阻塞后续窗口更新。
Activity pause/resume 与 guest pause 共同控制可见性/媒体和页面 shim；配置变化由既有 GameActivity 保持实例并接受后续 configure，QUIT_GAME 沿原退出路径回收。
公开系统引擎自身仍可能有后台计时或 GPU 活动，不承诺网页 manual-step 确定性。

ProxyController 是 :game 进程级配置，一个进程只运行一个游戏，随机回环地址、端口、凭据与 realm 在 VM 生命周期固定。
加载前等待 setProxyOverride 完成；removeImplicitRules 取消隐式回环旁路，不加 DIRECT。
认证只在 host/realm 精确匹配且 useHttpAuthUsernamePassword 为真（本请求 first attempt）时应答；
本请求凭据被拒后的挑战 cancel 并记结构化警告，不以代际限制其他请求/profile；不写 WebViewDatabase。
本监听地址的任何端口在 shouldInterceptRequest 直接拒绝，重定向与 ws 未经过该回调时由共享代理兜底。
内存代理证书通过公开 getX509Certificate/getEncoded 取 DER，仅完全一致放行；其他 SSL 错误转 guest Handler，上游证书校验与决策仍归 runtime/webview。

普通 profile 使用 MULTI_PROFILE，身份由可信沙盒绝对路径与沙盒内随机 marker 派生；数据实际在应用私有的
app_webview_ogplay-game，独立于启动器默认数据目录。WebView 124 的 deleteProfile 不允许删除本进程已加载的 profile，
即使所有 WebView 已销毁仍抛 IllegalStateException；因此 private/临时沙盒工厂明确不可用，交上层 NoWebEngine 并记账。
首次加载 profile 前读取应用私有目录的原子登记表，按规范化沙盒路径/marker 清理失效的自有持久 profile 和
ogplay-tmp-* 残留；保护当前 profile，未登记的持久 profile 只在使用时补登记。登记表损坏时保留持久 profile；
删除失败记警告、继续启动且本次不加载失败项，不触及启动器 store。

## 测试

构建与打包见 `android/MODULE.md`；定向自检可在 AVD 运行，真实设备/完整交互矩阵仍需外验。

## SDL surface 屏障

`native_surface.cpp` 导出 GameActivity 的 surface 生命周期 JNI 接缝，状态与 SDL window
使用同一 HAL 实例。Java 在进入 SDL surface 回调前使句柄失效，在本线程退役 EGL window surface 并归还
attachment；其间不持有 SDL Activity mutex。SDL 完成 changed 且尺寸非零后才开放
新代际发布。onPause 在暂停 guest 之前先执行同一屏障，避免 guest 挂起后仍持有旧 surface。
