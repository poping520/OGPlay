# 模块：hal

## 职责

定义 window、gfx、audio、input、fs、video、thread、clock 的宿主接口；平台实现只能位于
`hal/windows`、`hal/linux`、`hal/macos`、`hal/android`、`hal/ios`，macOS/iOS 共用的 `hal/darwin`，
以及 macOS/Linux/Android/iOS 共用的 `hal/posix`。`<UIKit/*>` 只能出现在 `hal/ios` 与 `frontend/ios`。
根目录的公共实现需要按宿主分支时，经私有头（如 `native_socket.h`）声明钩子，由各平台目录定义，不在公共
`.cpp` 里写整段平台宏分支。

## 公共 API

- `MotionSensors`：Android 与 iOS 的运动输入快照，目录选择不改变 guest 设备目录；桌面平台的 `CreateMotionSensors`
  返回空（`desktop_motion_sensors.cpp`），不创建或初始化宿主传感器，调用方据此保留静态姿态。
  `SetNeeded` 只写原子需要标志，`Snapshot` 只复制 mutex 保护的值，不调用 SDL；SDL 拥有线程的 `Pump`
  查询当前相对自然方向的旋转角，并在有 guest 订阅且前台时打开传感器，零订阅或后台时关闭；恢复时重新等待首样本。
  SDL Android 传感器线程约 60 Hz 写入快照；事件过滤器消费并丢弃 SENSOR_UPDATE，禁止它们进入前端事件队列。
  保留 SDL 该事件产生以辨认真实首样本（全零亦有效），不使用尚无样本时全零的 SDL_GetSensorData 缓存判定就绪。
  Open/Close、子系统生命周期和过滤器安装/撤销均在 SDL 拥有线程，过滤器不调用 SDL、不进入 guest。
  Android 关闭 SDL 默认的 block-on-pause，由既有前端生命周期暂停 guest/Clock 并关闭传感器，避免 PollEvent 等到恢复才交付后台通知。
  同类型优先 NDK 非唤醒默认传感器，只有唤醒版本时再选它；SDL 与 NDK 按同一原始目录顺序对应，不修改 SDL。
  加速度/磁场/陀螺/重力/线性加速度/旋转矢量发布宿主自然坐标中的最新值及 available/ready；宿主旧方向类型不打开。

- `FileLock::TryAcquire`：不阻塞的 OS 文件锁，默认排他，`FileLockMode::shared` 可与其他共享持有者并存；冲突返回空，IO 错误抛出；句柄不继承，析构/进程退出释放，锁文件不得在竞争期间删除。Windows 使用 LockFileEx，POSIX 使用 flock。

- `ReplaceHostFileAtomic`：提交已关闭的同目录临时文件，以原子名字替换保留旧读取对象；
  Windows 使用 ReplaceFileW，目标不存在时 MoveFileExW 创建，不退化为先删目标或跨卷复制。
  共享/锁冲突等瞬时错误最多重试 4 次、累计退避 150 ms，并记录重试与原生错误码；
  仍被不共享删除的句柄占用时明确失败。POSIX 保持 rename，调用方保留配额与临时文件清理责任。

- `HostReadFile` / `OpenHostReadFile`：拥有打开对象的身份与尺寸，拒绝最终路径 symlink/
  reparse point 和非普通文件；原生定位读取不共享 offset，取消与 IO 错误明确传播。
  Windows 使用原生 HANDLE/独立 OVERLAPPED，macOS/Linux 使用 fd/pread；无 CRT stream、
  无宿主线程池，不泄漏原生句柄。身份不承诺外部原地修改的内容快照。只读映射通过独立 owner 保活，供不可变归档借用。
  Linux/Android 上 `/proc/self/fd/<n>` 指本进程已持有的 fd（Android SAF 选取），复制该 fd 而不按路径重开。

- `WebViewHost`：归 ogplay_desktop_webview，移出 ogplay_hal，仅桌面链接（Windows WebView2、macOS WKWebView、Linux WebKitGTK）；仅宿主启动器使用的静态页面窗口、RPC 字符串回调、事件轮询与脚本投递；
  不暴露 native handle，不创建 guest。各桌面宿主均在 UI 线程派发 RPC；冒烟可记录响应并保存 PNG。
  需要预注册的桌面通过 `WebViewHost::GameIcons` 提供图标注册服务。`Sync` 同步接收本库全量条目，借用的图标与合成回调仅在调用期间有效；宿主负责缓存和清理。
- 离屏网页内容接口（供 guest WebView）：与 `WebViewHost` 分开，归 ogplay_hal，core、CLI 与 `--run-game`
  均可使用；macOS/iOS 用 WKWebView，Windows 用 WebView2，Android 用宿主 WebView，Linux 用 GTK3/WebKitGTK。
  不暴露 native handle，不含 Android/guest 语义；引擎调用只在宿主 UI 线程执行。具体 API 为 `WebContent`：`Load/LoadData/Script/Configure/Stop/Pointer/Focus` 提交异步命令，
  `Poll` 取得值型事件，`NavigationDecision/Resource` 回应请求；`TakeFrame` 取最新拥有型帧（顶部起始、
  非预乘 ARGB32），无帧返回空。`CreateWebContent` 不可用时返回空，`PumpWebContentEvents` 仅在宿主主线程泵事件。
  `SupportsTouch` 在实例生命周期内固定，默认不支持。支持时 `Touch` 与导航、脚本按提交顺序执行，
  每个采样携带 down/move/up/cancel 阶段、按下或抬起的触点索引、相对首次按下的毫秒数和全部触点
  （id、视图局部物理像素 x/y、压力），抬起采样仍包含离开的触点。历史采样按时间顺序先于当前采样提交。
  支持原生触摸的引擎在第二指按下前收到 `DataCommand("pinchZoom", "true" 或 "false")`，
  指定该次手势是否允许页面缩放。Windows 执行并回报 scale，Android 暂不处理。
  `SetEventWake` 只通知队列非空，上层只能排队；`Reply` 回应异步 UI/认证请求，不能被普通 Script 的
  排序等待挡住。`Navigate/SessionState/RestoreSession` 使用引擎历史与 opaque session，`AdoptWindow`
  接收引擎已经创建的子窗口；帧可通过 `RecycleFrame` 归还缓冲。`WebContentStorage::Command` 在宿主
  UI 队列异步完成，多个 View 可共享一个 storage；工厂的可信沙盒目录用于持久化身份，空目录为内存存储。
  接口不直接调用 guest，宿主 UI 线程不等待 guest；析构在宿主 UI 线程取消请求并释放实例。
  `WebContentProxySupported/WebContentProxy` 提供 macOS 14+、iOS 17+、Windows、Linux 与 Android 公开引擎代理配置入口，
  接受回环地址/端口、随机 realm、凭据及精确批准的 DER 叶证书；不包含 HTTP 解析、请求归属或 Android 语义。
  Linux 通过可选回调完成隧道建立前的叶证书登记及丢失认证后的恢复。
  带 WebContentProxy 的存储工厂重载供环境初始化前装配代理；Windows 的环境参数不可变，
  CookieManager 初始化与 View 必须使用同一代理身份。旧重载用于无代理存储，macOS 仍在创建 View 时配置 store。
  Windows 泵在回调返回后派发 UI 任务，退出时可用至多 500 ms 等待临时环境退出与清理；不进入 guest VM。
- `WebViewShellText` 由上层传入菜单/托盘初值，`SetShellText` 仅在主线程更新；HAL 无翻译表。
  macOS 重建主菜单并保留快捷键、selector 与 windowsMenu 注册；Windows 在弹出托盘菜单时用当前文字，Linux 更新现有 GTK 菜单。
  RPC 异常回退的 next_step_id（Web UI 消息 ID）同样由 WebViewHostOptions 提供。
- `WebViewHost::OpenDashboard/CloseDashboard`：按实例复用独立 loopback 窗口，仅允许指定
  端口 `/dash/` 导航，禁止弹窗且不绑定启动器 RPC；启动器结束时同时回收监控窗口。macOS 关闭主窗口只隐藏；Windows 和 Linux 在托盘可用时隐藏，否则退出启动器。
- `WebViewHost::OpenKeyEditor/CloseKeyEditor`：同上规则的按键设置窗口，仅允许 `/controls/`；
  完整窗口标题由上层传入；十六进制令牌经 `webview_init` 写入页面 sessionStorage，不出现在地址中。
- `OpenUrlInBrowser`：经 SDL 用默认浏览器打开 http(s) 地址，失败抛出。
- `WebViewHost::PickPath`：接受上层提供的 UTF-8 标题与文件扩展名，返回文件/目录选择 future，取消返回空；原生句柄不跨接口。
  `SavePath` 以建议文件名询问保存位置，覆盖已有文件由系统界面确认；写文件由调用方负责。
- `Clock::SteadyTimestampNs`：宿主诊断采集时刻，steady epoch 纳秒，与 guest ticks 分开。
- `Clock::UtcTimestamp`：仅宿主元数据使用的 UTC 时间，guest 时间仍为 Clock ticks。
- `Clock::HostUnixTimeMillis`：宿主 UTC 墙钟毫秒，只在会话开始时读取一次以确定 guest 墙钟原点；
  之后 guest 墙钟随会话 uptime 推进，不再读宿主时间。
- `HostNetwork` / `HostSocket` / `CreateSystemHostNetwork`：guest socket 栈的联网出口——宿主非阻塞
  socket（TCP/UDP、IPv4/IPv6）与宿主解析器；所有状态返回 0/正数或负的 *Linux* errno（宿主 errno 与
  WSA 码在此换算），macOS 用 SO_NOSIGPIPE、Linux/Android 用 MSG_NOSIGNAL 防止 SIGPIPE。
  `CreateHostLoopbackListener` 是仅供 WebView 代理的窄入口，默认绑定 127.0.0.1:0；可显式指定 127/8 内的 IPv4 地址，拒绝非回环绑定；只接受回环来源，
  返回非阻塞 HostSocket；认证由 runtime 负责。普通出口不监听、
  不读取宿主网卡与代理设置；宿主侧系统代理/TUN 对其透明生效。
  可取消的名字解析在 macOS 使用公开 CFHost run-loop 查询；glibc 使用 getaddrinfo_a，取消后由完成通知回收请求，不遗留调用方线程；
  Android、Windows 和所有平台的反查在自有请求数据的分离线程上运行，取消后调用方立即返回，线程自行结束。
  解析失败区分暂时失败、域名不存在与无地址；Android 系统解析器把各种失败都报为无地址。
- `HostWaiter` / `CreateHostWaiter`：本 HAL 宿主 socket 与回环监听者的可取消就绪等待，带唤醒通道；
  `Wake` 任意线程可调、只发信号且至多累积一次，`Wait` 在就绪、唤醒或超时（可无限）时返回并填写各项就绪。
  POSIX 用 poll 加非阻塞 self-pipe，Windows 用 WSAEventSelect 与手动重置事件。装饰 socket 经
  `HostSocket::ReadinessTarget` 转交被包装的系统 socket，其他实现抛 invalid_argument；不暴露原生句柄。
  监听者 backlog 为 SOMAXCONN。
- `HostTlsSession` / `CreateHostTlsSession`：OpenSSL 3.5 LTS（`third_party/openssl-prebuilt` 静态 SDK）
  的客户端 TLS 引擎，内存 BIO 交换密文，不验证对端、不接触 socket；TLSv1.2 为最高启用版本时同时
  提供 TLS 1.3，SECLEVEL 1，SNI 仅用于域名，意外 EOF 按正常关闭。read/write 以 -2/-3 报 WANT。
  会话可编码恢复；客户端证书经 PKCS#8 与 DER 链安装。
  可选择在客户端证书 lookup 处暂停，由上层取得 key types/issuer DER 并回调 Java 后恢复；
  HAL 不在持引擎锁时调用 guest。失败原因在下一次引擎操作前可查询。
  `CreateHostTlsIdentity/CreateHostTlsServerSession` 显式提供内存自签身份及服务端 BIO 会话，
  不落盘、不接触钥匙串；服务端 ALPN 只选择 http/1.1。`HostTlsCertificateMatchesName` 校验 DNS/IP。
  OpenSSL SDK 是所有受支持宿主的必需依赖，缺失在 CMake 配置期失败。
  Shutdown 为单向关闭，生成本端 close_notify 后完成；所有操作（含失败）后仍可 PullWire 刷出 pending alert。
- `VerifyServerChainWithHostRoots`：以宿主信任根判定服务端链（不做主机名校验）：macOS/iOS SecTrust
  （SSL 策略，默认允许 AIA；代理显式禁用，使用可取消的异步信任结果）、Windows CertGetCertificateChain + CERT_CHAIN_POLICY_SSL，
  Android/Linux 用 OpenSSL 载入系统 CA；Linux 优先 SSL_CERT_FILE/SSL_CERT_DIR，再尝试发行版证书包，无包时扫描系统目录；Android 按原顺序逐个读取 cacerts 的 old-hash PEM。首次加载记录数量与来源。
- `TryCloneFile`：把普通文件克隆为尚不存在的目标；macOS clonefile、Linux FICLONE，Windows
  暂返回不支持。跨卷/文件系统不支持返回 false 且不留目标，其他错误抛 system_error。
- `OpenHostDirectory`：打开已由上层验证的宿主目录，失败明确传播。
- `hal::Clock`：所有 guest 时间源使用的抽象。
- `hal::ClockRate`：正整数分子/分母表示的精确倍率。
- `hal::FramePeriodNs` / `hal::FramePacer`：宿主帧率上限的纳秒周期（0 表示不限）与按生产者独立的截止时间节拍；
  早于槽位返回需等待时长，准时或落后不等待，落后不足一个周期保持节拍，超过则从当前时刻重排而不补帧。
- `hal::SleepPreciseNs`：亚毫秒精度阻塞当前宿主线程（SDL 可用时经 SDL_DelayPrecise，否则 sleep_for）。
- `hal::WaitHostEvents`：按统一 Clock 的宿主 steady 时间等待指定时长；Linux 主线程有存活网页对象时分段泵送 GLib。macOS/iOS/Windows 的宿主 UI 线程有存活 WebContent 时在空闲期间
  服务宿主 run loop / 主队列或 Win32 消息，单次等待最多 4 ms，期限前留约 1 ms 用 SleepPreciseNs 补足；短等待、
  无 WebContent、非 UI 线程及其他平台直接 SleepPreciseNs。Windows 用可复用高精度 waitable timer 与入队唤醒 event，
  句柄创建或计时等待失败时退回 SleepPreciseNs。不轮询/消费 SDL 规范化输入、不推进 guest Clock；宿主回调本身可能超过期限。
  显式 pump_short_wait 选项在短等待中也处理已就绪的宿主 UI 事件，按统一 Clock 扣除回调耗时后补足剩余 sleep；默认短等待语义不变。
- `hal::FixedStepClock`：无 sleep、按帧推进且保留倍率余数的确定性后端。
- `hal::RealtimeClock`：基于单调宿主时间的实时后端，支持暂停与倍速。
- `hal::WindowInput`：不暴露 SDL 类型的窗口生命周期与输入事件接口。
  `Open` 按窗口宽高锁定移动设备的屏幕方向：宽 ≥ 高只允许两个横屏方向，否则只允许两个竖屏
  方向；桌面忽略该提示。`ResizeForOrientation` 在运行中接收明确的横/竖方向；桌面客户区形状不符时
  用户未手动改过尺寸时交换启动请求的未适配尺寸（启动时被工作区缩小的竖屏窗口转横屏后与横屏启动同大），
  改过后交换当前宽高、保留用户缩放比例；均复用 `FitWindowToDesktop` 的工作区/边框计算等比缩小，
  Wayland 由合成器放置顶层窗口，其他桌面以原客户区中心定位并夹紧到所在显示器工作区。方向形状相同（包括 180° 翻转）、正方形或 automatic
  不变；全屏/最大化不改尺寸，继续等比黑边呈现。桌面在返回前 `SDL_SyncWindow`，后续 State、
  present 和输入映射读取已完成调整的窗口尺寸；设置尺寸、位置和同步失败抛出。
  启动与旋转共用同一边框来源：macOS 的 SDL Cocoa 后端不报告边框，由 AppKit 按 NSWindow 计算标题栏/边框；
  其他后端取 SDL 值，无法提供时（dummy/Wayland）按零计算。首次显示时窗口管理器对框架的调整不算用户缩放。
  Android 上窗口总是
  全屏，并以沉浸式模式隐藏状态栏与导航栏；桌面仍为普通窗口。
  Android 运行中仅修改 `SDL_HINT_ORIENTATIONS` 不会重新锁定方向；`ResizeForOrientation` 设置提示后，
  通过公开的 `SDL_SetWindowResizable` 临时切换并恢复原标志，触发 SDL Android 后端重新调用
  `SDLActivity.setOrientation`。横/竖各允许两个方向；不新增自有 Java/JNI，实际 surface 变化异步到达，
  变化期间继续等比绘制并按当前 State 映射输入。SDL API 报错明确抛出；已在 Android 真机验证跟随旋转。
  桌面窗口首次显示前，按所在显示器可用工作区与真实窗口边框等比缩小过大的客户端并校正位置，
  避免竖屏/高分辨率窗口超出桌面。只改变宿主窗口尺寸，生产者帧与 guest 分辨率不变，
  PresentRgba8/MapDisplayPoint 沿用同一等比适配完成绘制与输入换算；Android 全屏路径不受此策略影响。
- `hal::PointerButton`：把宿主鼠标按钮规范为 primary/middle/secondary/auxiliary 语义；
  未知按钮显式标记为 unknown，不向上层泄漏 SDL 数值。
- `hal::InputEvent` 的键盘事实同时携带物理 scancode、当前键盘布局与 modifier 解析出的
  Unicode key symbol、左右 modifier/caps/num 状态及 repeat；这里不生成 Android keyCode。
  SDL 指针事件使用队列中此前键盘事件的修饰键状态，失焦或生命周期切换时清除。
- `hal::WindowInput::SetRelativePointer`：窗口打开期间切换相对指针（隐藏并约束光标，
  `pointer_motion` 只看 delta）；宿主拒绝时返回 false，失焦期间由宿主临时释放。
- `hal::WindowInput::SetTitle`：只在窗口打开期间更新宿主标题，拒绝内嵌 NUL，SDL
  失败必须明确传播。
- `hal::WindowInput::Show`：显示已打开的隐藏窗口；未打开或宿主显示失败明确抛错。可先配置图标再显示，避免任务栏首次显示默认图标。
- `hal::WindowInput::Hide`：把已打开窗口移出屏幕，供 guest 关闭回调期间使用；不抛错，未打开或宿主无法隐藏时返回 false，`Close` 仍负责释放。
- `hal::WindowInput::ToggleFullscreen`：按当前窗口全屏状态请求切换，结果由窗口事件异步反映。仅桌面支持，移动端、窗口未打开或 SDL 拒绝请求时返回 false。
- `hal::WindowInput::SetIcon`：窗口打开期间以同一图标的一组尺寸（最大在前；直通 RGBA8，≤1024 边长、尺寸与像素数一致）
  设置窗口图标。SDL 以首张为主图、其余为备选：macOS 即进程 Dock 图标（各尺寸为 NSImage 表示）；Windows 另由
  hal/windows `WindowIcons` 按窗口 DPI 的小/大图标度量各取最接近且不小于的尺寸设 ICON_SMALL/ICON_BIG。失败明确传播。
- `hal::SetGameApplicationIdentity`：由实例 ID、图标路径和样式生成宿主任务栏身份。需要预注册时须与桌面条目的标识一致。
- `hal::SetHostApplicationIdentity`：建窗前设置进程任务栏身份，1～128 个 `[A-Za-z0-9._-]`；Windows 为
  AppUserModelID（游戏与启动器分开成组），Linux 在 SDL 视频初始化前设置 SDL_HINT_APP_ID（Wayland app_id / X11 WM_CLASS），macOS/Android 只校验。
- `hal::InputEventType::close_requested`：用户请求关闭窗口（Android 为系统返回键/手势，不再作为按键上报），是否停止由窗口拥有者决定；`quit` 是宿主要求进程结束，不可拒绝。
- `hal::WindowInput::ConfirmClose`：在拥有线程阻塞显示依附窗口的确认框，文案由调用方提供；仅用户选择关闭时返回 true，无法显示时抛错。各平台自绘同一样式：配色、桌面卡片尺寸及从图标取主色在 `close_dialog_style.h`（Android 的配色在 `CloseDialog.java` 重复一份），`game_name`、`icon` 可空。Android 另有 `library_label` 选项（此时以 `library_message` 代替消息，说明两种选择）：经 `GameActivity.showLibrary` 把启动器任务带到前台，游戏继续运行（返回 false，失败时留在游戏）。
- `hal::WindowInput::PumpEvents`：处理宿主窗口消息但不移除规范化输入事件，供长任务
  在主线程维持窗口响应；关闭窗口上调用明确失败。
- `hal::WindowInput::PresentRgba8`：校验完整 RGBA8 帧并缩放提交到当前 SDL 窗口。
  Android 固定使用 SDL Vulkan 渲染器：ANGLE Vulkan display 把当前上下文写进 bionic `TLS_SLOT_OPENGL`，
  与 Mali 原生 GLES 驱动共用该槽，同线程的 SDL GLES2 渲染会全黑；不得改回系统 GLES 渲染器。该渲染器恢复前台时会重建设备，
  收到 `SDL_EVENT_RENDER_DEVICE_RESET/LOST` 后，下一帧之前会丢弃并重建帧纹理。
- `hal::WindowInput::PresentLayers`：由 SDL 渲染器把 `base::LayeredFrame` 混合到画面尺寸的目标纹理，再按 `PresentRgba8` 的方式
  缩放和叠加浮层。每个 producer 一张纹理，像素对象未变时不重传，图层离开画面即释放。软件渲染器遇到 alpha 无意义的图层，以及
  忽略 alpha 又要求淡化的图层，退回 `Flatten` 后走 `PresentRgba8`。
- `hal::WindowInput::SetFrameOverlay`：之后每次呈现在画面上叠加的预乘 RGBA 图，null 移除；`FrameOverlay::area` 用画面像素，
  图本身可更密，同密度时与画面同为锐利缩放。`ShownFrame` 给出某尺寸画面在窗口中的输出像素大小（macOS 按屏幕缩放换算），无窗口时为空。
- `hal::RasterizeHostText`：用关闭确认框的字体把一行 UTF-8 文字转为 8 位覆盖率，供宿主自绘的叠加层使用，language 选择中日韩字形。
  Apple 用系统圆体，其他宿主拉丁字用 `data/fonts` 的 SN Pro，其余文字用系统字体；只在 SDL 线程调用，失败抛错。
- `hal::WindowInput::DisplaySize`：新窗口将打开的显示器（已开窗时为窗口所在显示器）当前模式的像素尺寸，可在建窗前查询；无显示器时为空。
- `hal::WindowState::display_sleep_inhibited`：窗口打开期间宿主是否阻止显示休眠；SDL 取
  `!SDL_ScreenSaverEnabled()`（视频子系统默认禁用屏保），只报告事实，不另行修改宿主策略。
- `hal::FrameRateSampler`：以调用方提供的单调 ticks 和累计成功 present 数按固定窗口计算
  FPS；输入倒退明确失败，未到采样周期不发布新值。
- `hal::FitDisplayRect`：用无浮点整数运算把源画面等比居中适配到目标 surface。
- `hal::MapDisplayPoint`：复用内容矩形把有限窗口坐标映射到 source，返回黑边内外事实并
  将越界坐标夹紧到 guest 尺寸。
- `hal::CreateSdlWindowInput`：SDL3 实现工厂；关闭 SDL 的构建会明确失败。
- `hal::VirtualMemoryReservation`：页对齐的宿主预留、提交、权限和释放接口。
  `ResetToZero(offset,size)` 要求范围为已提交的 RW 私有匿名宿主页，保持宿主地址和可读写访问，
  不经过不可访问的中间状态；返回后读回零。macOS 用 MAP_FIXED 匿名覆盖，Linux/Android 用
  MADV_DONTNEED，Windows 用 memset 保证清零，不承诺释放物理页。参数不合法或 OS 操作失败抛出。
- `hal::ReserveVirtualMemory`：按目标平台选择 VirtualAlloc 或 mmap 后端。
- `hal::HostThread` / `StartHostThread`：真实宿主线程启动、标识与显式 join 边界。
- `hal::DiagnosticTrigger`：封装当前用户命名 event 或 POSIX signal/self-pipe 的阻塞
  wait/stop/signal，并统一诊断文件权限、宿主 PID 与 native thread id；不含 guest 语义。
- `hal::ScopedHostEnvironment`：串行覆盖一组宿主进程环境变量并在嵌套、异常和析构路径恢复
  原值；`HostEnvironmentValue` 提供同锁只读查询。
- `hal::DescribeHostSystem`：宿主系统版本、设备型号、CPU 名称、架构、逻辑核数和内存，只供诊断，不进入 guest、
  不参与行为判断；查不到的文本为空，不含主机名、用户名、序列号和地址。
- `hal::HostPreferredLocale`：SDL 首选 locale 的第一项（含 country 时以 `-` 连接），释放 SDL 分配；
  取不到时返回空串，不读取或修改 guest Locale。Android 改读 Java 外壳发布的环境变量（见 hal/android）。
- `hal::HostExecutableDirectory`：通过平台实现返回当前宿主可执行文件所在的绝对目录，
  供上层定位随程序交付且可重定位的运行时资源。
- `hal::SharedLibraryFileName` / `OpenSharedLibrary` / `ResolveSharedLibrarySymbol`：
  按平台命名规则组装带主版本号的共享库文件名，并在进程生命周期内加载与解析符号；
  加载与解析失败返回 nullptr，句柄不卸载，函数指针到进程退出前保持有效。
- `hal::GraphicsPresenter`：不暴露 SDL/EGL/平台句柄的 drawable 与 present 契约。
- `hal::AudioOutput`：格式、启动停止、帧队列与交错样本提交契约。
- `hal::CreateSdlAudioOutput`：按受检 stream config 打开 SDL3 默认播放设备并暂停，
  Stop 关闭设备并保留流和排队数据，Start 在关闭后重新打开设备。支持显式 dummy
  backend 契约测试，提交前后均以完整 frame 计量队列，不暴露 SDL 类型。
- `hal::FromChars`：locale-free 浮点解析，契约对齐 `std::from_chars` 的 general/hex。
  macOS 15 的 libc++ 未导出浮点 `from_chars` 符号，因此 macOS HAL 走 `strtof_l`/
  `strtod_l`，Windows/Linux 调用 `std::from_chars`。
- `hal::HostFileSystem` / `CreateStandardHostFileSystem`：宿主文件状态、建目录及二进制读写。
- `RgbSurfaceStorage`：拥有型宿主客户端像素存储；macOS 与 iOS 通过 [Darwin](darwin/MODULE.md) 提供 IOSurface 和 Metal 纹理。
  仅向 ANGLE 装配接口提供 opaque host buffer，不承担 EGL/GLES 或 guest 语义。
- video 接口按媒体能力需求在后续里程碑定义。

## 不变量

- 平台差异不泄漏到 runtime/session。
- 时间由统一 Clock 提供；线程接口必须映射真实宿主线程。
- 暂停期间 ticks 不增长；不支持的推进方式必须明确失败。
- SDL video 生命周期由创建它的宿主主线程拥有；输入只保留规范化宿主事实，不翻译 guest
  语义；只泵消息不得消费或改写待轮询事件。
- SDL finger 事件保留完整设备/触点身份与压力，归一化坐标转换到窗口逻辑像素后再交
  input；过滤 SDL 的 touch-to-mouse 和 mouse-to-touch 合成副本。失焦、尺寸/安全区
  变化发布 input_reset；后台/前台通知保持独立，不冒充普通触摸。
- SDL event-watch 只向固定容量的线程安全缓冲区保存后台/前台/终止通知，不执行 guest、
  SDL 调用或等待拥有线程完成任务。PollEvents 在拥有线程交付通知，合并重复后台阶段；
  生命周期切换批次丢弃过期输入，禁止恢复后重放旧手势。通知溢出明确失败，SDL 清队列
  不得丢失通知。这只保证通知采集；移动 OS 回调返回前的暂停/保存握手仍由移动入口负责。
- 帧尺寸与字节数必须精确匹配；只有 renderer 上传、缩放与 present 全部成功才累计
  present。guest 帧经流式纹理上传后由 renderer 缩放合成，不再走 CPU surface blit。缩放取 SDL 的 PIXELART，
  与 GPU 直接呈现同为锐利缩放；渲染器缺少所需着色器函数时由 SDL 退回最近邻。
- RGBA8 guest framebuffer 作为不透明窗口内容复制，alpha 保留为像素事实但不得与预清理的
  黑色宿主 surface 混合；窗口透明合成不属于当前契约。
- FPS 只能基于成功 present 计数，并从统一 Clock 获取时间；不得在窗口后端直接创建另一
  套时间源。
- present 每帧先清理黑边，再只向等比内容矩形缩放；窗口比例不得拉伸 guest 画面。
- 坐标映射与 present 必须共用 `FitDisplayRect`，禁止各自维护舍入规则。
- 音频 stream 只接受正采样率、1..8 声道和已知样本格式；提交必须完整对齐 frame 且不超过
  SDL 长度上限，start/stop 幂等，无设备、backend 冲突与 SDL 错误必须明确传播。
- 虚拟内存写权限必须同时具备读权限；范围必须页对齐且位于自身 reservation 内。
- 进程环境覆盖必须先完整验证名称集合，重复或非法名称不得产生部分修改；覆盖期间持有
  进程级递归锁，恢复按逆序执行。该锁必须首次使用时初始化，使运行时能力探测在跨翻译
  单元静态注册阶段调用 `HostEnvironmentValue` 也不依赖初始化顺序。

## 禁止

- 不包含游戏规则、Title Profile 或 guest API 语义。
- 不依赖 cpu/memory/runtime/gles/audio/input/session/frontend。

## 测试

后端契约测试放在 `tests/hal/`。

host_environment.h 的 FillSecureRandom(span<byte>) 提供 OS CSPRNG。
macOS 使用 arc4random_buf；Linux getrandom 处理 EINTR/短读；Windows BCryptGenRandom。
失败抛出，不使用 PRNG fallback；该边界不执行 Cipher 算法。

Darwin packed storage：仅从 gles 已验证的 native Metal device 创建 B5G6R5 或独立
Depth32Float_Stencil8 纹理；逻辑格式/导入/位数探测归 gles，
HAL 持有/释放原生对象，向上层只提供 opaque buffer。不是 guest 指针；不执行 GLES、
配置选择或呈现。其他宿主返回不可用，由原生 EGL 路径或明确失败处理。

## 宿主 GPU 选择与诊断

`EnumerateHostGpuAdapters/SelectHostGpuAdapter` 在 Windows 依据 DXGI 的高性能、省电或系统默认顺序
返回硬件适配器，排除软件设备；LUID 只用于本次会话，不持久化，不更改系统图形设置。
其他平台保持既有选卡行为，不产生 DXGI 身份。`DescribeHostD3d11Device` 从借用的宿主设备查询
实际适配器与驱动。Windows 的 HostVulkanAdapterId 按 LUID 匹配设备及驱动 UUID，找不到时返回空；
DescribeHostVulkanDevice 从 ANGLE 借用的物理设备反查适配器。公共类型不包含平台 SDK 类型，不接受 guest 句柄。
`WindowInput::RendererName/RendererAdapter` 独立报告 SDL 渲染器及可查询的实际设备；
未知设备保持未提供状态，不把游戏所选 GPU 冒充 SDL 的设备。

## 原生窗口生产者交接

`PresentationPlatform/PresentationWindow/ServicePresentationWindow` 显式提供宿主呈现事实。
真实 Android、macOS Cocoa 或 iOS UIKit、Windows、Linux X11 和 Wayland 的已显示 SDL 窗口分别发布 window/layer/hwnd/x11/wayland 目标类型。
dummy/offscreen、隐藏窗口与其他平台不启用。SDL owner 响应 `NativeWindow::Request`，销毁帧纹理与 renderer 后，
发布宿主句柄和 surface 代际；句柄不进入 guest。回到 CPU 的首帧准备好后，GL owner
退役 attachment 并 `ReturnToCpu`，SDL owner 重建 renderer、确认 `Reclaimed` 后才上传。
`CpuPresentationReady` 阻止在零尺寸、后台或尚未重建 renderer 时虚增呈现计数。

Linux X11 从 SDL 借用 Display，释放 renderer 后再取 XID。Wayland 在创建 SDL 窗口时请求高像素密度与
由 SDL 管理的 `wl_egl_window`，会话借用对应的 `wl_display`。SDL 负责调整缓冲区尺寸和缩放，
交接使用实际像素宽高，输入仍用逻辑坐标。像素尺寸或句柄改变、隐藏和最小化均使旧目标失效。
SDL owner 不等待 GL 线程，确认旧 attachment 已归还且窗口重新可见、像素尺寸有效才发布新代际。
原生连接与窗口句柄的生命周期归 SDL，呈现方不得关闭连接或销毁窗口。

Android Java 外壳在调用 SDL 的 surface changed/destroyed 回调前调用失效屏障：禁止发布
和新 attachment，由屏障线程执行 `Attach` 登记的退役回调（与在途 Present 互斥），销毁旧 EGL
window surface 并 Detach，然后才进入 SDL 回调。GL 线程停在 guest 等待中也能立即退役，
因此普通阻塞不释放 attachment，避免游戏每帧短睡眠时重建 surface。屏障不持有 SDL 的 Android Activity mutex，不等待 SDL owner 或 guest 生命周期。
created/changed 完成后才重新允许匹配新代际的句柄发布；旧指针即使地址复用也不能重新认证。
线程维护回调仅做宿主资源退役，不执行 guest；pacer/VM 等待按原条件继续，不能借维护放行
swap 或推进 Clock。各平台只在目标已失效时退役。

macOS 与 iOS 通过非阻塞 `BeginInvalidation/Detached` 退役发布代际；UI owner 在 attachment
归还后才能移除原生 layer。`QueueOwnerWork/ServiceOwnerWork` 在不持 publication 锁时
执行宿主准备任务，不调用 guest；原生句柄和准备任务均不向 guest 暴露。macOS ANGLE 的适配以实际 backing 像素尺寸
计算，CPU renderer 保留 SDL 原有的像素密度策略。

Windows 同样使用非阻塞失效；目标同时冻结 HWND 客户区的像素宽高。UI owner 不执行 EGL、
不等待 GL owner；尺寸、DPI 或可见性变化时先禁止新 attachment，旧 surface 退役后再发布。
UI 准备失败经 `FailPreparation` 锁存，停止发布；GL owner 在未能呈现时通过
`RethrowPreparationFailure` 取出原因并触发 CPU 回退，SDL owner 在 `Reclaimed` 时清除错误。
主动隐藏建窗的手动步进仍可通过 CPU 发布截图，最小化或零尺寸窗口暂停呈现。
关闭有在途 attachment 时延迟销毁窗口及其 SDL/图标资源，直到 GL owner 归还；细节见 windows MODULE。
`RecordPresent/HostPresents` 记录固定像素目标最近有界数量的实际宿主 swap 完成点和耗时，
时间由统一 Clock 提供，不能作为 guest 时钟或节拍来源。
