# 模块：session

## 职责

编排 APK identity、VFS、进程内 Android 服务、输入、统一 Clock 与运行检查点。
guest 主线程在独立宿主线程持续执行 ROM Looper.loop。session 提交启动、挂起、恢复和关闭请求给 AMS，向 WMS 输入分发提交事件，经合成器读取已提交的像素。

## 公共 API

- `/data/local/tmp` 映射到应用私有 cache，使 Bionic `tmpfile()` 可用。API 19 真机的应用不可写该目录；
  这是有意的宽松处理，因为 libjpeg 等 native 库取不到临时文件时会直接退出进程。
- `AndroidAppProcess::Create/StartApplication/StartLauncherActivity/Stop`：拥有 Manifest、
  native inventory/ABI、rootless guest process、动态 loader、DexVM、Application root 与
  Activity lifecycle；Create 只准备 API 19 system ELF，不预载 APK `.so`。Manifest MAIN/LAUNCHER
  是唯一根入口；无 native inventory 保持 Java-capable
  process mode。启动时执行 ROM RuntimeInit.redirectLogStreams，并按 commonInit 用
  getDefaultUserAgent 设置 `http.agent`；commonInit 的崩溃处理器、时区、日志与 socket tagger 不采用。
  对应 `ActivityThread.main()` 的进程内引导调用 ROM `CloseGuard.setEnabled(false)`，
  准备主 Looper、构造 ActivityThread、调用 `attach(false)` 经本地 AMS 投递 bindApplication，
  设置主 Handler、初始化 AsyncTask 并进入 ROM `Looper.loop()`。
  主队列首次空闲后发布 ROM Application，再允许启动 launcher。SDL 操作归宿主前端。

   把同一 sealed Manifest 的 package/version/target SDK/application
  label/icon/meta-data/requested permissions 注入 DexVM Android context；授权集合由 `ResolveAndroidAppPermissions` 从已挂载的
  `/system/framework/framework-res.apk` 读取权限定义后计算；配置缺失或解析失败明确终止启动。
  平台 normal/dangerous 授予，signature/system/development 拒绝；本 APK 自定义权限与未知来源
  权限保持授予，后者是兼容性偏离，完整规则见 dexvm_android 契约。
  安装事实装配后显式封存当前 APK 清单；Google Play 固定系统包按注入的 `google_play`
  开关另行投影（见 dexvm_android 契约）。独立未装配 context
  不视为空安装清单，也不读取宿主或 Launcher 的应用列表。
  同一 sealed Manifest 的 activity/activity-alias 也注入 context，供 `getPackageInfo`
  在 `GET_ACTIVITIES` 下发布当前包 Activity 元数据；Activity 主题注册按组件名以后声明覆盖，
  alias 直接使用 loader 封存的继承主题。receiver 声明独立注入，供当前包
  `getReceiverInfo/queryBroadcastReceivers` 使用，逐过滤器事实不合并。`AndroidAppProcessRequest` 同时把显式 `GuestProcFacts` 原样传给 native process；session
  接收按 manifest 顺序提供的原样 ROM 启动类路径 DEX，与应用 DEX 一起交给 bridge。
  系统数据由调用方预先挂载到 VFS；宿主 ICU 首次初始化经 core service 映射并校验
  与 `/system/usr/icu/icudt51l.dat` 挂载同源的 payload 文件，缺失/损坏明确失败。ZIP guest JNI 不再依赖 ICU 数据或 guest ICU 库。
  系统字体通过 payload 显式注入 ROM Typeface/Paint 的 Skia native，按 family/样式共享
  不可变字体；应用字体只经 APK assets 或 guest VFS，不读取宿主字体。
  不选择 Boot 类、不读取宿主内存，也不从 Profile 隐式覆盖虚拟设备 `/proc` 事实。
  外部 guest slice observer 及其可选宿主线程限定原样传给 native process。呈现帧来自
  WindowSystem 对软件/EGL/视频 Surface 的合成，FrameService 发布和回收不可变 RGBA 帧。
- `LoadTitleProfileText` / `LoadTitleProfile`：仅接受 v4 的 identity，
  旧 schema 和未知字段明确失败；Profile 是“仅 identity 的精确身份覆盖层”。
- `SelectApkCompatibilityProfile`：按 package 与可选 version/hash 约束选择覆盖；
  无匹配或纯 Java APK 可走 generic startup，ABI 只由 APK inventory resolver 决定。
- `LoadDevicePreset(directory, id)` / `LoadDevicePresetText`：读取 data/devices schema 1 设备预设，
  严格校验键、类型、范围，fingerprint 必须与 brand/name/device/build id/incremental 一致（与 tools/validate_devices.py 相同），未知字段失败；
  Build 身份、cpuinfo 身份、内核选项、GL 字符串与纹理族供运行时使用，核数、display、memory 仅校验并保留。
- `SuitableDevicePresets(manifest)`：只按 Manifest 返回适合该 APK 的机型预设，首个为推荐值，其余 APK 为空。声明必需的
  `com.nvidia.nvsi.*` 特性，或 supports-gl-texture 非空且全部为 S3TC 声明，即视为面向 Tegra；伴有 ETC1 或其他族的是
  多 GPU 版本，不推荐。不识别包名，不扫描资源、DEX 或 SO；只是建议，运行时不据此改机型。
- `TitleProfileCatalog::LoadDirectory`：稳定加载目录，校验非法及交叠身份；已删除旧的
  单根库 exact adapter，前端只投影 profile id。
  `LoadOptionalDirectory` 在目录缺失时返回空 catalog，已有目录使用相同校验。
- `DexActivityLifecycle` 启动或切换时等待主队列空闲，等待期间泵 HAL 网页主队列，允许同步 guest Cookie 查询在 onCreate 内完成。启动预算为 10 秒。到期时若主线程正争用 monitor 且直接持锁者在限时 Object.wait（含 park）中，允许等到新的 guest 等待期限再留 2 秒回调收尾，记录 startup_wait；同一期限不续期，总上限 30 秒。恢复等待主队列 2 秒，挂起等待 API19 STOP_TIMEOUT（10 秒），均不续期。实时会话到期后记录 slow_switch 并继续，主线程稍后按提交顺序完成剩余生命周期请求：Android 不因 Activity 回调慢而结束进程。手动步进到期即失败，逐帧等待不续期。启动、挂起、恢复和停止过程使用步进模式。实时会话在 Start 成功或 Resume 完成后跟随宿主单调时间，在 Suspend 或 Stop 开始时定格并切回步进模式；运行中切换 SetRealtimeVideoClock 即时生效。实时步进发布当前读数，手动步进每步固定推进一帧；每步提交输入和媒体 tick，并按帧率上限排队 vsync、放行 EGL swap。手动步进等待主队列处理到期工作、软件绘制和已登记 EGL 生产者完成或阻塞后读取合成器。实时前端在 step 前用 ReadyForFrame 查询，可选等待一个有界生产者切片，切片之间继续处理宿主事件，直接调用 step 也执行同一等待；实时模式等待期间 uptime 仍跟随宿主时间推进，生产者在 native 中轮询时间不会与步进互等。等待不持有 VM 执行锁，主线程的 guest 阻塞允许 GL 继续完成生命周期握手。EGL 生产者等待超过预算（实时步进 250 ms，手动步进 30 秒）时放行步进并记录警告，生产者下一次 swap 或可观测阻塞后恢复双向同步。
- `MapAndroidInput` 将通用 HID/SDL scancode 映射到 Android keycode，指针使用逻辑窗口坐标；WMS 拥有按键焦点、触摸目标和捕获。SDL 文本经本地 IMMS 的活跃输入连接交付。
- `FrameService` 接收合成器的不可变 RGBA 帧。全屏不透明图层满足尺寸、裁剪和覆盖条件时复用像素 lease。空图层产生黑底，干净帧保留发布序列。
  宿主重建窗口时可向 `RecomposeFrame` 提供单调时钟截止时间，仅延后空图层黑底，收到实际像素即结束等待。
  `CollectPendingFrame` 复用 step 的合成发布路径，允许实时限帧等待中收集晚到的窗口读回；只使用 step 在 VM 锁内取得的 WindowSystem owner，
  不重新获取 VM 锁、不推进 Clock、不派发 guest 回调或放行 swap。未变化的图层不重复发布，非运行或挂起时不收集。
- `Stop` 区分宿主关闭、guest exit 和运行故障。健康关闭在 Clock 预算内等 AMS 确认销毁，再停止音频、Java/native worker 和图形；保留原始故障与进程退出码。

- `BuildControlConfig` / `LoadControlOverride`（ADR-0142）：只合并“内置默认 → 用户
  input.toml”。内置仅鼠标/触摸直通与 Esc→Back，不提供官方区域或游戏键位。
  用户层只读取 zone/binding；schema 1、UTF-8、不超过 200 行，input.toml 中未知键跳过，
  按键编辑器 JSON 请求中的未知键明确失败。look 绑定字段为 zone、sensitivity、
  sensitivity_y、invert_y（布尔）、settle_frames、max_offset_x、max_offset_y、regrip
  （single/handoff）；button/key 可选布尔 release_pointer；lock 绑定只有 source/action/mode；
  swipe 绑定字段为 zone、dx、dy、duration_ms 与可选 reverse_source（双向滑动的反向键）。
  后层绑定替换同模式（或 `*`）共享输入源的默认绑定，none 解绑，区域按名称替换；
  未放置区域明确失败。`FormatControlLayer`/`SaveControlLayer` 保留 TOML 往返与原子替换，
  `DecodeControlLayerJson`/`WriteControlLayerJson` 共用同一 zone/binding 校验。
  `LoadControlOverrideIfPresent` 把缺失文件视为空用户层，不读取 Profile 或 bundled 模板。
- `Session::OpenEmpty/Close/State/Step/UntilFrame/Pause/Resume`：确定性会话原语。
- `AndroidAppProcess` 将 context 的 primary output 帧数/采样率经 boundary 构造选项注入
  OpenSL PCM 预取配置，与 ROM AudioSystem 设备参数同源，不提供隐式默认。
- `AudioOutputPump`：会话拥有的音频消费；实时 worker 按设备队列补 PCM，挂起时关闭已启动的设备，
  恢复时只重开由 pump 挂起时关闭的设备。离线路径按
  统一 Clock 差值换算帧数并保留不足一帧的余数。frontend 只注入 HAL 输出。设备
  启停、Submit 或水位查询失败时置位 `DeviceFailed` 并停止继续提交。设备、mixer 和 callback
  异常统一先调用显式 FailureInterrupt 唤醒 producer，再保存原异常并交还主循环。
  未注入 `sound_resource_loader` 时默认走 `LoadEncodedAudioWindow`。
  MCP 手动步进按 lifecycle Clock tick 差推进离线混音；许可 step 正在执行且 PCM writer
  被队列背压阻塞时，独立消费者可先混音释放 writer，避免主 Looper 写入与 step 后消费互等。
  提前消费帧从后续 Clock 额度扣回，不重复推进音频；无 step 或无背压不消费，不提交 HAL。
  消费者错误先 interrupt writer，再交还主循环，不能静默绕过写入。
  宿主协作停止期间恢复消费并暂启实时 worker，在生命周期回调结束、guest 线程退役前停止。
  mixer/callback 异常保留原异常并交还主循环，设备提交失败单独记录。进程按 stream 初始化 native gain，
  视频混音底座按每播放器 stream 应用增益；VideoView 固定 MUSIC，普通 MediaPlayer
  按已设置 stream，不在 session 再次缩放。

## 不变量

- Title Profile 仅接受 schema 4，root 只允许 schema/identity；identity
  只允许 package/version_code/so_sha256。文件 UTF-8、纯数据、不超过 200 行。
- Profile 不拥有运行时、资源、入口或音频策略。
  API 19 与 VM/guest call 默认值由通用实现决定；逻辑表面尺寸由用户设置提供；Manifest 和 APK inventory
  提供入口与 ABI，前端按标准 Android 路径装配 OBB 和外部目录。
- exact-key table 校验共用 TOML 私有入口，各 table 声明允许键集合与上下文。
- 身份必须精确匹配声明条件。
- 生命周期清理顺序固定，状态推进由固定帧步进驱动，不依赖 sleep。
- app process 发布逻辑键盘（id=-1）与鼠标映射触摸（id=0）；触摸轴范围采用逻辑窗口坐标。
  QueueInput 将宿主设备编号归一到这两个 id，Java 与 NativeActivity 输入队列共用该映射。
- app process 状态只允许 DexVmReady→ApplicationStarted→ActivityResumed→Stopped；
  frontend 不得跳过 Application 或直接选择/初始化 APK ELF root。
- Application 初始化失败必须先清除临时 root，且不得打开 surface、初始化或构造 Activity。

## 禁止

- 不复制每游戏帧循环。
- 不在代码中出现补丁地址。
- 不把导出符号、文件探针或模糊哈希当作游戏身份。
- 不恢复 Profile 声明的 JNI 调用序列或 Java handler 映射。

## 测试

`tests/session/` 覆盖 v4 身份/拒绝旧字段、生命周期、输入与确定性；
标准入口/音频见 application_startup 与 audio_track 测试，标准挂载见 run_apk_vfs 测试；
`rom_window_integration_tests.cpp` 通过 APK 验证 ROM 窗口、输入与呈现。

`tools/validate_title_profiles.py` 提供独立目录门禁。

纯 Java APK 也建立 NativeLibraryLoader，用于平台 Java 类加载 bundled JNI。
APK selected ABI 仍为空，application ELF 数仍为零。内部空 ARMv7 库视图只用于 API 19
系统进程，不表示 APK 自带 native 库。

根启动向 lifecycle 分别传实际 launcher descriptor 与 manifest component name，
alias 只影响实例化目标，Activity 的组件身份保留 alias。根启动和切换均在 attach base 后、onCreate 前附加 ComponentName/Intent；
旧实例保留自己的引用，不从进程 current_intent 动态读取。当前 APK 内受限隐式解析与显式
非根 alias 切换同样分别携带 Manifest 组件名和实际 target Activity descriptor。

AndroidAppProcess 把 sealed Manifest 的 application enabled、service 过滤器
及独立 `AndroidGuestPlatformConfig.android_id` 复制到同一 DexVmAndroidContext，并显式标记
inventory 已就绪；独立 VM 未装配时保持
未知，不能把缺少信息当作服务不存在。服务信息不参与 Activity 启动或产生绑定状态。
同一平台配置的 `strict_webview_errors` 只控制 Web facade 的开发诊断策略；默认关闭，
session 不据此创建浏览器、网络或 Activity 能力。

从 sealed Manifest 发布 application theme 与逐 Activity theme；alias 继承
目标 Activity，0 回退 application。integration 在 Activity.onCreate 前应用对应资源 id，
session 不解析 style/颜色或创建完整 Android Theme。


显式 guest Runtime/System.exit 先完成 BootDex hook 协议，halt 跳过 hook；VM 退出码
已发布的生命周期调用展开进入 Stop，不计为 guest fault。Application 内退出后不再启动
launcher；已退出 VM 的 Stop 不再调用 Java 生命周期回调。宿主 Stop 仍是已有取消/回收路径，
不隐式运行 hook；没有最后 non-daemon 线程结束自动退出或 hook 超时成功语义。挂起的原版
hook 可阻塞正常 exit，强制取消不能宣称正常 hook 完成。详见 ADR-0056。

DexActivityLifecycle 成功启动与恢复后向已连接 DiagnosticState 发布 running 阶段；无需启动写盘 coordinator，阶段 generation 仍由 DiagnosticState 维护。

退出前记录并退役已失败调用的 root JNI 异常；本地服务记录在 worker join 后由宿主回收。
native 清理失败仍继续关闭进程和 surface；前端保留运行首错，独立报告清理错误。

本地视频与软件 Canvas/EGL 通过各自的 ROM Surface 进入窗口合成器。

ADR-0095/0115：进程 Stop 显式区分 host shutdown、guest exit 与运行 fault，
退出事实优先。健康宿主关闭复用 AMS 的 suspend 路径，先调度 pause，再失焦、保存状态、stop 并隐藏窗口和 Surface。
保存状态的时序由 ROM 决定，targetSdk 低于 Honeycomb 时在 onPause 前保存。
所有 Activity 均收到 ROM 的 stop 确认且主队列空闲后，视为进程被杀。已 suspended 时不重复派发 pause 和 stop。
等待预算为 API19 ActivityStack STOP_TIMEOUT（10 秒，按宿主稳定时钟计，独立于逐帧回调预算）。
期间 VM 仍可创建 Java/native 线程，音频消费保持推进。确认后先调用显式
`before_guest_shutdown` 停止并回收音频消费者，再 BeginTeardown、VM shutdown/join；
超时传播原错并记 `session.lifecycle.cleanup_timeout`，到期后不继续 guest 回调。
宿主关闭不派发 Activity.onDestroy、Service.onDestroy 或 onServiceDisconnected；普通 Activity.finish 仍按实例执行 destroy 并传播异常。
进程关闭拒绝新转换/输入，关闭 ROM Looper/native 队列、join native/Java worker 后由 owner 退役媒体/图形
资源，再执行仍允许的 native cleanup。退出预算覆盖重入且不续期，首错保持、重复 Stop 幂等。
进程 Stop 不执行模块卸载式 DSO fini；底层显式 permitted 卸载/停机的执行与失败传播保持。
Java/native 进程退出事实发布后不再调用 guest 生命周期或 JNI 清理；原生
exit/exit_group 的真实退出码与展开规则保持。Stop 失败仍 join、flush、detach、关闭 surface；
取消不冒充卸载，native finalization 失败仍报告。

AndroidAppProcess 在 native 创建前由封存 Manifest 的 supports-gl-texture 决定默认厂商
压缩族：明确的单一已支持 ATC/PVRTC/S3TC 声明（可伴 ETC1）收窄发布，无/未知/多厂商声明
采用请求中设备预设的格式族，预设未指定时为 all。ASTC（LDR/HDR）声明不参与选族，只请求发布 ASTC LDR；未声明的应用不发布。
记录声明及策略来源，不会发布的未知声明记 warn；Profile 不提供纹理格式覆盖，不按名称猜资源。
各族的发布内容见[压缩纹理格式族](../gles/MODULE.md#压缩纹理格式族)。

AndroidAppProcessRequest 的原生单次调用默认预算引用 runtime/common 的统一看门狗常量
（100 亿 tick），与 AndroidGuestProcessRequest/AndroidGuestCallSessionRequest 一致；
Profile 和用户设置均不覆盖。

已解包 BootDex 显式交给 bridge；session 不读取宿主类路径。

ROM ActivityThread 在 Application 类初始化前以 ContextImpl.getCacheDir 设置 java.io.tmpdir，
按清单的 largeHeap 调用 VMRuntime.clearGrowthLimit。ActivityThread 使用独立 ContextImpl 附着 Activity。
具体窗口服务、Surface、输入和本地 Binder 边界见
[DexVM Android 契约](../runtime/integration/dexvm_android/MODULE.md)。

GPU 呈现认证使用 WindowSystem 的有效合成图层：裁剪、透明区域、alpha、可见性和
全屏不透明遮挡与 CPU 合成规则一致；唯一剩余图层须为候选 EGL window。认证代际只在
合成结构/生产者事实变化时前进，同一生产者的新像素不使它失效。legacy standalone EGL
作为 FrameService 的不透明基帧时，合成器须没有其他有效像素。共享 lease 与独占帧使用
同一认证语义；CollectPendingFrame 仍只收集实际像素变化，不拥有 GPU swap 或时钟。
