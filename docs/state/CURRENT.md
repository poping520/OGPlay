# 当前状态

更新：2026-12-10。

本文件是项目当前状态的快照：只写“现在怎样”，不写过程。修改时覆盖对应行，不追加流水；
跨会话在办事项写入任务单，完成后的过程、验证明细及证据留在提交说明中。能力见 [capabilities.toml](../../capabilities.toml)，
契约见各模块 MODULE，任务见 [任务总览](../tasks/README.md)。

当前启动类路径为单个 `bootdex.jar`，依次包含 OGPlay 与原样 API19 ROM DEX。应用与 ROM 共用 DexVM/JNI 对象模型，
ROM ActivityThread、主 Looper 和 ViewRootImpl 驱动启动、生命周期、配置派发/relaunch 与软件绘制。
宿主提供进程内 AMS/WMS/IMMS/通知等服务及 native：资源基于本地 framework-res.apk 和唯一资源表核心，
Java/NDK 共用 AssetManager；软件 Canvas 使用 Skia，EGL/视频 Surface 经 WindowSystem 合成后交付宿主。
Java EGL 生产者与会话 Clock 双向同步。My Boy! 的浏览器、GLES/输入/短音、设置/文本/存档/旋转路径
已实测。退出、原生 EGL Clock、历史画面及跨平台验收缺口见 [P3-window](KNOWN-ISSUES.md)，
应用核心差异、并发画面和长时音频边界见 [P4-myboy](KNOWN-ISSUES.md)；
跨会话问题见 [KNOWN-ISSUES](KNOWN-ISSUES.md)。

Conscrypt 审查修复完成：证书 BIO 输出、单向 shutdown 与不扫堆的宿主 token 退役已接入；宿主 OpenSSL SDK 成为必需依赖。

宿主 ICU51 迁移已完成：NativeBreakIterator 与原 guest 桥的 Normalizer、Character、Locale/TimeZoneNames、Pattern/Matcher、DecimalFormat、Converter 均下沉宿主，guest ICU 自有代码与注册已删除。macOS threaded 定向验证与 ZIP 回归通过，Release 已构建，Android Release 构建与 API35 CLI 启动已验证。Windows x64/MSVC、Linux x64 因无可用环境仍未构建；语义以 macOS 为准，完整边界与剩余缺口见 [宿主 ICU](../../src/runtime/dexvm/intrinsics/icu/MODULE.md) 和 KNOWN-ISSUES，证据 `.local/icu-host-b/`。

Java ZIP native 与 API19 libz Virtual SO 已迁到宿主 zlib 1.2.8，libogplay_jni.so 与 guest libz.so 已删除；macOS threaded ZIP 四用例、libz ABI 三用例及 Release My Boy! basic 63 个 checkpoint（实际命中 gz 读写）通过，Android Release runtime 已构建，证据 `.local/libz-stage2/`。

Linux 第一阶段已构建 release CLI 与 dev 单元测试，HAL、WebView proxy、ANGLE/EGL/SwiftShader、Conscrypt 定向验证通过；本机系统 Vulkan 设备为 llvmpipe，物理 GPU、其他宿主回归与 hosted CI 尚未验证。Ubuntu 24.04 / Clang 18 / 系统 libstdc++，运行库旁置与 glibc ≤ 2.38 已检查；构建入口见 [BUILD-LINUX](../playbook/BUILD-LINUX.md)，证据 `.local/linux-phase1-20261205/`。额外反射断言失败见 KNOWN-ISSUES；未跑全量测试。

## 游戏进度

“到达点”指最近一次原 APK 实测；My Boy! basic 场景已连续三轮通过，剩余缺口见下表。其他游戏未通过正式 title gate，均不代表全关卡或跨平台验收。

| 游戏 | 平台 | 到达点 | 阻塞 / 待办 | 任务 |
| --- | --- | --- | --- | --- |
| ProjectY 1.0.71.gf（com.luminencelabs.ProjectY.gf） | macOS | ROM DownloadManager 经进程内 downloads provider；threaded 定向通过。Release `--network allow` 独立存档按 SINGLEPLAYER → CUSTOM GAME → DOWNLOAD，画面 0%→2.4%→13.3%，HTTP 跳转 HTTPS 下载 Map2_8.zip，收到完成广播并记录 unzip complete；18 个地图文件落入 addon，游戏 remove 返回 1；4,992 帧、MCP shutdown 退出 0 | 无新终止首错；下载/解压路径 reached-fault，完整游戏、长时及跨平台未验。游戏查询 Cursor 未 close 的 GC 警告仍存在；证据 `.local/projecty-download-20261210/provider-verification/` | — |
| Azkend 1.2.6（com.the10tons.azkend-2） | macOS | OpenSL ANDROIDFD+MIME→OutputMix 编码播放及显式 SEEK/Volume/stream type 已接入；threaded 定向 47 用例通过（新增 OpenSL 9 用例，含偏移 MP3 窗口、prepare/销毁、循环/结束事件与共享声部）。Release 独立存档副本单次约 60.76 秒呈现 7,200 帧，点击 START 到主菜单；FD created/prepared/playing 日志、编码声部峰值 1，end=closed、退出 0；原 CreateAudioPlayer 返回 9 与 strlen(0x9) fault 消失 | 无新终止首错（error/exit_error 均为 null）；用户实机听测游戏声音正常；关卡、长时与跨平台未验，仅 reached-fault。证据 `.local/azkend-opensl-fd-20261209/` | — |
| Oceanhorn 1.0（com.FDGEntertainment.Oceanhorn.gp） | macOS | 启动链依次修复：本包 Service 隐式解析与 AMS start/stop/bind 接入 ROM IntentFilter 共用匹配器；无 Context 的 GLES1/2 glGetError 按 API19 返回 GL_NO_ERROR，托管 frame 不再跨线程借用；宿主侧 MemoryFault 报告地址、访问类型及 intrinsic Java 栈；NativeActivity 生命周期按 API19 从内嵌回调表分派，guest 改写 callbacks 指针不影响分派，替换表项仍生效、null 项为 no-op。改动行格式化、dev 测试与 Release CLI 构建通过；threaded NativeActivity 测试族 8 用例/104 断言通过（6 个进程用例，2 个 standalone runner 仅环境检查）。ARM mremap 已支持匿名私有缩小、原地增长与 MAYMOVE/FIXED 搬移；内存、缓存/provider 定向 46 用例/769 断言通过。Release 原 APK 独立克隆沙盒单次约 60.49 秒呈现 2,695 帧，MCP shutdown 后 end=closed、退出 0，原 onResumeNative 读 0x13 的 MemoryFault 与两条收尾错误均未再现 | 本次未触发新终止首错（error/exit_error 均为 null）；原 syscall.mremap 15 次未实现记账消失，含子键均未出现。画面交互、声音、长时与跨平台未验，仅 reached-fault；证据 `.local/oceanhorn-native-callbacks-fix/`、`.local/mremap/` | — |
| Xenowerk 1.6.1（com.pixelbite.mutant） | macOS | API19–23 系统库文件别名 libGLESv3.so→libGLESv2.so 屏蔽 APK 空桩，原 `libgame.so+0x686cf6` 启动 fault 消失（证据 `.local/mutant-analysis-20261208-glesv3-alias/`）。clock_getres(264) 与 clock_gettime(263) 共用 API19 时钟分类，MONOTONIC 分辨率如实报 1 ns；run-apk 与 Dashboard 显示两份未实现账本。时钟/进程账本/Dashboard 定向验证通过。Release 原 APK 独立克隆沙盒主菜单 35.285 秒呈现 2,116 帧、59.969 FPS（原基线 0.057，诊断 APK 59.935）；SIGINT 正常退出 0、总呈现 2,411 帧，process 账本仅 syscall.mremap 1 次，无 syscall.clock_getres | 下一异常仍为内购 beginRequestOffers→queryProductDetailsAsync 的 IllegalArgumentException: unknown Unsafe field offset，游戏已捕获；本次无新终止首错，仅主菜单 reached-fault/性能证据，游戏内交互、长时及跨平台未验。证据 `.local/mutant-analysis-20261209-clock-getres/` | — |
| RiddleWatch 1.02（com.clearbluecommunications.riddlewatch） | macOS | soinfo 普通 ELF 引用映像原表，SHN_ABS 在查找/重定位/dladdr 与 API19 一致加 load_bias。Release 独立空沙盒约 93.7 秒、10,677 帧，进入时钟主界面，MCP shutdown 退出 0，原 Il2CPP 加载弹框与符号表 LinkError 消失 | 下一异常为 ReflectionHelper 反射 `setStatusBarColor(I)V` 的 NoSuchMethodError（Unity 已捕获）；未触发新终止首错，仅 reached-fault。交互、声音、长时及跨平台未验；证据 `.local/riddlewatch-soinfo-fix/`、`.local/riddlewatch-shn-abs/` | — |
| Slide and Fly 6.54（com.lsgvgames.slideandfly） | macOS | 封存 APK 连续 classesN.dex 按应用组预登记；threaded 定向回归通过。Release 临时沙盒单次加载 3 个 DEX，原 FirebaseInitProvider ClassNotFoundException 消失，120 帧、end=closed、退出 0 | 本轮未触发下一阻断首错（error/exit_error 均为空）；有已捕获的 GMS 可选模块加载失败，画面/交互与长时未验，仅 reached-fault；证据 `.local/slideandfly-multidex/` | — |
| Looney Tunes Dash! 1.93.03 | macOS | 本地 PMS/AMS 共用组件启用状态及 ROM 保护级别授权；原 Application 初始化首错消失。原库 Release 单次 90 秒到 SplashScreenActivity.onCreate 并加载 libToonRunner.so，379 帧，SIGINT 退出 0（证据 `.local/looney-fix/`） | 本次未触达下一致命首错；账本命中 Process.readProcFile 未实现 1 次，交互与长时未验 | — |
| My Boy! 1.8.0 | macOS | 浏览器、240p 菜单/短音、hello、设置/文本/存档/横竖屏；basic 场景三轮通过 | ARM 自动核心 test 225、SRAM test 004 与同 APK API25 真机一致；并发下偶发半帧；长时音频未验 | P4-myboy |
| Island Castaway 1.3 / 1.5（72） | macOS / Windows | 1.3 的 CG 带字幕，PLAY 进入第一关，菜单与第一关音效已验证非零 PCM。1.5 在同一新沙盒连续三次各约 60 秒，呈现 4,262 / 4,350 / 4,352 帧，SIGTERM 均退出 0；Play 改为可用商店、购买一律取消后，getPurchases 得 0，“此帐户不能进行应用程序内购买”弹框消失 | 1.5 的 JNI 上下文错误与沙盒墓碑冲突均未重现，未触发下一阻断首错。1.5 的 xpromo 本地首页已由 macOS WKWebView 经 guest Canvas 显示，游戏名、图标和 Play Now 正常填充；MCP 点击后进入 guest-egl 与船只开场，原 ShowLandingPage 白屏阻塞消失。第二轮 Release 独立克隆沙盒复测仍从 Play Now 到船只开场，MCP shutdown 退出 0（1,524 帧）；仅 reached-fault，无新阻断首错。第三轮原 APK 在本机 Retina 下窗口缩放/全屏进出、分类鼠标命中、全屏 xpromo 星标动画与 Play Now 到船只开场通过，shutdown 退出0（8,785帧）；完全遮挡、跨显示器与完整 viewport 仍未验；新证据 `.local/webview-host-proxy/`。Windows Release 独立副本的 WebView2/WGC xpromo→Play Now→船只开场、窗口缩放与 1920×1080 无边框全屏命中通过（96 DPI，非 SDL fullscreen）；真实高 DPI 未验。运行期 SQLite disk I/O 与退出替换失败已定位为 Windows MoveFileEx 覆盖仍打开的 VFS backing（Win32 5）；改为 HAL ReplaceFileW 后，同一独立副本 xpromo→Play Now→船只开场、正常退出通过（3,088 帧、finished:true/exit_code:0），日志无 SQLiteDiskIOException 或替换失败，仅 reached-fault。证据 `.local/island-windows-sandbox/`。旧损坏沙盒需手动恢复，交互待验。1.3 既有 OpenSL、SurfaceView 闪烁、磁盘空间弹窗及 `runFinalizersOnExit` 修复待外验 | BND-56、SBX-16 |
| Island Castaway 2 1.2 | macOS | 触摸即崩溃已修（NDK getter 读取 Java MotionEvent.mNativePtr）；原 APK 临时沙盒建档并进入第 1 章开场对白，对白可轻点继续，呈现 3,272 帧，SIGTERM 退出 0 | 本次未见新的阻断错误；游戏内操作、声音与长时待验 | — |
| TML 1.0 | macOS | 标题；三点击 survey 零命中；基础场景退出 0 | 正式交互/稳定性待验 | LUI-18、DVM-257 |
| Lili 1.06 | macOS | 两段开场影片、CONTINUE 存档菜单，纹理正常 | 音频、按钮退出未验收 | DVM-247..249、BND-54 |
| Wild Blood 1.0.4 | Win / macOS | 中文菜单/教学；macOS 安装器 Large ProgressBar 已封存，原命令 120 秒 5550 帧退出 0 | 进关 MyVideoView 的 setText(NORMAL) 崩溃已修（DVM-372），手测正常；GAThread `ContentValues$1.<init>` 未实现；CG/Win 待验 | DVM-257、DVM-372 |
| Tales From Deep Space 1.0.0 | macOS | 1920×1080 存档重载，初始场景 80 FPS；2560×1600 菜单爆音已修，20 秒输出与 guest 音乐 PCM 逐样本一致 | **退出读 0x315f0001**；偶发启动黑屏；800×480/1280×720 菜单裁剪 | DVM-218、BND-29、DVM-373 |
| Dead Trigger 1.1.0 | Win / macOS | Win 第一关/存档重载；macOS 场景 1200 帧 | macOS 退出 native futex 超 2 秒预算；隔离 f=4740 receiver 错、默认存档缺 `Dialog(Context)` | DVM-204 |
| Dead Trigger 1.8.3（deadtrigger.mi） | macOS | Manifest hardwareAccelerated 按 API19 应用默认/Activity 覆盖/alias 继承发布 ActivityInfo.flags，Tapjoy 初始化成功，原 setEarnedPointsNotifier NPE 消失；Manifest/包元数据定向验证通过，原库 Release 单次约 61.7 秒呈现 2,129 帧，SIGINT 退出 0 | 本次未见新的 integrationCheck 或阻断首错；硬件 Canvas 仍不可用，窗口/呈现正常，触摸交互与长时待验 | — |
| Dungeon Hunter（P1000） | macOS | 1024×600：CG → 标题 → 建档/选职业 → 第一关可移动攻击，SIGTERM 退出 0 | 精灵/光晕白块由 VFS 拒绝纹理父目录路径导致，已修，第一关 MCP 复核；800×480 CG 后 nativeRender 读 0 | VFS-09、VFS-11、DVM-251 |
| Dungeon Hunter 2 HD 1.0.2（GloftD2SS） | macOS | 宿主私有 GL buffer 改用保留高位编号并拦截 guest 保留编号；定向 9 用例/832 断言通过。原库 Release 越过 CG 后 splash 加载，150.4 秒呈现 4,387 帧，SIGINT 退出 0 | 原异步读回 GLES 1282 消失，本次未触发下一阻断首错；游戏内交互与长时待验 | — |
| Dungeon Hunter 2 HD（GloftD2HP） | macOS | cmdline 与 setArgV0/ps 同源，文件 mmap 发布路径/offset/身份，APK 中央目录真实只读共享映射，threaded 定向回归通过；原库 Release 单次 9.374 秒呈现 290 帧，libStormGLOFT.so 完成 JNI_OnLoad，原 strlen(NULL) 消失 | 下一首错为 DungeonHunter2.onCreate（DEX pc 181）调用 requestWindowFeature，ROM PhoneWindow.requestFeature（pc 11）抛“must be called before adding content”；仅 reached-fault，画面/交互与长时未验 | — |
| Asphalt 6 1.3.2 | macOS | CG → 中文主菜单 → 自由竞速拿索赛道，车辆/HUD/暂停交互正常，SIGINT 退出 0 | 混合链接 glGetString 错报 ES1、JNI 音频回调关闭取消误报已修；全赛程/跨平台待验 | BND-55 |
| Asphalt 7 1.1.2h | macOS | 越过加载界面 `GL2JNILib.step` 读取约 1.4 MiB 车辆属性 XML 时的 strlen 拦截 1 MiB 上限故障；库运行约 4 分钟呈现 26,961 帧，SIGTERM 退出 0 | 本次未见新的阻断错误；画面与交互待验 | — |
| Asphalt 5 1.1.3 | macOS | 语言选择界面 | 无 Profile 场景 600 帧退出 0；交互未验 | DVM-19、WU5 |
| PVZ | macOS | 库中 6.0.1 清空沙盒首次启动收到标准 LVL 257；30 秒 36 帧，SIGINT 退出 0 | 原 LVL 999 引发列表越界已修；首次启动画面/交互与进关未验，旧版 onDestroy 的 `stopService` 缺口未复核 | DVM-205 |
| Angry Birds 2.3.0 | macOS | 5000 呈现帧，退出 clean | onDestroy 拒绝已修；换卡 WebView 的 setScrollBarStyle/动画缺口已修（DVM-371），手测正常；JIT 整缓存提交与 APK 多副本已修，footprint 932→502 MB（WU-PERF-16）；画面未验收 | DVM-186、DVM-371、WU-PERF-16、WU7-1a |
| Angry Birds 8.0.3 | macOS | 实现 poll/ppoll 后，13 个 worker 线程不再因 poll ENOSYS 空转（CPU 约 800%→80%），主菜单 32→120 FPS、episode 列表 10→109 FPS | 原首错为 socket 未实现后的网络失败与 worker `std::thread::join` EDEADLK abort；socket 栈已实现（离线按无网络失败），待复测 | — |
| The Amazing Spider-Man 2 1.2.7d | macOS | `--network allow`：安装器越过“WLAN 未连接”提示进入“文件校验中”，经宿主出口解析并以宿主 TLS 1.3 访问 Gameloft HTTPS（统计上报成功，下载组件多次握手），guest 墙钟为真实时间 | 下载组件拿不到 LVL 下发的扩展文件名参数，安装器以失败结果自行结束（非网络问题，LVL 按范围固定失败） | — |
| The Amazing Spider-Man 2 1.2.8d | macOS | 修复 NDK 传感器队列被创建线程退役错误关闭；传感器/Looper 定向回归通过，原库命令单次约 60 秒呈现 1,233 帧，SIGINT 退出 0 | 原 stale 错误消失，未触发下一阻断首错；画面/交互及长时待验 | — |
| GTA3 | macOS | 首次启动 EULA 长消息模态已发布（1280×720、320dpi），原容纳异常消失 | 20 秒有界运行未见新 uncaught 异常，SIGINT 退出 0；EULA 手测正常；影片画面与 NV clock 提示仍待验 | DVM-370、DVM-363 |
| GTASA | macOS | OFFLINE → 标题菜单 → Start Game 进入开场过场，约 2 分钟无 fault，SIGINT 退出 0 | OpenSL 播放器 BUFFERQUEUE/ANDROIDSIMPLEBUFFERQUEUE 未互为别名致 OpenAL 启动失败、随后堆损坏，已修；登录界面图片（guest onDraw）未绘制，游戏内交互未验 | DVM-366 |
| Monument Valley 2.5.18 | macOS | 720×1280：序章曲柄/行走至终点，进入第二章 The Garden，非零 PCM 已确认 | 默认入口竖屏、触摸复制及长期工作 Looper 已修；退出 IAP 未 bind 却 unbind 抛 IAE，正式 title gate/跨平台未验 | DVM-369、DVM-259 |
| NFS17 | macOS | 本地 PMS 忽略 getActivityInfo 的 GET_ACTIVITIES，完成 GameActivityMain.onCreate/onStart/onResume，加载游戏资源并呈现 33,846 帧 | 单次库诊断限时 SIGINT 退出 0，未见新阻断错误；游戏内交互待验 | DVM-367、DVM-368 |
| Bad Piggies HD 1.9.1 | macOS | Surface 回调后 `libRCSSDK.so` 加载及 JNI_OnLoad 完成，已越过 `0xec510f1e` 探测 | `f=3951` 时 UnityMain `UnityPlayer.nativeRender()Z` 报 `JNI object is not a string in this store`，本次未出现此前 FMOD 退出 | DVM-374、BND-57 |
| Monzo | macOS | VFS 文件身份统一后越过原约 14 秒的 nativeRender 空指针；原 APK 库运行 100 秒呈现 8,382 帧，SIGTERM 退出 0 | 本次无 `Event Store full` 或 `runtime.native_fault`，新阻断首错未触发；画面/交互及长时待验 | — |
| Sacred Odyssey 1.1.0 | macOS | 800×480：Logo 可见，Release 主菜单实测 24.3 FPS；NEW GAME → Mission 开场对白/Skip，MCP 关闭退出 0 | 非全屏视频黑屏、进关日志非 UTF-8 崩溃已修；开场 3D 区域仍黑；1280×720 Splash 的 `nativeRender` 读 `0x0`；游戏内操作待验 | DVM-375、DVM-353、DVM-303、BND-5 |
| Mega Run 1.5.0.1 / 1.5.2 | macOS | 1.5.0.1：API19 按文件名装载 `libverde.so` 后进入 VerdeActivity（缺 OBB 停在下载界面）。1.5.2：inotify/kqueue、fcntl POSIX 记录锁与 ROM URL codec 路径已通过，原 NULL+0x4a0、SQLite ENOSYS 重试与 ISO-8859-1 异常消失。约 5 秒冻结的 futex 共享 token 抢唤醒已改为独立 waiter 节点/FIFO，旧实现实测复现 B 抢走唤醒、A 超时；futex 12 用例/3,204 断言及相关 runtime 52 用例/878 断言通过。VFS open 已按 Linux 接受普通文件和目录 O_NONBLOCK，保留状态位，补齐无 O_DIRECTORY 的只读目录路径；52 个定向用例/1,705 断言通过。Release 原 APK/OBB 新空沙盒约 184.08 秒、10,351 帧，SIGINT 退出 0 | 短时新沙盒另捕获 GSFileOutputStream 的 `/data/data/com.getsetgames.megarun/cache/localhost_3e8_30c75b6e_0` 写入 321 字节（原子落盘临时文件副本已保留，游戏随后删除缓存）；原 GSFileOutputStream 打开失败后以对象指针作 fd 的 `libv.so+0x11954` fault 未再现；本次无新终止首错（error/exit_error 均为 null）。两次快照相隔 45.70 秒，runtimeLock.cond 无 waiter，pacer 代际 4,294→7,010、主线程进展更新；GLES 环内容相同，未含逐快照 presented 计数，不能据此宣称画面不冻结验收。另见线程 12 高频 read/write EBADF 循环，仅记录。RTLD_DEFAULT 已改查按进程装载顺序维护的全部模块，定向 18 用例/229 断言通过；Release 独立克隆沙盒联网在呈现帧 1,859 点击 EXTRAS 后进入 OPTIONS，继续约 15 秒，总呈现 2,743 帧，MCP shutdown 退出 0，原 `libverde.so+0x523e3c` 跳转 0 消失，未触发下一终止首错；仅 reached-fault，其他交互与长时未验，证据 `.local/megarun-extras-fix/`。framework_contract 基线检查仍受既有 ROM hash mismatch 阻断，原基线未改；readlink /proc/self/fd 已接入；flock(2) 已接入 VFS 打开状态锁表（LOCK_MAND 除外）；FileObserver native 仍缺。仅 reached-fault，证据 `.local/megarun-analysis-20261208-nonblock-open/`（此前 futex/inotify/fcntl/URL codec 证据保留原目录） | — |
| 水果忍者 1.8.8 | macOS | 第 110 帧越过原版 `View.isInEditMode` 调用 | 地图手势初始化：ROM `VelocityTracker` 已加载，`nativeInitialize` 未实现 | — |
| 割绳子 2.3.8（广告版） | macOS | ACRA 构造与 Application 生命周期回调注册通过，进入首个 Activity 的 onCreate，未呈现 | FragmentActivity 调用 `getLastNonConfigurationInstance()` 缺失 | DVM-376 |
| 保卫萝卜 1.1.0 | macOS | Cocos2d 文字位图越过 `Paint.getFontMetricsInt()`，呈现 2 帧 | `nativeRender` 的 JNI `CallStaticObjectMethodV` 返回类型与描述符不符 | DVM-376 |
| 鳄鱼小顽皮 1.13.1 | macOS | 闹钟登记已越过 `onResume` 的 UOE；库诊断运行 120 秒呈现 23,719 帧，SIGINT 退出 0 | 本次未见新的阻断错误；闹钟到期投递已通过 Probe，原 APK 到期路径和游戏内交互待复验 | DVM-211 |
| Inotia3 1.4.5 | macOS / Windows | 原生反外挂 `system("ps > temp")` 经进程内虚拟进程通过；第二轮 Release 独立克隆沙盒显示中文协议，MCP 拖动可滚动，点“同意”进入开场，关闭 news overlay 后到 Touch to Start 标题；MCP shutdown 退出 0（2,029 帧） | 仅 reached-fault，未触发新阻断首错；既有 AES/SDK 网络日志未处理，标题后/声音待验；第三轮 allow 的 news 实际经生产代理显示，runtime.net 记录 news/子资源出口，关闭 overlay 后回游戏，shutdown 退出0（2,918帧）；disabled 在 news 前的 PeppermintUtil.macAddress 重试，shutdown 超 ROM Clock deadline，未修非 WebView 路径。新证据 `.local/webview-host-proxy/`；Windows Release 独立副本协议显示/滚动/同意→生产代理 news→关闭 overlay 到标题通过，runtime.net 有出口，shutdown 退出 0（1,706 帧），仅 reached-fault，证据 `.local/webview-host-windows/` | — |
| Rayman Fiesta Run 1.4.2 | macOS | 越过 MSDK `http.agent` 的 strlen(NULL)（斜杠类名 findLoadedClass、启动未设 `http.agent` 已修），进入资源包加载；约 100 秒呈现 5659 帧，SIGTERM 退出 0 | 画面与交互未验；缺失报告列出 obb 与 73 个 `casa_gamedata` 路径，是否为正常探测未判定 | — |
| POPClassic | macOS | 快速开始并跳过过场，进入第一关，关卡 AAC 环境音已提交非零 PCM 至 SDL。约 190 秒呈现 9,202 帧，SIGTERM 退出 0 | FFmpeg 离线解码 APK 中全部 91 个 MP3 成功，覆盖此前两处 SoundPool 加载失败。游戏内声音、后续关卡和跨平台待验 | — |
| Assassin's Creed Pirates 2.9.1 | macOS | 原 APK 库诊断运行呈现 2,535 帧；MediaPlayer 构造错误和 Kontagent handler NPE 均为零 | Kontagent DNS resolver 初始化仍失败；上次关窗卡在 NativeActivity.onDestroy，CLI 退出 1；宿主关闭已改为 stop 后结束进程，原 APK 关窗及关卡待验 | — |
| Anomaly HD 1.18 | macOS | 越过 GCM 的设备检查、清单检查和注册调用，读取主 OBB，进入 GameActivity 的原生初始化，呈现 8,883 帧 | 90 秒库诊断 SIGINT 退出 0，未见新的阻断错误；GCM 后首条错误日志为 Bionic 缺 tzdata，运行继续；菜单 AudioTrack 周期欠载爆音已修；画面与交互待验 | — |
| Horn 1.3.2.7 | macOS | Play 授权弹框消失，启动阶段持续呈现；60 秒 2,921 帧，SIGINT 退出 0 | 后续画面/交互未验；该 APK 的首次授权检查已恒允许，弹框来自 ShowSplash 的诱饵公钥二次校验 | — |
| Zenonia 4 1.2.3（com.gamevil.zenonia4.global） | macOS / Android AVD / Linux | ICU native 全部已准入族迁宿主后，macOS Release 原 APK 联网、全新独立沙盒单次 60.5 秒呈现 1,255 帧，SIGINT 退出 0；原 NativeBreakIterator UnsatisfiedLinkError 与 NxGLThread 的 GetFloatArrayElements 空引用（libgameDSO.so+0x908d0）消失。Android AVD 此前已越过 SSL_CTX_new 缺失；Linux 此前 X11 建窗、13.2 秒/0 帧，宿主 TLS 1.3 握手完成但 server_name 为空 | 本轮未触发下一阻断首错（error/exit_error 均为 null）；exec("su") 未注册与广告 SDK 已捕获的网络/空引用日志仍在。仅 reached-fault，画面/交互/长时及 Windows/Linux ICU 构建待验；Linux 既有 ROM main MessageQueue 未空闲与 nb.gamevil.com 握手问题未复验。新证据 `.local/icu-host-b/zenonia/`，既有跨平台证据 `.local/conscrypt-host-20261205/`、`.local/linux-phase1-20261205/` | — |
| Zenonia 5 1.2.8（com.gamevil.zenonia5.global） | macOS | ELF 版本依赖先查指定库、未命中再向无版本 provider 按名称回退；threaded 定向 16 用例/100 断言通过，原 `__fpclassifyd` / `__isinf` 加载错误消失。Release `library run` 沿库配置联网单次到标题，约 71.9 秒呈现 1,667 帧，SIGINT 退出 0（error/exit_error 均为 null） | 本轮库启动未触发新阻断首错；此前默认离线 `run-apk` 的 nativeInit 读 `0x70` 已复现，但联网库启动未出现，不能当作统一启动阻塞；差异根因、交互及长时未验。仅 reached-fault，证据 `.local/zenonia5-library-run-20261205T140433Z/`，离线证据 `.local/zenonia5-link-fallback/` | — |
| Temple Run Oz（com.disney.TempleRunOz.goo） | macOS / Linux | Conscrypt 宿主迁移后 macOS Release 联网单次 91.8 秒呈现 9,817 帧，SIGINT 退出 0；Linux Release Wayland 联网单次 32.9 秒呈现 600 帧，按帧上限退出 0，系统信任根与宿主 TLS 1.3 完成日志已见 | 未见 SSL_CTX_new/SSL_CTX_free 缺失，未触发下一阻断首错；游戏交互与 title gate 未验。证据 `.local/conscrypt-host-20261205/`、`.local/linux-phase1-20261205/` | — |
| Godfire 1.1.3（220108） | macOS | NativeBN 全部 native 改由宿主 OpenSSL 3.5 BIGNUM 实现，十六进制 BigInteger → 原版 Conscrypt 512 位 RSA 加密定向通过；原 APK/原沙盒 Release 联网单次 60.8 秒呈现 3 帧，SIGINT 退出 0 | 本轮未见 `BN_hex2bn` 的 UnsatisfiedLinkError，未触发下一阻断首错（run report error=null）；SponsorPay `SPHttpConnection.readStream` 出现已捕获的 InputStream.read NPE，GMS 版本过旧与广告响应 JSON 错误仍在；此前 OBB 404 属 1.1.16（220106），不适用本版；画面/交互待验。仅 reached-fault；证据 `.local/nativebn-host-20261203/` | — |
| Sonic Dash 5.7.0 | macOS | ARM `_llseek`、il2cpp 解压与沙盒目录子树 rename 已越过；补齐 ARM `truncate`(92) 后 game_scenes 缓存生成；`Process.get/setThreadPriority` 按线程保存 guest nice 后 Measurement Worker 不再循环重建；DexVM native 上下文扩到 255 个 worker（栈改 mmap 动态映射），myTid 只取身份 TID，启动期满池（31 槽）失败消失；异常应急预算隔离到执行上下文，threaded throwable 13 用例/625 断言通过，原库 Release 单次约 90 秒呈现 1,186 帧，SIGINT 退出 0；google_play 新增预装旧版 GMS 与仅广告 ID 的本地服务，threaded 定向 6 用例/1,107 断言通过，原 APK 已绑定广告 ID 服务、Dynamite 远程 Context 正常 NameNotFound 后回退本地模块；StrictMath native 与 Math 共用宿主 libm，threaded 定向 2 用例/546 断言通过，原参数独立存档 Release 单次约 92.8 秒呈现 3,170 帧，SIGINT 退出 0，截图确认主菜单与更新 Play 服务弹框；GMS 改为 23.30.13 后该弹框消失；Play 游戏/登录服务按未登录回 SIGN_IN_REQUIRED、账号选择即取消后，GameHelper 记为用户取消，不再弹“无法访问 Google Play 服务”，Release 约 60 秒停在主菜单 | 原 AppsFlyer `StrictMath.pow(DD)D` 未绑定错误消失，本次未触发下一阻断首错；UnityTLS 证书错误及已捕获的广告 SDK 异常仍在；未见 ANDROID_ID 日志或 String(String) NPE，游戏内交互、Firebase 初始化后 90 秒超时及长时待验。证据 `.local/sonicdash-strictmath-20261202/` | — |
| Mass Effect Infiltrator 1.0.58（mod） | macOS | 原 APK 用既有数据越过路径型 `DT_NEEDED`、FreeType 和 EA Text 字体选择，Release 呈现 180 帧并按上限退出 0 | 180 帧后的进度与交互待验证 | — |
| N.O.V.A. 3 | macOS | 原 `libOpenSLES.so` 显式加载错误消失，`libNOVA3_neon.so` 已加载并完成 JNI_OnLoad；日志到达 GameInstaller，60 秒 7 帧，SIGINT 退出 0 | 下一阻断首错未触发；加载后首个能力缺口为 `exec("ls")` 未注册命令（警告后继续）；安装器后续与游戏内未验 | — |
| MC4 1.2.3e | macOS | Google Play 开启，越过 GameInstaller 的 `getInstalledPackages(GET_META_DATA)`，`libModernCombat4.so` 完成 JNI_OnLoad；90 秒呈现 200 帧，SIGTERM 退出 0 | 授权回调报 `Parcel underflow`，`LicenseChecker` 随后超时；本次缺失报告未列 OBB，弹框、画面及交互未验 | — |
| 蝙蝠侠 1.1.6（AMAZ.GloftKRAS） | macOS | 静态 JNI 调用按 API19 Dalvik 忽略 jclass、按 method ID 执行，越过原第 479 帧的类不兼容故障，到达 SplashScreenActivity；同库配置 Release 运行约 60 秒呈现 2,460 帧，SIGINT 退出 0 | 本次未见新的阻断错误；画面、游戏内交互与长时待验 | — |
| Gangstar Rio 1.2.2b（当前库 GloftG4HM） | macOS | MUTF-8 副本改为 slab 快照，移除 VM lease/GC 根，分配不足返回 NULL 并挂 OOME；字符串定向 16 用例、JNI threaded 字符串 21/21 通过。原库 Release 单次约 180 秒呈现 16,030 帧，原第 151 呈现帧后的预算首错消失，SIGINT 退出 0 | 本次未触发下一首错；158.259 秒触发 50% 预算告警（507,908 活跃副本），90% 未触发。游戏自身仍泄漏，单点估算 16 MiB 约 5.3 分钟耗尽，默认未改；画面、交互与长时待验 | — |
| GloftG4HM（旧加固包，com.gameloft.android.ANMP.GloftG4HM） | macOS | 新增 /dev/zero、/dev/null 后，原 `ANONYMOUS mmap failed` 未再出现；字符设备/mmap 定向 21 用例通过，原库命令单次约 2.7 秒启动失败、0 帧 | 加固壳先报 `libdvm.so` 不可用，随后 `Native.attachBaseContext` 在 `libdexload.so+0xe79a` 读空指针；仅 reached-fault 证据，下一阻断未修 | — |
| Strike Team 1.0.40 | Win / macOS | MediaPlayer 已接入 SurfaceStream，支持异步准备后晚绑定并保留位置/播放状态；原库配置 Release 单次约 62.5 秒呈现 2,739 帧，SIGINT 退出 0，视频 Submit 与 ROM 帧事件均有日志，原 video_surface 拒绝计数为 0；Windows 修复外部 sampler 的 uniform shape 后，D3D11 像素/uniform 定向通过，原 APK 截图确认 THE BLAST FURNACE 开场视频正立显示 | 下一阻断仍为 Metal 缺 GL_OES_EGL_image_external（shader 编译/updateTexImage 失败，external_backend 832 次）；仅 reached-fault，Metal 外部纹理上游未支持、自研补丁暂缓（见 KNOWN-ISSUES SurfaceTexture）；Windows 原约 27.8 秒的 `0xC0000005` 已定位至宿主 OpenSSL TLS 握手，SDK 的 `/OPT:NOICF` 消费参数已接入；Release 构建与实际 DLL 离线握手 3/3 通过，游戏关卡复测由用户进行；仅 reached-fault。证据 `.local/striketeam-media-producer-20261203/`、`.local/striketeam-windows-fix-20261203/`、`.local/striketeam-level-crash-20261203/` | — |

## 未闭合问题

- [DVM-260](KNOWN-ISSUES.md) 五阶段 macOS 已验收；数组/ROM String 的 value/NIO 共用稳定 guest payload，JNI 双后端 399/399、dalvik 85/91、九场景 6/9，耗时/帧时间门禁通过；Windows 未验证。

- 退出顺序：除上表外，GC 全周期、直接写入 ABA、直接访存卸载 quiescence 未验收；
  Java-only 线程误交 clone join 已修，MCP shutdown 稳定性待验。
- 门禁：[WU7-T](KNOWN-ISSUES.md) 已清理 HEAD
  测试失败，但现已不再全绿：受影响主题 672 用例中 ogplay_tests 仍有 31 个失败/崩溃、app 测试 DIAG-4 失败，9ab2ccd0 上同样存在，见 [DVM-369](KNOWN-ISSUES.md)；未跑全量。
- 一致性：dalvik/tests 双后端 86/91（94.5%，044-proxy 已通过，见 DVM-259/369）；threaded 89/92，068/086/087 经动态 DexFile 转为通过，switch 未复跑；035/046/070 通过，085 oracle 排除；070 共享数组已修复，见 [DIAG-7](KNOWN-ISSUES.md)；JNI 双后端 399/399（100%，DVM-260 / ADR-0152、0153：pending 按 Dalvik 非 CheckJNI 放行、heap capacity 对齐 4.4；JNI/dalvik 零回归、基础场景 6/9 无新增失败），静态覆盖 233/233（100%），见 [DIAG-8](KNOWN-ISSUES.md)。 Framework A–D=0/521/173/13/2、E=27/0/0；八类撤换，见 [DVM-268](KNOWN-ISSUES.md)。 BootDex父类准入，场景待外验。
- `--ephemeral-sandbox` 下 Dungeon Hunter 约 106 帧抛 `Invalid path: /sdcard`；持久沙盒不复现。
- 跨平台：近期修复多只在 macOS 实跑；[VFS-07](KNOWN-ISSUES.md) macOS 待验证。

## 支持边界与未验收项

- Profile（[APS-15](KNOWN-ISSUES.md)）：仅接受 v4 identity；API 19、入口、ABI、VFS 与音频走通用路径。Angry Birds 无 Profile 可启动并退出 0。

- VFS：语义根删除返回 EBUSY、缺失自动重建并记 warn；37 定向用例/436 断言通过，TML 现有 `-3` 持久沙盒自动恢复 obb，连续两次启动越过打开阶段、根保留且既有文件哈希不变，同达 Mono sigaction / Unity EGL 首错（证据 `.local/sandbox-roots-{tests.log,proof.json}`）。多实例需显式 installation-id；PackageManager 的安装清单枚举仅含当前 APK；多 ROM 未验收。
- GUI/Dashboard（[GUI-10](KNOWN-ISSUES.md)）：core 改为 C++ 外观与共享游戏库，桌面/CLI
  各自拥有交互；库锁/运行锁、CLI library、参数往返及两条真实 APK 有界路径已在 macOS 验证。
  Windows Release/原生 GUI 链路待复验（GUI-9 证据属旧架构）。macOS 交付 ad-hoc 签名 OGPlay.app
  （[GUI-11](KNOWN-ISSUES.md)），冒烟/包/游戏模式与真实导入→启动→移除流程已验；Linux GUI 未接入。
  同包导入可选择覆盖指定实例或另加副本；覆盖保留存档和设置，不选新数据包时保留原数据包，macOS 定向回归及 Release WebView 冒烟通过，向导点击未实测。
  数据包导入默认复制入库（[GUI-12](KNOWN-ISSUES.md)，APFS 克隆），GUI 向导点击未实测；
  游戏退出后按运行时缺失路径提示挂载位置（[GUI-13](KNOWN-ISSUES.md)），App 内点击未实测。
  每次库启动记录运行结果（last-run.json），失败游戏归入“待排查”，CLI `library list --filter attention` 同源（[GUI-23](KNOWN-ISSUES.md)），App 内点击未实测。
  Windows 启动器单例与托盘/最小化恢复已通过 Debug / Release 专项实测（[GUI-21](KNOWN-ISSUES.md)），Release 已重建。
- 图形：P1 范围内的 ROM 图形、软件 Canvas、效果、NinePatch 与 Camera 已接通 Skia。整形与双向重排仍降级；WebP 编码、Parcel blob、排除的图形能力仍有缺口。macOS arm64 已验证，x64 仅交叉链接，Windows/Android 未实跑。实际 context-loss、多窗口/透明 Activity 未验收；GLES1 vertex-array 首错未重达。
  SurfaceTexture 公共队列/Java 与 SwiftShader 合成帧外部采样闭环已验；Metal 无 external，
  MediaPlayer/NDK producer 与启动后端选择未接入（[APS-14](KNOWN-ISSUES.md)）。
- 音视频（[DVM-189](KNOWN-ISSUES.md)）：视频改为链接裁剪版 ogplay_ffmpeg
  （[VID-1](KNOWN-ISSUES.md)），macOS arm64 真实 CG 实测正常；预编译包已含 macOS arm64 与 Windows x64，Windows CG 未验；
  raw-resource 完整链、手动音频写入、媒体主时钟与影音同步未验收。
- 输入/显示（[INP-8](KNOWN-ISSUES.md)、ADR-0142）：仅内置直通/Esc + 用户 input.toml，删除 Profile 输入与类型模板。显示宽高（默认 1280×720、1..4096）、密度（默认 320 dpi、72..1280，写入 guest DisplayMetrics）和超采样经游戏 > 全局 > 默认解析；Angry Birds 720p/480p 活跃帧耗时中位数 5.29/1.83→1.30/0.78 ms，macOS 各 4000 帧退出 0（[WU-PERF-17](KNOWN-ISSUES.md)），basic 场景待复验；Angry Birds 1024×600 启动、F2 创建 J 键保存、重启加载及 F1 提示已实测，两次退出 0。input.toml 未知键（含旧 template）读取时跳过；滚轮与触控板捏合内置合成双指捏合（[INP-9](KNOWN-ISSUES.md)），Angry Birds 滚轮与 macOS 触控板缩放已手测；FPS 准星 look/相对鼠标（[INP-10](KNOWN-ISSUES.md)）待实机验；Windows/Linux 未实跑。
- Android（[AND-1](KNOWN-ISSUES.md)）：一加 7 Pro（Adreno 640，ANGLE 仅 ES 2.0）上 Demo 标题画面呈现、触摸进入选关；退出、切后台与屏幕方向未验。
  启动器已换成 WebView 承载的 webui（[AND-LAUNCHER](../tasks/AND-LAUNCHER.md)），PJZ110 上导入（含 ZIP/RAR 游戏压缩包，SAF 选取不再先复制）、设置、启动与退出回报实测；Android 构建只含竖屏触屏的手机布局（平板暂同），桌面构建只含游戏机布局。
  游戏压缩包已切到 7-Zip 动态库，macOS CLI 已验证 ZIP/RAR 导入及 solid 7z 定向用例，Android APK 已确认打包；新库真机待验。
- 性能（狂野之血 GloftWBHM 1.1.5 动态主菜单，Release）：renewable JNI 帧除 eglSwapBuffers/BufferQueue.Enqueue
  外走快速宿主调用，M1 Pro 720p 解锁副本 101→133.7 FPS；Vulkan 呈现读回改为 RGB565 先在 GPU 转 RGBA8 并启用
  PBO 异步，一加 13 1080p 原 APK 19.6→60.3 FPS（达 60 Hz 上限）。D3D11 仍同步读回；计数见 Dashboard `perf`，
  基准 `tools/perf_bench.py`。
  - JNI native 导出解析结果按长名缓存（每次未命中要扫描约 9.2 万个符号）：macOS 同机交替各跑 5 轮，中位数 130.3→154.8 FPS。
  - ARM64 Dynarmic dispatcher 先查每 CPU 直接映射表再回落 C++ 查找：macOS 交替各 5 轮中位数 149.5→161.1 FPS，240 秒长跑无故障。
  - APK native 库映像改为共享不可变缓冲，inventory 各副本与 `/data/app-lib` VFS 文件共用一份：Wild Blood 菜单（120 FPS 限帧）进程 footprint 约 1170→950 MB，帧率不变。
  - `UObject::execLetBool` 读 0x64 的间歇首错已定位为游戏自身的线程竞争（[应用差异](KNOWN-ISSUES.md#title-validation)），
    不是模拟层错误；派发线程与 API 19 一致，未加修复。当前制品无插桩菜单累计 800 秒未复现。
- WebView 的 macOS W1–W3 已收口（边界见 [guest/webview](../../src/guest/webview/MODULE.md)），Island xpromo→开场、
  Inotia3 联网新闻经代理显示；Windows WebView2/WGC 与代理、存储、输入定向已通过，原 APK 路径可达，明确差异与剩余边界见 [WebView 契约](../../src/guest/webview/MODULE.md)；Android 普通持久沙盒的宿主 WebView/随机回环认证代理已接入，AVD 定向通过、debug 包已安装，原 APK Island 离线 xpromo→Play Now 船只开场、Inotia3 中文协议滚动→同意→代理新闻→标题均已达并正常退出（证据 `.local/webview-host-android/`）；private/临时沙盒因已加载 profile 删除失败而回退，Linux 暂缓；TextToSpeech 未实现。
  macOS 主循环在 WebContent 存活时于空闲等待服务宿主 run loop；Island 1.3 Release 三轮 splash→web 从约 4.95 秒降到 3.88–3.92 秒，Play Now→开场与正常退出通过，证据 `.local/webview-runloop-idle/`。
  Windows Release 编译通过，无需修复；Island 1.5 三轮 engine→第二条 favicon 警告的中位耗时由 5.593 秒降至 2.360 秒（缩短 57.8%），xpromo→Play Now→船只开场及 MCP shutdown 通过（finished:true/exit_code:0），无新增 WebView2 错误；threaded WaitHostEvents/Clock 筛选 35/37 通过（等待器用例通过，DVM-110 terminate、HandlerThread 等待断言失败），证据 `.local/webview-runloop-idle-windows/`。Android 回包经独立主 Looper，不需改动等待实现。
- NDK Looper 支持 pipe 的 ident 和 callback 轮询；非 pipe fd、完整 mmap/lock 待验收。网络见 [runtime/net](../../src/runtime/net/MODULE.md)：
  默认离线，联网经宿主出口与宿主 TLS；Angry Birds、AC Pirates 的网络首错待复测。
