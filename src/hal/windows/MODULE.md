# 模块：hal/windows

## 职责

实现 Windows 宿主专属 HAL 适配，仅处理 OS 资源与跨平台 HAL 类型之间的转换。

## 依赖与边界

- 文件克隆暂未实现（ReFS 块克隆未接入），TryCloneFile 恒返回不支持。
- `native_socket.cpp`：Winsock socket 原语、WSA 错误码到 Linux errno 的换算与 WSAEventSelect 等待器；
  WSAStartup 在进程内首次联网调用时执行一次，失败时开 socket 与解析返回 ENETDOWN/未找到。可取消解析沿用同步默认实现。
- `host_trust.cpp`：CertGetCertificateChain + CERT_CHAIN_POLICY_SSL 校验服务端链。
- 宿主只读文件使用可共享删除/替换的原生 HANDLE；每次读取独立 OVERLAPPED/event，
  完成前保持缓冲与操作状态存活。文件 identity 来自卷编号与 file index。
- 同目录临时文件提交使用 ReplaceFileW，保留共享删除的存活读取/映射；新目标用不覆盖的
  MoveFileExW(WRITE_THROUGH) 创建，目标竞争和瞬时共享冲突按 HAL 契约有界重试。
  不使用 MoveFileEx(REPLACE_EXISTING) 覆盖仍打开的目标，不通过删除目标兜底。

- 可依赖公开 HAL 接口、SDL3 及 Windows SDK。
- 不得被除 HAL 装配点之外的上层模块直接包含。
- 回调上层必须经过显式 HAL 接口，不包含 guest、游戏或 Android 语义。
- `WebViewHost` 与 ogplay_webview 编入仅桌面链接的 ogplay_desktop_webview，不属于 ogplay_hal；
  可消费 app 日志/JSON 外观。封装固定 webview/WebView2、同一本地页面导航限制、禁止新窗口、100ms 宿主
  事件计时器与 PNG 冒烟截图。绑定只转交字符串请求，方法语义由上层提供；不启动 HTTP 服务。
  文件/目录选择使用独立 STA 线程的 IFileOpenDialog，父窗口关联当前宿主；取消返回空，
  HRESULT 失败传播，避免在 WebView 消息回调中运行模态消息循环。
  `Minimize` 只最小化当前宿主窗口，不改变子进程生命周期。
  主窗口与辅助窗口从当前 EXE 的 `OGPLAY_ICON` 资源设置大小图标；资源缺失明确失败，共享图标随模块存活。
- SDL 游戏窗口图标（`window_icon.cpp`）：`WindowIcons` 以 `GetDpiForWindow` 与 `GetSystemMetricsForDpi`
  取 SM_CXSMICON/SM_CXICON，从给定尺寸中选最接近且不小于者，以 32 位 BGRA DIB + 全零掩码 `CreateIconIndirect`
  生成 HICON 并 WM_SETICON；持有到下次设置或窗口销毁后释放。窗口跨显示器改变 DPI 时不重选尺寸（系统缩放）。
- 窗口外观（`window_chrome.h`）：启动器、辅助窗口和 SDL 游戏窗口经 DWM 使用启动器配色的深色标题栏；
  配色需 Windows 11、深色模式需 Windows 10 1809，更旧系统保持系统默认，失败不影响建窗。
- 游戏关闭确认（`close_dialog.cpp`）：在拥有线程运行模态框，按 `../close_dialog_style.h` 自绘（Direct2D 软件绘制 + DirectWrite，
  拉丁字体用 `data/fonts` 的 SN Pro，不可用时为 Segoe UI，按文案 language 选字体回退区域）。卡片是逐像素透明的分层窗口，禁用游戏窗口并以另一分层窗口压暗；
  默认焦点在取消，方向键/Tab 切换，回车/空格确认焦点按钮，Esc 与 Alt+F4 取消，游玩时按住的按键（重复消息）不作答。
  无 HWND 或无法创建/重绘时抛错，由调用方按 `ConfirmClose` 契约处理。
- `host_text.cpp`：DirectWrite + Direct2D 软件绘制的 `RasterizeHostText`；`launcher_font.h` 的字体加载与关闭确认框共用。
- `SetHostApplicationIdentity`：`SetCurrentProcessExplicitAppUserModelID`，游戏进程与启动器分属不同任务栏组。
  未设置 RelaunchCommand 等窗口属性，固定到任务栏的游戏按钮行为未定义（未验）。
  Dashboard 按实例使用独立 WebView，仅允许指定 loopback 端口 `/dash/`、禁止新窗口，
  不绑定启动器 RPC；主窗口销毁会回收全部 Dashboard，创建/销毁期间防止计时器重入。
  主窗口带通知区域图标：关闭按钮只隐藏主窗口（进程常驻），单击图标或菜单“显示”恢复，菜单“退出”销毁主窗口结束运行；
  Explorer 重启后重新添加；图标不可用（无 shell/资源）时关闭按钮仍结束启动器。
  上游实现单独编译。启动器与游戏内 WebView 共用主仓库直接收录的 `third_party/webview2-windows/`
  原生 SDK 子集，配置时离线校验清单，关闭 GUI 仍须提供该 SDK。
  构建目录中的上游头文件补丁增加显式数据目录参数，子模块保持原样。主窗口、Dashboard 和按键编辑窗口
  共用调用方提供的绝对 `user_data_directory`，不修改环境变量；目录不可用时初始化失败，不回退到其他位置。
  WebView 初始化失败时显示安装指引，用户确认后打开微软官方下载页；不自动下载或安装 Runtime。
- `desktop_entry` / `cli_entry` 是 EXE 专用的系统启动适配，不链接入 HAL/DLL；仅将宽字符
  参数转为 UTF-8 后交给所属 EXE 的 C++ OgplayMain，不依赖应用接口，不链接 SDL 或内核。
  desktop_entry 以会话级 named mutex 保持启动器单例，通过主窗口属性和注册消息请求已有窗口恢复；游戏模式及帮助/版本查询直接分派。
- `HostExecutablePath` 返回宿主 EXE 的完整绝对路径，供 GUI 启动自身子进程；目录查询由它派生。
- `HostExecutableDirectory` 与宿主环境覆盖使用 Win32 模块路径及进程环境 API，
  不把 Windows SDK 类型泄漏到公共 HAL。
- `HostSupportsPortableMode()` 返回 true，允许前端判定是否启用便携数据根。
- 共享库加载使用 `LoadLibraryW`/`GetProcAddress`，命名规则为 `<name>-<major>.dll`。
- 诊断触发使用当前会话 `Local\\` named event；event 与输出文件使用仅当前用户的保护
  DACL，Windows handle 不泄漏到公共 HAL。

## guest 离屏网页

`web_content.cpp` 属于 ogplay_hal，core、CLI 与 `--run-game` 均静态链接 WebView2 Loader，
不依赖启动器的 WebViewHost 或额外的 WebView2Loader.dll。使用系统 Evergreen Runtime，
最低 Runtime 110.0.1661.34（SDK 固定 1.0.1661.34），WGC 路径要求 Windows 10 2004+
（[关闭捕获光标所需 API](https://learn.microsoft.com/en-us/uwp/api/windows.graphics.capture.graphicscapturesession.iscursorcaptureenabled)）。
Runtime、交互式桌面会话、环境、controller 或捕获初始化不可用时返回空，记录 NoWebEngine 选择。

承载采用 CompositionController + Windows.UI.Composition ContainerVisual；visual 挂在从不显示的
WS_EX_TOOLWINDOW/WS_EX_NOACTIVATE 承载窗，设置 WS_DISABLED 避免按下时抢走 SDL 焦点，
既不叠在 SDL 上，也不生成任务栏/Alt-Tab 项。
GraphicsCaptureItem.CreateFromVisual + free-threaded frame pool 经 D3D11 staging 读回，
由独立的 WebContentCapture 接口封装；未依赖未公开纹理接口。WGC BGRA 是预乘 alpha，转为顶部起始、
非预乘 ARGB32 后交给 Canvas。透明背景可保留，区别于 macOS snapshot 的不透明降级。
只在 guest View 可见且游戏窗口未隐藏/最小化时读回。WGC 到帧即更新最新像素，合并未取走的帧和通知，
不依赖页面脚本或输入。隐藏期间只保留最新 GPU 副本，恢复可见时补交；静止时不轮询。
SDL 窗口状态事件只排队，STA 上更新可见性；没有 SDL 窗口的测试夹具仍可离屏捕获。
尺寸不符或取帧失败时，若未被有效帧、尺寸变化或关闭取代，在 STA 上重建一次捕获会话。

CompositionController 通过 `SendPointerInput` 接收 PT_TOUCH，坐标为视图局部物理像素。
每次按下前只平移隐藏承载窗，使按下点映射到当前系统光标，避免 WebView2 将光标移到视图局部坐标，
从而让 SDL 把按住误判为拖动。此定位不改变捕获范围与触摸坐标。
触点按按下顺序和稳定 id 更新，采样时间相对首次按下。取消、暂停、隐藏、关闭或新手势开始时，
通过将 controller 设为不可见释放残留触点，可见的 View 随即恢复。关闭默认菜单、边缘导航和内建双指缩放。
环境启用 `--touch-events=enabled`，让没有触摸屏的机器也暴露页面触摸属性。

原型在本机 Runtime 158.0.4370.45、96 DPI 下，1280×720 动画约 60 fps，前台 staging 读回约 1.9 ms，
遮挡/最小化原型约 4.1–6.0 ms；游戏窗口全屏时约 60 fps、1.9–5.8 ms。
1920×1080 全屏原型约 57–60 fps、3.2–8.3 ms。首个统计区间含预热帧，不用它声称超过 60 fps。
这些是合成页上限，不承诺真实游戏/更高分辨率 60 fps；CPU 像素转换、guest Bitmap 与 Canvas 仍有复制。
CapturePreview 对照在 640×360 约 11.5 fps，故未选为当前实现；捕获层可单独替换。
原始数据与源码位于 `.local/webview-host-windows/`，跨显示器/真实高 DPI 显示器仍需专项验收。

创建、命令与 COM 释放只在宿主主线程 STA 上运行，guest 线程只提交值型任务；
SDL 主线程派发与 PumpWebContentEvents/AwaitIdle 承接任务及消息泵。即使已在 STA 也不在引擎回调内重入清理，
取消后的 CookieManager/创建回调可迟到，但只完成宿主 promise，不引用 guest 对象。
创建有 10 秒 Clock 截止；回复/资源/JavaBridge 独立于普通 Script 排序，不进入 guest VM。
同步 JavaBridge 沿用 prompt + deferral，ROM IO、View 与 JavaBridge 线程语义不变。

`WaitHostEvents`（`host_events.cpp`）仅在同一 IsUiThread 判定且有存活 WebContent 时，于空闲等待中
排空 UI 任务并经 PeekMessageW/TranslateMessage/DispatchMessageW 分发消息；不调用 SDL PollEvents 或 guest。
每轮用统一 Clock 重算剩余时间，最多等待 4 ms，距期限不足 1.5 ms 后以 SleepPreciseNs 补足。
线程内复用高精度 waitable timer，以负的 100 ns 相对到期值设置；MsgWaitForMultipleObjectsEx 同时等 timer、
auto-reset 入队 event 和 QS_ALLINPUT（MWMO_INPUTAVAILABLE），不用毫秒超时控制切片精度。
SDL_RunOnMainThread 仅在 SDL 自己等待且设置 wakeup_window 时 PostMessage，故 Main 入队另行 SetEvent；
Main 在 UI 线程也始终延迟执行，等待只由回调外的主循环空闲点调用。无 WebContent、非 UI 线程、短等待或
高精度 timer/唤醒 event 不可用时直接精确 sleep；计时设置/等待失败也退回 sleep。不影响原有 PumpWebContentEvents 的清理泵。
显式 pump_short_wait 的短等待也排空 UI 任务并在剩余预算内分发已就绪消息，扣除耗时后精确 sleep；不使用清理泵的 500 ms 等待。

每个 guest 进程的 store 与认证代理一起存活到 VM teardown；环境参数不可变，不能在 CookieManager
先创建环境之后更换代理。普通 profile 在可信沙盒根的 `.ogplay-webview2/`（不映射到 guest 路径），
不使用用户浏览器或启动器的数据。private profile 使用 InPrivate；临时沙盒在 OS 临时目录建立专用环境，
最后一个 store 退役后等待 BrowserProcessExited 再删除。正常退出泵清理，崩溃/强杀后残余目录不保证即时删除。
CookieManager 使用同一 profile 的公开 Cookie API 双向同步；clearStorage 清 DOM storage。
Cookie 接受开关、第三方/file Cookie 完整语义、WebStorage origin/用量/配额、认证/表单凭据持久化仍不承诺。

`ogfile`/`ogcontent` 通过公开 custom scheme registration 与 WebResourceRequested deferral 请求上层字节，
绝不交给宿主文件系统。file 的内部 origin 为 `ogfile://guest`，回调还原 `ogfile:///…`；
content 保留 authority。本地相对资源、XHR、localStorage 和内联 baseURL 均走此机制；内置 file 请求阻断。
HTTP(S)/ws/wss 统一经 runtime/webview 的认证代理，再走 runtime/net；离线主框架报 -2，子资源阻断。
BasicAuthenticationRequested 处理 407；仅代理 URI获随机凭据，上游认证继续交 guest。
ServerCertificateErrorDetected 只在 DER 与代理内存叶证书完全一致时 AlwaysAllow，不安装 CA 或修改证书存储；
上游根/主机名校验及 SSL proceed/cancel 仍由 OpenSSL 与 runtime/webview 执行。

浏览器参数（公开 AdditionalBrowserArguments；不设置 DIRECT fallback）：

| 参数 | 用途与依据 |
| --- | --- |
| `--proxy-server=http://127.0.0.1:<port>` | 统一 HTTP(S)/ws/wss 出口；未配置代理时用拒绝连接的端点。依据 [Chromium proxy](https://chromium.googlesource.com/chromium/src/+/main/net/docs/proxy.md) |
| `--proxy-bypass-list=<-loopback>` | 取消 localhost/回环隐式绕过；同一公开 proxy 文档 |
| `--disable-quic` | 禁用 QUIC/UDP 出口；[Chromium network switches](https://source.chromium.org/chromium/chromium/src/+/main:net/base/net_switches.cc) |
| `--dns-prefetch-disable` | 禁用 DNS 预取，实际解析由代理上游负责；同一 switches 源码 |
| `--force-webrtc-ip-handling-policy=disable_non_proxied_udp`、`--webrtc-ip-handling-policy=disable_non_proxied_udp` | 同时传递旧版与当前引擎开关以禁止 WebRTC 非代理 UDP；[旧 content switch](https://chromium.googlesource.com/chromium/src/+/e7826db76aa66d4727cb28afa9e3a722901ca5fc/content/public/common/content_switches.cc)、[Chrome switch](https://chromium.googlesource.com/chromium/src.git/+/ca99885e1b71766c251e04cad68de31921f4e07e/chrome/common/chrome_switches.cc)。本机 Runtime 158 的隔离 STUN 回归证明仅旧开关仍会出 UDP，两者并用时不出 UDP；Evergreen 更新后需复核 |
| `--disable-background-networking` | 关闭浏览器后台服务联网；[Chromium content switches](https://source.chromium.org/chromium/chromium/src/+/main:content/public/common/content_switches.cc) |
| `--no-first-run` | 禁用首次运行流程；[Chrome switches](https://source.chromium.org/chromium/chromium/src/+/main:chrome/common/chrome_switches.cc) |

公开 DevTools 协议用于引擎历史查询/定位、缓存清理及隐藏承载窗的焦点模拟（Page/Network/Emulation），
不使用未公开 WebView2 API。NavigationStarting 无公开异步 deferral，HTTP(S)/自定义 scheme 的页面导航
先在 WebResourceRequested 识别方法：POST 按 API19 不调用 shouldOverrideUrlLoading，原样保留方法与请求体；
GET 在资源 deferral 内等待 guest 决策，拒绝时不写上游，放行后取消原请求再走 beforeunload/GET 重放。
资源 deferral 阻塞期间不能执行卸载探针；表单 POST 在提交前以同步 prompt shim 处理 beforeunload。
非资源 scheme 经取消后放行重放。
应用 Load 的 POST 同样保留请求体；重定向/认证重试的完整时序矩阵未验收。
SessionState 使用带版本标识的 Windows 状态，RestoreSession 当前重新加载选中 URL并降级记账，
不恢复完整多项历史或表单现场；不能读取 macOS interactionState。
beforeunload 使用页面 shim 保证 API19 的无用户手势路径，避免现代 Chromium 原生弹框的 gesture 限制；
native beforeunload 事件不重复运行已捕获的监听器。主框架 video 采用同形伪全屏 shim；元素/子框架全屏降级。
暂停经既有页面 shim；原生媒体/全部 CSS/按键、跨框架行为仍需完整矩阵验证，WebArchive 明确返回失败并记账。

## GPU 适配器

`gpu_adapter.cpp` 使用 `IDXGIFactory6::EnumAdapterByGpuPreference` 的高性能、省电或默认排序，
过滤 DXGI 软件和远程设备，再经 D3DKMT 排除无渲染能力、软件、间接显示和半虚拟化设备。
打开适配器或查询类型失败时保留 DXGI 候选，仅在已确认硬件之后按原顺序参与自动选择，游戏启动时记录警告。
从硬件注册表键提取 PnP 实例路径作为跨重启标识（去除 ControlSet 前缀和设备参数后缀），无稳定标识时仅参与自动选择。
不按厂商、设备名称、显存或固定序号推测性能。
无硬件适配器或 DXGI 查询失败明确报错；要求 Windows 10 1803+ 的 DXGI 1.6（既有 WebView
窗口路径要求更高版本）。实际 D3D11 设备经 `IDXGIDevice::GetAdapter` 查询 LUID、名称及厂商/设备 ID；
驱动版本查询不可用时为空，不生成猜测值。不修改系统设置或第三方实现。
Vulkan 使用 SDL 所附 Khronos 头和 ANGLE 随包的 Vulkan loader。临时 Vulkan 1.1 实例仅枚举物理设备，
按有效的 deviceLUID 匹配 DXGI，交付设备与驱动 UUID。实际设备以 ANGLE 提供的 instance、physical device
及函数查询入口为准，按返回的有效 LUID 反查 DXGI 硬件身份。

## 游戏呈现 HWND

子 HWND 在 ANGLE 首次 swap 前没有内容。SDL owner 因此先读回当前画面，用 GDI 画到新建的子 HWND 上，
再销毁 SDL renderer，最后才发布；DWM 显示这份 GDI 像素直到首次 swap 替换，交接期间不出现空画面。
只在每次交接时读回一次；没有 CPU 帧或读回失败时不画，交接照常进行。
SDL owner 在发布 HWND 前销毁帧纹理及 renderer。D3D11 路径临时持有 renderer 的真实交换链和
device，销毁后 ClearState/Flush 并释放临时引用，最后一次交换链 Release 必须为零；失败明确报错，
不发布仍被 SDL 占用的目标。ANGLE 使用全客户区宿主子 HWND：SDL 的 flip 交换链实际呈现后，
父 HWND 的 bitblt 输出可能继续显示旧 flip 内容，不能仅凭成功 swap 判定交接完成。
子窗口每代新建，只承载 ANGLE D3D11 或 Vulkan 的窗口交换链；命中测试穿透给父窗口，不获取焦点或改变 SDL 输入。
回 CPU 时须先收到 ANGLE surface 的 Detach、销毁子 HWND，再重建父窗口的 SDL renderer。

`GameWindowTarget` 仅在 HWND 所在线程维护，读取 GetClientRect、GetDpiForWindow 和可见/最小化状态；
尺寸、DPI 或可见性变化使用 BeginInvalidation/Detached，冻结每代像素尺寸后才重新发布。
等待 Detach 期间即使恢复原尺寸也必须完成退役。交接和模态 timer 内的准备错误通过
NativeWindow 交给 GL owner，按 CPU 首帧交接顺序恢复 SDL；异常不得穿过 Win32 回调边界。
16 ms 窗口 timer 使拖动缩放和关闭确认的模态消息循环仍能维护代际；已排队的退役 timer 消息
须核验窗口当前 owner 身份，不能触碰已释放目标。UI 不调用 EGL、不阻塞等待 GL；
固定尺寸 surface 的创建、swap 与销毁全部属于 GL owner。子 HWND 每代尺寸不变，父窗口尺寸/DPI
变化先退役 surface，再销毁旧子窗口并新建。普通 guest 等待保留有效代际，安全点处理失效。
关闭时若仍有 attachment，保活 HWND、SDL 子系统及图标，timer 在 Detach 后执行最终销毁。

## 测试

契约测试放在 `tests/hal/`；需要窗口的测试必须提供 headless 跳过条件。

`HostUserDataDirectory()` 返回本平台的用户数据根（Windows `%APPDATA%\OGPlay`、
macOS `~/Library/Application Support/OGPlay`、Linux `$XDG_DATA_HOME/OGPlay` 或
`~/.local/share/OGPlay`）；宿主环境未声明时返回空，由调用方明确报错而不是猜测。

FillSecureRandom 分块调用 BCryptGenRandom 的 SYSTEM_PREFERRED_RNG，链接
bcrypt，失败抛出；Windows Release 代理/等待器定向构建与运行已验证。
