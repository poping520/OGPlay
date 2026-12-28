# 模块：hal/darwin

macOS 与 iOS 共享的 Darwin 宿主实现，只依赖公共 HAL 类型、SDL 和 Apple 系统框架。
虚拟内存按宿主页粒度预留和改权。平台专用窗口与呈现留在各自目录。

- 文件克隆用 clonefile(CLONE_NOFOLLOW)，ENOTSUP/EXDEV 视为不支持。
- socket 原语与等待器复用 `hal/posix`；`host_resolver.cpp` 用公开 CFHost 在调用线程 run loop 上做可取消解析；
  `host_trust.cpp` 用 SecTrust 校验服务端链，异步求值依赖 blocks（该文件以 `-fblocks` 编译）。
- 宿主只读文件使用 O_CLOEXEC/O_NOFOLLOW fd 与 pread；身份来自 fstat dev/inode，
  EINTR 重试、取消及错误传播，不使用共享文件偏移。
- RGB888 使用有界尺寸的 BGRA IOSurface，由 ANGLE 按 GL_RGB 导入。RGB565 和深度模板存储
  在 gles 提供的 Metal 设备上创建 B5G6R5 和 Depth32Float_Stencil8 纹理。
  新建的 B5G6R5 纹理在交给 ANGLE 导入前完成一次全幅清黑，失败则不交付。
  HAL 管理存储生命周期，配置是否可用由 gles 实际导入、绘制与读回探测决定。

- `rounded_font.h` 是关闭确认框与 `host_text.mm`（CoreText 实现的 `RasterizeHostText`）共用的系统圆体，按语言指定中日韩回退字体。
- `HostUserDataDirectory` 在 iOS 使用应用容器内的 `Documents/OGPlay`，macOS 使用 `~/Library/Application Support/OGPlay`。
- `HostExecutableDirectory` 通过 dyld 查询并规范化；宿主环境覆盖使用 POSIX
  `setenv`/`unsetenv` 并遵守公共 HAL 的作用域恢复契约。
- 共享库加载使用 `dlopen`/`dlsym`(RTLD_NOW|RTLD_LOCAL),命名规则为
  `lib<name>.<major>.dylib`。
- 浮点 `FromChars` 使用 `strtof_l`/`strtod_l` 与 C locale，对齐 `std::from_chars`
  的 general/hex 契约。
- 诊断触发使用 `SIGUSR1` 写 nonblocking self-pipe；signal handler 只执行 async-signal-safe
  `write`，输出文件权限替换为 owner read/write。
- `WaitHostEvents`（`host_events.mm`）仅在有存活 WebContent 且宿主主线程空闲时运行默认模式 CFRunLoop，
  单次最多等待 4 ms，每处理一个 source 或超时后重算剩余时间，余下约 1 ms 经 SleepPreciseNs 完成；无 WebContent 或非主线程直接 sleep。
  不调用 SDL PollEvents 或 guest，AppKit/SDL 通知仍排队至下一次 PollEvents 交付。
  显式 pump_short_wait 的短等待先以零超时运行一次默认模式 CFRunLoop，再按剩余时长精确 sleep；默认短等待不变。

离屏 WebContent 复用 WKWebView 主队列、资源回调、快照和存储隔离。
AppKit 与 UIKit 分别挂接窗口，具体边界见 [macOS](../macos/MODULE.md) 和 [iOS](../ios/MODULE.md)。
