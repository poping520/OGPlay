# FastArm

[简体中文](README.zh-CN.md) | English

FastArm is OGPlay’s own ARMv7 execution engine, written in C++20 and AArch64 assembly. For now it consists of an interpreter,
which never generates machine code at run time, so it can run 32-bit ARM code where JIT is not allowed, such as in an
ordinary iOS app that you sign yourself.

The standard iOS build of [OGPlay](../../README.md) uses it to run the games’ native libraries. Other builds use
[Dynarmic](../../third_party/dynarmic) for dynamic translation by default. FastArm depends only on the C++ standard library
and can also be built and used on its own.

A JIT backend is planned in the same module but does not exist yet. It will be a separate build target, so the interpreter
will remain usable where JIT is not allowed.

This document covers what FastArm is for, how fast it is, and how to use it. The API contract and module structure are in
[MODULE.md](MODULE.md), and the interpreter’s internals and invariants in [its own contract](src/interpreter/MODULE.md) (both in Chinese).

## Performance

On an M1 Pro, FastArm reaches about **79%** of Dynarmic’s frame rate overall (the geometric mean of the three ratios below).

| Scene | Dynarmic | FastArm | FastArm / Dynarmic |
| --- | ---: | ---: | ---: |
| *Wild Blood* 1.0.4, village tutorial | 78.9 FPS | 66.0 FPS | 84% |
| *Modern Combat 3* 1.1.1, first mission rooftop | 155.7 FPS | 130.9 FPS | 84% |
| Probe 3D benchmark | 114.5 FPS | 81.3 FPS | 71% |

Frame rates include graphics and system service work that is the same for both backends. Probe’s individual tests do not draw the scene,
so they show more clearly how the gap depends on the kind of code:

| Test | Speed relative to Dynarmic |
| --- | ---: |
| Scripts (Lua) | 44% |
| Crowd | 49% |
| Physics | 58% |
| Particles | about 100% |
| Dynamic code | about 100% |
| Skeletal animation | 146% |

Test conditions: December 29, 2026, macOS arm64 Release, 1280×720, no frame rate limit, both backends built from the same source.
*Wild Blood* was measured for one 20-second window per backend. *Modern Combat 3* is the average of two such windows.
Probe 3D was launched twice per backend, taking the pass after warm-up each time. The individual tests were run twice.

These results are from this Mac. Frame rates on other devices will differ.

## Supported Features

- **Instructions:** ARMv7-A user-mode A32 and Thumb-2, VFPv3-D32, NEON, exclusive accesses, and memory barriers. SDIV/UDIV is optional and off by default.
- **Threads:** each guest thread uses its own `Cpu`, and several `Cpu` objects can share one `AddressSpace`.
- **Self-modifying code:** after the guest changes code, the caller reports it with `InvalidateCode`.
- **Not supported:** SWP, VFPv4, privileged instructions, and big-endian mode. An unsupported instruction stops execution with `UnsupportedInstruction`.

The assembly kernel needs an arm64 host and a Clang- or GCC-style toolchain. Other environments use a slower C++ kernel.
So far, FastArm has been verified and integrated into OGPlay only on macOS and iOS arm64.

## How It Works

1. Guest instructions are translated into a sequence of 8-byte micro-ops, called a trace. Traces continue through direct jumps and calls to reduce the number of dispatches.
2. Each micro-op maps to an assembly handler generated at build time. During execution, one handler jumps straight to the next.
3. Most code uses a compact form that combines common instruction sequences into a single dispatch. Hot code switches to a specialized form that keeps guest registers in host registers.
4. Rare instructions and memory accesses that cannot be completed directly go to a reference interpreter, so that results and fault locations stay exact.

## Usage

This program executes one addition and returns when it reaches an SVC:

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
    cpu.State().regs[15] = 0x10000;  // For Thumb code, also set CPSR.T (0x20)

    const fastarm::RunResult result = cpu.Run(1000);
    if (result.reason != fastarm::StopReason::SupervisorCall) return 1;
    std::printf("r0 = %u\n", cpu.State().regs[0]);  // 42
}
```

The argument to `Run` is the maximum number of instructions to execute. To handle system calls or memory without a direct mapping,
implement `Host` and pass it to `Cpu`. In your own CMake project, add this directory with `add_subdirectory` and link the `fastarm` target.

## Building and Testing

Run these commands from the repository root. To build FastArm on its own:

```bash
cmake -S src/fastarm -B build/fastarm -G Ninja -DCMAKE_BUILD_TYPE=Release && cmake --build build/fastarm
```

To run the tests, which compare each kernel with the reference interpreter:

```bash
build/fastarm/fastarm_tests
```

To run the benchmarks, optionally filtered by name, such as `game`:

```bash
build/fastarm/fastarm_bench --quick game
```

`fastarm_bench` compares FastArm only with native code, not with Dynarmic.

To build the OGPlay command-line version with FastArm on an arm64 Mac:

```bash
cmake --preset release -B build/fastarm-release -DOGPLAY_USE_FASTARM=ON && cmake --build build/fastarm-release --target ogplay-cli
```

For differential testing against Dynarmic, on-device benchmarks, and updating the guest benchmark programs, see
[MODULE.md](MODULE.md#构建与验证) (Chinese).

## Directory Layout

| Path | Contents |
| --- | --- |
| `include/fastarm/` | Public API |
| `src/` | Decoder, instruction semantics (including the reference interpreter), and address space; build target `fastarm_core` |
| `src/interpreter/` | Translator and execution kernels; build target `fastarm` |
| `tests/` | Randomized differential tests and the optional comparison with Dynarmic |
| `bench/` | Benchmarks, with the on-device version in `bench/ios/` |

## License

Same as OGPlay. See [LICENSE](../../LICENSE) in the repository root.
