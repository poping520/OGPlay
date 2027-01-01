# 模块：fastarm

## 职责

自研 ARMv7 A32/Thumb-2 执行引擎，可单独构建。解释器支持普通 iOS arm64，macOS arm64 可选择 JIT。
Windows、Linux 和 macOS x64 可单独构建整数、标量 VFP 与 NEON JIT、解释器、测试和基准。
其中 Windows 和 Linux x64 可在 OGPlay 中选用 JIT，要求 AVX2、BMI1、BMI2、LZCNT 及系统 AVX 状态支持。
OGPlay 的 [cpu 适配器](../cpu/MODULE.md) 在编译期链接所选引擎。
宿主验证范围见[当前状态](../../docs/state/CURRENT.md)，性能限制见[已知问题](../../docs/state/KNOWN-ISSUES.md#fastarm-performance)。

## 结构

| 目录 | CMake 目标 | 内容 |
| --- | --- | --- |
| `include/fastarm/` | — | 公共 API，各执行引擎共用 |
| `src/` | `fastarm_core` | 译码、trace 收集与分析、指令语义（参考解释器、VFP、NEON）、地址空间、执行现场 |
| `src/interpreter/` | `fastarm` | `Cpu` 与解释器，契约见[解释器](src/interpreter/MODULE.md) |
| `src/jit/` | `fastarm_jit` | `JitCache`、`JitCpu` 与 arm64、x64 代码生成，契约见 [JIT](src/jit/MODULE.md) |

- 使用者链接所选引擎，各引擎均带入 `fastarm_core`。
- 依赖只能由执行引擎指向 `fastarm_core`。后者没有执行引擎目录的包含路径，引擎之间也不互相包含内部头文件。
- `context.h` 的 `Context` 是参考解释器与解释器执行核共用的现场，字段偏移由汇编固定，其中含解释器专用字段。
- JIT 后端须放在独立目录和独立 CMake 目标，只依赖 `fastarm_core`，自带代码缓存和运行时，不使用解释器的微操作。
  它不得成为 `fastarm` 目标的依赖，使不链接它的产物（普通 iOS 包）不含申请可执行内存的代码。

## 边界

- 库代码使用 C++20 标准库，JIT 额外私有包含 oaknut（arm64）或 Xbyak（x64）头文件；不链接 OGPlay、Dynarmic 或宿主平台框架。`bench/ios` 只用 UIKit 显示报告，
  `tests/dynarmic_oracle.cpp` 是可选对照，二者都不进入库。
- `fastarm_core` 和 `fastarm` 不申请可执行内存，不在运行时生成宿主指令。
- 支持范围：ARMv7-A 用户态整数指令的 A32、T16、T32 编码，含 DSP、饱和、并行整数（Q、GE）、位操作、IT 块、APSR 读写、
  SVC、BKPT、屏障/预取提示和 ARM/Thumb 互调；VFPv3-D32 的 A32、T32 编码，单双精度，含半精度与定点转换、短向量和
  FPSCR 的舍入、清零、默认 NaN 模式与累计异常标志。A32/T32 支持 ARMv7 NEON 整数、逻辑、移位、饱和、长短转换、
  多项式乘法、重排、表查找、标量通道、单精度运算和转换、VLD1～4/VST1～4，以及字节至双字独占访问和 CLREX。
- CP15 只开放 TPIDRURO 读取与旧式 MCR 屏障（c7,c10,4/5 和 c7,c5,4）。DSB/DMB 在客体共享内存域执行完整屏障，
  ISB 不代替代码失效通知。固定小端，无浮点异常陷入。
  可通过 `CpuOptions::integer_divide` 在慢路径执行 SDIV/UDIV，默认关闭。SWP、VFPv4、其他协处理器与特权操作、
  不支持和非法编码均以 `UnsupportedInstruction` 停止。

## 公共 API（`include/fastarm/`）

- `AddressSpace` 管理 4 GiB 客体空间，页大小为 4 KiB。后备内存归调用方，映射和基址变化要求所有 CPU 停稳。
  参考解释器、C++ 执行核与 x64 JIT 使用读、写两张偏移表，表项为 `宿主页 - 客体页`，零表示该方向没有直接映射。
  arm64 JIT 和汇编执行核另用每页一字节的权限表，位 0 可读，位 1 可写，其余位为零。
  `SetDirectBase(void* host)` 指定客体地址 0 的宿主地址，默认或传入空指针时禁用快速路径。
  基址不变时保留权限，变化时只清空权限表，调用方须重新发布需要加速的页。
  `Map`、`Unmap` 和 `SetDataPage` 同步更新偏移和权限，读写分别仅在对应非零偏移等于基址时置位。
  未置位的访问由参考解释器按偏移表处理，必要时调用宿主或报告故障。
  使用外部 `InstructionSource` 时，`SetDataPage` 按页独立发布读写宿主地址，空指针撤销对应映射，并清除该页内部取指权限。
  它和 `SetDirectBase` 均不推进映射代次，调用方负责失效受影响的代码、清除独占预约并保证后备内存有效。
  取指可能是翻译期试探，只有返回 `FetchFault` 才提交故障。
- `CpuState`：指令集由 CPSR.T 决定，`regs[15]` 的 bit 0 被忽略；ITSTATE 位于 CPSR，可在 IT 块内停止和续跑。
  宿主为各线程设置 `thread_pointer`（TPIDRURO）。
- `VfpState`：S、D、Q 寄存器共享同一组 64 个字，`Cpu::Vfp` 直接返回执行中使用的存储，FPSCR 只在 `Run` 之外和 `Host` 回调内完整。
- `CpuOptions::code_cache_ops` 默认为 2²⁰ 个槽。直接跳转使用 32 位有符号字节偏移，调用方配置的 op 区不能超过 2²⁸ 个 8 字节槽，构造时尚未检查上限。
- `Cpu`：一个客体线程。`Run(budget)` 精确执行至多 `budget` 条指令；`RequestHalt` 可跨线程调用；
  `InvalidateCode` 可在 `Host` 回调内调用，只移除译自该范围的代码，回调返回后的下一条指令即生效。范围按 64 字节块保守扩大；
  客体改写代码而没有报告时，何时看到新代码不作保证。`Map/Unmap` 改变代次、单次回调内超过 16 个范围仍整体清空。
- `RunResult`：停止原因及陷阱、数据故障的原始编码；SVC 与 BKPT 的立即数在 `svc_immediate`，BKPT 停在指令本身，不计入执行数。
- `Host`：可选回调，处理 SVC 与没有直接映射的访存，只在慢路径调用，期间宿主浮点控制位是调用 `Run` 时的值。多字写先询问全部未映射的字，都被接受后才写已映射的
  内存；回调对被拒绝之前的字所做的事由宿主负责，不会撤销。
  `CpuOptions::register_svc` 可替代完整 SVC 回调，直接借用 16 个寄存器和只读 CPSR。
  PC 已前进且去掉 Thumb 标记，回调内通过借用视图访问寄存器，返回时保持原指令集。
- `Backend`：arm64 默认用 `Arm64Threaded`，其他宿主默认用 `ComputedGoto`。可用性见[解释器](src/interpreter/MODULE.md)。`Reference` 逐条译码，是语义基准。

## 共享内存与独占访问

- 多个 `Cpu` 可在映射稳定时并发使用同一个 `AddressSpace`。各自维护本地独占地址、大小、原值和版本。预算切分保留它，
  CLREX、映射代次改变及 `Cpu::ClearExclusive()` 清除它。宿主切换客体线程现场时调用后者，代码失效仍需通知每个 CPU。
- 直接映射上自然对齐的普通字节、半字、字访存具有单拷贝原子性，包括与独占访问并发及预算尾部单步的情况。
  C++ 路径使用同宽无锁 relaxed 原子操作，成组传输按各自的访存单元保证。非对齐访问和整组传输不保证整体原子性。
  非对齐写先检查所有目标字节的映射，缺页仍交给宿主处理或报告首个故障地址。
- 地址空间按客体 8 字节粒度散列到 4096 个原子版本槽。LDREX 先读版本再读值，STREX 消耗本地预约，先原子占有对应版本，
  再对原值执行同宽强 CAS，最后发布下一版本。同粒度的其他独占提交即使写回相同值也使旧预约失效，散列冲突允许偶发失败。
  普通读写不查表，普通写造成的值变化由 CAS 检测。同值普通写、先改后还原以及不同客体地址映射同一物理位置的别名不跟踪。
- 独占访问要求自然对齐。直接映射使用宿主原子读和 CAS。没有可直读映射时调用 `Host::ReadExclusive`，
  读写映射不相同或无法直写时调用 `Host::CompareExchange`。宿主须保证与直接写之间的原子性，不能拆成普通读写。
  回调返回 false 表示访存故障，比较失败则返回 true 并令 `exchanged=false`。故障不提交目标寄存器。

## 共同不变量

所有执行引擎都须遵守。

- 库内代码地址以 bit 0 表示 Thumb，译码结果、翻译缓存的键、LR 值都是这一格式，因此同一位置的两种指令集不会混淆，
  运行时无须检查指令集。
- 浮点语义以 `vfp.cpp` 的整数实现为准，它不依赖也不影响宿主浮点环境。`VMLA` 一类舍入两次，不得用宿主的融合乘加；
  NaN 的选择依赖操作数顺序，不得交换。
  VFP、NEON 在支持 `__int128` 的编译器上用原生整数，MSVC 用双 64 位实现。定义 `FASTARM_PORTABLE_INT128` 可强制使用后者。
- 回调一律经 `HookScope`，期间是宿主的浮点环境：内存回调返回前换回客体环境，SVC 之后等下一次浮点运算再切换。
  执行核内调用的其他 C++ 代码不切换，不得使用浮点运算。
- 一条客体指令在最后一个可能失败的步骤之前不得提交任何寄存器或内存，保证慢路径可从头重做、故障精确。
- 条件不成立的指令计入执行数，折叠掉的跳转和 IT 同样计入；一条 32 位 Thumb 指令计为一条。

## 构建与验证

```bash
cmake -S src/fastarm -B build/fastarm -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/fastarm
```

- `fastarm_jit_tests`：arm64 与 x64 的 JIT 随机差分、SVC 和共享缓存验证，计时列见 [JIT](src/jit/MODULE.md)。
- `fastarm_tests`：接口契约，以及各执行核与参考解释器的随机程序差分（寄存器、标志、浮点状态、内存、故障、退休数、任意预算切分）；
  另测局部改写、NEON 随机序列、宿主环境恢复、结构访存故障和多 CPU 并发独占提交。
- `fastarm_dynarmic_oracle <程序数> <单指令数>`：参考解释器与 Dynarmic 差分，浮点程序逐条锁步；另逐条核对全部 16 位编码和随机 32 位 Thumb 编码，需 `-DFASTARM_DYNARMIC_BUILD=<含 Dynarmic 的 OGPlay 构建目录>`。
  Dynarmic 拒绝而 FastArm 执行的 VFP 指令算作失败；另用随机 VFP 编码核对两者的取舍，并检查拒绝时状态不变。
  Dynarmic 的已链接块可能漏掉 FPSCR 模式变化，因此浮点程序使用锁步。16 位定点转换不比较异常标志。
  随机 NEON 仅送入 FastArm 接受且对照可执行的编码，单列对照排除项和拒绝项。
  x64 单列 Dynarmic 的 FPSCR 差异，寄存器结果、访存与控制流仍须一致。整数跨块执行可能多报 IXC；
  浮点清零时可能漏报 IDC 或多报 IXC，微小乘积或窄化结果舍入到最小正规数时可能漏报 UFC。
  浮点转整数或定点的饱和、缩放可导致 IOC、IXC、OFC 差异，向量最大最小值遇静默 NaN 可能多报 IOC。
  锁步时核对这些差异后同步异常标志，防止影响后续 VMRS。Dynarmic 会重复短向量模式下的半精度转换，对照时临时清除 Len。
  VQRSHL、64 位 VQADD 和倒数修正另用定值用例验证，D 形式估算忽略对照未用通道多报的 DZC。
- `fastarm_bench`：性能基准，`t-` 前缀为同一工作的 Thumb-2 版本，跨指令集以每次迭代的时间比较。`entry-vfp`、`entry-fz`、
  `entry-neon` 在 `entry` 前分别预跑浮点、不同模式的浮点、NEON。另有整数、单精度、交错、综合向量和独占递增负载。
  各项计时前先与参考解释器核对，有原生 C/C++ 对照的再与其核对。MSVC 下 NEON 向量项无原生对照。
  非 iOS 构建设置 `FASTARM_DYNARMIC_BUILD` 后，
  增列默认 FastArm 后端与 Dynarmic 的耗时比，大于 1 表示 FastArm 较慢，`-` 表示 Dynarmic 无法运行该项。
  耗时项目单列中位数，支持同样的名称筛选。`translate` 用新 Cpu 首次执行 footprint 与热执行的差值计算每条客体指令的翻译耗时，
  `svc` 测量寄存器回调的单次往返，`invalidate` 测量每轮执行 128 个函数前失效其中 8 字节带来的额外耗时（含重新翻译）。
- `bench/ios/run_device.sh <udid> <team>`：构建、安装并运行真机 Release 原型。
- 客体基准源码在 `bench/guest/`，改动后运行其中的 `build.py` 更新 `guest_programs.inc`。
