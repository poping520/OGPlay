# 模块：frontend

## 职责

ogplay_core 聚合游戏运行宿主、共享游戏库与公共服务，只导出 `ogplay::app` C++ 外观；
ogplay 拥有桌面模式分派、GUI/RPC 和自身子进程管理，ogplay-cli 拥有命令呈现与 stdio。
只编排内核 API，把 Profile、窗口、输入、截图和会话控制交给 session/agent，不实现游戏兼容行为。

## 公共入口

- 实时 run-apk 启用能力受检的异步窗口读回；手动步进不启用。实时暂停/空闲时仍
  可呈现已完成末帧，不执行 guest step 或推进 Clock，FPS 只累积实际成功 present。
  实时 guest uptime 跟随宿主时间，与 step 频率无关；帧率上限只决定 step 和显示帧的节拍
  （unlimited 不限速），停顿后不补发积压的 step。
- `run-apk`：选择 compatibility Profile，挂载数据，创建 SDL3/ANGLE surface，装配 Android
  guest、DexVM 与 Activity lifecycle；VFS 的 guest cwd 固定为 `/`。
  guest 自行结束返回 Java/native exit(n) 的 n、信号的 128+n 或 Activity.finish 的 0；
  首次呈现前自行结束写结构化 error，保留非零 guest 码，否则返回具名启动失败码
  kRunApkStartupFailureExitCode=1（沿用 CLI 失败码，参数错误为 2）。宿主关闭、帧上限及
  MCP shutdown 返回 0；runtime_failure 仍传播原错，不改停止顺序或 MCP/Scenario 控制流程。
  文件系统容量只由 guest VFS 的配额卷统计发布，前端不再将 external-dir 的宿主
  剩余空间写为无路径 StatFs 标量。
- `ogplay`：桌面主入口，默认 GUI；ready 条目只启动当前 EXE 的 `--run-game` 子进程，
  回收状态与退出码。`ogplay-cli run-apk` 与游戏模式共用选项解析和运行服务。
- `ogplay_android`：Android 入口，SDLActivity 进入 `SDL_main` 后直接调用 `app::RunGame`，见 `frontend/android`。
- `ogplay_core`：同次构建/同工具链的 C++ 外观，MSVC 统一 /MD，不承诺跨版本 ABI。
  动态库产物为 Windows 的 `ogplay.dll`、Android/Linux 的 `libogplay.so`、macOS 的 `libogplay.dylib`。
  运行归 game、游戏库归 library、外观装配归 app；GUI/CLI 的交互与呈现各归自己的 EXE。
  EXE 不静态链接内核；SDL 为共享动态库，启动器 WebView 仅桌面链接（guest WebView 的系统引擎归 HAL，随内核链接），不在加载 DLL 时初始化应用资源。
- `HostBundledDataPaths`：优先读取可执行文件同目录（macOS bundle Resources）的
  Android 运行库与 `framework/` 启动类路径 jar，源码树仅作开发回退。内置 `profiles/` 缺失时
  使用空目录索引，显式配置的 Profile 目录仍须可读。
- `--sandbox-dir` 是本次运行的存储目录本身；缺省时为 `<用户数据>/library/<id>/storage`，与同 id 库实例共用。
- `--external-dir` 默认挂到 `/sdcard`，游戏对其中文件的写入、创建与删除直接作用于该目录
  （`--ephemeral-sandbox` 时改为进沙盒、不写目录）；
  可用 `--external-guest-dir` 指定 `/sdcard` 内的 guest 根。
  `/mnt/sdcard`、`/storage/emulated/0` 与 `/sdcard` 共用节点。`--obb` 将原文件只读挂到
  `/sdcard/Android/obb/<package>/<filename>`，不按 Profile 解包。
  `--supersample` 选择 1..4×；`--max-fps <1..1000>` 设宿主帧率上限（省略不限，手动步进不生效）：
  主循环 step 不等待（step 同时推进 Looper 与逻辑时钟），由 session 生命周期只在槽位到达的 step 产生显示帧；
  同一周期下发 boundary 原生 window swap 与 DexVM SurfaceHolder 画布提交。截止时间节拍不叠加游戏自带的限帧，
  实际帧率取两者较低者；
  不改变 guest eglSwapInterval 与 Display refreshRate 事实；`--dexvm-interpreter` 显式选择解释器，
  默认 `threaded`。
- `--mcp`/`--mcp-port` 同时提供 `/dash/` 页面与 `/dash/rpc` 只读 Dashboard，复用端口。
  静态产物来自 bundled `data/webui/dashboard`；启动前只加载固定文件白名单，每文件最多
  2 MiB，worker 不解析宿主路径。缺失制品明确失败，路径变体、非 loopback Host/Origin
  与重复 Host/Origin 拒绝，不提供 CORS 授权。JSON-RPC 只分派 `dash.*`，控制仍走 `/mcp`。
- `run-apk` 在有 MCP 时连接会话、DiagnosticState、日志与账本；不开启诊断写盘协调器，
  除非显式 `--diag*`。连接 DexVM/JNI/CPU/memory/loader/VFS/GPU/AudioTrack/窗口/MediaPlayer 的 try-snapshot；
  FFmpeg 装配事实在启动时封存进 metadata，不在 HTTP 查询中初始化 decoder。
  HTTP server 作用域比 app_process 短，析构 stop/join 后才允许销毁诊断来源。
- `--mcp`/`--mcp-port` 提供本机服务；`--mcp-manual-step` 等待 step/suspend/resume/
  shutdown。`--diag*` 与 `ogplay-cli diag snapshot` 提供不依赖 SDL 主循环的停滞取证。

`run-apk` 默认使用持久沙盒（ADR-0020）；裸 APK 启动在没有实例时分配 package 首实例，
唯一已有实例自动复用，多实例则要求 `--installation-id` 消歧。GUI 始终传递库中选定的实例。
`--sandbox-dir` 与 `--ephemeral-sandbox` 互斥。打开失败必须终止，不降级为内存模式。持久/
临时沙盒分别保存/重建 CSPRNG `ANDROID_ID` 与序列号（注入 `ro.serialno`），且不读取宿主设备身份。临时沙盒使用独立配额卷，运行结束后移除其目录。pause 与 clean stop 均
通过同一 VFS `FlushAll` 落盘。

## 不变量

- `run-apk --cpu-cores`（1..32）与 `--cpu-frequency-mhz`（1..10000）在进程创建前固定
  guest CPU 查询参数；默认 1 核/1000 MHz。GUI 单游戏配置通过相同 CLI 参数接入，主频
  仅为标称值，不改变 Clock/执行速度。CPU 名称仍未接入。
- `run-apk --device-preset <id>`（默认 gt-i9300）在启动前从 bundled `data/devices/<id>.toml` 读取
  设备预设，注入 Build、cpuinfo、内核选项、GL 身份与默认纹理族；未知或无效预设在创建窗口前失败。GUI 的
  `device_preset` 设置经同一参数接入，选项与 data/devices 的 ID 一致。run-dex 固定使用默认预设。
- `--cpu-limit-parallelism` 按虚拟核数限制同时执行的原生 guest CPU；
  `--cpu-max-mticks-per-second` 接受 1..10000，限制进程总 backend tick 速率。
  两项独立、默认关闭；GUI 对应速率值 0 表示省略限速参数。启动日志记录查询和执行配置。
  不限制 Java 解释/HLE、宿主 CPU 占用或物理频率，也不改变游戏 Clock。
- `--no-google-play` 关闭 Google Play 环境（默认开启），设备不再发布 Play 商店或 Google Services Framework；
  GUI 的 `google_play`（全局设置，游戏可覆盖）生效值关闭时传递该参数。`--play-license licensed|not-licensed|error-contacting-server`
  选择 LVL 授权验证的回答（CLI 默认 not-licensed；对应 `google_play_license`，启动器默认 licensed，与 CLI 默认不同才传递）。
  `--play-license-compat` 对应 `google_play_license_compat`（默认 false），仅在商店开启且回答 licensed 时认可本会话本地响应；
  GUI 按生效值满足这两个条件才传递，隐藏/禁用选项不删除已保存的偏好，运行时再次检查前置条件。更改在下次游戏启动时生效。
  `--google-account <name>` 指定本地模拟 Google 账户（默认 `OGPlayer@example.com`），`--no-google-account` 保留 Play 服务但不提供账户。
  对应全局或游戏的 `google_play_account`，空串表示无账户，关闭 Play 时忽略。自定义名称会传给游戏，启动参数日志脱敏，诊断设置摘要省略该项。
  `--play-billing available|unavailable`（默认 available）选择应用内购买回答，unavailable 供个别游戏改回计费不可用（对应 `google_play_billing`，仅 unavailable 时传递）。
- `--network disabled|loopback|allow`（启动器 `network_policy`，设置默认 allow；CLI 默认 disabled）选择 socket 栈模式：disabled 为
  Wi-Fi 开启未连接的离线设备，allow 经宿主出口真实联网并报告已连接 Wi-Fi。
  TLS 固定使用 ROM Conscrypt 与宿主引擎；旧 settings 中 tls_mode 作为未知键忽略。
  会话启动时 guest 墙钟原点取宿主 UTC 时间。

- CLI/GUI 共用 session、Profile 与 bundled payload。API 固定 19，入口来自 Manifest MAIN/LAUNCHER，ABI 来自 APK inventory；系统
  库依赖闭包不得由 CLI 手写。API 19 缺任一启动类路径 jar 与缺 ELF 同样在装配前失败。
  run-apk 读取固定 payload 的 `zoneinfo/tzdata` 并注入 session，缺失明确失败；来源、
  格式与哈希由 Android payload 校验入口维护，不使用宿主时区数据。
- Profile 仅接受 v4 identity，旧 schema 与 runtime/data/audio 明确拒绝。
  用户表面默认 1280×720 @ 320 dpi（每边 1..4096、密度 72..1280），VM/guest call 使用默认配置；无资源清单预检，`--external-dir` 最多一个。
- `--preflight`/`library run --mode preflight` 在所选 ABI 下逐个将 APK `.so` 作为静态根，
  复用 native 来源与 NEEDED/SONAME 闭包、Bionic boundary catalog 及 ELF 查找/版本规则；
  无关 APK 导出不能跨 scope 消除缺口。逐库输出 `preflight import`（binding=strong/weak、referenced=true/false）及
  `preflight imports: strong_missing=N weak_missing=N`，同步结构化日志。强缺口退出 1，
  未引用强/弱缺口另列 unused 计数并保留诊断，不影响退出码；
  仅弱缺口不失败；无引用强缺口沿用 ready 输出。坏 ELF/缺依赖保持明确失败，全程不执行 guest。
- MCP 仅绑定 `127.0.0.1`，拒绝非 loopback Origin、错误路径/方法、chunked 或超限 body；
  控制请求在 worker 只排队。manual-step 必须启用 transport，且不能与 preflight 共用；无许可不得推进
  Clock、输入、frame 或 present。
- MCP 发布唯一 lifecycle/frame/ticks/presented-frame/movie/exit/fault 快照；fault 不冒充
  stop/success，截图只读已 present 的 RGBA8。`McpPointerDispatcher` 每个 guest step 把一个
  MCP 手势阶段作为外部触点交给 `ControlMapper`，与窗口鼠标、原生触摸和绑定按键触点并存。
  输入重置时取消 session 中的按住状态，静默清空 `ControlMapper` 并清空 MCP 当前和待处理
  手势；后台暂停仅在对应前台通知后自动恢复，不覆盖手动暂停。
- 操控映射（ADR-0142）：`run-apk` 在启动前仅用内置默认与用户 input.toml 构建
  `ControlConfig`，按用户逻辑表面校验区域；配置错误在 guest
  启动前明确失败。用户键位文件为 `--input-config <file>`，否则为持久沙盒根下的
  `<installation_id>.input.toml`，临时沙盒不落盘；文件不存在视为空布局。窗口事件全部交给
  `ControlMapper`，每个 guest step 前 `Flush` 并经 `session::MapControlOutput` 入队；呈现
  尺寸变化时更新 surface。每帧按 `ControlMapper::WantsRelativePointer` 切换窗口相对指针；
  编辑冻结、MCP 暂停、后台与失败时放开；宿主拒绝时记 warn。锁定与放开由用户的 lock 绑定
  与 `release_pointer` 绑定（默认 Esc）决定，宿主不截留其他键。GUI 总以 `--input-config <实例目录>/input.toml` 启动，该文件独立于
  `settings.toml`。
- 按键编辑器会话（ADR-0134）：loopback 服务存在时，`/controls/rpc` 提供
  `control.get/freeze/resume/frame/apply/status`（`resume {close:true}` 表示编辑完成，计入 `close_requests`），要求 `Authorization: Bearer <token>` 且 Host 为
  loopback；令牌取 `OGPLAY_CONTROL_TOKEN` 环境变量（由启动方提供，不进 argv），缺省时生成
  128 位随机令牌并打印。请求经 `ControlEditorChannel` 在主循环执行（`HandleControlRequest`）。
  `control.get` 额外返回 `language`（界面语言标签）和 `fullscreen_shortcut`（游戏窗口全屏键，Windows/Linux 为
  `f11`，macOS 为 `control_command_f`，移动端为 null）。`ControlRequestContext::ui_language` 由游戏进程
  传入启动时固定的宿主界面语言，不读取启动器配置。guest Locale 由独立的应用语言选项决定，默认跟随启动时解析的界面语言。
  冻结只停止 guest 推进与窗口输入投递并取消现有触点，不触发 Android 生命周期；`apply`
  校验失败返回 -32010 且运行布局不变，成功后热应用并原子写回用户键位文件。run-apk 的
  状态行写入后立即刷新 stdout。
- `/controls/` 提供编辑器静态页（`data/webui/controls`，与 Dashboard 同一白名单预载与 CSP），
  页面本身不需令牌、Host 须为 loopback；目录不存在时页面返回 404 并提示构建 webui，RPC
  不受影响。run-apk 打印 `/controls/#token=<令牌>`（令牌在片段中，不发往服务器）；令牌
  来自启动方时只打印地址。
- 编辑器服务来源：`--mcp`/`--mcp-port` 时共用 MCP 服务；`--key-editor-port <port>`（与 MCP
  互斥）启动只含 `/controls/` 的服务（`McpHttpServer::StartKeyEditor`，无 `/mcp`、`/dash/`）；
  都没有时游戏内首次 F2 在空闲端口懒启动。帧快照存储在每个窗口会话中存在，供 `control.frame`。
  control.frame 在 HTTP worker 先按需获取像素，500 ms 后仅可复用与最新呈现同序号的缓存；
  否则临时请求 CPU 首帧并再等 1,500 ms，再将编辑器请求交给主循环。窗口/UI 线程不阻塞等待读回。
- 宿主快捷键（`HostShortcutFilter`）：F1、F2、Windows/Linux 的 F11、Cmd/Win 及 Ctrl/Cmd 按住时按下的键由宿主截留，
  同一按键的重复与抬起跟随按下的归属（先松修饰键也不漏给 guest）；Ctrl 单独按下仍是普通键。
  Windows/Linux 的 F11 长按不重复切换全屏。macOS 由 SDL Cocoa 菜单处理 ⌃⌘F，F11 可映射给游戏。
  F1 提示栏按游戏宿主显示全屏键，移动端不显示。
- 宿主文本输入按键（`HostTextKeyFilter`）：guest 开启宿主文本输入时宿主键盘充当软键盘。同一批事件中
  紧跟宿主文本的按键（SDL 在文本前送出产生它的原始按键，输入法组字吃掉的键不送）只以文本交付；
  无组字、不带 Ctrl/Alt/Meta 的回车与小键盘 Enter 每次按下为一次软键盘 Enter；两者的重复与抬起
  都留在宿主，文本输入结束后也一样。其他键照常交给按键映射。
  F1 切换提示叠加层：`ControlHintsTexture` 把 `ControlMapper::Hints` 的区域、键帽与快捷键胶囊画成一张透明图，
  尺寸为画面在窗口中的实际像素，低分辨率游戏上文字仍清晰。滑动按实际方向画箭头、键帽在箭头末端，
  有准星时快捷键下方由 `PointerHintFor` 给出锁定键与锁定/放开/未设置状态。文字经 `hal::RasterizeHostText` 用系统字体，
  文案由 `HintWords` 传入（`app::Text`，随界面语言）；Apple 宿主的修饰键等显示 ⌃⌥⇧⌘ 符号，其他宿主显示键帽文字。
  配色与关闭确认框一致，胶囊放不下时换行并避开 FPS 计数。guest 帧、MCP 截图与 `control.frame` 不含叠加层；
  切换在下一帧生效，宿主无法绘制文字时记错误日志并关闭提示。
- FPS 计数（`--fps-overlay top-left|top-right|bottom-left|bottom-right`，省略不显示）：`DrawFrameRate` 在呈现画面一角的
  深色半透明圆角底板上只画数字（与窗口标题同一测量，0.5 秒更新，测得前为 `--`）。字体是内嵌的 SN Pro SemiBold
  数字子集（`counter_font.inc`，由 `tools/counter_font.py` 从 webui 的 SN Pro 生成），stb_truetype 按尺寸生成一次
  有向距离场并缓存，数字按等宽格居中；黄绿色加深色描边以适应亮色画面，高约短边的 1/30，并内缩短边的 1/30
  避开手机圆角/挖孔。
  独占帧就地绘制，经 `SavedArea` 在呈现后恢复该区域，不整帧复制；共享帧画在呈现副本上，F1 提示打开时画进提示图，
  与提示同在左上时提示横幅下移。同样不进入 guest 帧与 MCP 截图。
  F2：最近 3 秒内有启动器以 `control.status {client:"launcher"}` 轮询时计入 `edit_requests` 交给
  启动器打开，否则用默认浏览器打开 `/controls/#token=…`。`control.status` 同时报告
  `edit_requests` 与 `close_requests` 两个累计数。
- 冻结看门狗：冻结期间若 8 秒内没有编辑器请求（启动器轮询不算），自动恢复并记 warn 日志。
- pointer 按最新 guest frame 与等比内容区映射；黑边不开始手势，既有 release 必须闭合。
  FPS 计数使用独立 `RealtimeClock`，不改变 guest Clock；窗口标题不显示 FPS。
- 音频只消费已解析的 resid/APK/VFS 字节区间；解码归 audio，补充有界，退出停止设备。
- process exit、fault、shutdown 均走正常 teardown；native finalizer 先于 ANGLE surface 关闭。
  observer 只在 SDL 宿主线程泵事件，guest Java worker 不触碰窗口或共享进度。
  CLI 显式将外部 observer 限定到窗口宿主线程，后台普通 HLE 可走快路。
  等待 renderer 的生命周期回调复用同一 owner 检查和 Clock 节流泵；只收集 OS 消息，
  输入消费与生命周期命令仍留在帧循环，不从等待回调递归进入 guest。
- 日志保留 backend 来源、Profile、bootstrap、生命周期和原始 JNI/CPU 故障上下文。CLI 顶层
  每个失败只输出一个缩进的 `error [ogplay]` 块；运行循环仍发布 MCP `guest_fault`、清理并
  传播；运行首错在清理前立即写结构化日志，日志失败不得替换原错。
- 库的导入/移除/清理和库内配置读写使用 OS 排他锁；List 锁冲突跳过 `.importing` 清理。
  库启动显式带 library-root/installation-id，持有实例 OS 运行锁至游戏退出；移除与单实例以锁为准。
  GUI 只将 ResolveLaunch 的选项交给 FormatGameRunArgs，禁止另一份运行参数格式。
- GUI 与 CLI 共用用户数据根。显式 `--library-root` 或 `run-apk` 的 `--sandbox-dir`、`--ephemeral-sandbox`
  优先。默认解析时，Windows 可执行文件旁有普通文件 `portable.txt`（可为指向普通文件的符号链接）即使用同目录
  的 `userdata/`，自动创建并探测写权限，失败明确报错且不回退。其余情况使用平台默认根。旧数据不自动迁移。
- GUI 子进程关闭 stdin、继承 stdout、stderr 写入实例 `run/last-run.log`，旧日志先按 `log_retention` 轮换；同 installation id 单实例，
  GUI 退出不杀游戏。存档在实例 `library/<id>/storage/`；删除条目默认保留存储，不删除 external。用户数据根下另有
  `config.toml`、`logs/gui.log`、`cache/update-check.json` 与 `import-staging/`。CLI
  名为 `ogplay-cli`；GUI 不依赖 CLI 文件。所有用户可见失败同时写结构化日志并给出下一步。

## 禁止

- 不实现 syscall/JNI/GLES、游戏特判或仅 GUI 可用的内核行为。
- 不恢复 Profile 驱动的 Java registry、native phase 或 JNI 调用序列。

## 验证

CLI 参数、MCP transport 和会话控制由 CTest 覆盖；真实 APK 按 playbook 使用
`tools/run_scenario.py` 产出机器可判定证据。

显示设置 screen_resolution/screen_aspect（或 custom 时的 screen_width/screen_height）/screen_density（或 custom 时的 density_dpi）/supersample 由
EffectiveGameSetting 按游戏、全局、默认解析，再经 GameRunOptions（surface_width/surface_height/surface_adaptation）与
--surface-width/--surface-height/--surface-adapt/--surface-resolution/--density-dpi/--supersample 传入。分辨率和密度默认自动、桌面 16:9、Android 跟随屏幕（见 library 契约）；
宽高每边 1..4096；密度默认 320、72..1280，run-apk 写入 guest ui_density
（dpi/160，scaledDensity 相同）；超采样 1..4。GUI 字段使用同一设置定义。
预设不超过显示器、跟随屏幕取其比例（见 game 契约），不另设缩放；bundled payload 不携带 input 目录。
