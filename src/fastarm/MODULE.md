# 模块：fastarm

## 职责

自研 ARMv7 A32 解释器后端，面向不能 JIT 的宿主（首个目标：普通 iOS arm64）。独立库，不属于 OGPlay 主构建，
没有生产模块依赖它。任务状态、性能数据与后续步骤见 [FASTARM](../../docs/tasks/FASTARM.md)。

## 边界

- 核心只依赖 C++20 标准库；不依赖 OGPlay、Dynarmic、Android 或宿主平台框架。`bench/ios` 只用 UIKit 显示报告，
  `tests/dynarmic_oracle.cpp` 是可选对照，二者都不进入库。
- 禁止 JIT：不申请可执行内存，不在运行时生成宿主指令。全部处理器在构建时由汇编宏展开，位于普通代码段。
- 支持范围：ARMv7-A A32 用户态整数指令，含 DSP、饱和、并行整数（Q、GE）、位操作、APSR 读写、SVC、BKPT 和屏障/预取提示。
  SDIV/UDIV 与 SWP 不在项目虚拟 CPU 的特性内，Thumb、VFP、NEON、独占访问、协处理器与特权指令未实现，都以
  `UnsupportedInstruction` 或 `ThumbUnsupported` 明确停止。字节序固定小端。

## 公共 API（`include/fastarm/`）

- `AddressSpace`：4 GiB 客体空间的读、写两张页表（4 KiB 页），表项为 `宿主页 - 客体页`，零表示不可直接访问。
  后备内存归调用方。映射变化不得与运行中的 `Cpu` 并发。
- `Cpu`：一个客体线程。`Run(budget)` 精确执行至多 `budget` 条指令；`RequestHalt` 可跨线程调用；
  `InvalidateCode` 可在 `Host` 回调内调用，目前整体清空译码缓存。
- `RunResult`：停止原因；SVC 与 BKPT 的立即数在 `svc_immediate`，BKPT 停在指令本身，不计入执行数。
- `Host`：可选回调，处理 SVC 与没有直接映射的访存，只在慢路径调用。多字写先询问全部未映射的字，都被接受后才写已映射的
  内存；回调对被拒绝之前的字所做的事由宿主负责，不会撤销。
- `Backend`：`Arm64Threaded` 为默认执行核；`ComputedGoto`、`TailCall` 为可移植对照；`Reference` 逐条译码，是语义基准。

## 执行流程

1. `Translator` 从某个 pc 出发生成 trace（至多 64 条客体指令）：沿未跳转的条件分支、无条件直接跳转和调用继续，
   条件跳转作为侧出口；返回地址可证明时折叠返回，可预测时加守卫。标志活跃性分析省去不可观察的 C/V 合并。
2. 每个 op 为 8 字节：低 32 位选择处理器，高 32 位为立即数。直接分支后跟一个槽，存退休指令数与跳转距离。
   回溯地址、原指令等冷数据放在平行数组。
3. 未解析的直接分支指向 trace 末尾的 LINK 桩，首次执行时解析并改写距离，此后不再离开执行核。
   间接分支查 16384 项直接映射表。
4. 没有专用处理器的指令和访存快速路径失败，都由参考解释器重新执行整条客体指令；其中不访存、不写 pc 的低频指令
   由 `HELPER` 直接调用，不离开执行核。
5. 汇编执行核的 trace 有两种形式，译码时先用紧凑形式：
   - 紧凑：连续的简单指令合成一个 `BATCH`（按元素类型序列选处理器，用无分支数据流执行），LDM/STM 用 `BLOCK`。
     分派少，适合宿主间接分支预测装不下的大工作集。
   - 特化：每个处理器按寄存器操作数展开。trace 在小工作集内反复执行后晋升为它，并定期抽样退回重新评估。
   工作集以“期间首次运行的紧凑指令数”度量，常量与定义见 `context.h`。去掉立即数后指令序列相同的 trace 使用同一串处理器，
   共享一个记录槽，按同一段代码计量。宿主直接进入的 trace 与内部跳转同样计数；退回评估按累计指令数触发，与 `Run` 的预算大小无关。
6. `Run` 从任意地址开始都会建立 trace；只有从上次预算用尽处续跑时，才先单步到下一次跳转，避免为每个切分点译码。

## 不变量

- 客体 r0–r14 固定在 w0–w14，T（w15/x15）为临时寄存器，NZCV 固定在宿主 NZCV；处理器不得破坏标志，
  寄存器高 32 位恒为零，不使用 x18。完整分配见 `kernel_arm64.S` 文件头。
- 处理器地址由操作数直接算出，因此同一族内所有处理器大小必须相等。
- 批内元素经 `Context::regs` 传值；元素失败时由参考解释器做完该批剩余指令，因此批内每个槽都要能找回自己的客体指令。
- 译码可把置标志指令下移到条件跳转前、省去必被覆盖的 LR 写入，但不得越过任何可能停止或离开 trace 的指令。
- 一条客体指令在最后一个可能失败的 op 之前不得提交任何寄存器或内存，保证慢路径可从头重做、故障精确。
- 字与半字快速路径只处理自然对齐地址，因而不跨页；`GROUP_*` 先验证整段位于同一页。
- 预算在离开 trace 时扣除，执行核最多超出一个 trace；`Cpu` 为此预留余量，并用参考解释器补足尾数。
- 跳回本 trace 起点的分支必须从 x28 取指针，不得从 op 流加载：这条依赖链决定循环性能。
- 条件不成立的指令计入执行数，折叠掉的跳转同样计入。

## 构建与验证

```bash
cmake -S src/fastarm -B build/fastarm -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/fastarm
```

- `fastarm_tests`：接口契约，以及各执行核与参考解释器的随机程序差分（寄存器、标志、内存、故障、退休数、任意预算切分）。
- `fastarm_dynarmic_oracle`：参考解释器与 Dynarmic 差分，需 `-DFASTARM_DYNARMIC_BUILD=<含 Dynarmic 的 OGPlay 构建目录>`。
- `fastarm_bench`：性能基准，每项先与原生 C/C++ 结果（footprint 为参考解释器）核对再计时。
- `bench/ios/run_device.sh <udid> <team>`：构建、安装并运行真机 Release 原型。
- 客体基准源码在 `bench/guest/`，改动后运行其中的 `build.py` 更新 `guest_programs.inc`。
