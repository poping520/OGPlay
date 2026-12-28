# 模块：hal/linux

## 职责

实现 Linux 宿主专属 HAL 适配，仅处理 OS 资源与跨平台 HAL 类型之间的转换。
Android 复用本目录的公共 POSIX 实现，修改时须同时兼容 Bionic（minSdk 29）。
`host_paths.cpp`、`host_resolver.cpp` 和桌面启动器的入口及 WebView 文件仅供 Linux 使用。

## 依赖与边界

- 文件克隆用 FICLONE ioctl，文件系统不支持或策略拒绝该 ioctl（EACCES/EPERM，如 Android SELinux）时删除新建目标并返回不支持。
- 宿主只读文件使用 O_CLOEXEC/O_NOFOLLOW fd 与 pread；身份来自 fstat dev/inode，
  EINTR 重试、取消及错误传播，不使用共享文件偏移。

- 可依赖公开 HAL 接口、SDL3 及 Linux/POSIX 宿主 API。
- 不得被除 HAL 装配点之外的上层模块直接包含。
- 回调上层必须经过显式 HAL 接口，不包含 guest、游戏或 Android 语义。
- `HostExecutableDirectory` 通过 `/proc/self/exe` 解析；宿主环境覆盖使用 POSIX
  `setenv`/`unsetenv` 并遵守公共 HAL 的作用域恢复契约。
- 共享库加载使用 `dlopen`/`dlsym`(RTLD_NOW|RTLD_LOCAL),命名规则为
  `lib<name>.so.<major>`。
- 诊断触发使用 `SIGUSR1` 写 nonblocking self-pipe；signal handler 只执行 async-signal-safe
  `write`，输出文件权限替换为 owner read/write。

- `SetHostApplicationIdentity` 在 SDL 视频初始化前设置 SDL_HINT_APP_ID，提供 Wayland app_id 与 X11 WM_CLASS；Android 仍只校验，身份由 Java 外壳决定。
  X11/XWayland 在首次显示前将 WM_CLASS 的实例名与类名都设为应用标识，避免 GNOME 按可执行文件名把游戏并入启动器。原生 Wayland 的窗口图标依赖合成器支持 xdg_toplevel_icon_v1。
- 游戏关闭确认使用依附游戏窗口的透明 SDL popup（X11 override-redirect / Wayland xdg_popup），不创建独立任务栏条目。
  Cairo/Pango 按 `../close_dialog_style.h` 绘制遮罩与卡片，不读回游戏画面；拉丁字体用 `data/fonts` 的 SN Pro，经 fontconfig 加入本进程，
  缺失时为系统无衬线体。模态期间暂停相对鼠标模式；
  默认选中取消，Tab 或左右键切换，回车或空格选择，Esc 或再次请求关闭取消，忽略键盘自动重复。
- `host_text.cpp`：Pango/Cairo 实现的 `RasterizeHostText`，不需要显示连接；`typesetter.h` 与关闭确认框共用。未装中日韩字体时由 Pango 画缺字框。
- `host_resolver.cpp`：glibc 的 `ResolveCancellable` 使用 getaddrinfo_a(GAI_NOWAIT)，以 10 ms 间隔检查完成和取消；gai_cancel 无法中止已执行的 NSS 查询时，完成通知持有请求并最终释放，不阻塞取消方。Bionic 无 getaddrinfo_a，由 `hal/android` 保持同步路径。
- `host_trust.cpp`：Linux 与 Android 的 `VerifyServerChainWithHostRoots`，OpenSSL 按下条载入的系统信任根校验。
- Linux 系统信任优先读取 SSL_CERT_FILE 与 SSL_CERT_DIR（冒号分隔目录），再依次尝试 Debian、RHEL、通用 cert.pem、Fedora ca-trust、openSUSE 的证书包；成功加载总包后不再扫描两个系统 CA 目录。Android cacerts 与系统路径顺序不变。首次加载以 hal.tls.roots 记录根数量与来源。
- 构建目录的共享库部署由 cmake/RuntimePackaging.cmake 负责，见 [Linux 构建](../../../docs/playbook/BUILD-LINUX.md)，不属于 HAL OS 接口。

## 桌面启动器

- 游戏进程和启动器共用 `game_identity.h`，以图标绝对路径摘要和样式生成同一 WM_CLASS / app_id。
  `game_icons.cpp` 将合成图标放在库的 `cache/running-icons`，在 XDG 应用目录注册同名隐藏条目，无启动命令。
  仅更新或清理带 OGPlay 运行标记的桌面条目。GNOME 缓存有延迟，首次导入后立即启动可能暂时显示默认图标。
- `desktop_entry.cpp` 用 GtkApplication 在会话总线上按登录会话注册。再次启动恢复原窗口，
  `--run-game`、帮助、版本和冒烟不参与单例。只有主窗口关联 GtkApplication。
- GUI 必需 Ayatana AppIndicator 3。GTK 主线程异步监听会话总线上的 StatusNotifierWatcher。
  桌面有托盘宿主且图标注册成功后，关闭主窗口只隐藏，继续轮询游戏进程；菜单可恢复或退出。
  宿主或连接消失时恢复隐藏窗口，未连接时关闭即退出。恢复不重新导航，冒烟不注册托盘。
- 启动器在加载桌面模块前先加载系统 `libEGL.so.1`，供 WebKitGTK 的 GStreamer 使用。
  游戏子进程不预加载系统 EGL，由 `libogplay.so` 依赖的 ANGLE 提供 EGL。
- `webview_backend.cpp` 编译固定版本的 webview，构建目录副本从宿主 GtkWindow 取得 WebKitWebContext。
  主窗口和辅助窗口共用库根下的 `WebKitGTK/{data,cache}`，不改进程的 XDG 环境。
- `webview_host.cpp` 在 GTK 主线程处理导航、RPC、100 ms 轮询、异步原生选择器及截图。
  GTK 窗口默认图标与托盘共用随包品牌图标，桌面入口使用稳定的 ogplay 标识。
  主窗口只接受指定本地入口。辅助窗口只接受指定回环地址，按用途和实例复用，不绑定启动器 RPC。
  退出时先停止接收 RPC，再派发已排队的回复，先销毁 WebView 再释放其借用的窗口。

## 测试

契约测试放在 `tests/hal/`；需要显示服务的测试必须提供 headless 跳过条件。

`HostUserDataDirectory()` 返回本平台的用户数据根（Windows `%APPDATA%\OGPlay`、
macOS `~/Library/Application Support/OGPlay`、Linux `$XDG_DATA_HOME/OGPlay` 或
`~/.local/share/OGPlay`）；宿主环境未声明时返回空，由调用方明确报错而不是猜测。

FillSecureRandom 循环调用 getrandom，处理 EINTR/短读，其余失败抛出。

`HostExecutablePath` 返回宿主完整可执行路径，`HostExecutableDirectory` 由其父目录派生；共享库不作为宿主路径锚点。

## guest WebView

`WebContent` 与启动器窗口分离。主线程在 PumpWebContentEvents 和 WaitHostEvents 中泵送 GLib，
初始化 WebKit context 时通过 SDL 临时解绑并恢复当前 GL 上下文，避免 Wayland 窗口停在旧帧。
通过 GTK3 离屏窗口的重绘通知取帧，交付非预乘 ARGB。WebKitGTK 4.1 的 context 按存储实例共享，
持久数据与缓存位于对应沙盒的 WebKitGTK 目录，临时实例使用 ephemeral 数据管理器。
代理设置覆盖 HTTP、HTTPS、WS、WSS。仅代理地址、端口和 realm 均匹配时提供非持久凭据。

隐藏页面访问保留地址，须同时确认代理已认证请求和页面收到 200。失败按 50、100、200、400、800 ms
在主循环重试，耗尽后重建隐藏页面再试一轮。初次失败不创建引擎，恢复期间延后导航。
每次 CONNECT 都为共享代理的存活 context 按主机登记本代理叶证书，IPv6 去方括号。
等各 context 的 Cookie 接受策略查询完成后才确认准备成功，不缓存主机。上游信任决策仍由代理与 guest 处理。
