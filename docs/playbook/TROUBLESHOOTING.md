# 排查手册

按“症状 → 结构化查询 → 判断 → 修复 → 回归”记录可复用经验。新增条目必须链接相关测试、
能力账本项和 ADR；不得只记录某个游戏的绝对地址或临时环境变量。

建议索引词：黑屏、缺失 UI、guest fault、死锁、资源缺失、音频欠载、JNI 异常、GL error。

dexvm 适配过程中的失败信息判读表见 [NEW-TITLE.md](NEW-TITLE.md) §3；本篇只收跨
title 的通用症状。手册总览见 [README.md](README.md)。

页面仍可读时，先按 [Dashboard 排查流程](DASHBOARD.md) 用共享键缩小范围；
主循环或 HTTP 无响应时，直接使用下面的独立取证入口。

## 停滞与退出卡住

宿主关闭先调度 pause，再失焦、保存状态及 stop，随后结束进程。先核查 ROM 是否确认全部 Activity 已 stop、
主队列是否空闲。等待超过 10 秒记 `session.lifecycle.cleanup_timeout`；已过 stop 确认点时检查 worker join 和资源退役。

启动时显式打开诊断；超时值只触发取证，不会强杀 guest：

```powershell
.\build\windows-msvc\Release\ogplay-cli.exe run-apk game.apk `
  --diag --diag-dir .local\diagnostics --diag-on-teardown-timeout 5
```

控制台会打印 `diag-control-<pid>.json`。主循环已卡住时，从另一终端触发 OS 路径：

```powershell
.\build\windows-msvc\Release\ogplay-cli.exe diag snapshot --pid <pid> `
  --diag-dir .local\diagnostics
```

先读 `diag-<pid>-<seq>.txt` 首行和 `sections`。`unavailable: busy` 表示局部证据缺失；futex
只有 waiter/wake 事实，没有 owner 就不能断言死锁。随后按 lifecycle unchanged 时间、active
execution 的 ARM PC/last progress、Java 栈、最后一个未闭合 native enter、monitor
`confirmed_cycle`、pacer blocked 与最近 GLES/syscall 顺序缩小范围；不要跨不同 section 的
采样时刻拼成确定因果。需要宿主栈时保留进程并执行：

```powershell
procdump -accepteula -ma <pid> .local\diagnostics\ogplay-<pid>.dmp
windbg -z .local\diagnostics\ogplay-<pid>.dmp
```

WinDbg 中用 `~* k` 列出全部线程。其 `Id: <pid>.<tid>` 默认是十六进制，而快照
`host_tid` 是十进制；可以人工换算，或把输出保存后运行：

```powershell
python tools\diagnostics\align_host_threads.py --snapshot <diag.json> --stacks <windbg.txt>
```

Linux/macOS 使用 `lldb -p <pid>`，再执行 `thread backtrace all`；对齐工具识别
`tid = 0x...`/十进制。PDB/DWARF 缺失时只记录 `module+offset`，禁止按相邻符号猜函数。
Windows 定向诊断构建使用 `windows-msvc` 预设并保留对应配置目录的 PDB；Release 是否含
完整符号取决于构建配置，不把缺符号解释为无线程活动。Release 配置不生成 PDB，macOS/Linux 的
可执行文件、`ogplay_core` 与 SDL3 只保留导出符号；需要内部函数名时，Windows 用 RelWithDebInfo
配置，其他平台用 `dev` 或 `ci` 预设复现。dump 和诊断 JSON 可能含运行现场，
交付前按需要脱敏，确认无用后删除。

## 已知易误判的症状

| 症状 | 真实含义 | 处置 |
| --- | --- | --- |
| native 侧报 `GetObjectClass` 之类无关的 JNI 错 | 解释方法抛出的 Java 异常按 JNI 语义置为 pending，下一次 native 调用被严格门禁挡下，报出的却是那次无关调用 | 入向桥会把 pending 异常打成结构化 `warn`（类/消息/解释器栈）；先看这条 warn，不要查报错的那个 JNI 函数 |
| `register vX out of range`，而 X 比方法声明的寄存器数只大 1 | `GetWide(vN)` 需要 `vN`/`vN+1`，越界消息报的是 `vN+1` | 先核对方法的 `registers`/`ins`，再怀疑 precheck 规则（k22b 类 bug 有先例） |
| `uncaught ... An error occured while executing doInBackground()` | `AsyncTask` 包装后台线程原异常 | 读 `Caused by` 中的异常类与首帧，结合 `frontend.run_apk.unimplemented` 的命中定位接口缺口 |
| `guest memory is unmapped` | guest 访存故障也可能来自 fast host call 或宿主代读写 | 先看 `frontend.run_apk.fault` 的地址、访问类型和宿主侧标注，再看 `runtime.dexvm.intrinsic_fault` 的 intrinsic 与 Java 栈；ARM 故障继续结合 PC/LR、`soname+offset` 和加载日志定位 |
| 缺资源条目时抛宿主 C++ 异常，游戏直接崩 | 游戏期望的是可捕获的 Java 异常 | 平台侧缺失必须抛游戏真能 catch 的异常（如 `AssetManager.open` 缺条目抛 `java.io.IOException`），不炸宿主 |
| 长时运行后 GC 预算耗尽 | 瞬态资源数组把 GC-A 预算打满（Asphalt 5 换语言/进赛道路径实测） | 先按 profile `[runtime.dexvm]` 兜住并记录，根治靠精确标记清除（GC-B），不要在解释器里打特例 |

## Native 调用中的 guest 退出

`A32 guest call terminated by a guest thread exit request` 报告分三层读取：先用
`class/method/descriptor/context_token` 确认 Java→native 边界，再看 `origin/code/requester`
区分宿主取消、`exit` 和 `exit_group`，最后用 request PC/LR、stop、寄存器与 code 窗口定位
guest SO。`exit_group` 会标记全部 live 线程，`affected_guest` 不一定等于 requester；不要把
受影响线程误判为发起线程。code 不可读时仍以 request PC/LR 为事实，不按相邻符号猜测。

`origin=signal_termination` 时先读其前面的 `guest.stderr` / `guest.kernel_log`：C++ terminate、
stack protector 和 libc fatal 往往先写原始原因，再通过 `tgkill(SIGABRT)` 终止。回溯每帧的
`pc` 已清除 Thumb bit，`lr` 保留原值；`stop=end_of_frame_chain/unreadable_frame_record/
non_monotonic` 是证据边界，不应继续按栈内相似地址猜帧。当前进程内 handler 投递范围见
[ADR-0079](../adr/runtime.md#adr-0079) 与 [信号契约](../../src/runtime/syscall/MODULE.md)，
不代表完整 POSIX 信号或 CPU fault 自动转信号。
