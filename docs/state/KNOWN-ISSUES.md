# 已知问题与长期限制

本文件记录跨会话仍然有效、但不一定阻塞当前工作的事项。已解决项由 Git 历史保留，
不在这里累积；`CURRENT.md` 只列当前阻塞。

## 执行与平台

- **解释器覆盖**（状态：active；目标阶段：持续）：`cpu.interpreter` 是确定性参考/诊断后端，未覆盖完整 A32/Thumb-2、VFP/NEON、原子访问和异常模型；主执行后端为 Dynarmic，缺失指令必须明确失败。

<a id="rom-replacements"></a>

- **ROM 替换与覆盖**：catalog 仍有整类替换及非 native 方法覆盖，需分阶段移除，新代码不得增加。
  查询：`ogplay-cli dexvm dump-surface`，对照 ROM class_def、own method flags 和 catalog；方法见 [DexVM](../design/dexvm.md#存量-intrinsic-与支持边界)，不在文档维护清单。
- **动态代理与注解**：Proxy 已用 ROM 校验/缓存，但注解仍走受限合成类，私有 throws 字段仅保留形状；统一实现类身份与语义尚未完成。
  复核入口：`tests/dexvm/reflection_tests.cpp` 的代理/注解主题及 `tools/conformance/dalvik_tests.py` 的 004、044 用例。
- **线程与内存**：GC 全周期、直接写 ABA、直接访存卸载 quiescence 和 MCP shutdown 稳定性尚未完整验收；不宣称完整 ARM reservation 模型。
  复核入口：CPU/GC/线程主题与现有游戏关闭路径；Windows 的稳定 payload 路径尚未实跑。
- **位置服务**：位置更新订阅仍缺能力。
  复核入口：水果忍者的位置订阅路径，当前启动首错另见 CURRENT。
- **网络与 TLS**：`network_policy=allow` 才经宿主出口（启动器默认 allow，CLI 默认离线）；默认 TLS 为宿主 OpenSSL 3.5 与宿主信任根，
  Linux 无 OpenSSL SDK 时宿主引擎不可用。guest 引擎（`tls_mode=guest`，OpenSSL 1.0.1）暂不开放，启动器隐藏该项：
  正式 payload 不发布默认 CA 包 `/system/etc/security/cacerts.ogplay`（仓库只有测试根），`TrustManagerFactory.init(null)`
  因缺包失败，只有游戏自带 KeyStore 时可握手；开放需把 AOSP 4.4 `system/ca-certificates` 打包为 OGPLAYCA 随 payload 注入。
  该引擎不承诺公网，且 2/3 字节读写与 WANT 状态码歧义未修。游戏 .so 静态链接的 TLS 只获得 socket，不经宿主信任；URL 仍为替换类
  （jar: 资源、file: 未接 ROM）。SSLEngine、server TLS、AndroidKeyStore、完整 PKIX、组播成员、宿主监听、对外 IPv6 不支持。
  复核入口：`tests/runtime/guest_network_tests.cpp`、`tests/runtime/tls_trust_tests.cpp`（含 TLS-04 宿主引擎）。
- **文件与 Looper**：Java Posix 与 native 共用 PRIVATE R/RW、只读 fd 的 SHARED R 文件映射及区间校验。
  共享回写、文件执行映射、MS_INVALIDATE、跨进程文件锁、WAL/跨进程共享以及 NDK Looper 非 pipe fd 仍未实现。
  复核入口：VFS/syscall/guest_looper 主题；临时沙盒的 Dungeon Hunter `/sdcard` 路径仍待相同启动复核。

## 窗口、图形与媒体

<a id="window-media"></a>

- **退出清理**：Tales 菜单关闭仍读 `0x315f0001`；已知为根线程析构链中的失效读取，未证明是宿主 UAF 或原 APK 缺陷。
  复现：默认持久沙盒、1920×1080，菜单关闭；Dead Trigger 的 NativeActivity.onStop native futex 等待、Wild Blood 双 Activity 共享引用 CleanUp 空指针也未关闭。
- **EGL 与窗口验收**：原生 EGL 生产者仍沿单向 pacer；真实 context loss、多窗口/透明 Activity、GLES1 vertex-array 原路径及跨平台未验收。
  复核入口：原生 EGL 游戏帧推进/关闭、窗口 relaunch 和现有场景；Java EGL 双向同步不覆盖原生自建循环。
- **呈现读回**（后续优化）：实时会话的 Java EGL 窗口 swap 与 FrameService 已用 PBO+fence 异步读回，
  Metal/Vulkan 启用（RGB565 surface 先经 GPU 转为 RGBA8），D3D11 仍在生产线程同步读回；超采样仍整帧读回后在 collector 上 CPU
  降采样，可改为 GPU blit 后只读逻辑尺寸。终态是 GPU 常驻 buffer 队列（IOSurface/D3D 共享句柄/
  AHardwareBuffer）与 GPU 合成，只在截图/诊断时读回，需先把 WindowSystem 改为 GPU 合成。
  复核入口：`rom_window_integration_tests.cpp` 的 realtime GLSurfaceView 用例与 Wild Blood 菜单帧率对照。
- **软件图形**：文字整形/双向重排降级，WebP 编码、Parcel blob、硬件 Canvas 等能力缺失；不得把原样类加载当行为支持。
  复核入口：ROM 软件 Canvas/Paint/Bitmap 路径；Wild Blood 安装器、PvZ TermsActivity、NFS17 下载布局仍缺完整双侧画面对照。
- **SurfaceTexture**：Metal 缺 external：ANGLE 固定版与 2026-12 上游 main 的 Metal 均未实现（扩展关闭、无 GL 2D 来源 EGLImage、
  External 纹理与 MSL 翻译缺失），自研补丁估 4–7 工程日，经用户决定暂缓；D3D11/Vulkan 源码具备，Windows 未实测。NDK/EGL window producer 与后端切换尚未完整接入，context-loss 恢复未完成。
  复核入口：SurfaceTexture 公共队列与 Java/SwiftShader 外部纹理采样路径，范围见图形和 Android 契约。
- **音频交叉验收**：raw-resource 完整加载链、手动 step 背压写入的端到端证据、媒体主时钟/影音同步及长时听测尚不完整。
  手动消费与提前帧扣回已实现；复核入口：AudioTrack/AudioOutputPump、MediaPlayer raw resource 和游戏长播。
- **WebView 与语音**：macOS 已有同 SDL 窗口的宿主渲染、事件唤醒、IO/JavaBridge guest 线程、
  标量同步桥接、ROM JS 弹框、触摸/输入/查找/命中查询与基础 viewport；仍只部分对齐 API19。
  Island 1.5 首页和 Play Now 进入船只开场；Inotia3 中文协议可滚动、点同意后到标题，均仅 reached-fault。
  同窗口承载已用 Island 原 APK 验证全屏、窗口缩放与分类输入/星标动画；完全被其他窗口遮挡时 rAF 仍暂停；无窗口只保证快照，
  JS 使用宿主引擎时钟、manual-step 不确定。公开 snapshot 仍合成不透明背景，透明色记 UI 降级。
  完整多指/viewport/滚动/IME/暂停矩阵、JavaBridge 页面代际回收与完整 Chromium 30 转换、beforeunload、
  全屏视频自定义 View 尚未验收或未做。页面音视频直接走宿主，不经 guest 混音器。
  macOS 14+ 普通 View 共享沙盒标识 store，Cookie 双向及跨进程 localStorage/IndexedDB/持久 Cookie
  探针通过；13.x、private browsing 和临时沙盒使用内存 store，13.x Cookie 接受开关也缺宿主支持。
  数据位于宿主 Library/WebKit；复制沙盒不会复制该数据，外部删沙盒只在下一次初始化申请清理旧 store，
  删除成功才移除注册，失败重试；未证明无文件残余。完整 WebStorage origin/配额/表单/认证持久化、第三方/file Cookie 仍缺。
  macOS 14+ 已经生产认证代理接 runtime/net，上游宿主 OpenSSL 校验与远程 intercept/onLoadResource 接入；
  HTTP(S)/ws/wss、流式拦截与 VM stop 已有隔离回归；13.x 仍直连且远程拦截缺。
  离线子资源/XHR/fetch/WebSocket/EventSource/beacon/iframe 有本地服务阻断回归。
  SSL proceed/cancel、HTTP auth、下载有隔离服务验证，全部证书错误位和 guest 查询矩阵未齐。
  原 APK Inotia3 离线在 news 前的 PeppermintUtil.macAddress 重试，shutdown 超 ROM Clock deadline；未修非 WebView 路径。
  Windows/Android 仍回退 NoWebEngine，TextToSpeech 未实现。
  复核入口：[WebView 任务单](../tasks/WEBVIEW-HOST.md)、WebView 定向测试及 `.local/webview-host-proxy/`、`.local/webview-host-w2w3/`。

## 应用差异与验证边界

<a id="title-validation"></a>

- **应用模拟核心差异**：My Boy! 自动 ARM test 225 和 SRAM test 004 与同 APK API25 真机一致；属于当前应用结果，不修改核心或伪造通过画面。
  复现：同一测试 ROM 和 APK；API19 真机、更广 ROM 与跨平台仍未验。
- **文件 URL 与并发画面**：My Boy! 金手指配置重载仍有应用捕获的 IOException；并发压力下偶发局部/黑色半帧，根因未定位。
  复现：金手指导入/重载、并发运行后进入声音菜单；独占 basic 三轮通过不关闭此项。
- **Wild Blood 脚本全局状态竞争**：主线程 legacy orientation 回调（SENSOR_DELAY_NORMAL）调用 `NativeIsInAP` 执行
  UnrealScript，与 GLThread 共用进程全局 `GProperty`/`GPropAddr`，可使 `execLetBool` 读到另一属性并读 0x64 崩溃。
  API 19 同样把该监听器派发到主 Looper，属游戏固有竞争；真机概率与模拟执行变慢的放大程度未测，未选定缓解方案。
  复现：扩大 GLThread 求值后的交错窗口可稳定重现，无插桩时间歇（历史 1～2 分钟到 800 秒未出现不等）。
- **游戏路径**：各游戏当前首错、到达点及交互/退出待验继续以 [CURRENT 游戏进度](CURRENT.md#游戏进度) 为准。
  Tales 的尺寸裁剪/偶发黑屏、Bad Piggies JNI 字符串归属、Sacred Odyssey 黑色 3D 区域等尚未完成正式 title gate。
- **回归与平台**：现有测试并非全绿；受影响主题的已有失败、dalvik 输出差异和场景失败未全部闭合，不能把历史局部通过当当前全量结果。
  复核入口：CURRENT 未闭合问题与一致性工具；多数近期真实游戏验证仅 macOS，Windows/Linux、Android 退出/后台/方向仍有缺口。
- **前端交互**：Linux GUI 未接入；macOS 部分设置/挂载提示/运行分类和 Windows 新 GUI 仍缺 App 内实际点击复核。
  复核入口：导入→设置→启动→Dashboard→移除及 input look/相对鼠标；跨窗口拖放与原生文件选择验收尚不完整。
- **游戏标记**：内置颜色/自定义标记及按标记筛选尚未实现，当前仅有自动运行分类。
  复核入口：GUI 游戏库与 CLI `library list`；不把暂缓方案的数据格式当现行契约。
- **外部停滞取证**：协调器和快照已实现，可杀死真实停滞子进程的跨进程 OS 触发限时落盘仍缺验收。
  复核入口：按排障手册构造受控停滞并从独立进程触发，不能用普通 diag.snapshot 替代。

## 构建与依赖

- **Linux NativeBN**（状态：planned；目标阶段：待定）：Linux 无宿主 OpenSSL SDK，NativeBN 不可用（BN_new 抛 UOE 并记账 `dexvm.native_bn.unavailable`），BigInteger/BigDecimal 相关路径在 Linux 上明确失败。
- **Linux 窗口依赖**（状态：planned；目标阶段：待定）：Linux 无显示环境可使用 SDL Unix-console；可见窗口构建仍需要 X11 或 Wayland 开发依赖。
- **hosted CI**（状态：active；目标阶段：持续）：hosted CI（`.github/workflows/ci.yml`）已在 GitHub Actions 运行；最近 3 次 main 推送（2026-10-11、10-12）均在约 1–2 分钟内失败，原因未诊断。本地与测试机结果不替代 hosted CI 状态。
- **doctest 配置警告**（状态：upstream；目标阶段：持续）：doctest 2.4.11 在 CMake 4.x 配置期产生上游旧 policy deprecation warning，不影响 warnings-as-errors 编译与测试。
