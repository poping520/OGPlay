# 模块：base

## 职责

提供不依赖其他 OGPlay 模块的日志、错误、配置、能力账本和序列化基础设施。

## 公共 API

- `ogplay::base::Logger`：结构化记录、环形缓冲、限流、sink、符号化与诊断包。
- `Sha256`：对只读 bytes 计算确定的十六进制 SHA-256，供 Loader 与受审运行资源校验共用。
- `ConsoleSink` / `FileSink`：文本或 JSONL 输出；Agent 通过 Logger 快照读取同源记录。文本行以 UTC 时间 `HH:MM:SS.mmmZ` 开头，
  日期见 `frontend.session` 的 `started_at`；多行消息和字段的续行缩进两格，行首顶格的都是独立记录。
- `RepeatFolder`：文本 sink 合并级别、类别、消息和字段都相同的连续记录，只写第一条，其余以
  `previous record repeated count=N` 汇总，在出现不同记录、sink 关闭或持续重复满 5 秒时写出。
  JSONL 与环形缓冲保留每条记录。
- `GuestSymbolProvider`：由 Loader 提供的地址符号化抽象，base 不依赖 ELF 实现。
- `GpuStateProvider`：图形实现注入统计、渲染目标、能力与有界 trace 的强类型只读快照；
  base 不依赖 GLES 或 Agent。
- `ogplay::base::CapabilityLedger`：登记能力并记录运行时命中。
  `RecordWarning/Warnings` 独立累计 warn 级命中及首末 LR，不冒充未实现调用或成功实现。
- `Logger::TrySnapshot` / `CapabilityLedger::TryUnimplemented`：try-lock 读取同源记录，busy
  返回 nullopt，成功空集合仍有值；不调用 sink/符号化。日志限 128 条、32 fields/条、
  512-byte UTF-8 文本，账本按 id 顺序复制调用方指定上限，不改变原始记录。
- `JsonDocument` / `JsonWriter`：基于 yyjson 的唯一 JSON 解析、只读访问（含 `Number` 与按
  文档顺序的 `Keys`）、树复制与构造边界；调用方不接触第三方类型。
- `CapabilityLedger::RecordNullCall/NullCalls`：吞错路径共用的空调用观测表。
- `SoftwareSurface` + `CompareFrames`：M0 无 GPU 黄金帧生产、像素差与感知哈希基础设施。
- `byte_order.h` / `arithmetic.h`：overflow-safe range、little-endian 整数读取/写入与
  power-of-two 对齐原语；格式模块负责在调用前检查并保留自己的 typed error。
- `text.h`：canonical UTF-8 校验与 UTF-16 code-unit 计数、受检 code point 编码、
  ASCII whitespace trim，以及 reject/replace 策略化 UTF-16→UTF-8；
  `IsValidPackageName` / `IsValidLowercaseIdentifier` 提供点分包名与小写标识符的
  共享词法校验，供 session、input 与前端复用。
- `atomic_shared_ptr.h`：`AtomicSharedPtr` 原子发布/获取 shared_ptr；标准库提供
  `std::atomic<std::shared_ptr>` 时使用它，否则（libc++）退回 `std::atomic_load/store`。
- `LayeredFrame`：一帧的不可变 RGBA8 图层清单（自下而上，底为不透明黑），只租借像素。`FrameLayer::Regions` 给出裁剪和透明区之外
  实际绘制的矩形，GPU 与 CPU 混合共用；`Flatten` 首次调用时在 CPU 上混合一次并缓存，线程安全，只供截图和无法混合的渲染器使用，
  次数记入 `present_flattens`。
- `perf_counters.h`：进程级单调性能计数器 `PerfAdd/PerfSnapshot`，每项独占缓存行、relaxed 原子累加，
  只供诊断读取差值，不参与行为判断；耗时由调用方用 hal Clock 计量后累加纳秒。
- `version.h`：`Version()` 返回构建版本，是界面、`--version`、更新检查与 MCP 的唯一来源。`versionName` 尚无同名 git 标签或
  当前提交未越过该标签时为纯版本号（正式版），越过后为下一次版本的预发布号，如 0.6.0 之后的 `0.7.0-dev.<提交数>+<哈希>[.dirty]`（测试版）；缺少 git 信息时
  构建告警并退回纯版本号。规则只在 `cmake/BuildVersion.cmake`，打包脚本也调用它；实现在独立静态库 `ogplay_version`。
- `encoding.h`：标准/URL-safe Base64（padding/wrap/newline 可配置）与大小写可选 hex；
  Android flags 仍由 runtime adapter 解释。

## guest CPU 时间原语

`CpuTimeAccount` 只接收上层注入的纳秒 Clock 读数，base 不依赖 HAL 或 runtime，也不读取宿主
CPU 时间。进程共享线程状态持有账户；`CpuTimeBinding` 在真实 guest 执行入口绑定当前宿主线程，
未绑定时所有作用域为空操作。嵌套 Java/native/syscall 入口不重复计时，不同账户临时嵌套时暂停
原账户。`SystemCpuScope` 将非阻塞时长归 system，其他运行时长归 user；`OffCpuScope` 与
`OffCpuWait` 在阻塞期间停止两类累计。作用域支持嵌套及异常展开，Finish 冻结已退出账户，
读数回退不减少已累计值。原始快照保持 run_ns=user_ns+system_ns，纳秒累计接口供上层 tick
投影及后续 CPU timer 复用。Clock 回调不得重入账户或上层线程状态锁。

原语位于 base，是因为 cpu/futex、audio、boundary、VFS、网络与 DexVM 都能单向依赖它；
线程身份、Clock 和进程汇总仍归上层显式注入。新增 guest 可达的阻塞点必须以该作用域标记
实际等待，不得把完整 native 调用一概算作 off-CPU（其中仍可执行算法与回调）。

已覆盖：futex WAIT；nanosleep（含 signal runtime）；poll/ppoll/select/epoll 与 pipe/inotify
共用的 VFS readiness 等待；flock；socket 收发/accept/connect；wait4；sigsuspend；Java monitor
进入争用/Object.wait、Thread.sleep/join、LockSupport 经 ROM Thread/monitor 的 park；clinit
争用、VM 执行锁排队；MessageQueue/NDK Looper；Java EGL 帧同步与 native swap pacer；
AudioTrack mixer 阻塞 enqueue。timed-park 的 Clock 补时也在 off-CPU 作用域内。

未覆盖：宿主文件/backing/归档读取、同步落盘、DNS/TLS、图形驱动/GPU 同步调用内部的停顿、
执行速率预算的等待、其他宿主服务或普通互斥锁争用；这些时间仍计入运行时长，可能使 CPU
时间偏高。此模型不模拟 runnable 线程超过核数时的分时，也不承诺宿主真实 CPU 利用率。

## 不变量

- text 日志中的单行 field 保持 `key=value`；多行 string field 渲染为 `key=` 后的缩进块，
  并保留值自身的相对缩进。JSONL 仍保存原始字符串，不把展示空格写回结构化值。

- 日志 message 为固定文本，可变信息只能放在 fields。
- 环形缓冲常开；Trace/Debug/Info 默认首次记录并累计重复次数。
- 未实现能力的调用计数不会被清零或伪装为 complete。
- CI 将当前能力状态与基线逐项比较；现行条目状态不得无证据后退；退役能力按顶层规则删除条目。
- base 不知道游戏、guest ABI、前端或平台实现。
- GPU provider 的 trace 必须由调用方给出上限；结构中不得夹带预序列化 JSON。
- JSON 输入默认不超过 1 MiB/64 层，必须是合法 UTF-8 且无重复对象键；输出对象也拒绝
  重复键。所有失败均显式返回或抛出，不做宽松修复。

## 禁止

- 不得裸写 stdout/stderr。
- 不得反向依赖任何其他 `src/` 模块。

## 测试

`tests/base/`；`ctest -L unit`。
