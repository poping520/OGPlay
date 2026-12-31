# 子模块：frontend/game

统一游戏运行选项解析、校验、APK/宿主资源装配与执行；桌面游戏模式和 CLI 共用此实现。
`app::ParseGameRunArgs` 接受以 APK 路径开头的 UTF-8 参数，不依赖入口名称或读取 payload。
`app::FormatGameRunArgs` 与解析按选项值严格往返；公开选项不暴露 runtime 类型。
`app::RunGame` 在 app 层完成 SDL bootstrap/运行租约/日志装配，内部 `RunGame` 消费选项，按宿主 EXE 定位 payload 并编排 session；兼容行为仍由下层实现。
`--ui-language <标签>`（ui_text.h 的九种）只影响宿主界面；重复、非法或缺值明确失败，缺省使用系统语言。
应用启动时固定解析结果供关闭确认框与 control.get 使用，不跟随启动器后续切换。
`--app-language <ui|标签>` 独立选择模拟 Android 的语言，缺省或 ui 跟随本次解析的界面语言；
在 VM/资源创建前按标签的 语言-地区 注入同源的 locale_language/locale_region，供 Java Locale、资源与 NDK 配置及只读语言属性使用。应用没有对应翻译时按 Android 资源回退规则处理。
用户关闭请求经 HAL 确认后才停止，确认框文案来自 app 文案表；取消恢复输入/音频推进。
Windows GUI 游戏模式与 CLI 共用 HAL 选卡，默认按高性能排序。`--gpu-adapter` 指定 PnP 实例，
找不到设备或 Vulkan 无对应物理设备时记录 `frontend.gpu.fallback` 并按自动顺序选卡。
建会话前确定 LUID 并传给所有 ANGLE 上下文；
不修改 Windows 或用户配置。Windows 默认自动选择，仅当 Manifest 的 supports-gl-texture 非空且全为 ASTC LDR/HDR 时，
按实际显示模式试建 Vulkan EGL 上下文并检查 ANGLE 的 ASTC LDR 格式是否完整，选卡、初始化失败或格式不全时回退 D3D11，其他声明直接选 D3D11。
`frontend.gpu.backend` 记录模式、最终后端、选择原因与回退错误。会话启动后不切换。游戏运行参数 `--angle-backend d3d11|vulkan`
仅覆盖本次会话，拒绝重复选择、未知值和其他平台。Vulkan 先按高性能顺序排除没有匹配物理设备的 DXGI 适配器，
手动后端不切换，确定会话设备后仍核验实际 LUID。`frontend.gpu.selection` 记录选择策略、身份与驱动，
`frontend.gpu.sdl` 单独记录 SDL renderer 的实际设备及是否跨适配器。SDL D3D11 仍自行选择设备，
其 CPU 帧上传与主 guest GPU 可不同，不声称已实现统一的 SDL 设备绑定。
`runtime.gpu.device` 使用真实 ANGLE context 的设备身份和未改写的 GL_RENDERER 记日志，没有设备身份的平台只记 GL_RENDERER，
不使用模拟 Android 设备的 GPU 文案替代真实硬件。
非故障停止在调用 guest 关闭回调前先隐藏窗口，避免回调期间停在冻结画面；隐藏失败只记 warn。

VFS 装配、持久实例选择、MCP/诊断、Clock、输入与退出不变量沿用父模块契约。
每次运行最先写出 `frontend.session` 记录：OGPlay 版本与开始时间、宿主系统、完整运行参数，解析 Manifest 后再记游戏包名、版本、
SDK 和 APK 大小；前三条不依赖 APK，打不开 APK 时仍在。收集失败只记 warn，不影响启动。
启动或运行故障的 `frontend.run_apk.fault` 保留多行异常诊断；MemoryFault 另保留 address/access/reason/thread_id 与 access_origin 结构化字段，thread_id=0 在文本中标为宿主侧访问，增强文本同用于运行报告，不改变异常类型或 what()。会话结束时 `frontend.run_apk.unimplemented`
逐条告警 DexVM 与 runtime 进程两份能力账本的未实现命中，字段含 `ledger`（`dexvm` / `process`）、次数和可用的首个 LR；进程快照在 owner 销毁前捕获，覆盖正常与故障收尾。
`frontend.run_apk.google_play` 以 info 逐条汇总账本中 `google_play.` 前缀的 Play 交互及次数。
未实现能力明确失败；不拥有启动器窗口，不包含平台 API。
参数由 frontend.run_apk_options 和运行选项定向测试验证；真实 APK 按 playbook 验证。

Profile v4 只提供身份匹配；启动固定 API 19，surface 使用 GameRunOptions 用户值，
ABI/入口来自 APK，VM/guest call 使用默认值。OBB 原文件挂到标准包目录，cwd 为 `/`；
外部目录由显式选项指定，不做 Profile 挂载、清单预检或音频替代。
run-game 与 run-dex 从同一 API19 payload 根目录装配 guest `/system`。统一入口将
`bootdex.jar` 和 `framework-res.apk` 挂至 `/system/framework/`，将 manifest 中的系统和回退
字体挂至 `/system/fonts/`，将 `icudt51l.dat` 挂至 `/system/usr/icu/`，将 `tzdata` 挂至
`/system/usr/share/zoneinfo/`。Google Play 开启时另挂载 `/system/priv-app/PrebuiltGmsCore.apk`，关闭时不发布该路径。guest 通过 VFS 对宿主文件按需发起只读随机访问，目录可枚举，
写打开返回 EROFS。缺少清单或任一文件时启动明确失败并报告路径。Skia 从同一批字体文件按需读取。

输入仅内置默认 + 用户文件；用户文件位置沿用 --input-config、库条目/input.toml 或
sandbox 旁的 <installation_id>.input.toml。缺文件为空布局，旧 template 字段拒绝。
宿主文本输入开启时，`HostTextKeyFilter` 截留的文本按键不进入按键映射，软键盘 Enter 交 runtime。

`--missing-data-report <file>`（ADR-0146）：MissingDataRecorder 启动时删除旧报告，收集 `/sdcard`
子树缺失（去重、512 条上限并标记 truncated）与外部挂载内查找成功的路径（found，去重、2048 条上限），
会话结束或析构时剔除已存在的缺失并原子写 JSON（schema 2、end、external_dir、external_guest_dir、
missing、truncated、found）；写失败只记 warn。preflight 不记录。end 由 ClassifyRunEnd 在运行循环停止、
teardown 之前判定，用户关闭后 onDestroy 等退出错误不改变它：游戏自行退出时信号或非零码为 crashed、
无呈现帧为 no_frame、否则 exited；其余运行故障为 fault，无呈现帧为 no_frame，用户/宿主关闭为 closed；
未写即析构为 startup_failed。

`--run-report <file>`：非 preflight 时 RunGame 开局原子写未完成报告（version、started_at），结束写 finished、
同一 end（会话未到判定点即失败时，进入运行循环或已有 guest 退出按 ClassifyRunEnd，否则 startup_failed）、退出码
（异常退出为 null）、呈现帧、首个故障/启动失败文本与 closed/exited 后的 teardown 错误（exit_error）。
通用建议列表 `suggestions` 仅由运行事实产生：结束时 DexVM 账本的
`google_play.license.local_rejected` 计数大于 0 则含 `play_license_compat`，其余为空；preflight 不写报告。
文本截断至 4 KiB 并保证 UTF-8；写失败只记 warn，不改变运行结果。

`--play-history <dir>`：`PlayRecorder` 从首次呈现起计时，格式见 [游戏库](../library/MODULE.md)。宿主后台、会话挂起、编辑器冻结
与故障后不计；桌面窗口失焦或最小化时游戏仍在运行，照常计。主循环两轮间隔最多计 30 秒（排除宿主休眠）。
每 60 秒及暂停时存盘，判定 end 后、teardown 之前定稿。首帧前结束的运行、preflight、手动步进与 --exit-after-frames 不记录；
写失败只记 warn。

`--window-title <name>`：窗口标题为 `OGPlay · <name>`（不含 FPS，帧率只由 `--fps-overlay` 画面计数显示），缺省用 APK 文件名；限 1～256 字节可打印 UTF-8。
库启动由 ResolveLaunch 传入游戏库显示名称。
`--window-icon <png> [--window-icon-style badge|cradle]`：建窗前以 `ComposeRunningIcons` 合成
512/256/64/48/40/32/24/20/16 px 一组图标（小尺寸覆盖 Windows 100%～200% DPI 的图标度量），然后隐藏建窗并 `SetIcon`；读图、合成或设置失败只记 warn，保留默认图标；设置成功或失败后再显示，手动步进模式保持隐藏。样式缺省 badge，单独给样式参数明确失败。
库启动（有 installation id 与图标）在建窗前把实例 ID、图标路径和样式交给 HAL 设置游戏任务栏身份，失败只记 warn。

ValidateExternalGuestDirectory 为 CLI、导入与游戏设置提供统一 /sdcard 子树约束；
初始 cwd 由 VFS 建立为 /，之后仅 guest chdir/fchdir 改变，不由挂载配置隐式改变。

显式诊断环境变量 `OGPLAY_FRAME_BENCHMARK=1` 在 Activity 会话结束输出
`frontend.frame_timing`：最后至多 4096 个呈现帧的 active wall-time 中位数。统一 Clock
计时覆盖 step、离线音频混合与 present，累计无呈现的有效 step；不含 MCP 等待、截图、
启动与循环外 idle sleep。关闭时不读额外时间源，不输出逐帧明细。
限帧等待中呈现的新读回帧同样计入 active present/帧样本，切片等待时间不计入。


`AssembleAndroidContext` 在建立 VM 前校验 API19 启动类路径。ROM AssetManager 从框架归档
及当前应用 APK 建立资源视图。

启动建窗前只读取入口 Activity 的 screenOrientation（alias 用继承的入口配置）：
portrait/sensorPortrait/reversePortrait/userPortrait 仅对继承全局或内置尺寸交换宽高，已有竖向或正方形尺寸不变。
命令行任一 --surface-width/--surface-height 或游戏级任一尺寸显式设置均固定整组尺寸。
GameRunOptions.surface_size_explicit 保存来源，--inherited-surface-width/height 用于跨进程参数往返，
不将继承值升级为显式设置；窗口、DisplayMetrics、Surface 和触摸映射共用交换后的同一尺寸。
surface_adaptation（`--surface-adapt limit|follow`，库启动的分辨率预设传入）在建窗前读 hal 显示器像素尺寸：
surface_resolution（`--surface-resolution auto|native`）先由 `SurfaceSizeForDisplay` 定尺寸：auto 在显示器短边 ≥1080 时取 1080，否则 720；
native 取显示器内该比例的最大尺寸，使画面 1:1 呈现，短边最多 2160、长边最多 4096；
短边超过显示器短边时按原比例缩到显示器短边；follow 再按显示器比例取长边（SurfaceLongSide），方向不变；
未知显示器保持原尺寸。density_auto（`--density-dpi auto`）由 `AutoDensityDpi` 按最终短边取最接近 720p=320 dpi 比例的标准档。命令行与 custom 的 guest 尺寸不适配。guest 帧、DisplayMetrics 与 Surface 使用同源尺寸；
桌面宿主窗口另由 HAL 在首次显示前按可用工作区和边框等比缩小，保持 guest 分辨率并复用绘制/输入坐标换算。
逻辑显示宽高及后续 Activity 配置变化由本地 AMS/WMS 更新。运行中前端只读该逻辑显示的
`display_rotation_for_input` 原子镜像（固定竖屏自然方向，奇数为横屏），不以 Activity 请求值或单帧尺寸
决定窗口方向。CPU 路径上，与当前逻辑方向不符的在途帧直接回收，保留上一幅已呈现画面；匹配新方向的首帧呈现前
调用 `ResizeForOrientation`，成功后同一宿主线程更新 guest 尺寸、control_mapper surface 并呈现，
中间不消费输入。GPU 直接呈现时，宿主线程从已呈现帧的元数据取得尺寸，沿用相同的逻辑方向检查，
仅匹配时调整窗口并更新触摸映射，无需读回像素。后续指针事件使用新的 WindowState，绝对坐标沿用 MapDisplayPoint，相对指针保留锁定状态，
look 原点/范围随新 surface 重算。已应用的方向形状不变时不再调整窗口，因此用户缩放及 180° 翻转不会
触发重复调整；正方形帧不触发方向调整。主动请求与后续 Activity 声明方向共用此路径。
桌面尺寸同步完成后才呈现；Android 的 SDL 方向锁定和 iOS 的 UIKit 旋转请求异步生效，过渡期间继续按真实窗口尺寸等比适配。

实时循环在开始计时和推进 step 前查询 session 的 ReadyForFrame；生产者未完成且未进入真实阻塞时，
前台不限帧模式等待一次可提前唤醒的生产者切片，超时后继续处理窗口/MCP 事件，不叠加固定睡眠。
查询不放行 swap，实时等待期间 Clock 仍跟随宿主时间；手动步进仍以完整
step 为单位。帧时间的计算口径保持原样，空闲分支与原有 FPS 节流一样位于活跃帧计时之外。
FPS 上限生效时，本步剩余时间内新读回的帧到达即呈现：沿用下一步的绝对截止时刻，
以最多 1 ms 的 WaitHostEvents 切片取帧，并显式服务短等待中的宿主 UI 事件；不增加固定一帧延迟，
不改变 swap 放行或 guest Clock。取帧前仅收集已变化的 WindowSystem 像素，使经 ROM holder 发布的
异步读回无需等下一步合成。已到截止时刻不再等待，呈现与宿主回调的耗时从剩余预算扣除。
不限帧率与 MCP 手动步进仍只取最新帧，步进后无呈现时保留空闲睡眠。
Linux X11、Wayland 不限帧实时循环在每轮开头泵送 WebKitGTK 事件，确保没有长等待时仍能创建网页并派发更新。
Android 后台期间空闲等待为 50 ms，每秒约 20 次唤醒，前台通知、MCP 请求和退出广播增加的轮询延迟最多为 50 ms。

Android、macOS、iOS、Windows、Linux X11 和 Wayland 实时窗口按 HAL 发布的平台事实显式传入原生平台类型，并选择可窗口化 display。后台/挂起、超采样及
不符合单一全屏不透明 EGL 图层认证的合成保留 CPU 路径：EGL 图层仍读回并上传，多个图层由 `WindowInput::PresentLayers` 在 GPU 上混合。MCP 会话与编辑器端口本身不要求
像素；输入只读最新 GPU 呈现元数据，exit-after-frames 使用实际 CPU/GPU 成功呈现计数，
诊断状态/栈快照不读取画面。这两类模式不因启用而切 CPU；目前退出参数没有保存末帧的消费者。
MCP 与 control.frame 在 HTTP worker 请求像素，按 agent 的 500 + 1,500 ms 规则等待/回退。
CPU 首帧成功呈现或一次性像素交付后解除 capture_timeout，重新认证 GPU。
申请 GPU 到首次 GPU 呈现之间，前端保留最新一幅 CPU 帧，GPU 首次呈现后回收，窗口未经 GPU 呈现即交还时补呈现。
此后 GPU 持有窗口期间合成的 CPU 帧被回收；窗口交还后强制重新合成一次，使无 swap 交还（生产者退役）
时静止的软件 UI 也能上屏。

GPU 路径累加实际成功的 EGL window swap 数，更新同一 FrameRateSampler，并回收残留
FrameService 帧；主循环不再 SDL present。FPS 小纹理由原 CPU 字形及布局生成；F1 打开时改为窗口像素密度的整屏透明图，
含提示与 FPS；CPU 路径经 `WindowInput::SetFrameOverlay` 叠加同一张图（含单独的 FPS），不复制或改写帧。均使用预乘 alpha 和同一内容缩放矩形，
仅文字、提示内容/模式、可见性、逻辑尺寸或窗口像素尺寸变化时上传，FPS 变化不重绘提示。F1 不触发 CPU 路径。
CPU 路径的原帧、MCP/editor 快照与 guest 像素不加入浮层。

macOS 与 iOS 的 GPU 目标在主线程异步准备；呈现仍由原 guest GL 线程完成。基于统一 Clock 的
`frontend.drawable_timing` 只汇总 drawable 获取次数、累计/最大时长与超过一帧预算的次数，
用于确认驱动等待，不改变 FramePacer、PaceEglSwap 或 Choreographer 的调用顺序。

GPU 拥有窗口时释放空闲的 CPU 浮层合成暂存；保留最近读回及其序号以支持静止画面复用。
一次性读回带 consumer_only，只更新截图仓库，绝不 SDL 上屏或再次计为呈现。
编辑器已有与最新呈现同序号的像素时直接冻结；否则挂起短期读回租约，覆盖边界内已经在途的 swap。沿用首帧就绪前允许推进的
边界，正常路径最多再完成一个 guest step，元数据到达后立即停止推进。collector 直接更新截图仓库，
像素序号必须追平最新呈现序号才完成取帧；期间继续服务宿主事件、暂缓 editor RPC。
像素追平或编辑结束即解除取帧租约，独立 GL 线程的后续 swap 不重新触发旧请求超时；没有租约/请求的普通 GPU 帧不读回。
失败走同一临时 CPU 首帧回退；2 秒未交付对 control.frame 明确报超时，其他 editor 请求可继续处理。
冻结不增加 Android lifecycle 或 guest 时间跳变；这与此前等待 CPU 首帧的可观察边界相同。

支持 Android Vulkan、macOS 和 iOS Metal 与 Windows D3D11/Vulkan 的 RGBA8888/RGB888/RGB565 backing，格式按 ANGLE 探测结果提供。
Linux X11 和 Wayland 使用 SDL 的原生 display 与 Vulkan，源格式按 ANGLE 实际配置支持 RGBA8888、RGB888 和 RGB565。
Linux 与 Windows Vulkan 窗口 display 初始化失败时重试 headless，呈现资源失败时由原有流程交还 SDL。
多图层直接呈现（免读回）、独立呈现线程及 vsync 主循环仍不支持。认证来自 WindowSystem，不以游戏名或帧存储形式判定。
性能复核采用同会话 HEAD Release 基线、MC3 同一标题/菜单、限 60 帧；macOS 取 20 秒进程 CPU
时间与 sample/top、上屏间隔和 footprint；非性能步骤允许噪声但超过 5% 必须先调查。
Android 首阶段 MC3 门槛为至少 4 对独立启动、每次 3×20 s，按启动配对的 instructions 降幅
95% CI 下界 ≥20%、task-clock 下界 ≥10%；未锁频 cycles 仅辅助。后续功能步骤要求不回退。
macOS 缩放、全屏、最小化、换屏、关闭确认、F1、F2 的实际窗口交互由用户验收。
Windows 使用同一认证、浮层及按需捕获管线。诊断开关 `OGPLAY_VULKAN_READBACK=1` 仅令 Windows Vulkan
窗口使用 headless 读回，供同一游戏对照。性能总计的 gpu_presents 是实际成功 swap 次数。
`OGPLAY_FRAME_BENCHMARK=1` 每约 5 秒记录一次 `frontend.present_sample`，按相邻快照差值统计
统一 Clock 经过时间、上屏、GPU swap 及源帧读回。`OGPLAY_FRAME_BENCHMARK=1` 时，结束日志
`frontend.present_timing` 导出最近 4096 个 HWND、X11 或 Wayland EGL swap 完成时间点、耗时及 p50/p95/max；
由统一 Clock 计时，不改变 guest swap、帧节拍或时间源。Windows 性能按启动配对计算
3×20 秒进程 CPU、实际 Present 间隔及内存，95% CI 的 CPU 降幅下界要求至少 10%。
