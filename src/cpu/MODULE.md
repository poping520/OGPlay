# 模块：cpu

## 职责

执行 guest A32/T32/A64 指令，管理每线程寄存器与异常；提供 JIT 和解释器双后端。

## 公共 API

- `A32State`：A32/T32 核心寄存器、CPSR、VFP/NEON 扩展寄存器、线程号及
  可快照的 guest thread pointer；完整核心/扩展寄存器组支持等尺寸批量导入，供 JIT
  状态快照避免逐槽虚调用开销。
- `Cpu::Run(ticks) -> RunResult`：以统一预算运行，返回停止原因和已消费 tick。
- `Cpu::InvalidateCodeRange(GuestRange)`：发布同进程代码变更。Dynarmic 和 FastArm 解释器向共享 context
  中所有存活 CPU 排队范围失效并中断正在运行的 peer，由各自执行线程处理缓存；注册与
  退役串行化。FastArm JIT 直接失效共享缓存，不暂停或遍历 CPU。`InterpreterCpu` 直接取指，无缓存可清；其他未实现后端明确失败。内部失效的零 tick
  中断自行续跑，不作为 guest 无进展错误；不修改 guest 寄存器或模拟 CPU 时间。
- Dynarmic 通过 MemoryBus 映射订阅对每个实例排队范围失效，包括独立 context；映射移除、
  权限撤销、地址复用及快照恢复不能继续执行旧块。退役先解绑订阅；CPU 创建失败也释放
  processor ID。普通内容写入仍须 guest 主动 cacheflush，不推断所有写入都是代码。
- `HostCallHook`：可选的 backend-neutral A32 SVC hook，直接借用 16 个 live core
  registers；`handled` 继续当前 Run，`unhandled` 保持 supervisor stop，`fault` 形成
  显式 host-call fault stop。CPU 不解释 SVC 的上层含义。
- `CpuSnapshot`：带显式版本的可复制 CPU 状态。
- `CpuFault`：将 memory fault 的地址、访问类型、原因和线程号保留到 CPU 边界。
- `InterpreterCpu`：确定性逐指令后端；当前覆盖 A32/T32 标量算术、条件、控制流及
  word/byte 单次 load/store 基础集。
- `guest_backend.h` 在编译期选定 `GuestCpu` 和 `GuestExecutionContext`，默认 Dynarmic，
  Apple arm64 可用 `OGPLAY_USE_FASTARM=ON` 选择静态解释器。macOS、Android、获 JIT 授权的 iOS arm64
  以及 Windows、Linux x64 同时开启 `OGPLAY_USE_FASTARM` 和 `OGPLAY_FASTARM_JIT` 选择 JIT。
  Android 和 Windows、Linux x64 不支持单选解释器。桌面测试构建同时链接 Dynarmic 供夹具直接使用。
  x64 JIT 创建缓存时检查 CPU 特性，缺失即启动失败，不在运行时切换后端。
- `FastArmCpu` 每线程持有执行核、独占预约和小型取指页缓存。状态切换导入寄存器、
  CPSR、FPSCR、TPIDRURO，保留 FPEXC 和线程号，清除预约；仅切分预算不清除预约。
  适配器为 Bionic 启用可选 SDIV/UDIV。每条退休指令计一个 tick。数据异常始终精确；SVC 借用 live 寄存器，允许宿主调用期间进入嵌套 CPU。
- `FastArmExecutionContext` 绑定一个进程总线，所有 CPU 共享偏移页表、arm64 权限字节表、独占版本表和可选配额。
  直接表按映射范围增量转换，无映射屏障时只走受检访问。取指源属于执行线程，翻译和预算尾部单步
  均按执行权限访问。只有实际取指失败才提交故障，保留地址、原因及当前线程号。
- FastArm 映射写方持屏障注册锁，`Pause` 取得进程 CPU 列表锁，阻止进入，通知活跃 CPU 停止并等其离开。
  等待时不持账本锁或缓存锁。翻译可持缓存锁经 `InstructionPage` 取账本锁。写方改完映射并释放账本锁后
  才在 `Refresh` 更新数据页表、失效译文，清空每 CPU 的取指页缓存并标记下次进入清除独占预约。
  `Refresh` 从范围内首个已发布的读页或写页减去客体页地址得到保留区基址，先调用 `SetDirectBase` 再用
  `SetDataPage` 发布各页。快照恢复更换保留区时刷新整个空间，重新确定基址并发布权限。
  首次注册在 CPU 入列前同步全表。CPU 注册和退役分别取得缓存锁和列表锁，二者不嵌套。
  SVC 在生成代码、缓存访问期和映射访问期之外分派，可嵌套执行、退役和重映射。继续时先重新进入屏障。
- 解释器每 CPU 私有翻译缓存。映射刷新和 cacheflush 在暂停期间向各 CPU 排队，最多合并 16 段，
  再多覆盖整个地址空间，所属线程在进入时处理。JIT 每进程一份 32 MiB 可执行内存和一个
  [共享缓存](../fastarm/src/jit/MODULE.md)。`SetDataPage` 不改代次，每个刷新范围只失效一次。
  cacheflush 只取缓存锁，不清预约。调用线程恢复执行即见新代码，活跃 peer 最迟在当前执行片结束后可见。
- `DynarmicCpu`：ARMv7 A32/T32 动态翻译后端；通过 `MemoryBus` 回调及其受保护数据页表
  访存，并与解释器共享状态、tick、停止、fault 及 TPIDRURO 契约。code cache 为
  64 MiB（Dynarmic 上限 128 MiB，映射惰性提交）：16 MiB 会被真实标题稳定期打满，
  触发整缓存冲刷与逐帧重编译。
- `DynarmicExecutionContext`：为同一 guest 进程的 JIT CPU 分配唯一 processor ID 并共享
  exclusive monitor；STREX 在无 observer、自然对齐的 RW 非执行直接页上用宿主 CAS
  提交；ARM64 可在自然对齐单页内 inline 读写：直接读以 writer epoch 校验并原子
  发布 reservation，写及 callback reader 仍使用共享 monitor 锁与真实宿主 CAS。地址和
  保存值按 processor 以 128 字节对齐槽隔离；所有地址槽访问均原子化。直接读遇到奇数/
  变化版本即丢弃 reservation，允许 STREX 失败重试；写者和 Clear 必须先以完整屏障
  发布奇数版本，结束时 release 发布偶数版本。peer 失效扫描仅省略单调 high-water bound
  之外从未分配的槽。
  bound 在 processor 首次 Run 前发布，退役不缩小，ID 复用不继承 reservation。
  其他访问通过 MemoryBus 的硬件原子 CompareExchange；与普通 JIT
  直接写竞争时不可覆盖已经发生的不同值写入。不能以仅覆盖回调的互斥锁模拟原子提交。
  monitor 保留 exclusive peer 写入的 reservation 失效；普通直接写入后恢复原值的 ABA
  不由值比较检测，本接口不宣称完整 ARM reservation granule/write-history 模拟。
- `ExecutionBudget`：可选的进程共享并发名额和 token bucket，使用 Clock 单调纳秒计时。
  FIFO 入场、取消通知、RAII 释放与未消费 tick 退款；单片不超过 50000 tick，速率突发量
  为 `max(rate/20, 1)`（50 ms），限速时每片最多使用半桶额度，以容忍宿主计时粒度。
  统计提供 active/peak/waiting/consumed/draining 快照。
  进程 context 在创建时固定预算；启用时 Run 可提前以 budget_exhausted 结束，累计
  watchdog 预算不变，所有 SVC 先返回 runner 释放名额再分派。此模式不启用 fast host hook。
  BeginDrain 解除限额并唤醒等待者，供上层生命周期清理；不修改线程身份或宿主亲和性。
- `GuestThreadGroup`：每个 guest thread ID 启动一个宿主线程和独立 CPU 实例，将
  TLS 基址装入 CPU thread pointer，保存退出状态并提供真实 join 生命周期。可注入失败回调，
  覆盖 CPU 构造、初始 SetState、执行与最终 GetState，保存原异常后在 record 锁外调用；
  回调次生异常不得替换首错，析构 join 不持有线程注册锁。
- `FutexTable`：以 32 位对齐 guest 地址为键，提供比较等待、精确 WAKE N、普通全局唤醒和
  失败清理所需的 sticky `InterruptAll`。每个栈上 waiter 节点有独立条件变量，按 FIFO 入队；
  WAKE N/WakeAll 只选中调用时已排队的节点，后到 waiter 不会抢走唤醒。返回判定依次为
  sticky 中断、已选中唤醒、谓词中断、超时；已计数的唤醒优先于超时与谓词中断。
  `WaiterCount` 只统计尚未选中的排队节点。sticky 中断会唤醒当前 waiter，并让之后的匹配等待立即
  返回 interrupted。M2 syscall 层负责把 interrupted 映射为 `-EINTR`，并把统一 Clock
  超时语义装配到该等待核心。
- `FutexTable::Wait` 的条件变量驻留用 base off-CPU 原语标记，未绑定 guest 账户时为空操作。
- `FutexTable::Wait` 可接收显式中断谓词；`NotifyWaiters` 只通知谓词检查，不标记节点已唤醒、
  不增加 wake_count，也不设置全局 sticky interrupt，用于上层定向信号。谓词不得反向等待 futex 锁。
- `FutexTable::TrySnapshot`：以短 `try_lock` 复制 waiter、expected、等待开始时间、wake
  count 与已唤醒未返回数（保留 `wake_tokens` 字段名）；明细包含两类节点。锁忙时返回
  `complete=false`，不阻塞诊断线程，也不推断 owner 或死锁环。
- 解释器保留为确定性参考/单步后端，后续按诊断需求扩展指令覆盖。

## 不变量

- 每个 guest 线程拥有独立执行上下文。
- 精确 WAKE N 与普通全局 futex 唤醒只释放调用时已经等待的线程，不改变 guest 值，也不让后续等待伪成功；
  失败中断一旦发布不得复位，当前及未来匹配等待必须明确返回 interrupted。
- 内存失败产生 Fault，不得返回零；CPU 只调用无上层语义的显式 HostCallHook。
- 两个后端的所有数据访问故障都在出错指令处停止，PC 精确，块内后续指令不执行。解释器的寄存器现场始终精确；
  Dynarmic 在 `RequirePreciseDataFaults` 之后精确，此前沿用完整的读写消除：寄存器可能滞后，未使用结果的读可能被删除。
  基址回写及同一指令已完成的传输可能先于故障可见，取指故障不保证精确。
- `RequirePreciseDataFaults` 对共享执行上下文的全部 CPU 生效且不可撤销，首次调用清空各 JIT 的代码缓存，
  各 CPU 在下一次进出 JIT 时丢弃旧块。之后翻译的块以访存为寄存器和标志写入消除的屏障（仍可转发读取），
  并保留未使用结果的读，指令数约增加 1%。所有宿主经受检构建扩展接入；停机检查只在回调 fallback 之后，
  直接页访问不增加检查。
- CPU 后端只通过 `MemoryBus` 及其显式页表能力访存；ARM64、Windows x64 和 Linux x64 的独立读表允许 R/RX 数据
  读取，写入仍只使用 RW 非执行页表。observer、取指及跨页访问回退受检 bus；exclusive
  保持原有 monitor；inline 及其回调只在对应已发布页内借用 backing，跨页/对齐/权限不满足即回退，
  不额外保存宿主指针。寄存器状态不得包含宿主指针。独立读表通过哈希受检构建扩展
  接入 Dynarmic，其他宿主保留既有读写表路径。
- ARM64 A32 普通页表访存保留 live FPSR，不在纯整数访存上反复 spill/reload；受检
  wrapped memory fallback 在调用 C++ 前后保存/恢复 FPSR。浮点结果、累积异常、VMRS
  和普通 ABI/host-call 的原状态边界保持一致。inline exclusive 的整数寄存器准备也
  保留 live FPSR，其 fallback trampoline 负责发布/恢复状态。
- ARM64 A32 的 guest FPSR 在一次 Run 内可跨链接块保留；C++/dispatcher 入口发布、
  出口从 guest 状态恢复，软件浮点 helper 修改的累积异常不能丢失。VMSR/VMRS、停止、
  fault 与快照保持可观察语义；Run 保存/恢复宿主调用者 FPSR，x64 不变。
- ARM64 A32 dispatcher 先查每个地址空间独占的直接映射表（完整 location descriptor 为键），
  命中直接跳转且不经 FPSR 发布/恢复，未命中走原 C++ 查找并回填。表只由所属执行线程访问；
  任何块失效或整体清缓存都先清空该表，跨线程失效仍排队到所属 Run 边界执行。
- `Run` 的 tick 预算和消费量必须确定且可测试。
- 所有停止结果必须显式初始化指令、立即数和 fault 字段，跨编译器不得依赖聚合尾字段补零。
- Dynarmic 指令能力缺口返回 `unsupported_instruction`，不是 guest 非法指令；其 fallback
  保留原 PC，协处理器缺口保留当前 IT 及已执行效果，禁止当作 NOP。非法/不可预测编码
  返回 `undefined_instruction` 并保留故障 PC/IT，内部 DecodeError 返回 `backend_error`。
  Thumb-2 指令字以首半字为高 16 位。CPU 层不投递 SIGILL/SIGSEGV，由上层按虚拟 CPU 模型决定。
- SVC/BKPT 返回陷阱 PC，同时 CPU 状态 PC 指向下一条指令。
- A32/Thumb-2 `MRC p15,0,*,c13,c0,3` 只读取当前线程 TPIDRURO；其他 CP15 访问
  返回明确能力缺口。旧式非 MCR2 CP15 `c7,c10,5/4` 和 `c7,c5,4` 复用 DMB/DSB/ISB
  语义，ARM 条件与 Thumb IT 保持原路径。通用协处理器翻译采用受检构建扩展，只放行上述
  屏障及 TPIDRURO；其余在实际执行处停下，不进入后端 coprocessor assert，不产生访存或
  基址回写。VFP/NEON 仍由上游独立解码；不是任意 JIT 内部断言的恢复机制。

## 禁止

- 不得包含游戏分支或直接宿主 IO。
- 不得绕过 memory 页表生命周期或长期保存其外的宿主裸指针。

## 测试

`tests/cpu/` 的解释器/JIT 指令级对拍。

`DynarmicExecutionContext::TrySnapshot` 只 try-lock 复制最多 128 个活跃 processor 的最近完成 Run 缓存发布值；带发布 Clock 时间戳，未发布不等于零。Windows x64 通过构建目录的受检 Dynarmic 扩展读取 code capacity/used/full flush，不修改固定 submodule；FastArm JIT 用缓存锁的 try-lock 返回一行进程快照，processor_id 固定为 0，
`shared_translations` 是累计翻译次数。解释器或锁忙时返回 unavailable。

固定 Dynarmic 的构建树 overlay 准入 A32 ASIMD VADDHN/VRADDHN/VSUBHN/VRSUBHN 与
VQDMULL/VQDMLAL/VQDMLSL（含 scalar），复用上游向量 IR、饱和与 QC 后端；输入 hash 变化拒绝构建。
VQRSHL 仍为明确的 unsupported_instruction；Windows x64 overlay 未实测。
