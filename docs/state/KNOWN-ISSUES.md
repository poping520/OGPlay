# 已知问题与长期限制

本文件记录跨会话仍然有效、但不一定阻塞当前工作的事项。已解决项由 Git 历史保留，
不在这里累积；`CURRENT.md` 只列当前阻塞。

## 执行与平台

- **解释器覆盖**（状态：active；目标阶段：持续）：`cpu.interpreter` 是确定性参考/诊断后端，未覆盖完整 A32/Thumb-2、VFP/NEON、原子访问和异常模型；主执行后端为 Dynarmic，缺失指令必须明确失败。
- **Linux x64 Dynarmic 跨页回调的浮点状态**：`tests/cpu/dynarmic_tests.cpp` 的
  `Dynarmic page memory preserves floating exceptions through fast and clobbering fallback paths`
  在跨页读、写回调主动设置宿主 FE_INVALID 时，VMRS 和 FPSCR 均读到 3（预期 2），页内路径通过。
  `56929b3d` 回调基线与 Linux 独立读表版本均复现，证据见 `.local/linux-l2/{baseline-fp,tests-with-fp}.log`。

- **Temple Run 1.6.2 启动竞争**（状态：active）：macOS Dynarmic 下启动约 2 秒时偶发 SIGSEGV，30 余次启动中约 8 次。
  界面线程调用 `nativeActivityIndicatorStyle` 时 Unity 的设置对象尚未创建，`libunity.so+0x3dfae4` 读空指针加 0x78。
  FastArm JIT 下 20 余次启动未出现，但竞争仍在。未查明原机为何不触发。

<a id="fastarm-performance"></a>

- **FastArm 性能**：M1 Pro 上，P8 相对 P7 的《Wild Blood》国王村和 MC3 第一关帧率分别提高 18.6% 和 5.0%，
  均未达到 20% 的目标，`game-wide` 吞吐下降约 6%。P9 在 P8 基础上把 Probe 3D（`workload=2`）从约 68 提高到约 78 FPS，
  超过 P7 的约 71 FPS；同两款游戏分别再提高约 1% 和 5%。两款游戏每版各测一个约 20 秒的窗口。
  继续调整晋升策略、字典大小和组合长度已无可测收益。iPhone 上的性能、持续运行降频和代码页占用尚未验证。

<a id="ios-host"></a>

- **iOS 宿主（IOS-1）**：普通签名 FastArm 在 iPhone 15 Pro Max（17.3.1）上运行《登山赛车》和《粘粘世界》时，
  GLThread 曾报 `No config chosen`，接入 Darwin RGB 存储后待复验；《神庙逃亡 2》可进入跑酷画面，但角色显示异常，
  Unity 反复报告 `GamePlayer.Update` 空引用，另有大量 EGL NV 时钟扩展缺失日志。
  Dynarmic 验证集中在 iPhone 11（iOS 16.2，TrollStore）；iOS 14 真机、越狱 rootful/rootless 差异及长期运行没有单独的验证记录，
  Metal 直接呈现仅在 MC3 片头确认进入 GPU 路径，guest WebView 代理需 iOS 17。UIKit 失活回调返回前不保证 Activity 已挂起。边界见 [ios](../../ios/MODULE.md)。

<a id="rom-replacements"></a>

- **ROM 替换与覆盖**：catalog 仍有整类替换及非 native 方法覆盖，需分阶段移除，新代码不得增加。
  查询：`ogplay-cli dexvm dump-surface`，对照 ROM class_def、own method flags 和 catalog；方法见 [DexVM](../design/dexvm.md#存量-intrinsic-与支持边界)，不在文档维护清单。
- **动态代理与注解**：Proxy 已用 ROM 校验/缓存，但注解仍走受限合成类，私有 throws 字段仅保留形状；统一实现类身份与语义尚未完成。
  Linux threaded 定向检查中，`Field runtime marker annotations dispatch on both backends` 的最后一处宿主异常类型断言失败：预期 JavaLinkageError，应用 ClassLoader 路径实际抛 VmJavaThrow（NoClassDefFoundError: Lunavailable/JarFile;）；其余注解断言通过。尚未建立改动前基线，不据此修改断言或宣称整组反射通过；证据 `.local/linux-phase1-20261205/tests-annotation-regression.log`。
  复核入口：`tests/dexvm/reflection_tests.cpp` 的代理/注解主题及 `tools/conformance/dalvik_tests.py` 的 004、044 用例。
- **线程与内存**：GC 全周期、直接写 ABA、直接访存卸载 quiescence 和 MCP shutdown 稳定性尚未完整验收；不宣称完整 ARM reservation 模型。
  复核入口：CPU/GC/线程主题与现有游戏关闭路径；Windows 的稳定 payload 路径尚未实跑。
- **位置服务**：位置更新订阅仍缺能力。
  复核入口：水果忍者的位置订阅路径，当前启动首错另见 CURRENT。
- **网络与 TLS**：`network_policy=allow` 才经宿主出口（启动器默认 allow，CLI 默认离线）；
  ROM Conscrypt native 固定使用宿主 OpenSSL 3.5 与宿主信任根，guest TLS 引擎和 tls_mode 已退役。
  CRL 仅支持工厂解析和 DER 编码；通用 BIO 操作、撤销检查未绑定。
  默认协议升级得到的 TLS 1.2/1.3 会话不在 Java 默认 enabled 集合中，ROM 缓存检查不复用它们；
  显式启用 TLSv1.2 可复用 TLS 1.2 会话，保留 ROM 策略。
  X509 除 RSA、EC、DSA 外的公钥走 ROM 的 KeyFactory/OID→编码公钥兜底；通用 PKIX、撤销查询、SSLEngine、
  server TLS、channel ID、renegotiate、AndroidKeyStore 不支持。AndroidCAStore 仍是只读 OGPLAYCA
  视图，正式 payload 不发布测试根；它不控制默认宿主信任。游戏 .so 自行加载或静态链接的 TLS
  只获得 socket，不经宿主信任。URL 仍为替换类（jar: 资源、file: 未接 ROM）；组播成员、宿主监听、
  对外 IPv6 不支持。Windows 本次未编译未实测。
  复核入口：`tests/runtime/guest_network_tests.cpp`、`tests/runtime/tls_trust_tests.cpp`、
  `tests/runtime/guest_crypto_certificates_tests.cpp`。
- **文件与 Looper**：Java Posix 与 native 共用文件映射、共享回写、fd 变更刷新与 EOF 门控，MS_INVALIDATE 校验锁页。
  文件执行映射、重叠可写别名、文件 mremap 增长/搬移、SIGBUS 投递、跨进程文件锁/共享及 NDK Looper 非 pipe fd 仍未实现。
  复核入口：VFS/syscall/guest_looper 主题；临时沙盒的 Dungeon Hunter `/sdcard` 路径仍待相同启动复核。

## 窗口、图形与媒体

<a id="window-media"></a>

- **退出清理**：Tales 菜单关闭仍读 `0x315f0001`；已知为根线程析构链中的失效读取，未证明是宿主 UAF 或原 APK 缺陷。
  复现：默认持久沙盒、1920×1080，菜单关闭；Dead Trigger 的 NativeActivity.onStop native futex 等待、Wild Blood 双 Activity 共享引用 CleanUp 空指针也未关闭。
- **EGL 与窗口验收**：原生 EGL 生产者仍沿单向 pacer；真实 context loss、多窗口/透明 Activity、GLES1 vertex-array 原路径及跨平台未验收。
  复核入口：原生 EGL 游戏帧推进/关闭、窗口 relaunch 和现有场景；Java EGL 双向同步不覆盖原生自建循环。
- **呈现读回**（后续优化）：Android Vulkan/macOS Metal/Windows D3D11 与 Vulkan 的单一全屏不透明 EGL 图层已接直接 GPU 呈现，
  截图/编辑器按需读回；多图层与超采样仍用 PBO+fence 或同步读回；多图层读回后由 SDL 渲染器在 GPU 上混合。RGB565 surface 先经 GPU 转为 RGBA8，
  D3D11 在 RTX 2060 实测有 PBO/map、无 EGL_KHR_fence_sync，CPU 回退及按需捕获保持生产线程同步读回；超采样仍整帧读回后在 collector 上 CPU 降采样，可改为 GPU blit 后只读逻辑尺寸。
  Windows 当前固定 ANGLE 的 D3D11 输入布局缓存键把未初始化填充纳入哈希，造成索引与链表失配并原生崩溃；独立程序与 MC3 已确认，
  该缺陷未修改；统一选卡后的 RTX 2060 基线正常退出，已继续 HWND 阶段；设备与证据见 [GPU 呈现任务](../tasks/GPU-PRESENT.md#windows-阶段基线阻塞2026-12-13)。
  Windows 游戏按高性能策略显式选卡并核验真实 LUID，MC3 已确认 RTX 2060；直接路径在专用子 HWND 呈现，
  SDL D3D11 仅在 CPU 路径独立选核显并保留跨适配器上传。Windows 真实跨 DPI/模态交互仍待用户手测。
  RTX 4060 Ti 上 `GPU present Windows ANGLE` 的 D3D11 RGB565 用例有一个采样点 R/G 各高 1，
  旧版同一断言也失败。Vulkan 的三种格式与屏幕像素一致。
  独立呈现线程、Linux、多图层免读回呈现与常驻 buffer 队列仍留后续阶段。
  复核入口：`rom_window_integration_tests.cpp` 的 realtime GLSurfaceView 用例与 Wild Blood 菜单帧率对照。
- **软件图形**：文字整形/双向重排降级，WebP 编码、Parcel blob、硬件 Canvas 等能力缺失；不得把原样类加载当行为支持。
  复核入口：ROM 软件 Canvas/Paint/Bitmap 路径；Wild Blood 安装器、PvZ TermsActivity、NFS17 下载布局仍缺完整双侧画面对照。
- **SurfaceTexture**：Metal 外部纹理由 ANGLE SDK 的 `apple-metal-external-textures.patch` 提供，升级 ANGLE 须保留或重做；
  macOS arm64 已验，macOS x64 与 Windows D3D11 未实测。NDK/EGL window producer 与后端切换尚未完整接入，context-loss 恢复未完成。
  复核入口：`tests/gles/angle_frame_tests.cpp` 的 SurfaceTexture 用例与 Java/SwiftShader 外部纹理采样路径，范围见图形和 Android 契约。
- **音频交叉验收**：raw-resource 完整加载链、手动 step 背压写入的端到端证据、媒体主时钟/影音同步及长时听测尚不完整。
  手动消费与提前帧扣回已实现；复核入口：AudioTrack/AudioOutputPump、MediaPlayer raw resource 和游戏长播。
- **WebView 与语音**：macOS W1–W3 已收口，宿主渲染、事件唤醒、IO/JavaBridge 线程、JS 弹框与 beforeunload、
  视频全屏自定义 View、触摸/输入/查找、认证代理与沙盒数据均有定向回归；未对齐 API19 的部分已写成
  `src/guest/webview/MODULE.md` 的明确边界（完全遮挡暂停 rAF、透明背景降级、13.x 无远程拦截、完整
  viewport/多指/IME/历史时序矩阵、WebStorage 配额与表单/认证持久化、删除沙盒残余等）。页面 JS 用引擎时钟，
  manual-step 不确定；页面音视频直接走宿主，不经 guest 混音器。Island 1.5 与 Inotia3 联网新闻仅 reached-fault。
  原 APK Inotia3 离线在 news 前的 PeppermintUtil.macAddress 重试，shutdown 超 ROM Clock deadline；未修非 WebView 路径。
  Windows WebView2/WGC 与认证代理已接入，HostWaiter/网络/交互定向通过；Bundle 仅重载选中 URL，
  Cookie 接受开关/WebArchive 不支持，真实高 DPI/完整输入历史未验。Island Windows 同一沙盒 xpromo→船只与退出已通过；
  运行期 SQLite I/O/退出替换失败已由 HAL 原子替换修复，证据 `.local/island-windows-sandbox/`。Android 已接入普通持久沙盒宿主引擎；private/临时沙盒因已加载 profile 不能同进程删除而回退 NoWebEngine，
  Island 原 APK 离线 xpromo→Play Now 开场和 Inotia3 协议滚动→联网新闻→标题均已达，正常退出；完整配置变化/IME/视频矩阵未验。TextToSpeech 未实现。
  Linux 的 NetworkProcess 崩溃时在途请求可失败，恢复前的 WebSocket 可触发 onerror，恢复后页面需重连。
  直接 POST 导航与 WebArchive 未支持，完整 IME、视频及高 DPI 未验。
  macOS WKWebView 打不开游戏自建的 `http://127.0.0.1:<port>`（Probe `network.webview.guest_server`，报 ERROR_CONNECT）：WebKit 对回环地址
  直接连接宿主，公开代理接口无法改变；转发端口会放宽宿主监听规则，别名网址不支持页面内写死的回环地址，暂不修，iOS 未测。
  iOS 17.3.1 的 WebView 无法联网：系统不使用应用设置的代理密码，改由 AuthBrokerAgent 弹框；Probe `network.webview.*` 可稳定复现，
  证据 `.local/ios-looney-proxy/probe-20270102/`。应用取消证书错误后，API 19 真机只回调 onPageFinished，
  而 HAL 代码会另报 onReceivedError(-11)，尚未实跑对照。
  复核入口：[WebView 契约](../../src/guest/webview/MODULE.md)、WebView 定向测试及 `.local/webview-host-close/`、`.local/webview-host-windows/`、`.local/webview-host-android/`。

## 应用差异与验证边界

<a id="title-validation"></a>

- **Minecraft 改包偶发崩溃**：启动时在 `libc.so+0x2a86e` 读空地址，LR 指向 `libsupport.so+0x60c0`。
  推测后台线程在库名初始化前使用了它，线程创建位置尚未确认。与扩展表的 `strcmp` 崩溃分开跟踪，证据见 `.local/ams-gc-es2/mc1.log`。

- **NVIDIA THD 游戏**：检查 GPU 厂商的游戏需选 Tegra 预设。无原生 DXT 时走软件解码，Pixel 8 Pro 已验证
  Fruit Ninja THD 计时模式和 Backbreaker THD 球场画面。iOS 与长时内存占用未验。
  Puddle 停在拇指玩渠道启动图：渠道 SDK 绑定声明在 `:helper` 进程的 `LogService` 后一直等连接回调，按 ADR-0170 绑定返回 false。
  临时允许该服务在本进程托管后可进入主菜单，是否放宽范围待定。
- **Unity 4 启动竞态（Shiny THD、Banana Kong）**：每个线程各有 JIT 代码缓存，首次执行的路径要现场翻译，
  原本微秒级的步骤被拉长到 0.4～1.2 ms，游戏自身的竞态因此暴露。Shiny 在 macOS 上约三分之一的启动出错。
  - 资源读坏（`Unknown compression method`、`Mismatched serialization`）：Unity 读线程标记完成后先释放队列节点再 `pthread_cond_signal`，
    主线程此时已销毁流对象并复用其内存存放 ZIP 头，迟到的信号把压缩方式 8 改成 6。同类越界写可能还表现为 mono 元数据断言和 `length_error`，未逐一证实。
  - 空指针退出：UI 线程执行 `nativeActivityIndicatorStyle` 时，UnityMain 正在重建管理器表，PlayerSettings 为空
    （Shiny `libunity.so+0x3d01e4` 读 `0x74`）。Banana Kong 在 `+0x3df814` 读 `0x78`，函数和时机相同，按同因处理，未单独取证。
    新沙盒 4 路并发时约 9/24 次，证据 `.local/gms-location/bananakong-base-crash.log`。

- Activity 启动标志 CLEAR_TOP、SINGLE_TOP、CLEAR_TASK、REORDER_TO_FRONT、FORWARD_RESULT 被静默忽略，尚无已知受影响游戏。
- `com.google.android.gsf` 未登记签名证书，GET_SIGNATURES 返回的 signatures 为 null。需用真实 APK 或真机核实后再登记。
- **应用模拟核心差异**：My Boy! 自动 ARM test 225 和 SRAM test 004 与同 APK API25 真机一致；属于当前应用结果，不修改核心或伪造通过画面。
  复现：同一测试 ROM 和 APK；API19 真机、更广 ROM 与跨平台仍未验。
- **文件 URL 与并发画面**：My Boy! 金手指配置重载仍有应用捕获的 IOException；并发压力下偶发局部/黑色半帧，根因未定位。
  复现：金手指导入/重载、并发运行后进入声音菜单；独占 basic 三轮通过不关闭此项。
- **Wild Blood 脚本全局状态竞争**：主线程 legacy orientation 回调（SENSOR_DELAY_NORMAL）调用 `NativeIsInAP` 执行
  UnrealScript，与 GLThread 共用进程全局 `GProperty`/`GPropAddr`，可使 `execLetBool` 读到另一属性并读 0x64 崩溃。
  API 19 同样把该监听器派发到主 Looper，属游戏固有竞争；真机概率与模拟执行变慢的放大程度未测，未选定缓解方案。
  复现：扩大 GLThread 求值后的交错窗口可稳定重现，无插桩时间歇（历史 1～2 分钟到 800 秒未出现不等）。
- **游戏路径**：近期推进游戏的首错、到达点及交互/退出待验以 [CURRENT 游戏进度](CURRENT.md#游戏进度) 为准，更早记录见 git 历史。
  Tales 的尺寸裁剪/偶发黑屏、Bad Piggies JNI 字符串归属、Sacred Odyssey 黑色 3D 区域等尚未完成正式 title gate。
- **回归与平台**：现有测试并非全绿；受影响主题的已有失败、dalvik 输出差异和场景失败未全部闭合，不能把历史局部通过当当前全量结果。
  复核入口：CURRENT 未闭合问题与一致性工具；多数近期真实游戏验证仅 macOS，Windows/Linux、Android 退出/后台/方向仍有缺口。
- **前端交互**：Linux 启动器已完成 Wayland 与 Xvfb 自动化联调，独立 X11 登录会话未验；macOS 部分设置/挂载提示/运行分类和 Windows 新 GUI 仍缺 App 内实际点击复核。
  复核入口：导入→设置→启动→Dashboard→移除及 input look/相对鼠标；跨窗口拖放与原生文件选择验收尚不完整。
- **游戏标记**：内置颜色/自定义标记及按标记筛选尚未实现，当前仅有自动运行分类。
  复核入口：GUI 游戏库与 CLI `library list`；不把暂缓方案的数据格式当现行契约。
- **外部停滞取证**：协调器和快照已实现，可杀死真实停滞子进程的跨进程 OS 触发限时落盘仍缺验收。
  复核入口：按排障手册构造受控停滞并从独立进程触发，不能用普通 diag.snapshot 替代。

## 构建与依赖

- **宿主 libz 验证边界**：API19 Virtual SO 与 Java ZIP 已迁宿主；macOS threaded 定向验证与 My Boy! basic 通过（en-US、隔离的原始 ROM 夹具），Android Release 仅构建 ogplay_runtime，未做设备运行；Windows/MSVC、Linux 本轮未构建或运行。payload 校验仍被 source-manifest 漏记 external/junit 阻塞，ICU 负向夹具仍因缺 framework-res.apk 失败，未放宽检查。MT2 是最低 API21 的文件管理器，在 API19 启动缺 android_set_abort_message、0 帧，属于基座范围外，不作为 libz 验收门禁。复核入口见 [libz 契约](../../src/runtime/boundary/modules/zlib/MODULE.md)，证据 `.local/libz-stage2/`。

- **宿主 ICU51 验证边界**：已准入族全部迁宿主；macOS threaded 定向受检，Android Release 仅构建与 API35 CLI 启动。当前无 Windows x64/MSVC、Linux x64 环境，这两项构建/启动仍未验证，不阻塞已授权的存量迁移收尾。ICU 上游全量测试、完整游戏交互与长时未验；NativePluralRules、NativeCollation、DateIntervalFormat、NativeIDN、AlphabeticIndex、Transliterator 未准入，BigDecimal 精确解析及具名时区显示名保持已有拒绝边界。复核入口与支持契约见 [宿主 ICU](../../src/runtime/dexvm/intrinsics/icu/MODULE.md)，证据 `.local/icu-host-b/`。

- **宿主 OpenSSL 依赖**：受支持宿主必须提供对应的静态 SDK，缺失在配置期失败；Linux x64 SDK 已提供并通过 CLI 与定向 TLS 验证，其他宿主本次未回归。
- **Linux 第一阶段**：Ubuntu 24.04 / Clang 18 / 系统 libstdc++ 的 CLI、核心测试已构建，Wayland 游戏呈现与 X11 建窗已实跑；依赖见 [BUILD-LINUX](../playbook/BUILD-LINUX.md)，无显示时使用 xvfb。系统 ICD 本机实际设备为 llvmpipe，物理 GPU 未验；Linux guest WebView 已接入。DEB 已验证隔离升级、卸载与 GUI 启动，应用中心双击升级及 GNOME Dock 固定分组未验。Zenonia 本轮 0 帧、主 MessageQueue 等待空闲超时，未确认 nb.gamevil.com 的握手完成；macOS NxGLThread 空引用属于已知游戏基线，均不在本次修复范围。
- **hosted CI**（状态：active；目标阶段：持续）：hosted CI（`.github/workflows/ci.yml`）已在 GitHub Actions 运行；最近 3 次 main 推送（2026-10-11、10-12）均在约 1–2 分钟内失败，原因未诊断。本地与测试机结果不替代 hosted CI 状态。
- **doctest 配置警告**（状态：upstream；目标阶段：持续）：doctest 2.4.11 在 CMake 4.x 配置期产生上游旧 policy deprecation warning，不影响 warnings-as-errors 编译与测试。
