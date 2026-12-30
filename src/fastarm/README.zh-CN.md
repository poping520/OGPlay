# FastArm

简体中文 | [English](README.md)

FastArm 是 OGPlay 自研的 ARMv7 执行引擎，用 C++20 和 AArch64 汇编编写。其中的解释器不在运行时生成机器码，
因此可以在不允许 JIT 的环境中运行 32 位 ARM 代码，例如自行签名安装的普通 iOS 应用。

[OGPlay](../../README.zh-CN.md) 的 iOS 普通版用它执行游戏的原生库，其他版本默认使用 [Dynarmic](../../third_party/dynarmic) 动态翻译。
FastArm 只依赖 C++ 标准库，也可以单独构建和使用。

JIT 后端正在同一模块内开发，还没有接入 OGPlay。它是单独的构建目标，不影响解释器在禁止 JIT 的环境中使用。

本文介绍用途、性能和用法。接口约定和模块结构见 [MODULE.md](MODULE.md)，
解释器的内部结构和不变量见[解释器契约](src/interpreter/MODULE.md)。

## 性能

在 M1 Pro 上，FastArm 的综合帧率约为 Dynarmic 的 **79%**（下表三项比值的几何平均）。

| 场景 | Dynarmic | FastArm | FastArm / Dynarmic |
| --- | ---: | ---: | ---: |
| 《Wild Blood》1.0.4 国王村教学 | 78.9 FPS | 66.0 FPS | 84% |
| 《Modern Combat 3》1.1.1 第一关屋顶 | 155.7 FPS | 130.9 FPS | 84% |
| Probe 3D 性能测试 | 114.5 FPS | 81.3 FPS | 71% |

帧率还包含图形和系统服务的开销，这部分两种后端相同。Probe 的分项测试不绘制场景，更能看出差距随代码类型的变化：

| 分项 | 相对 Dynarmic 的速度 |
| --- | ---: |
| 脚本（Lua） | 44% |
| 人群 | 49% |
| 物理 | 58% |
| 粒子 | 约 100% |
| 动态代码 | 约 100% |
| 骨骼动画 | 146% |

测试条件：2026-12-29，macOS arm64 Release，1280×720，不限帧，两种后端使用同一份源码。
《Wild Blood》每种后端测一个 20 秒窗口，MC3 各测两个并取均值。Probe 3D 各启动两次，取每次预热后的一轮，
分项测试各运行两次。

以上结果来自这台 Mac，其他设备上的帧率会有所不同。

## 支持范围

- **指令：** ARMv7-A 用户态的 A32 和 Thumb-2、VFPv3-D32、NEON，以及独占访问和内存屏障。SDIV/UDIV 可选，默认关闭。
- **多线程：** 每个客体线程使用一个 `Cpu`，多个 `Cpu` 共享一个 `AddressSpace`。
- **自修改代码：** 客体改写代码后，由调用方通过 `InvalidateCode` 通知。
- **不支持：** SWP、VFPv4、特权指令和大端模式。遇到不支持的指令时停止并返回 `UnsupportedInstruction`。

汇编执行核需要 arm64 宿主和 Clang 或 GCC 风格的工具链，其他环境使用较慢的 C++ 执行核。
目前只在 macOS 和 iOS arm64 上验证并接入 OGPlay。

## 工作原理

1. 把客体指令译成一串 8 字节的微操作（trace），沿直接跳转和调用延伸，减少分派次数。
2. 每个微操作对应一段构建时生成的汇编处理器，执行时从一个处理器直接跳到下一个。
3. 一般代码使用紧凑形式，把常见的指令序列合并为一次分派。热点代码换用特化形式，客体寄存器直接放在宿主寄存器中。
4. 少见的指令和无法直接完成的内存访问交给参考解释器，保证结果和故障位置准确。

## 使用

下面的程序执行一条加法，遇到 SVC 后返回：

```cpp
#include "fastarm/cpu.h"

#include <cstdint>
#include <cstdio>

int main() {
    // ADD r0, r0, r1; SVC #0
    alignas(4096) static std::uint32_t code[1024] = {0xE0800001, 0xEF000000};

    fastarm::AddressSpace memory;
    if (!memory.Map(fastarm::GuestAddress{0x10000}, code, sizeof(code),
                    fastarm::Permission::Read | fastarm::Permission::Execute))
        return 1;

    fastarm::Cpu cpu(memory);
    cpu.State().regs[0] = 40;
    cpu.State().regs[1] = 2;
    cpu.State().regs[15] = 0x10000;  // Thumb 代码另需置 CPSR.T（0x20）

    const fastarm::RunResult result = cpu.Run(1000);
    if (result.reason != fastarm::StopReason::SupervisorCall) return 1;
    std::printf("r0 = %u\n", cpu.State().regs[0]);  // 42
}
```

`Run` 的参数是最多执行的指令数。要处理系统调用或没有直接映射的内存，实现 `Host` 并传给 `Cpu`。
在自己的 CMake 工程中，用 `add_subdirectory` 引入本目录并链接 `fastarm` 目标。

## 构建与测试

以下命令都在仓库根目录执行。单独构建 FastArm：

```bash
cmake -S src/fastarm -B build/fastarm -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/fastarm
```

运行测试，将各执行核与参考解释器对照：

```bash
build/fastarm/fastarm_tests
```

运行基准，可用名称筛选，例如只跑 `game`：

```bash
build/fastarm/fastarm_bench --quick game
```

`fastarm_bench` 只比较 FastArm 与原生代码，不包含 Dynarmic。

在 arm64 Mac 上构建使用 FastArm 的 OGPlay 命令行版：

```bash
cmake --preset release -B build/fastarm-release -DOGPLAY_USE_FASTARM=ON && cmake --build build/fastarm-release --target ogplay-cli
```

与 Dynarmic 的差分测试、真机基准和客体基准程序的更新方法见 [MODULE.md](MODULE.md#构建与验证)。

## 目录

| 路径 | 内容 |
| --- | --- |
| `include/fastarm/` | 公共 API |
| `src/` | 译码、指令语义（含参考解释器）和地址空间，构建目标 `fastarm_core` |
| `src/interpreter/` | 翻译器和执行核，构建目标 `fastarm` |
| `tests/` | 随机程序差分测试，以及可选的 Dynarmic 对照 |
| `bench/` | 性能基准，`bench/ios/` 为真机版本 |

## 许可证

与 OGPlay 相同，见仓库根目录的 [LICENSE](../../LICENSE)。
