# 子模块：runtime/integration/dexvm_android

## 职责与装配

为 dex_activity 提供 Android native 与进程内服务绑定，将 session 的 VFS、窗口服务、
ANGLE、媒体、线程及平台事实接入 DexVM。禁止 title/厂商分支；不实现完整 Android、
跨进程 Binder/system_server、外部包数据库、真实 Play 或手机系统服务。移动宿主经 HAL 接入（ADR-0086）。

`catalog.cpp` 唯一注册；每类一个声明函数，命名规则同 [intrinsics](../../dexvm/intrinsics/MODULE.md)，shape/handler 在所属
content/os/view/graphics/gl/media/database/device family TU 同址。`shared.*` 仅跨类 helper；
禁止静态自注册、转发命名空间、字符串 handler id、单类 TU/misc 聚合。非 Android family
归 core；本地 PMS 集中在 `android_package_service.cpp`，AMS 的声明、组件调度及生命周期集中在
`android_activity_service.cpp`。平台事实由 `DexVmAndroidContext` / `AndroidCoreIntrinsicServices` 显式注入。

## 共用不变量

- 普通 Java 字段/数组/算法归 BootDex，catalog 仅 native/平台边界，不重复类或普通方法。
  工厂先初始化类再执行原构造器；host state 必须 owner-attached，具备 trace/sweep/clone policy。
  session root、object owner、window ID、native token 不混用，浅 clone 不提前释放共享 token。
- guest 引用强类型，字段用 bound token，flags 来自 `access_flags.h`；override 显式声明、不复制
  继承成员。token 不保存 host 指针，保存在 Java long；MediaPlayer.mNativeContext 沿 API19
  为非零 32 位 token；资源均登记 GC/teardown。原版 Java 的参数异常、状态及监听协议不另建副本。
- 资源/设备/路径/身份仅取显式 context，不探测 host。classpath 由启动类路径 jar 与 APK 组成：
  bootstrap 不见 APK、application parent-first，返回归档 guest 路径/entry，校验来源及 ZIP/CRC。
  启动类路径使用 `/system/framework/bootdex.jar`，按 DEX 条目顺序加载 OGPlay 与原样 API19 ROM DEX。
  APK 用 package_resource_path；无宿主文件映射/跨 VM 缓存。
  ROM 类调用未绑定 native 时记账并抛 UnsatisfiedLinkError。已绑定的显示降级由具体入口记账。
- 未实现记账并抛可捕获 Java 异常，禁止伪成功；结构化日志保留异常，回调保持身份/代际。
  Clock 唯一时间源，一个 guest 对应一个 host 线程，共用 VM 锁；图形 ANGLE，窗口/输入 SDL3。

IntentFilter 的 actions、categories、MIME、scheme、authority 和 Parcelable 协议归原版 BootDex；
Context 不持过滤器内容副本。宿主仅登记 receiver 身份，方法/签名中的类型引用使用同一 Java 类。
CountDownTimer 的状态和 tick/finish 算法归 BootDex，通过既有 Handler/Looper 与统一 Clock 调度，无宿主倒计时侧表。
Time 的 native 入口仅转发到 guest Calendar/TimeZone 实现；format 转发原版 LocaleData 和
系统资源字段，当前时间取既有 System.currentTimeMillis。

## Context、组件与进程

ROM Build 通过 SystemProperties 读取会话的模拟设备身份 `device_state.build_identity`：ro.product.manufacturer/brand/name/model/device/board/cpu.abi、ro.build.product/id/version.incremental/display.id/fingerprint 与 ro.hardware/ro.board.platform 由前端从设备预设注入，ro.serialno 取自每实例沙盒；ro.build.version.sdk/release/type/tags 固定 19/4.4.4/user/release-keys。身份默认全空，空字段不发布（Build 读到 "unknown"）；运行时不内置任何机型。

设备语言地区仅存 locale_language/locale_region，默认 en/US，严格校验小写两字母语言与大写
两字母地区。System 初始化从该事实写 user.language/user.region；bridge 通过 boundary
provider 发布同源的 DeviceLocale 投影，不向 core 注入 ISO3。Resources.getConfiguration 的
locale 每次取当前 Locale.getDefault；setDefault 不修改设备事实。只读 persist.sys.language/country 与
ro.product.locale.language/region 也从同一设备事实回答。前端在启动前注入选定语言，设置 UI、
Bionic 属性区与旧 headless HLE 不属于此边界。


ROM ActivityManager 通过本地 IActivityManager 获取内存和当前进程快照。栈顶未 stopped
（含 onCreate/onStart）为前台，否则任一可见为 visible，其余为 cached 后台。内存档位由
SystemProperties 读取本 VM 的常规 growth limit 与 maximum，largeHeap 不改变常规档位。

Context→ContextWrapper→Application/Service/ContextThemeWrapper→Activity 层级固定。
Context、ContextWrapper、PackageManager 整类执行 ROM；ContextImpl 和 ApplicationPackageManager
分别持有应用环境与本地 IPackageManager，构造、attach 校验和虚派委托由原版 Java 管理。
封存 APK 经 ROM ActivityThread.H 处理 bindApplication，LoadedApk/Instrumentation 创建 Application
及 ContextImpl。Application 和各 Activity 使用独立的 ROM ContextImpl，应用 loader 由 ROM
ApplicationLoaders 缓存，与 VM 应用类的 loader 同一对象。
APK 与 boot classpath 归档通过 HAL 只读映射持有 owner + span，封存 APK 的 VFS 只读节点、
资源及 asset 共用同一映射，不复制整份归档。boot DEX 的 STORED 条目借用归档区段并把
owner 传给 DexUnit；旧 deflate 条目仍解压到自有 vector。manifest、资源表、应用 DEX 与
native 库解压结果继续独立持有。映射期间调用方必须保证文件不被原地改写或截断；游戏库
更新/移除受 running 租约保护，payload 更新须在游戏结束后进行或发布到新目录。

封存 APK 默认将 classes.dex、classes2.dex…作为一组应用主 DEX 按 ART 语义加载：这是用户已同意的
API 19 有意偏离，全局开启且无游戏分支或开关。次级条目从 classes2.dex 连续递增，首个缺号即停止；
启动时全部解析并校验，非法条目明确失败并带条目名。同名描述符以编号最小的 DEX 为准，
后续副本不贡献成员、层级或注解，应用 DEX 组同样遵循 parent-first。ROM 加载器与 dexElements
保持原样；DexFile 的 int cookie 仍为主 unit ID，定义与去重枚举覆盖整组，关闭不卸载组内 unit，
次级 unit ID 不能作为独立 cookie。java.vm.version 仍为 Dalvik 1.6.0，MultiDex.install 可照常
提取并追加 dexElements，同一 loader 的已有类复用同一个 Class。
外部 DEX 和 MultiDex 提取归档经 VFS 打开并交给链接器按 loader 定义；外部归档仍只读 classes.dex，
独立 run-dex 的单 DEX 边界保持不变。
Activity、PhoneWindow、WindowManagerGlobal 和 ViewRootImpl 执行 ROM。AMS 通过 IApplicationThread
调度启动、暂停、停止、结果、恢复及销毁。当前 APK 的封存 Manifest 提供组件身份、主题和 alias。
同包 Activity 由封存清单解析。隐式启动遵守目标包，与 PMS 共用 MATCH_DEFAULT_ONLY 匹配，含 data 和 resolvedType。
唯一匹配且 alias 目标启用时启动，多匹配记账拒绝。task 与实例复用遵循四种 launchMode，
支持本地 for-result，包含 Fragment/子 Activity 的 resultWho 路由。resultWho 以宿主字符串保存，
交付结果时重建 guest String，由 ROM dispatchActivityResult 分发；finishSubActivity 同时匹配 caller、requestCode
和 resultWho（双方均为 null 或值相等）。ActivityOptions 的转场动画忽略并记录 UI 降级。
可见性按 API19 fullscreen 规则（透明/浮动主题）计算；被透明 Activity 覆盖的下层保持可见，停止时保留窗口。
动态透明转换遵循原主题的可转换条件；TranslucentConversionListener 完成回调尚未派发。
发起方不在栈中或正在结束时，不登记也不回送结果。有效结果请求遇到 singleTask 或 singleInstance 目标、
singleInstance 发起方或 FLAG_ACTIVITY_NEW_TASK 时，在调度暂停前立即回送 RESULT_CANCELED（保留 requestCode
和 resultWho，data 为 null），再按无结果启动。发起方已暂停时也立即投递，不等待恢复。
singleTop 按 API 19 topRunningActivity 跳过正在结束的 Activity，仅无结果请求时复用栈顶，否则新建实例并保留结果。
singleTask 目标或 singleInstance 发起方启动非 singleInstance 目标时，拒绝目标的自定义 taskAffinity。
NEW_TASK 只影响结果取消，不改变任务选择。忽略 CLEAR_TOP、SINGLE_TOP、CLEAR_TASK、REORDER_TO_FRONT 和 FORWARD_RESULT。
Activity 栈的服务入口与宿主启动、挂起、恢复和关闭共用可重入的 VM monitor，竞争时让出 VM 执行锁。
跨 Java 回调或等待时保护 token、Intent 和结果等引用，遍历先快照 token，返回后按 token 重查记录和状态。
token、Intent 与结果由 AMS 持有至对应确认。宿主关闭复用 suspend，等整栈 stop 确认与主队列空闲后结束进程；
guest finish 保留实例销毁与最后一个实例销毁后的退出信号。关闭截止时间按宿主稳定 Clock 计。
启动未安装包的组件或隐式启动无匹配时抛 ActivityNotFoundException。已安装的 Google Play 系统包未建模的启动仍记账拒绝。
未指定包的 ACTION_CHOOSER 优先匹配本包，否则记录日志和 UI 降级，不显示系统选择框。
忽略选择框或显式、隐式 HTTP(S) 浏览器时，有结果请求通过外部界面覆盖回送 RESULT_CANCELED；严格 WebView 模式仍拒绝浏览器。
覆盖不创建 guest Activity 或栈记录，按半透明界面处理：暂停栈顶并阻断窗口焦点和输入，保留窗口与 Surface。
API19 立即暂停调用方，本地覆盖通过主 Looper Handler 和统一 Clock 先等 1 秒再暂停，为 Swing Copters 等调用方的 GL 线程留出初始化时间。
发起方为 singleInstance 或带 FLAG_ACTIVITY_NEW_TASK 时，按 API19 在打开覆盖时先回送取消（data 为 null），再暂停和失焦；
若届时已有覆盖，则随该次覆盖关闭时派发。
若栈顶正在启动，等它恢复后再暂停。确认暂停后等 500 ms，将到期的结果按启动顺序派发，再处理待启动项或恢复栈顶，最后归还焦点。
宿主挂起时仍可结束覆盖并回送结果，栈顶等宿主恢复。调用方已结束或正在结束时丢弃其结果，宿主关闭或进程停止时清空覆盖及结果队列。
不启动其他应用进程，不提供跨进程 Binder 及系统任务管理。
AMS handleApplicationCrash 记录异常类、消息与抛出位置，并经 ledger warning 记账后返回；
不在服务内杀进程，后续退出由 ROM RuntimeInit 负责。

运行期固定方向请求在主队列安全点更新单显示的宽高与全局 Configuration。AMS 经
IApplicationThread.scheduleConfigurationChanged 交付进程配置。AMS 保存全局及每个 Activity 上次交付的独立快照，恢复可见前核对自身快照，不能把 Resources 的可变 Configuration 当旧值；可见且未结束的 Activity 按
Configuration.diff 与 ActivityInfo.getRealConfigChanged 判定 relaunch 或 activity configuration
通知。保存状态、销毁、恢复和应用回调归 ROM ActivityThread；资源及 DisplayMetrics 归 ROM
ResourcesManager.applyConfigurationToResourcesLocked，宿主只发布显示事实及新的配置值对象。
密度和用户显示设置只有启动入口，不提供宿主旋转、缩放或运行期密度设置。

| 内存查询 | 平台边界 |
| --- | --- |
| ActivityManager.MemoryInfo | ROM 值类，本地 AMS 写入注入快照；availMem=(free+cached)*1024，服务按 API19 阈值计算 lowMemory；缺内存事实 UOE，wrapper 共用 base |
| Debug.getNativeHeap* | 每次读取 guest Bionic `mallinfo()`，Size 为历史峰值 usmblks，AllocatedSize 为已分配 uordblks，FreeSize 为空闲 fordblks，单位为字节。宿主实现的图形、位图、ICU、TLS 等内存不计入。缺会话或导出时抛 UOE。 |
| Debug.getPss() | 与 getMemoryInfo 共用快照来源、校验和失败语义，返回当前进程 dalvik、native、other 三类 PSS 之和（KiB）。 |
| Debug.MemoryInfo | Debug 与 MemoryInfo 整类执行 ROM；native 写入快照，原版字段/构造/汇总/Parcel；仅当前进程，注入值优先 provider，全部校验后提交；缺事实/忙 UOE，非法数据 IAE，null NPE；无 PID 查询/trace/DDMS |

FileObserver 的线程、弱引用与监听器分发由 ROM 管理。ObserverThread 的四个 native 共用
[VFS inotify](../../vfs/MODULE.md#进程内-inotify)，只观察进程内事件。创建实例或添加监听失败返回 -1，
撤销忽略已失效的 watch。阻塞读取时释放 VM 执行锁，恢复后按记录顺序回调原线程的 onEvent，
无名称时路径为 null。普通信号中断后继续读取，进程退出时结束等待并释放描述符。

SystemClock 只绑定 native 时间源，sleep 执行 ROM；currentThreadTimeMillis/Micro 与 core
VMDebug.threadCpuTimeNanos 读取当前 guest 线程共享 CPU 账户的 run_ns，分别截成毫秒/微秒/纳秒，
与 CLOCK_THREAD_CPUTIME_ID 同源，阻塞不累计，不再用 uptime 代替 CPU 时间。ROM
android.net.http.ConnectionThread 的耗时统计因此排除请求等待；Looper/MessageQueue 未发现
对原错误行为的依赖。MessageQueue、Java EGL 同步及 AudioTrack 阻塞写使用 base off-CPU 原语。
Process 的 myPid/myUid/myTid 经
Libcore.os 的 Posix native 读取本进程事实（myTid 只取身份 TID，不准备 native context），优先级不映射宿主调度。get/setThreadPriority 按
getpriority/setpriority(PRIO_PROCESS) 语义读写进程 GuestThreadLifecycle 的唯一 guest nice，与 ARM
96/97 和 clone 调度继承同源；Java 身份分配时登记生命周期，不需要 native CPU/TLS/JNI 上下文。
tid 0 为调用线程、PID 对应主线程，默认 0，越界钳到 [-20,19]，非 running TID
抛 IAE("Given thread does not exist")；线程退出即丢弃。Thread.setPriority 不联动 nice。sendSignal 仅允许本 PID
的 SIGKILL，沿不可返回退出协议；其他信号/外部 PID 按方法记账拒绝。Trace 的 native
只启用 view 调试标签并写结构化日志，不探测宿主 tracing。Environment 整类执行 ROM，
路径从 guest environ 读取，卷查询经本地 IMountService 提供唯一外置 VFS 卷。

## PackageManager、权限与路径

本地 PMS 发布 session 封存的当前 APK Manifest/path/label/permission/feature，并从由 `google_play` 过滤的固定系统包表回答受支持的单包查询。
值对象来自 BootDex，Context 保持稳定 ApplicationInfo，查询返回独立值；FLAG_INSTALLED 是已知事实。
ApplicationInfo.theme 和 ActivityInfo.theme 发布各自的 Manifest 值，未声明为 0。alias 沿用目标快照，ActivityInfo.getThemeResource() 由 ROM 回落到应用主题。
ActivityInfo 按组件声明发布 labelRes 和 nonLocalizedLabel，未声明时由 ROM 处理应用标签回退。
ActivityInfo.flags 目前只发布 Manifest 已解析的 FLAG_HARDWARE_ACCELERATED（常量读取 ROM），其他位暂未解析；
receiver 不发布该位，ApplicationInfo 不添加对应位。此标记不改变现有宿主硬件 Canvas 不可用的事实。
meta-data 的 value 解码 ARSC 类型（含 float→Bundle.putFloat），非 RIGID 不支持类型告警忽略，
TYPE_NULL 缺 value/resource 仍失败；Manifest TYPE_STRING 转换失败保留 Bundle null string，
key 仍必须存在，NUL/孤立 surrogate 保留 Java code units；resource 保留 ID，application/组件分别物化；selected-ABI 库
在 `/data/app-lib` 只读挂 VFS，`/data/data/<包名>/lib` 为其别名；nativeLibraryDir 仍为 `/data/app-lib`。

| 查询 | 支持与失败边界 |
| --- | --- |
| getInstalledPackages/getInstalledApplications | 封存当前 APK 加上当前存在的 Google Play 系统包（含停用包），通过 ROM ParceledListSlice 返回独立列表，分别复用包/应用投影；系统包按单包查询规则投影，未建模字段为 null，不中断列表。缺安装清单的应用列表查询记账失败 |
| getInstallerPackageName/setInstallerPackageName | 当前 APK 与表内系统包的安装来源按目标包会话内保存，未设置为 null；未知 target/非空未知 installer 抛 IAE。新旧 installer 与调用 APK 证书不同时抛 SecurityException；只允许本 APK 证书来源或清除，不推测商店 |
| getResourcesForApplication(String) | 当前包共用应用 Resources/AssetManager；开启 Google Play 时 GMS 使用独立资源表；未知包（含空串/system）NameNotFoundException，null NPE |
| getPackageArchiveInfo | ROM PackageManager/PackageParser 从 guest VFS 中的 APK 解析 Manifest。缺路径或损坏归档沿 ROM 返回 null |
| getApplicationInfo | 当前包的独立 ApplicationInfo，含按请求返回的元数据及当前应用启用设置；表内系统包返回最小 ApplicationInfo |
| getPackageInfo/getPackagesHoldingPermissions | 当前包按请求投影 activities、receivers、services、providers、instrumentation、权限、配置及签名。组件数组保留声明顺序和 alias；仅按组件声明过滤禁用项。没有声明时数组为 null；已有声明但全部被过滤时为零长度。Instrumentation 仅发布元数据。getPackageInfo 对表内系统包按请求返回已声明的活动、服务和已登记的证书 |
| getActivityInfo/getReceiverInfo/getServiceInfo/getProviderInfo/resolveContentProvider/queryContentProviders | 当前包组件或 authority。组件查询与 AMS 共用应用及组件的有效启用状态；同名 Activity/receiver/service 取最后声明。Provider 可按请求发布 URI 授权模式。前三个 getter 查不到组件时，本地 PMS 返回 null，由 ROM ApplicationPackageManager 抛 NameNotFoundException |
| getPermissionInfo/queryPermissionsByGroup | 当前 Manifest 注册的权限定义，GET_META_DATA 发布定义元数据。仅请求或授予的权限仍无定义。getPermissionInfo 查不到定义时，本地 PMS 返回 null，由 ROM ApplicationPackageManager 抛 NameNotFoundException |
| queryIntentActivities/resolveIntent/queryIntentActivityOptions/queryIntentContentProviders | 当前 APK 显式组件及隐式过滤器。隐式查询的 action、scheme、type 全为空时，指定本包则遍历本包过滤器，未指定包名则返回空列表。ROM IntentFilter 匹配 action/category、MIME、scheme、authority 与路径模式，按优先级、DEFAULT 与匹配分排序；resolveIntent 取首项。queryIntentActivityOptions 按 API19 将 specifics 前置，去除组件/action 重复和 caller，按 flags 保留 filter；非 user 0 返回空列表 |
| queryBroadcastReceivers | 支持显式组件；隐式查询要求非空 action、同一 filter category 子集、无 selector/data/type，按启用状态过滤并稳定排序。候选 data 条件无法解析时记账失败 |
| queryIntentServices/resolveService | 支持显式组件（含 selector）及经 ROM IntentFilter 的本包隐式匹配。隐式查询的 action、scheme、type 全为空时，指定本包则遍历本包过滤器，未指定包名则返回空列表。排序与 Activity 相同，resolveService 取首项。应用/组件启用状态及 MATCH_DEFAULT_ONLY 参与筛选；独立进程服务保留清单事实 |
| get/setComponentEnabledSetting、setApplicationEnabledSetting | 当前 APK 的会话内启用设置；组件校验覆盖 activity/alias、receiver、service、provider、instrumentation。组件 DEFAULT 清除覆盖，ENABLED/DISABLED 写入相应集合，3/4 警告后忽略；应用接受 0..4。未知包/非法 state 抛 IAE，他包须 CHANGE_COMPONENT_ENABLED_STATE，普通 APK 修改 Google Play 系统包总被权限拒绝。类名缺席时 targetSdk≥16 抛 IAE，旧 APK 警告后接受；同值 no-op，变更且未带 DONT_KILL_APP 则经 AMS 强制退出本包。组件 get/set 与应用 set 对非 user 0 分别返回 2/静默忽略/静默忽略 |
| addPreferredActivity/replacePreferredActivity/clearPackagePreferredActivities | 首选表恒为空；add 无 action 时忽略，replace 先校验仅一个 action、无 authority/path/type、至多一个 scheme。无 SET_PREFERRED_APPLICATIONS 时 targetSdk<8 忽略，否则 SecurityException；有权限的 add/replace 仍记账拒绝存储。本包 clear 为 no-op，他包按相同权限规则 |
| clearApplicationUserData/getPackageSizeInfo | PMS 清数据以 CLEAR_APP_USER_DATA 拒绝；包大小先查 GET_PACKAGE_SIZE，无权限 SecurityException，有权限仍记账拒绝，暂不统计 VFS 或异步回调 |
| 暂缓的 PMS/AMS 操作 | setLastChosenActivity、setPackageStoppedState、AMS clearApplicationUserData、startActivities、grantUriPermission、revokeUriPermission、openContentUri、appNotRespondingViaProvider、startActivityAndWait、startActivityWithConfig 保持原有记账拒绝边界 |
| bindService/unbindService | 显式和隐式统一解析；主线程、当前 APK 启用的同进程服务。仅 BIND_AUTO_CREATE 触发创建，其他连接可挂起，服务创建后先调度 onBind、再调度 onStartCommand。started 或存在 AUTO_CREATE 连接时保持存活；停止时先通知剩余连接断开并移除，再调度 onUnbind 和 onDestroy；会话关闭只调度 onUnbind/onDestroy，不发断开回调。BIND_DEBUG_UNBIND 和旧版 ContextImpl 使用的 BIND_WAIVE_PRIORITY 不影响存活；其他 flag 记账拒绝。独立进程/isolated 返回 false，仍登记连接且可解绑，无回调（[ADR-0170](../../../../docs/adr/runtime.md#adr-0170)） |

启用状态由 `device_state` 唯一保存，仅当前会话有效、不持久化，也不发送 PACKAGE_CHANGED 广播。
组件按 API19 Settings.isEnabledLPr 判定：GET_DISABLED_COMPONENTS 放行；GET_DISABLED_UNTIL_USED_COMPONENTS
在应用状态 4 时放行；其后应用禁用优先，再看显式启用/禁用集合，最后回落 Manifest enabled。
应用启用设置沿 API19 ApplicationInfo 投影。PMS 组件 getter、Intent/provider 查询与 AMS 的 Activity
解析、Manifest 广播投递、Service 启动/绑定、attach 的 Provider 安装共用此判定；PackageInfo 组件数组
仍只按 Manifest 声明过滤，ComponentInfo.enabled 仍发布 Manifest 值。

本地 PMS 按 API19 各入口实际消费的 flag 掩码处理，忽略其余位。GET_UNINSTALLED_PACKAGES 对已安装的包不影响查询结果。
GET_DISABLED_UNTIL_USED_COMPONENTS 按应用启用设置生效。GET_GIDS 按固定 API19 AOSP platform.xml、AID 定义和会话已授予权限生成。
GET_SHARED_LIBRARY_FILES 按 API19 aosp_arm 的 XML 库注册表发布 guest 路径，必需项在可选项之前。
没有可发布路径时为 null；未知可选项跳过，未知必需项记账拒绝。路径是包元数据，库加载由独立机制负责。
GET_SIGNATURES 从 package_resource_path 对应的封存 APK 字节惰性提取证书；每会话用 once_flag 缓存
成功的 DER 或解析错误。每次请求创建新的 ROM Signature(byte[]) 和数组，解析失败逐次记账并抛出 UOE。
证书提取边界见 [loader 契约](../../../loader/MODULE.md#公共-api)。

Google Play 系统包的元数据查询忽略 API19 掩码外的位，启用状态取系统包表。GET_ACTIVITIES 返回 vending 的
商店入口，GET_SERVICES 按包筛选服务声明，与组件查询共用声明和投影。无声明的数组及应用级 meta-data 为 null。
请求未建模的 receivers、providers、instrumentation、permissions、requestedPermissions、configPreferences、
reqFeatures 或 gids 时，相应字段为 null，按 `dexvm.disabled_system_packages` 记账，不抛异常。
getApplicationEnabledSetting 对 vending 返回 DEFAULT、对 gsf 返回 DISABLED_USER；getPackageUid 返回预留的应用 UID，isPackageAvailable 返回 true。
这些系统包查询限 user 0，跨用户查询抛出 SecurityException；启用设置写入边界见上表。
getPackagesForUid、getNameForUid 和 checkSignatures 的事实范围仍为当前 APK。
除 GMS 只读资源 APK 外，系统包的 APK 与数据路径仅作元数据发布。GET_SIGNATURES 对 vending 和 GMS 返回表内登记的公开证书。
gsf 未登记证书，GET_SIGNATURES 返回的 signatures 为 null，并按 `dexvm.disabled_system_packages` 记账。不伪造证书。

显式查询优先使用 Intent 的 component，其次取 selector 的 component；按对应组件 getter 投影，
MATCH_DEFAULT_ONLY 和 GET_RESOLVED_FILTER 在显式路径无效果。命中时 ResolveInfo 仅填对应组件；
组件缺失或包未安装时返回空列表，resolveIntent 和 resolveService 返回 null，不记账。本包清单不可用仍记账失败。
隐式匹配时 GET_RESOLVED_FILTER 发布匹配过滤器。
广播查询先检查显式组件或 Intent/selector 的目标包，再检查 resolvedType 和过滤条件。setPackage 指向未安装的包时，
API 19 返回 null；这里与 queryIntentServices 一致返回空列表，兼容直接遍历结果的应用。
广播同名声明各自保留过滤器与配置，跨声明按组件去重，首个匹配提供结果。
permission/exported 不限制声明查询；服务启动与绑定按各自的进程边界处理。
独立进程/isolated 服务 start 返回 null、bind 返回 false，每次记账并限流 warn，
PackageManager 保留清单事实（[ADR-0170](../../../../docs/adr/runtime.md#adr-0170)）。显式或隐式绑定在主 Looper 异步 construct/attach/onCreate/onBind 后交付原本地 Binder；
同组件共享，创建、绑定、解绑和停止经 ROM ActivityThread.H 排队；回调及释放按 ROM 调度。
连接早于 bind 结果登记、失败可解绑一次；Context 强边/session roots 保活连接/Intent/服务。
进程退役只清理宿主侧服务记录，不调度解绑、Service.onDestroy 或 onServiceDisconnected；
定向反射不解析无关签名。

权限定义/requestedPermissions/granted 独立；会话从 guest VFS 的 `/system/framework/framework-res.apk`
读取平台权限定义，读取或解析失败即启动失败。平台 normal/dangerous 授予，signature、signatureOrSystem
（含 system 标志）及 development 不授予；当前 APK 自定义权限按同证书授予。其他应用定义或来源未知
的权限有意保持授予，视为普通手机已安装其定义应用，偏离原版未知权限拒绝规则。
所有服务权限判断只经 `HoldsPermission` 查询 granted 集合，申请本身不构成授权。
checkPermission 仅 self PID/UID，外部/未授予 denied，
null permission IAE。checkCallingPermission 无 Binder 时总 denied，CallingOrSelf 查 self，enforce
拒绝抛 SecurityException；无 UID 数据库/Binder caller/运行时授权系统，wrapper 委托 base。
code/resource 共用 `/data/app/<package>-1.apk`，files/cache 经 VFS；getFileStreamPath/openFileInput/
openFileOutput 共用单文件名校验，前者不创建，后者 PRIVATE 覆盖/APPEND 追加。getDir(name,PRIVATE)
返回 `app_<name>`，mkdir 失败仍返回 File、实际 IO 由 VFS 判定；名称含 `/` IAE，null/空串沿 API19
拼接，路径由 LoadedApk 的安装信息固定，不随宿主元数据改写。文件流和目录操作使用 VM 已绑定的 VFS；
getObbDir(s) 经 ROM Environment 与挂载服务取得 primary external 的 `Android/obb/<package>`。
权限设置保留现有 VFS 的未实现记账，返回值按 ROM 处理。

## 服务、设备与网络边界

ROM ServiceManager 经 BinderInternal 取得进程内服务目录。注册表和 Stub 归当前 VM，
Stub.asInterface 返回 queryLocalInterface 的本地对象，缺席按服务名记账并返回 null。
calling identity 固定为进程 UID/PID，StrictMode mask 按执行上下文隔离。无跨进程 Binder。

| 能力 | 支持范围与所有权 |
| --- | --- |
| DisplayManager/UiModeManager | 本地 IDisplayManager 发布单显示和原版默认 WifiDisplayStatus。本地 IMediaRouterService 登记当前用户的客户端且提供空全局路由目录；默认路由由 ROM MediaRouter 管理。Wi-Fi 显示控制保留权限和扫描登记检查；无适配器时无无线动作。UiModeManager、初始 Configuration 与资源匹配共用设备 uiMode，普通手机默认 NORMAL、NIGHT_NO。 |
| Settings/SystemProperties | ROM NameValueCache 通过本地 Settings provider 读取 System、Secure、Global。只读默认层取 API19 常量和会话设备状态，进程内写入层优先；URI 表查询包含默认行，支持投影与名称筛选。System 有效值变更递增版本并由 IContentService 通知，写需 WRITE_SETTINGS；Secure/Global 写抛 SecurityException。依赖未建模服务的键不发布。SystemProperties 从显示、电话和 VM 配置读取事实，键集合是 android_os 中的唯一属性表，内置 getprop 读同一张表；Secure ANDROID_ID 取自沙盒。 |
| Notification | ROM Notification/NotificationManager 持有字段、构造、extras 与本地 Parcel 值；本地 INotificationManager 按当前包 tag/id 保存通知并支持取消。展示记 UI 降级，跨包访问检查 UID；无系统展示、声音、点击或持久库存 |
| SMS | SmsManager 和 SmsMessage 来自原样的 telephony-common.jar。PDU 由 ROM 解析。本地 ISms 对获准查询返回无 SIM、无 IMS 状态，获准发送请求记账拒绝。无 Phone/RIL、SIM 存储或短信传输 |
| NFC | ROM NfcAdapter 经 IPackageManager 查询 NFC feature，缺席时 NfcManager 捕获 UOE，默认适配器为 null；无监听或通信 |
| PendingIntent/AlarmManager | 当前 APK 的单 Activity/service/broadcast 令牌（另有上文 GMS 登录 PendingIntent，仅它可经 startActivityIntentSender 启动），创建只保存 Intent 快照及匹配身份。ROM Intent 处理快照、filterEquals、replaceExtras 和发送时的 fillIn。已取消令牌返回 START_CANCELED，ONE_SHOT 先失效后发送。发送使用正常的进程内 Activity、Service 和广播入口；广播完成回调等待接收器完成。闹钟按令牌替换或取消，主 Looper 使用统一 Clock 区分 RTC 和 elapsedRealtime，按窗口起点触发，补算重复次数并附带 EXTRA_ALARM_COUNT。条目随进程清理，无持久化或进程外唤醒。selector、content MIME 推断、跨包解析和 Parcel 仍受现有边界约束。 |
| Connectivity/Wifi | ROM ConnectivityManager 使用本地 IConnectivityManager。支持的类型取自 framework-res 的 networkAttributes，保留 Wi-Fi 和 GSM 移动系列。Wi-Fi 默认开启但断开，无 SIM 的移动网络断开、不可用、subtype UNKNOWN；活动网络为 null。NetworkInfo 查询需 ACCESS_NETWORK_STATE，返回原版对象并按 API19 对缺席类型返回 null。getConnectionInfo 需 ACCESS_WIFI_STATE，返回断开的 WifiInfo；初次注册可收到断开的粘性广播。Wifi 开关归会话。会话 socket 栈为联网模式且 Wi-Fi 开启时同一事实改为已连接 Wi-Fi：活动网络、类型 1 与粘性广播为 CONNECTED（extraInfo 为带引号的 SSID "OGPlay"，无 noConnectivity），isActiveNetworkMetered 为 false，Wi-Fi 的 LinkProperties 接口为 wlan0，带设备地址、默认路由与 DNS，WifiInfo 带 SSID、BSSID、RSSI、链路速率、设备 IPv4 与 COMPLETED；关闭 Wi-Fi 即断开。getDhcpInfo 不返回 null：已连接时为设备 IPv4、/24 掩码，网关、DNS1 与 DHCP 服务器同为 `gateway_ipv4`，未连接时各项为 0。系统属性 net.dns1 与这些 DNS 取同一值，未连接时不存在；native 属性区是启动快照，会话中切换 Wi-Fi 开关不更新它。 |
| TrafficStats | 字节数取会话 socket 栈的非回环收发，总量、wlan0 与本应用 UID 同值，其他 UID 与接口为 0；包数与 lo 返回 UNSUPPORTED（-1）。无 netstats 服务，getMobile* 与 incrementOperationCount 不可用。 |
| USB/备份 | ROM UsbManager 使用本地 IUsbManager，设备列表为空，配件缺席，打开设备或配件返回 null，权限查询 false。USB 管理权限不授予普通 APK，设备权限 PendingIntent 投递显式失败。ROM BackupManager 保留服务缺席语义，备份请求不排队，恢复请求返回 -1、无恢复会话。 |
| AppOps | ROM AppOpsManager 经本地 IAppOpsService 查询包名归属和操作模式，默认模式与切换码由 ROM 提供。会话内记录操作、客户端令牌与监听器，使用统一 Clock；模式变更直接通知本地回调。普通 APK 的统计查询与全局重置经 AMS 拒绝。无持久化或跨进程服务。 |
| UserManager | 本地 IUserManager 建模单一 owner（ID 和 serial 为 0）、无访客、全局用户限制或限制 PIN。当前应用的限制经本地 PMS 校验身份后可在会话内读写独立 Bundle 副本。普通 APK 的管理操作经 AMS 权限检查拒绝。无持久化。 |
| DropBox | 本地 IDropBoxManagerService 经 ROM Global Settings 读取标签开关，拒绝空条目，接受启用标签的条目并交由调用方关闭。条目不保存、不广播，普通 APK 的读取经 AMS 权限检查拒绝。 |
| Wi-Fi Direct | 设备无 `android.hardware.wifi.direct`，本地 IWifiP2pManager 恒处 API19 WifiP2pService 的 P2pNotSupportedState。getMessenger 需 ACCESS_WIFI_STATE 与 CHANGE_WIFI_STATE，返回主 Looper 上的本地 Handler（不可返回 null，否则应用得到空 Channel）：操作请求异步回复 P2P_UNSUPPORTED，查询回复空对端、连接和持久组对象，组信息为 null；SET_CHANNEL 不回复。setMiracastMode 拒绝普通应用。不发 P2P 广播，无对端发现、建组或传输。 |
| Camera/录音 | 设备无摄像头：数量为 0，无参 open 返回 null，指定 ID 打开抛 RuntimeException，无 CamcorderProfile。麦克风按无法打开处理：AudioRecord.getMinBufferSize 返回正常大小（游戏会直接用它分配缓冲），构造后停在 STATE_UNINITIALIZED。MediaRecorder 按 API19 libmedia 状态机接受配置，start 抛 RuntimeException。不接入宿主摄像头或麦克风。 |
| WifiLock/MulticastLock | ROM WifiManager 计数、held 和每 manager 50 锁上限；本地 IWifiManager 校验锁模式及 WAKE_LOCK/CHANGE_WIFI_MULTICAST_STATE 权限，不改变连接、网卡或组播。 |
| Sensor/Telephony/Keyguard | ROM SystemSensorManager 与 NDK 共用会话注入的不可变设备目录和可替换数据源，独立订阅经同一 Looper fd 路径投递。桌面数据源发布静止朝北的运动传感器；Android 宿主用真实运动输入，按宿主当前方向与 guest 旋转角换算。LegacySensorManager 经 IWindowManager 查询当前旋转角并接收 rotation watcher 通知；Keyguard 查询沿进程 provider，缺席表示桌面无锁屏。ITelephony 报告 PHONE_TYPE_GSM，SIM 为 ABSENT，运营商为空，无订阅时 subscriberId=null；身份经 IPhoneSubInfo 与 SystemProperties 读取。ITelephonyRegistry 按掩码推送当前状态，注销时释放回调。 |
| AccountManager | 本地 IAccountManager 保留 API19 GET_ACCOUNTS 权限检查。当前用户的全量查询、按类型查询和空 feature 的 onResult 共用同一账户列表，按类型精确匹配。每次新建 ROM Account 和数组，不共享可变结果。无 authenticator，令牌失效为空操作。需 authenticator 的会话以 onError 报 bind failure。账户权限变更、跨用户与共享账户写入受限。 |
| Google Play 环境 | `google_play` 默认开启，模拟商店与 Play 服务工作正常、用户对每次购买和登录都选择取消的设备。`android_google_play.cpp` 集中拥有包事实、组件声明与本地 Binder 工厂；PMS 查询及 AMS 绑定共用声明。三个服务分别持有共享 Binder/连接，支持纯 action（包名为空或 vending）及显式组件绑定；BIND_AUTO_CREATE、支持 flags、重复连接合并、禁止跨组件复用、最后解绑释放及 session GC/关闭清理共用一条路由。LVL 经主 Looper 异步回传会话注入的响应码（`play_license_response`，默认 NOT_LICENSED 1，可选 LICENSED 0 或 ERROR_CONTACTING_SERVER 257）：0/1 按 SDK `ResponseData` 格式回传 `code|nonce|packageName|versionCode|userId|timestamp`（nonce 与包名取自请求，versionCode 取当前 APK，时间取统一 Clock，LICENSED 另带 VT/GT/GR extras），默认签名为 344 字符 Base64 的 256 字节伪随机值，验签失败，标准 SDK 调用 dontAllow(NOT_LICENSED)；可显式开启下述本地授权辅助；257 两个字段为空串，客户端交由 RETRY 策略决定访问；checkLicenseV2 见下文；IAB v3 仅事务 1–5：isBillingSupported 得 0；getPurchases 得 0 及空 ITEM_ID/PURCHASE_DATA/SIGNATURE 列表；getSkuDetails 得 0，并为 ITEM_ID_LIST 中每个商品按请求顺序返回一份占位详情（去重，字段见下文），列表缺失或为空得 DEVELOPER_ERROR 5；getBuyIntent 得 0 及商店所有的 BUY_INTENT；consumePurchase 得 ITEM_NOT_OWNED 8。包名不符或类型非 inapp/subs 得 DEVELOPER_ERROR 5，API 非 3 得 3。v2 仅 sendBillingRequest：CHECK_BILLING_SUPPORTED 得 0；其他已知请求同步得 0 与递增 REQUEST_ID，并向本应用广播 `com.android.vending.billing.RESPONSE_CODE`（REQUEST_PURCHASE 另附 PURCHASE_INTENT，其响应码在购买界面取消时广播 USER_CANCELED 1，其余请求立即广播 0）。会话 `play_billing_available=false`（CLI `--play-billing unavailable`）恢复为一律同步回传计费不可用 3、只含 RESPONSE_CODE、不发广播。从不授予购买，不生成真实 Google 签名。v3 新增事务不实现；LVL、计费与广告 ID 服务的未知应用事务（1 至 LAST_CALL_TRANSACTION）记 `google_play.transaction.<接口描述符>.<事务号>` 未实现并告警后交 Binder.onTransact。 |
| AudioSystem/AudioManager | AudioSystem 发布内置扬声器和未静音麦克风。主输出采样率和缓冲帧数取会话 PCM 输出配置。AudioSystem 的设备、路由、音量、静音和低内存策略 setter 返回错误并逐方法记账。setParameters 接受参数并按键限流告警，getParameters 返回空串。输出延迟根据 PCM 缓冲与目标排队帧数计算，输出参数缺席时返回 -1。IAudioService 用同一份别名流索引、按 token 计数的静音和铃声模式派生线性混音增益。音频模式和强制路由状态只在进程内维护。媒体键经本地 PendingIntent 投递给栈顶接收器，RCC 仅登记。oneway 方法不向调用方抛 Java 异常。显示端及不支持的系统专用操作记账，系统 UI 音效播放走 UI 降级。 |
| Vibrator | ROM SystemVibrator 经本地 IVibratorService 查询硬件缺席；单次请求及取消更新进程事实，模式请求检查权限和 UID，不驱动宿主硬件。 |

### 模拟设备状态

`DexVmAndroidContext::device_state` 保存会话级模拟设备事实，读写由 VM 执行锁串行。本地服务、
`LocalSettingsProvider` 和系统属性从同一状态投影已纳入模型的字段，不另存副本，
也不访问宿主的真实设备服务。API19 的定位设置通过 Secure 读取。

状态取“普通手机、用户关闭了相关功能”这类老游戏测试过的现实状态，服务行为按 API 19 系统服务源码
在该状态下推出。本地服务实现的每个 AIDL 方法都必须有声明：如实实现，或审定后显式拒绝并记账，
不得留下未绑定的抽象方法。不接入宿主真实服务（定位、电源、电话等），确有需要时先与用户确认；
连接性服务按同一状态回答（见上表 Connectivity/Wifi），不读宿主网卡与网络状态。

用户已同意：guest 自然方向固定为竖屏手机，不随宿主变化，无设置项或 CLI 参数。
旋转角由当前逻辑画面形状和栈顶 Activity 请求方向推导，取 API19 PhoneWindowManager 的
竖屏自然方向映射（config_reverseDefaultRotation=false）：portrait/sensorPortrait/userPortrait 为 0，
reversePortrait 为 180，landscape/sensorLandscape/userLandscape 为 90，reverseLandscape 为 270；
其他请求按形状取竖屏或正方形 0、横屏 90。guest 旋转角不随宿主物理翻转，宿主方向锁定
仍按画面形状允许两个方向，这是用户同意的有意设计；运动输入以 Rh−Rg 坐标换算保证与画面一致。
旋转角更新同时发布 `display_rotation_for_input` 原子镜像，持 AndroidModule 锁的数据源只读镜像，禁止取 VM 锁。旋转角及 watcher 登记归
`device_state.display` 会话状态，登记的 Binder 与回调由会话根保活，按 Binder 身份注销所有匹配项。
启动时按入口 Activity 方向和逻辑尺寸初始化，首次 resume 前查询即有效；不改变逻辑尺寸选择、
smallestScreenWidthDp 或 screenLayout，也不读取宿主自然方向。

定位设备具有 gps、network 和 passive。Secure 的 provider 允许列表为空，定位模式由 gps/network
的设置推导为 OFF，mock 关闭。LMS 的始终启用规则使 passive 可用，Secure 的允许列表查询仍返回
false。权限和定位精度从当前 APK 的已授予权限推导。服务按 Binder 或 PendingIntent 身份登记，每个
provider 保留最新请求；已登记的回调和请求由会话强持有。禁用通知沿 ROM listener transport 派发，
需要通过 PendingIntent 投递的禁用通知显式失败并记账。网络 provider 按 4.4 时期 NLP 建模，依赖网络和基站，无卫星、费用、海拔、速度或方位，功耗低且精度粗略。设备无历史位置、无 geocoder，
不会产生位置、GPS 状态或围栏事件。

电话初始无 SIM、无服务、无可用信号、空闲且数据断开。网络保持离线，Wifi 和移动数据开关
是会话状态。电源记录活跃 WakeLock Binder token，屏幕常亮。音频策略维护 API19 流音量、
铃声模式、焦点栈和路由观察者，实际播放沿已有 AudioTrack/混音链；ToneGenerator 为 ROM 类，native 接 audio 的音调合成并进入同一混音。无障碍与拼写检查关闭，
外部存储沿 VFS 事实。OBB 状态由会话唯一 ObbMountManager 保存，Java IMountService 与 NDK
查询同源；rawPath 为键，成功后返回只读 `/mnt/obb/<md5(canonicalPath)>`。footer/归属/重复/key/FAT
依序返回 20/25/24/21/1，卸载返回 23/2/22（未挂载/成功/忙）。rawPath、canonicalPath、token 的
挂载 null 参数按 API19 抛 NPE。同步 token 回调经 ROM Handler 后续投递 listener；不建第二套 Java
监听器队列。加密 OBB 记账并返回 21；边界与资源生命周期见 [OBB](../../storage/obb/MODULE.md)。
备份与 USB 无可用后端。同步初始关闭，无同步适配器。
可变的剪贴板、通知库存、回调注册和设备开关均归会话；回调及有效 Binder token 由
会话根保活。进程与任务查询沿 ROM Activity 栈及注入的内存事实。
Google Services Framework（`com.google.android.gsf`）只在 `google_play` 开启时预装，用户已停用；UID 10001。

Google Play 范围：只模拟“装有商店、预装已更新的 Play 服务，商店可用，用户取消每次购买与登录”的设备事实，由
`google_play` 开关控制；AccountManager 可见一个只读模拟账户（类型 `com.google`，名称来自会话 `google_account`，默认 `OGPlayer@example.com`，空串表示无账户）。该名称不参与授权、计费或 GMS 登录。GMS 取 KitKat 可得的最终版本系列（23.30.x），客户端可用性
检查得 SUCCESS，不触发更新、获取或启用 Play 服务的提示；进程内只提供广告 ID 服务、始终没有位置的定位服务，以及按用户尚未授权该 API
拒绝连接的 Play 游戏、Plus、Drive、AppState 与 GoogleApiClient 登录服务（连接得可解析的 SIGN_IN_REQUIRED，登录界面与
直接 GOOGLE_SIGN_IN 均模拟用户在 1 秒后取消）；另一项依赖登录的服务只需在服务表登记。
Google 登录（auth.api.signin）的账户与授权、推送、
Firebase 远程、Dynamite 模块等其他 GMS 能力以及真实授权、购买一律不实现，缺席服务按下文绑定失败、查询为空，
客户端得 API_UNAVAILABLE 后自行降级。
扩展 GMS 能力或改变上述设备事实须先与用户确认。

| 设备事实/行为 | 开启 | 关闭 |
| --- | --- | --- |
| com.android.vending | 已安装、启用的系统应用；UID 10002、versionCode 80290013、versionName 4.9.13、targetSdk 19、/system/priv-app/Phonesky.apk，无 sharedUserId | 不存在，单包查询 NameNotFound |
| com.google.android.gsf | 已安装、用户停用 | 不存在，单包查询 NameNotFound |
| com.google.android.gms | 已安装、启用的系统包；UID 10003、versionCode 233013000、versionName 23.30.13 (000300-552628474)、/system/priv-app/PrebuiltGmsCore.apk；复用 vending 证书，客户端版本检查得 SUCCESS | 不存在，单包查询 NameNotFound |
| LVL / IAB v3 / IAB v2 | queryIntentServices/resolveService 发布 vending 已声明服务，绑定本地服务；LVL 按设置回答（默认签名无效，可显式接受本地已授权响应），计费可用但购买一律取消（可按会话恢复为计费不可用） | 查询为空、绑定失败，LVL 客户端走 RETRY |
| market: VIEW | 解析为 exported/enabled 的 LaunchUrlHandlerActivity（DEFAULT/BROWSABLE）；启动记录 kind=play_store、scheme/host 后静默成功；for-result 经外部界面覆盖回送 RESULT_CANCELED | 解析为空，启动抛 ActivityNotFoundException |
| Play 游戏 / Plus / 登录 | 服务可查询、可绑定；连接回调 SIGN_IN_REQUIRED，附 GMS 账号选择 PendingIntent；启动它或直接以 GOOGLE_SIGN_IN action 并 setPackage(com.google.android.gms) 启动时，记录 kind=play_services_sign_in；for-result 经外部界面覆盖回送 RESULT_CANCELED、null data 并保留 resultWho，不添加未经真机基线确认的 12501 errorCode | 查询为空、绑定失败；直接登录启动抛 ActivityNotFoundException |
| Drive / AppState | 与 Play 游戏相同，未登录，连接回调 SIGN_IN_REQUIRED | 查询为空、绑定失败 |
| GMS 定位 | 服务可查询、可绑定，无需登录即连接成功；按定位关闭回答，永不产生位置、活动识别或围栏事件 | 查询为空、绑定失败 |
| Google 账户 / 安装来源 | 按配置提供模拟账户 / 当前 APK 的 installer 默认 null，可按上表修改 | 零账户 / 安装来源同左 |

商店的三个 exported/enabled 服务组件为 LicensingService、InAppBillingService 和 MarketBillingService，
action 分别为 com.android.vending.licensing.ILicensingService、com.android.vending.billing.InAppBillingService.BIND、
com.android.vending.billing.MarketBillingService.BIND。隐式服务 Intent 不含 data/type/category/selector；
服务过滤器无 DEFAULT，MATCH_DEFAULT_ONLY 隐式查询为空。商店链接的 http(s) 及其他 data Intent 既有行为不变。
GMS 仅声明 exported/enabled 的 `com.google.android.gms.ads.identifier.service.AdvertisingIdService`，
action 为 `com.google.android.gms.ads.identifier.service.START`；与商店服务共用组件声明、查询、解析和绑定路径。
本地 Binder 不提供 local interface，客户端通过 ROM Parcel 使用
`com.google.android.gms.ads.identifier.internal.IAdvertisingIdService`：事务 1 返回全零 UUID，
事务 2 消费 boolean 并返回 true（限制广告跟踪），事务 6 返回 false；回包均先 writeNoException，
其他事务记账后交 ROM Binder.onTransact。不读取宿主标识，不保存额外状态。
GMS 另声明 `com.google.android.gms.games.service.GamesAndroidService`、`com.google.android.gms.plus.service.PlusService`
和 `com.google.android.gms.signin.service.SignInService`，action 分别为 games/plus/signin 的 `service.START`，以及
Drive（`com.google.android.gms.drive.ApiService.START`）和 AppState（`com.google.android.gms.appstate.service.START`）；
绑定接受 GmsClientSupervisor 的 4225 flags（ADJUST_WITH_ACTIVITY 与 API 19 忽略的 0x1000 只影响优先级）。
上述服务共用 `com.google.android.gms.common.internal.IGmsServiceBroker` 本地 Binder：任何调用事务（旧客户端的
按 API 方法与 getService 46）只读取接口令牌和首个 IGmsCallbacks Binder，回包 writeNoException 后同步调用其
onPostInitComplete（事务 1）：状态 4、无服务 Binder、Bundle 的 `pendingIntent` 为 GMS 所有的 Activity
PendingIntent（组件 AccountPickerActivity，getTargetPackage 为 GMS，UID 10003）。该 PendingIntent 经
startActivityIntentSender 或 send 启动均不创建 Activity。请求码 ≥0 时经外部界面覆盖向调用 Activity 回送 RESULT_CANCELED。
GameHelper 等客户端据此记为用户取消登录，不弹错误框。
GMS 定位（`com.google.android.location.internal.GoogleLocationManagerService`，action 加 `.START`）使用同一 broker 协议，
但回状态 0、`IGoogleLocationManagerService` 本地 Binder 和 null Bundle。GMS 可用时定位连接不得失败：真机客户端只在
GMS 缺席时失败，而且会先检查可用性，部分 SDK 的失败监听器会因此崩溃。服务无状态，不接宿主定位：
最近位置（7、21）、可用性（34）和最近活动（64）返回 null；位置更新和活动识别的登记、取消（5、6、8～11、20、52、53）
直接成功；59 和 67 经 IFusedLocationProviderCallback 回 SUCCESS；围栏增删（1、2、3、57）经 IGeofencerCallbacks
回 GEOFENCE_NOT_AVAILABLE（1000）。其他事务记 `google_play.location.<事务号>` 未实现并抛 UnsupportedOperationException。
请求码 ≥0 的 Play 登录、购买、付费墙和商店链接按 Activity 栈的外部界面覆盖流程处理。
请求码 <0 时不触发覆盖或焦点变化。v2 取消广播与启动记账、日志在启动时发出。
创建者为商店或 GMS 的 PendingIntent（登录 kind=play_services_sign_in、
v3 BUY_INTENT kind=play_billing_purchase、v2 PURCHASE_INTENT kind=play_market_purchase）经
startIntentSender 或 send 启动均不创建 Activity。v3 购买以 RESULT_CANCELED 加 RESPONSE_CODE=1 的 Intent
回送，v2 购买广播 USER_CANCELED，登录回送无数据的 RESULT_CANCELED。
本地授权辅助 `play_license_compat` 默认关闭，只有 `google_play` 开启且响应为 LICENSED 0 时生效。
商店开启时每份 LICENSED 响应均登记签名字节及准确消息字节的摘要（V1 为 SHA-1，V2 为 `header.payload` 的 SHA-256）；辅助关闭时保留原有确定性
伪随机签名字节，开启时产生 256 字节宿主安全随机令牌。`AndroidCoreIntrinsicServices.local_license`
向宿主 Conscrypt 返回 `{digest, accepted}`：仅签发时与查询时辅助均开启的安全随机令牌才接受，
辅助关闭时签发的确定性签名即使之后开启也不接受；不修改 APK 或 ROM Java。
登记表由当前 context 持有、受 VM execution lock 保护，保留最近 64 份（超限淘汰最旧项），重复验证不消费，
不跨 VM/会话持久化；服务 shutdown 清空。未授权/连接失败不登记也不接受历史签名，关闭商店拒绝查询。
仅系统 RSA/SHA-1、RSA/SHA-256 接缝中签名、算法与摘要均匹配时记账：接受返回成功并记 `google_play.license.local_verified`；
辅助关闭则记 `google_play.license.local_rejected` 并走真实验签，游戏可见行为不变。其他输入正常验签。
nonce、包名、版本、有效期与最终策略继续由游戏的原版 LVL 检查。

LVL 事务 2（checkLicenseV2）按同一设置经主 Looper 异步回答 `ILicenseV2ResultListener`，Bundle 始终非 null：
oneway 客户端没有超时，不回答会一直等待。LICENSED 回 0 与 `LICENSE_DATA`（RS256 紧凑 JWS，默认签名无效）；
NOT_LICENSED 回 2（不同于 V1 的 1）与商店所有的 `PAYWALL_INTENT`（kind=play_license_paywall，启动即按取消处理）；
ERROR_CONTACTING_SERVER 回 257 与空 Bundle，真机的 V2 取值未知，客户端按未知错误处理。JWS 载荷字段没有公开资料，
只含包名、版本和时间，游戏若检查其他字段仍会失败。`play_license_compat` 同样覆盖 V2。

商品占位详情含 `productId`、`type`、`title`、`description`（后两项为商品 ID）、`price` `$0.99`、整数
`price_amount_micros` 990000 和 `price_currency_code` USD，订阅另有 `subscriptionPeriod` P1M。真实目录已不可得，价格不代表原价；
商店可用时 getBuyIntent 接受任何商品，因此详情也不得缺项。同一会话内按 inapp 回答过的商品不再按 subs 返回，
避免客户端用同一列表先后查询两种类型时被覆盖为订阅。已购列表仍为空，购买仍一律取消。

Play 交互经能力账本以 `google_play.` 前缀记数（`billing.<方法>=<码>`、`activity.<kind>`、`gms.sign_in_required`、
`gms.location_connected`、`location.<事务号>`、`transaction.<描述符>.<事务号>`、`absent_service.<action 或组件>`），运行结束由前端汇总；绑定未提供的 GMS/商店服务记 absent_service 并记日志。
窗口服务在 addToDisplay 时把非应用窗口（对话框等）可见 TextView 文本截至 240 字节写入
`runtime.android.window "window text"` 日志，用于定位游戏弹出的错误框。
Google Play 开启时，ROM `createPackageContext` 和 `getResourcesForApplication` 从 GMS 只读 APK 加载独立资源，
提供 PlusOneButton 的按钮与计数气泡 drawable。缺少的资源沿用 ROM 查找与异常语义。
GMS 不声明 FLAG_HAS_CODE，不提供可执行代码。关闭后包和资源均不可见，创建包上下文抛 NameNotFoundException。
其他 GMS action、组件与 provider（含 chimera、auth.api.signin）不存在，查询为空、
绑定失败；GMS 推送、Firebase 远程及 Dynamite 模块均不可用。无真实账户认证、授权、购买或推送。

本包启用的同进程 provider 由 ROM ActivityThread 按 initOrder 安装，AMS 按 authority 登记。
本地 IContentService 按 authority 与路径匹配观察者，使用 ROM ContentObserver transport 分发。
同进程 Service 的创建、绑定、命令及销毁通过 IApplicationThread 投递。动态 Receiver 经 ROM dispatcher，
同进程 Manifest Receiver 由 ActivityThread 实例化。串行投递逐个等待 ROM finishReceiver，
每个接收器使用独立完成令牌。主 Looper 按统一 Clock 在前台 10 秒或后台 60 秒后跳过超时接收器，
保留先前广播结果并忽略迟到的完成回调。受权限保护的 sticky 保留未定向的 action 快照，电池快照声明无电池。

## 进程内 downloads provider

ROM API19 `DownloadManager` 保持原样，AMS 对 authority `downloads` 返回
`org.ogplay.framework.LocalDownloadsProvider` 本地 IContentProvider（与 LocalSettingsProvider 同装配）。
只服务当前包的公共 DownloadManager 请求：insert、投影/ID/status 选择及排序 query、deleted/restart update、
delete、getType、只读 openFile 及 ContentResolver 所需的 asset/typed-asset 包装、addCompletedDownload。
`bulkInsert` 和 `applyBatch` 经临时 ContentProvider 子类交给 API 19 ROM 顺序执行，保留结果回引、断言和
预期行数检查，各项仍经相同调用包和单项操作校验，失败不回滚已完成项。
按原版默认行为，`call`、`getStreamTypes`、`canonicalize` 返回 null，`uncanonicalize` 返回原 URI。
列、内部状态与客户端转换以 pinned `packages/providers/DownloadProvider` 和 ROM 为准；不实现
DownloadProvider 进程、DownloadService、系统通知栏 UI、跨应用下载或 Downloads 应用。

- 表和重试状态仅在会话内有效，不跨重启持久化；表最多 1024 行。文件属于唯一 guest VFS，下载以有界
  块流式写入沙盒 cache 临时文件，成功后移至目标。完成文件保留；remove/delete 删除其对应目标及临时文件。
  会话关闭取消并 join 唯一宿主下载线程，删除临时文件，随后在 VFS 退役前关闭会话 SQLite 连接。
  下载线程无 guest 身份，不执行 Java，不占 guest 线程槽。
- 调用包必须为当前包，权限从会话真实 grant set 判断，不能因服务在进程内就绕过 INTERNET；外部文件
  目标还检查 WRITE_EXTERNAL_STORAGE。file URI 规范化后限于外部根，addCompletedDownload 还允许本包私有
  路径。默认目的地为本包 cache；只支持公共 API 的 cache、FILE_URI、NON_DOWNLOADMANAGER_DOWNLOAD。
  已存在 FILE_URI 不覆盖；restart 重置状态，cache 使用新路径，外部目标存在时仍按原版报 488。
  通知可见性的原版权限检查保留，通过后统一 `RecordUiDegraded`，不显示通知。
- 联网判定复用 Connectivity/Wifi 的 `IsSimulatedWifiConnected`，不读宿主网卡。当前设备无 SIM/移动连接，
  活动网络仅为非漫游、非计费 Wi-Fi；allowedNetworkTypes 必须允许 Wi-Fi，roaming/metered 限制不会屏蔽
  这条网络。未连接或类型不允许为 195（ROM 映射 PAUSED_WAITING_FOR_NETWORK），恢复连接后重试。
- HTTP 执行走 runtime/net 的服务流，支持原版 5 次请求内重定向、ETag/Range 续传；IO/500/503 依原版最多
  5 次失败及 Clock 退避，paused/retry 状态不伪装为完成。lastmod 取会话墙钟，超时和重试取注入 Clock。
  VFS 错误映射原版文件/空间状态；198 保留原版存储等待语义，不当作已完成广播。
- 宿主线程只更新状态并唤醒主队列，主 Looper 的既有 pump 经 IContentService 通知 my_downloads URI；
  成功或终止失败经现有 AMS 投递 setPackage 当前包的 ACTION_DOWNLOAD_COMPLETE，携带 EXTRA_DOWNLOAD_ID。
  不在 worker 直接调用 receiver，不把失败当作成功；ROM CursorTranslator 独占公共 status/reason 换算。

## 资源、图像与存储

- API19 ROM Java 管理 Resources、AssetManager、Theme、TypedArray、XML 与流的状态和调用协议。
  native 使用 [资源核心](../../resources/MODULE.md)，按类型分配非零 32 位令牌，销毁后拒绝旧令牌。
  每个 manager 的 Java/NDK 操作共用锁，XML parser 和独立 StringBlock 由 VM 串行化。
  表与 XML 的 StringBlock 借用池，独立 StringBlock 及 nativeCreate 的输入副本由对应句柄拥有。
- 默认 manager 映射只读 framework-res，应用 manager 通过 guest VFS 路径追加当前 APK。
  framework/app cookie 为 1/2，字符串表 block 从 0 开始，内联 XML 值 cookie 为 -1。
  资源选择使用 managed 显示尺寸、density、方向、区域和 API19 配置。
- AssetInputStream 直接读核心流。STORED FD 是完整 APK 的只读 guest 描述符，加受检的
  起点与长度，压缩条目抛 FileNotFoundException。ROM AssetFileDescriptor 持有 PFD。
  媒体在调用时捕获同一 VFS 区间，调用者随后可关闭描述符。
- 编译 XML 使用核心 parser，Java inflation 负责构造对象。软件位图经 ROM BitmapFactory
  选择源、密度和关闭协议，Skia 解码直接借用 STORED 字节并处理采样、缩放和 NinePatch。
  ROM View/Drawable 执行布局与软件绘制，Bitmap/NinePatch/Paint native backing 提供像素与图形状态。
  ViewRootImpl 的软件 Surface 经 WindowSystem 合成，不保留宿主 UI 树或逐 View 位图快照。

- ROM Bitmap 的 mBuffer 是计入 Java 堆的 byte[]。Skia 直接在借用的宿主跨度读写像素，
  NDK lock 返回同一数组的 guest 地址。Java、Canvas 与 GLUtils 共用这一存储，合成器发布不可变帧。
  RGBA 默认预乘。Canvas 的 Java mBitmap 与 Bitmap.mBuffer 形成强边，native 像素借用随句柄退役。
  VM 锁串行化 Canvas 绘制和 NDK lock/unlock。NDK 持锁期间可能在 VM 锁外写像素，Canvas 拒绝
  读写该 Bitmap（包括图层合成），抛 IllegalStateException。回收后已有 NDK 锁可正常归还。
  最后一次 NDK unlock、Canvas 绘制及图层合成推进像素版本；Canvas 绘制到回收目标抛 RuntimeException。
  不支持 WebP 编码和共享内存 Parcel blob。
- StatFs 字段/构造/restat/getter 归 Java，Posix.statvfs 只查 VFS 沙盒配额卷，其他卷失败、无 host
  空间采样，见 [ADR-0122](https://github.com/poping520/OGPlay/blob/6beee68524f76d4a90e4957c9433171f30784425/docs/adr/runtime.md#adr-0122)。SQLite 固定真实引擎，只经 VFS
  访问主库/journal/临时文件；Java 拥有事务/连接池/Cursor，native 仅 ABI/token/错误码/受审配置。
  损坏由引擎/原处理器判定，teardown 取消/关闭 host 资源；CursorWindow 有界且遵循
  requiredPos/countAllRows，时间经 Clock，journal 模式取 ROM 资源配置、无 WAL。SharedPreferencesImpl/EditorImpl 整类执行 ROM，
  应用数据根的 XML 经同一 VFS 持久化；缓存、监听和 apply 排队由原版 Java 管理，无宿主偏好表。
- Parcel 由 ROM 初始化，native 提供 VM 隔离 backing/游标及本地 Binder 记录。GC 通过 Java token 追踪记录并回收 backing。长度
  先验、含对象拒绝 marshall、无 FD/远程 Binder。Binder 线程策略保存 mask/GATHER 但仅记录；
  StrictMode 只查询/清理无 violation 状态，无检测/violation 编解码，异常编码仍归 Java。
- Parcel 的 open/dup/close/clearFileDescriptor 经 guest VFS；clear 只解除登记并置 -1，不关闭 fd。
  nativeWrite/ReadFileDescriptor 仍记账失败；不提供 pipe/socket/跨进程 comm 通道。
- Log Throwable/getStackTraceString 共用 guest printStackTrace(PrintWriter)，flush 后取字符串、保留
  虚派/异常；null 或 cause 链含 UnknownHostException 子类返回空串，不按消息判断。EventLog 保留
  API19 类型/截断/返回值，无服务时读取失败；均用结构化日志。

## UI、Surface 与输入

WMS 在单逻辑显示上管理应用窗口、子窗口及 Toast 的 frame、层级、焦点、可见性和输入通道。
外部界面覆盖期间没有应用窗口获得焦点（对应 API19 WMS 的 mFocusedApp 语义）。打开时取消正在进行的触摸，
期间丢弃新输入，关闭后触摸从下一次 DOWN 恢复。焦点变化走现有 WMS 回调。
同 app token 的 base application 放在既有 Dialog 之下，子窗口沿所属根窗口排序。
本地服务前台通知按 token 和 ComponentName 验证，非零 id 配 null 通知抛 IAE；通知展示调用 RecordUiDegraded。
切换 Activity 时，新的可见 app token 贡献首个图层之前（含后继启动仍在排队），没有图层的合成标为 `opening`，会话不发布空白帧，
宿主窗口留住上一幅画面。对应 API19 WMS 等 opening app 画完才切换；这里不设其 5 秒超时，也不改变生命周期、焦点与输入。
首个图层出现后的空白照常发布，包括应用自己的黑色画面。GPU 直接呈现交还窗口后没有可保留的画面，此时仍为黑色。
AMS 结束 Activity 时先隐藏其 app token，再调度 pause、stop 和 destroy。宿主关闭沿 suspend 先调度 pause，
再隐藏栈中 token，完成 pause、保存状态及 stop 后结束进程。WMS 仅向仍登记的窗口派发焦点变化。
ROM 自己测量、定位和绘制 View。PopupWindow 的锚点与 gravity 是 WindowSession 的布局输入。
系统 inset 为零，窗口动画缩放为零。多显示、系统装饰和非单位窗口矩阵超出支持范围。
显示宽高变化先取消当前触摸捕获，再更新 WMS 几何并经 IWindow.resized 请求 ROM relayout。
DisplayManager 的本地回调失效缓存后，资源管理器读取新尺寸；新帧尺寸更新前端触摸映射。
IWindowManager.getRotation/watchRotation 返回值与 DisplayInfo.rotation 共用会话旋转角。
旋转时先发布显示信息并发 onDisplayEvent(0, 2)，再按 API19 逆登记顺序通知 rotation watcher，
最后在尺寸变化时派发 Configuration。180° 翻转只更新旋转角、失效显示缓存并通知 watcher，
不改 Configuration、不 resize 或重建 Activity；角度与尺寸均不变时不重复发事件。
重建窗口沿已有 remove/add 与 Surface 退役路径，EGL backing 随 ROM Surface 生命周期重建。
带 RELAYOUT_DEFER_SURFACE_DESTROY 的隐藏保留旧 Surface 有效性，ROM 完成 surfaceDestroyed
和 transferFrom 后，由 performDeferredDestroy 退役；窗口移除同时清理延迟持有的引用。
合成器在同一锁内取得显示矩形及图层快照，不在此处理像素：单个全屏不透明图层借用原像素，其余交出 `LayeredFrame`，由宿主渲染器混合。

ROM Surface 和 SurfaceControl 的 native 使用分型句柄。Skia 软件 Canvas 保持 backing；首次锁定或尺寸变化
请求全量重画，其余保留 dirty 外像素。每次 post 发布不可变图层，合成器使用 crop、透明区、format
和窗口 alpha；满足条件的全屏不透明图层可直接借用像素。SurfaceView、GLSurfaceView、NativeActivity
与 MediaPlayer 经同一窗口标识发布生产端图层。View 树和输入分发在 ROM 内，合成器仅读图层快照。

IInputManager.hasKeys 按会话的逻辑设备回答：触屏拥有 HOME、BACK、MENU 键（与 hasNavigationBar 为 false 一致），
虚拟键盘按 EventHub 语义没有扫描码，不报告任何按键。
WMS 分发触摸 DOWN 并锁定手势目标，按窗口 flags 交付 OUTSIDE，按键交给焦点窗口。InputEventReceiver
消费排队的事件和批次，MotionEvent 与 NDK AInputQueue 共用输入样本；mNativePtr 指向的不可变快照供
NDK getter 跨线程读取，修改时发布新快照。IMMS 使用活跃 IInputContext
提交 SDL 文本与 composing，通知前端开启和关闭文本输入。宿主文本输入开启时，宿主回车作为软键盘
Enter 与文本同序交付：按 API19 `InputMethodService.sendKeyChar('\n')`，绑定时 EditorInfo 有动作且无
IME_FLAG_NO_ENTER_ACTION 则 performEditorAction，否则经 sendKeyEvent 发软键盘 KEYCODE_ENTER 按下/抬起。Toast 经本地 INotificationManager 排队，
调用 ROM ITransientNotification.show/hide，LENGTH_SHORT 为 2000 ms，LENGTH_LONG 为 3500 ms。

硬件加速不可用。依赖硬件的显示功能经 `RecordUiDegraded` 记录。

## GLES/EGL 与消息调度

Java GLES/EGL 经 session managed 冷入口共享 [native boundary](../../boundary/MODULE.md) 的 binding/
registry/current/error；参数错误 guest 锁存、host 契约故障硬失败。javax GL 接口归 Java，GLImpl
native 用生成 ABI/既有 GLES 编组，每 EGLContext 字段持独立 GLImpl/Buffer、正常初始化/构造；
目标以线程 current 为准，Buffer 经 dexvm 的 ROM 字段访问器取当前位置地址，
heap/direct 和 primitive array 参数共享稳定 payload，不复制到临时 guest 内存；
持久 client pointer 仍只允许 direct Buffer，间接 Buffer 按 targetSdk 报错/拒绝。
GL 映射返回值经 ROM DirectByteBuffer(long,int) 构造。Bitmap native 的 copyPixels 只搬运
当前位置之后的原始 payload，Java 按元素宽度推进 position。
EGL10 和 EGL14 均运行 API 19 ROM 原版类，宿主只注册 native，句柄保存在 ROM 对象字段中。
android.opengl 的 Matrix、ETC1 和 Visibility 运行 ROM 原版类，宿主只实现矩阵乘法、ETC1 编解码与 PKM 头、可见性计算的 native，并检查数组和 direct buffer 的访问范围，防止越界。
两者共用窗口登记、生产者解绑与 swap 节拍，均不支持以 SurfaceTexture 创建 EGL 窗口。
config 可投影请求颜色位数但不换 native handle，current/延迟销毁/pbuffer/share/扩展/error 归 registry。
GLES30 类/常量/重载按 delta catalog，缺 handler 记账；String/sync long/
mapped Buffer/active/uniform-block/transform-feedback/String[] 专用编组。各 Java 类的 glGetString/glGetStringi
调用 native 同名入口并读回 guest 字符串，按 current Context 版本应答，返回 0 时为 Java null；GLUtils 按四种 Bitmap.Config 编码；GLU 用 API19 数学/GL10 虚派，不入 native 目录、失败不回写。

GLSurfaceView 使用 ROM GLThread、EGLContext 和 EGLImpl。Surface 与 SurfaceHolder 解析出对应
窗口端点，EGL window surface 使用现有 ANGLE Context、swap 节流和资源退役。
SurfaceTexture 继续使用 SurfaceStream。底层保留独立的 EGL 错误和 context-loss 语义。
会话每次放行显示帧后，在下一步发布 Clock 前等已登记的 Java EGL 窗口生产者完成 swap，
或进入执行锁观察到的真实阻塞、解绑、退役或退出。线程运行时等待状态补齐解除阻塞通知到重新取得 VM 锁之间的窗口，不能将排队取得锁误认为仍在渲染。JNI 渲染与 swap 的图形读回虽释放 VM 锁，仍算生产中；JNI 内的 futex waiter 为明确阻塞。Java 线程退出即退役其生产者；
pacer 自身的等待也不作为普通 guest 阻塞。正常 swap 要求新一代显示放行。步进模式下 uptime 须比进入 swap 时
至少前进 1 ms，不足时报告已就绪并等待下一代。跟随模式下首次换代即放行，此后距同一线程上次放行须满 1 ms，
不足时保持未就绪，只等剩余时长。原生拥有线程只记录 swap 计时，不加入 Java 生产者登记。
主线程进入 guest 等待时，swap 释放 VM 锁并作有界宿主定时等待，复用 monitor 的停滞 Clock 预算：
uptime 不超过停滞起点加真实已过时间，放行截止为进入 swap 后 1 ms 与上次放行后一个显示周期的较大值。
手动与实时会话均使用独立的宿主实时 stall Clock；驱动恢复后回到换代条件。未装配实时停滞源的独立 VM
保持阻塞驱动的直接放行；无驱动、驱动自身及 shutdown 直接返回。队列正常空闲不解除节流。WHEN_DIRTY 的 monitor.wait
允许继续步进。登记的 Java 生产者也可在 native 方法中直接调用 `eglSwapBuffers`（游戏常跳过 Java swap）：
同一宿主线程对登记 surface 的成功原生 swap 与 Java swap 等价，计为该帧完成并等待下一次放行；节流未生效时改用帧率上限。
未登记的原生 EGL 边界线程沿自身 FramePacer；原生拥有的 JNI 附着线程调用 EGL 时保留原有单向 pacer，均不纳入 Java 线程的双向同步，避免其进程级循环反向依赖 Clock。只有活的 EGL window surface 登记生产者，pbuffer 不参与帧等待。
等待生产者时不持 VM 锁。实时不限帧时条件等待切片为 3 ms，其他情况为 1 ms；切片超时只触发复查和发布，不直接放行 swap。到达等待预算（实时步进 250 ms，手动步进 30 秒）后，按生产者记录一次等待时长并放行 Clock，
该生产者在下一次 swap 或可观测阻塞后重新参与双向同步。

Handler、Looper、MessageQueue 和 Choreographer 由 ROM 执行。主 Looper 持续派发；宿主推进 Clock，
排队 vsync 和设备请求，并唤醒 MessageQueue native 等待。同步屏障、异步消息和 idle 回调由 ROM 排序。
Java 与 NDK ALooper 共用同一线程的 boundary Looper 与 wake。独立 VM 测试可使用条件变量等待。
跟随模式下两条 MessageQueue poll 路径均按 poll 超时与本 Looper 最早的 scheduled_work 截止时间中较早者
限时等待，每次唤醒重新计算剩余时长，到期自行复查；达到跟随上限后等待下一次发布或事件。

## 媒体、Dialog 与 WebView

`CaptureDescriptorAudioSource` 是 MediaPlayer 与 OpenSL FD 共用的无 VM 锁 VFS 窗口捕获接口：
只接普通可读文件，拒绝越界 offset，length 按剩余长度截断且不超过 64 MiB，返回拥有型
`EncodedAudioDataSource`（底层 `CaptureReadLease`）。MediaPlayer 的
`CaptureDescriptorAudioWindow` 仍在 context 中登记 lease 与源元数据；OpenSL 直接持有 source，
不访问 context 的 lease 表。

ROM MediaExtractor 持有本地路径、file://、FD 区间的现有媒体窗口（64 MiB 上限）或 Java
DataSource。每条已选轨只缓存一个样本，按最小 PTS 暴露，seek 覆盖全部已选轨。
MediaCodecList 与 MediaCodec 共用软件解码器目录，按名称或 MIME 创建。只解码明文，
网络来源、编码与加密接口记账并失败。start 建立 direct 缓冲区，输入和输出各四槽；
flush 撤销索引，stop、release、GC 和退出退役状态。解码、RGBA 转换及等待释放 VM 执行锁，
返回时校验运行代际。ByteBuffer 输出为 I420 或 PCM16，Surface 输出数组元素为 null。
仅 render=true 的有效视频帧交付窗口图层或独占 SurfaceStream；后者沿用解码器 Y 翻转矩阵，
时间戳取入队时的 Android 单调时钟。

ROM VideoView 经 MediaPlayer.setDisplay 把有效 Surface 绑定到解码器。MediaPlayer.setSurface 同样
使用 ROM Surface 句柄，输出目标为窗口或 SurfaceStream 的独占生产者租约。换目标、解绑、reset、
release、GC 和实例退役均撤销租约；consumer abandon 后停止提交。连接冲突按 API19 只记警告，
失效 Surface 仍抛 IAE。已准备的音频槽晚绑定显示目标时复用视频准备与预算检查，保留位置及播放状态。
播放由统一 Clock 驱动；本地文件经 VFS 打开，视频帧成为窗口图层或锁外移交队列的 RGBA/源 PTS，
队列视频不翻转像素，提供解码器 Y 翻转矩阵；忙、替换及失效均不阻塞 guest。
音频通过既有 PCM mixer；字幕、网络源与完整系统媒体服务超出支持范围。
Dialog/AlertDialog/Toast 的内容及回调由原版 ROM 管理。原版 ROM WebView 通过固定工厂接入
[OGPlay guest Java provider](../../../guest/webview/MODULE.md)，由 ROM View 层级测量和布局。
provider 经 `WebEngine` 发起操作；macOS 的 `HostWebEngine` native 将值型命令/事件和 ARGB 帧接到 HAL WebContent，资源 owner 随 GC/销毁释放。
WebContent 只唤醒原 Looper scheduler 的 opaque 代际事件，poll 边界再调用弱 Runnable；native
宿主回调不读 guest heap。owner 表及 GC sweep 同步，sweep 在收集线程的 VM execution lock 内执行。
Cookie/storage 异步宿主查询的 guest 等待释放 VM 锁；13.x/临时沙盒持久化边界见 provider 契约。
平台不可用时 `NoWebEngine` 在 View Looper 异步交付 DNS 失败/本地降级，仅绘制背景并记账 JS。实际宿主支持边界见 provider 契约。
现有 ROM Log native 接收 provider 的固定诊断事件，转入 `RecordUiDegraded` 或未实现账本。
WebView 状态和进程内 WebKit 服务由 guest Java 持有。

## JNI、诊断与验证边界

load/loadLibrary 经 process loader 携 application ClassLoader，应用调用 loadLibrary 先走 ROM
PathClassLoader.findLibrary 的 VFS 搜索，失败为 Java 异常。soundpool/media_jni/javacrypto
仅平台库身份、不加载 ELF，其他名称不改写。JNI 对象按
真实 runtime class 原子幂等注册，数组元素不猜声明类型。Mac/MacSpi/HmacSHA1 SPI 归 BootDex/
Conscrypt，经 AOSP NativeCrypto ABI 调宿主 OpenSSL，token 由 VM 拥有并接入 GC/teardown。
支持边界见 [宿主 Conscrypt](../../dexvm/intrinsics/conscrypt/MODULE.md)。

Dashboard 的音频、视频和窗口快照使用 try-lock，繁忙时返回空值。
窗口快照提供窗口数和焦点标识；读取诊断不执行绘制或解码。
能力范围与验证入口由 [capabilities](../../../../capabilities.toml) 维护；未关闭项见 KNOWN-ISSUES，过程留在提交说明中。

## SurfaceTexture 与进程内生产端

SurfaceTexture 原版 Java 保留 Handler/WeakReference/监听与参数包装；native 字段仅是逻辑令牌。
构造可无 GL，允许完整 GLuint 位型；最多 64 consumer、256 Surface producer endpoint，
进程 CPU 图像 lease 共享 64 MiB 预算，RGBA 1..4096、紧密 bottom-origin 布局及显式 transform。
Surface Java 客户端普通锁/代际/释放归 guest，private native 携 owner；holder 创建时执行构造并
登记同源 token。Surface.release 不 abandon consumer，SurfaceTexture release/GC/进程退出使
队列永久失效。native 表只沿存活 owner trace weakSelf 包装，不成为 consumer 强根。

producer 不入 VM；主泵只把实际 enqueue 通知投给原版 postEventFromNative/Handler，异步 pending
替换不重发。update 在合法 current Context 上传/import/bind 后锁存图像/PTS/矩阵；空更新保留
图像且仍校验/bind。detach/attach 复用同一 ANGLE Context 身份，releaseTexImage 归还消费权并使用
固定 API19 debug bitmap；遗留 queued-count、NDK/EGL window producer、Camera 与 context-loss
恢复不在范围。后端缺 external 能力时纹理更新记账失败；构造不触发后端切换。已排入 Java
Handler 的消息沿原版语义，不宣称 abandon 能撤销已交付消息。MediaPlayer 可连接同一队列。

Context 服务派发与 dump-surface 共用 platform_tables.h：未知名称返回 null，注册但
未提供的服务记账并抛 UOE。DisplayManager 只查询既有 managed Display；不提供
外接/虚拟显示及监听。ROM System 属性通过显式 core 回调读取 Bionic 环境与 passwd，ICU51 版本由宿主 native 查询。
随附 JNI 库只保留 ZIP，ICU native 不依赖 guest ICU 导出。Android 时钟按纳秒推进，Java 与
原生时间查询读取同一计数；Java 毫秒接口由纳秒读数派生。
宿主 ICU 的 common data 通过 `CoreIntrinsicServices.icu_common_data` 映射显式注入的 payload
`icu/icudt51l.dat` 宿主路径，与 guest VFS `/system/usr/icu/icudt51l.dat` 挂载同一文件，
校验 pinned 大小后交给 core 安装；不向 core 暴露宿主路径。

## 图形几何 native

几何类与枚举执行 API19 ROM Java。矩阵、路径、区域及迭代器的对象操作绑定 Skia CPU，
经分型 int 令牌寻址；ROM finalizer、owner sweep 和会话退出幂等退役。区域迭代保有独立快照。
路径布尔运算沿 API19 的五种 Op 映射至 Skia PathOps，失败时保留目标路径。硬件 Canvas 查询返回不可用。

## ROM Paint、Typeface 与文字

ROM 构造、参数检查、兼容缩放及 Java 效果强边执行原字节码。Paint 的分型 int 令牌持有
SkPaint、SkFont、字体引用、文字属性和效果引用，native reset/set/复制与 ROM 字段同步。
终结及 GC sweep 幂等退役会话句柄。系统字体由 context 注入，按 API19 family/别名选面，
APK asset 经 AssetManager 读取，文件只走 VFS。无效字体按 ROM 构造器抛 RuntimeException。
Paint 和软件 Canvas 使用同一字形、度量及回退，未整形或未重排的文字按逻辑顺序处理并记显示降级。
几何、位图、网格/顶点及文字使用同一 Paint 效果，PorterDuff 模式共用统一映射。
Blur 半径转换为 API19 sigma，颜色矩阵平移按 0～255 换算，阴影半径非正时清除。
DrawFilter 在绘制副本上清除和设置 flags，native 状态随 Canvas save/restore 保存。
Rasterizer setter 记录显示降级，其他排除的返回值能力由未绑定 native 明确失败。
NinePatch chunk 由 ROM Bitmap 持有；副本共享 chunk 时最后一个 Java owner sweep 后退役。
Camera 的变换、位置、矩阵与 Canvas 应用使用同一 Skia 投影。
