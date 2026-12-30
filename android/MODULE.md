# 模块：android

Android 宿主工程（Gradle 根），只含 Java 外壳和打包配置。C++ 留在 `src/`，由根
`CMakeLists.txt` 构建；Gradle 不维护第二份原生源码或数据清单。

## 职责

- `launcher/`：主进程入口。`LauncherActivity` 在 WebView 中加载运行数据里的 `webui/gui`：页面只经私有 https 源
  由 `shouldInterceptRequest` 从运行目录提供，其他请求与导航一律拒绝，不开放文件/内容访问；注入的桥接脚本定义
  `window.rpc`，经 `LauncherBridge` 进入 `libogplay_launcher`。返回键先交给页面的 `ogplay-back` 事件，页面未处理才退出。
  文件与目录用 SAF（`ACTION_OPEN_DOCUMENT` 不限类型 / `ACTION_OPEN_DOCUMENT_TREE`）选取后不复制：文件保持打开
  （只留最近一个）、以 `/proc/self/fd/<n>` 交给原生层；目录登记为 `SafTrees` 句柄，原生导入时列出并逐个打开文件。
  启动时清掉旧版本留在 cache 的副本。导出文件用 `ACTION_CREATE_DOCUMENT` 询问位置后由 Java 侧写入，写入失败删除未完成的文件。
  系统不允许选存储根、Download 根及 `Android/data|obb`，需选其下的目录。
  Android 的 webui 构建只有触屏布局：手机锁竖屏，平板（最小宽度 ≥ 600dp）跟随用户旋转、横屏为分栏布局，视口固定设备宽度、不可缩放；API 30+ 全面屏绘制，
  状态栏/导航栏高度经 `__ogplayInsets` 写成 CSS `--safe-top/--safe-bottom`，只有软键盘缩小视图，WebView 不再收到 insets。
  debug 包开启 WebView 远程调试（chrome://inspect）。启动只显示页面自己的闪屏：窗口底色与页面一致，Android 12+ 的
  系统启动画面不带图标；运行数据准备超过 0.8 秒（安装或升级后首次解压）才显示状态文字。
- `game/GameActivity`：`:game` 进程，继承 `SDLActivity`，发布运行目录、用户数据目录和 locale 环境变量后进入
  `SDL_main`；参数为启动器启动计划的完整 argv。一个进程只运行一个游戏，结束即退出进程。游戏在独立任务（singleInstance）：
  启动器以 `RESUME_GAME` 把它带回前台（游戏已结束时该意图直接结束），以包内广播 `QUIT_GAME` 请它退出（`nativeSendQuit`，
  走与关闭确认相同的退出流程，后台时也能唤醒）；运行中不再启动另一个游戏，否则只会回到原游戏。
- `runtime/RuntimeData`：把 assets 的 `data/` 按安装版本原子解压到私有目录，供原生层按普通
  文件读取；`publishEnvironment` 发布两个根目录与 `OGPLAY_ANDROID_LOCALE`。

GameActivity 使用 SDLSurface 扩展禁用 SDL 为检测方向常驻的加速度订阅；DisplayListener 将
真实显示旋转变化（含 180°）交给 SDL 原有 onNativeRotationChanged。方向锁定规则不变，
运动输入只由 HAL 的按需传感器打开，后台/零 guest 订阅时不保留 SDL 外壳隐式订阅。
SDL block-on-pause 关闭，暂停 guest/Clock 和按需资源由既有前端生命周期处理；不在 SDL PollEvent 内等到恢复才交付后台通知。

## 构建约定

- `minSdk` 29、`targetSdk`/`compileSdk` 36，只打 `arm64-v8a`；NDK 固定 r30。
- 默认使用 Dynarmic。Gradle 属性 `ogplayCpu=jit` 仅为应用选择 [FastArm JIT](../src/fastarm/src/jit/MODULE.md)，
  不链接 Dynarmic 或 FastArm 静态解释器。应用进程须允许同一 memfd 的 RW、RX 双映射，
  验证须覆盖 `:game` 的 SELinux 域。构建命令见[开发参考](../docs/playbook/DEV-REFERENCE.md#arm-客体执行后端)。
- 版本统一取自根 `version.properties`：`versionName` 是显示版本号，`versionCode` 是每次发布递增的
  整数（1–2100000000）；CMake 与 Gradle 各自读取该文件，不互相解析构建脚本。APK 的 versionName 与文件名用
  `cmake/BuildVersion.cmake` 的构建版本，测试版为下一次版本的 `-dev` 预发布号；versionCode 不随测试版变化。
- Release APK 命名为 `OGPlay-v<构建版本>-android-arm64.apk`，输出到 `app/build/outputs/apk/release/`。
- SDL Java 源码直接引用 `third_party/SDL/android-project`，不复制；SDL Java 与原生库版本
  因此始终一致。
- `externalNativeBuild` 构建 `ogplay_android`、`ogplay_launcher` 与 `ogplay_stage_data`；启动器页面来自
  `webui` 的 `npm run build:android`（输出 `data/webui/android/gui`，平台标记 Android），缺失或哈希不符时构建失败。运行库由 CMake 放到
  库输出目录，运行数据放到 `build/generated/ogplay-assets/data`，assets 合并排在原生构建之后。
- guest 网页后端固定 `androidx.webkit:webkit:1.10.0`（Google Maven），关闭传递依赖，不引入其他 AndroidX 组件；许可证由统一 credits 清单发布。
- 原生 STL 固定 `c++_shared`：`ogplay_core` 的 C++ 接口跨动态库。
- 只改 C++ 时可用 CMake 预设 `android-arm64` 编译原生代码，不经 Gradle。

## 宿主行为

- 声明 `appCategory=game`，在大屏上保留游戏的方向约束；`enableOnBackInvokedCallback=false`
  并让 SDL 捕获返回键（官方称该退出方案是临时的）。系统返回键/手势不交给 guest，由 hal 转为关闭请求，
  与桌面关窗一样弹出关闭确认。
- `CloseDialog` 按启动器样式自绘关闭确认（配色与 `src/hal/close_dialog_style.h` 一致，拉丁字体用随运行数据打包的 SN Pro），
  保持游戏的全屏状态。返回键或点卡片外部即取消，接键盘或手柄时默认焦点也是取消。启动器请求退出或 Activity 销毁时
  直接收起对话框，不让 SDL 线程继续等待。“回到游戏库”经 `showLibrary` 以启动器的 launch intent 把其任务带到前台，游戏进程留在后台并暂停。
- 仅宿主 WebView 是调用 Android framework 运行 guest 内容的例外，限于 HAL 离屏网页接口；其他 guest 能力仍不走宿主 framework，guest 仍只看到 API 19。

明文 HTTP 因 guest 旧网页需要而对整个应用开放（usesCleartextTraffic=true）。公开 network security config
只有应用/域名规则，不能按 :game 进程或 WebView 实例限定；guest 域名不固定，不能用白名单代替。启动器只加载
私有 https 源、更新检查只用 HTTPS，不发起明文请求；网页外链由外部浏览器处理。

## 验证

`./gradlew assembleDebug` 产出 APK，再用 `zipalign -c -P 16` 检查 16 KB 对齐。运行行为需要
AVD 或真机，见 [当前限制](../docs/state/KNOWN-ISSUES.md#title-validation)。

Debug 构建启用 `OGPLAY_ANDROID_WEBVIEW_SELFTEST`，可把单个 `--webview-selftest=online` 或
`--webview-selftest=offline` 参数传给非导出的 GameActivity；只运行宿主 fixture，不运行 guest APK、
不修改游戏库。在线自检还验证两个持久 profile 的独立认证及错误凭据防循环。结果写 HostUserDataDirectory 下 `webview-selftest-<mode>.json`。Release 不编入该入口。

可执行自检入口：`python3 tools/android/webview_selftest.py --serial <avd> --out .local/webview-host-android`。
仅接收显式 AVD，要求 userdebug 的 adb root；发现已有 :game 进程则拒绝运行，不替换正在运行的游戏。
默认 both 模式随后以独立 debug-only Activity 在 :game 冷进程验证登记表/持久数据保留与清理，仅使用自检专用目录，
登记表损坏测试结束后恢复原登记表；Release 不包含此 Activity。
平台无关代理/HostWaiter/NET 可单独构建 `ogplay_android_webview_tests`，把二进制及其动态依赖推至 AVD 的
临时目录，以 `-tc='*WebView*,NET-07*,NET-08*'` 运行，不使用 instrumentation。

GameActivity 的 SDLSurface 扩展在 surfaceChanged/surfaceDestroyed 调用 SDL 原实现前
执行 native 失效屏障；SDL 返回后仅在 surface 尺寸有效时开放新代际。onPause 在原
生命周期前执行同一屏障，onResume 只重新发布仍有效的 Surface。屏障等待的是 GL owner
退役宿主 EGL window surface，不是 guest onPause；因此不依赖 VM 锁、guest Clock 或
后台恢复。原生运行入口有 run-report 时保存同目录结构化 last-run.log，GPU 切换日志
无需开启会强制 CPU 帧的诊断模式。
