# 子模块：runtime/process

## 职责

在游戏进程内模拟子进程：进程表、fork/exec/exit/wait/kill 语义，以及以宿主代码实现的内置命令。
不创建宿主进程，不装载 guest ELF；对 guest 而言它们是普通子进程。native 入口由 syscall 的
`BindAndroidProcessSpawnSyscalls` 接入，Java 入口（ProcessManager、Posix.waitpid/kill）由
integration 经 `CoreIntrinsicServices` 接入，两者共用同一个 `VirtualProcessKernel`。

## 依赖

依赖 `runtime/vfs`、`runtime/common` 与 `base`；不得依赖 syscall、dexvm、jni、framework 或 integration。

## 接口

- `VirtualProcessKernel`：每个 guest 进程一个，析构时停止并等待全部命令线程、释放其 FD 表；
  必须先于 VFS 析构。
  - `Fork(parent, table)` 创建 `forked` 子进程并复制 FD 表；`Exec` 只接受 `forked` 进程，按精确路径
    查找注册命令，缺失返回 ENOENT 并记账 `process.exec.missing_command`，参数超过 1024 项或 128 KiB
    返回 E2BIG；成功后关闭 cloexec 表项，在独立宿主线程上运行命令。`Exit` 结束仍在 `forked` 的进程。
  - `Spawn`/`SpawnCommand`：不经 guest 代码的 posix_spawn，`arrange` 在子表绑定下布置描述符。
  - `Wait(caller, selector, no_hang, interrupted)`：selector > 0 等指定子进程，其余等任意子进程；
    无匹配子进程 ECHILD，`interrupted` 以 10 ms 片检查并返回 EINTR。状态按 Linux 编码：
    退出为 `(code & 0xff) << 8`，信号终止为信号号。
  - `Kill` 的信号 0 只检查存在，init 与应用进程返回 EPERM（应用信号由调用方处理）。
    内置命令在 Checkpoint、管道等待、等待子进程和退出边界响应 SIGSTOP，SIGCONT 恢复或撤销未生效的停止。
    仅实际状态变化通知父进程。SIGKILL 和内核析构可唤醒已停止的命令。SIGCHLD、SIGURG、SIGWINCH 和
    终端停止信号无效果，其余经停止令牌协作终止。`forked` 子进程在父线程上运行 guest 代码，不能从外部终止，记账 `process.kill.forked_child`。
  - `ResolveExecutable` 按 execvp 规则解析：含 `/` 视为路径，否则沿 PATH 查注册命令。
- `SetApplicationName`/`ApplicationName` 在进程表锁内更新/读取唯一应用名；初始为 integration
  发布的包名，ROM native setArgV0 可更新。ps 与 /proc/self/cmdline 共用此来源。
- `SetSystemPropertySource` 注入模拟设备的系统属性（由 integration 提供，与 SystemProperties 同源）；
  替换或清除会等待进行中的读取，未注入时属性集为空。`SystemProperties()` 按键排序返回。
- `RegisterBuiltinCommands` 注册 `/system/bin/sh`、`/system/bin/ps`、`/system/bin/getprop` 与按 argv[1]
  分派 ps/getprop 的 `/system/bin/toolbox`。

## 不变量

- 应用进程的 kill(pid=本进程或既有 pid=0 路径) 由 syscall 接缝交给 signal runtime 的 shared
  pending，优先主线程、否则选未屏蔽的存活线程；不转成调用线程 tgkill。内置命令子进程、init
  与 pid≤-1 继续沿本模块既有 Kill 边界。ITIMER_REAL 归游戏进程的 signal runtime，内置命令
  不继承/触发 guest 定时器，也不获得 guest 信号 handler。

- 进程表固定含 init(1, uid 0, `/init`) 与应用进程（配置的 pid/ppid/uid，名称由 integration 设为包名）；
  虚拟 pid 取 2000..32767 中未用且未被 `reserved_id` 占用的号。命令退出时先释放 FD 表（管道读端随即见到
  EOF），再按处置保留 zombie 或自动回收，均唤醒等待者。孤儿转给 init，退出后自动回收。
- `SetApplicationChildHandler` 只接收应用的直接子进程事件。进程表锁内由上层登记信号并返回回收决定，
  回调不得重入进程表。锁外执行唤醒。未绑定时默认保留退出状态。失败的 Spawn 清理子表，不产生退出事件。
- 命令线程绑定自己的 FD 表，阻塞管道检查暂停与终止请求。写入无读端的管道使命令以 SIGPIPE 状态结束。
- ps 输出 Android 4.4 toolbox 表头与 `%-9s %-5d %-5d %-6d %-5d %08x %08x %c %s` 行格式，只列进程表中的进程；
  USER 为 root/system/u0_aN，VSIZE/RSS 以 KiB 计（应用来自注入的地址空间统计，其余为固定值），
  WCHAN/PC 为 0，状态为 R（ps 自身）/S/T（暂停）/Z。数字参数按 pid、其他参数按名称前缀过滤，`-` 选项接受但
  不生效并记账 `process.ps.option`。
- getprop 按 Android 4.4 toolbox 行为：无参数按键序输出全部 `[key]: [value]`；`getprop KEY [DEFAULT]`
  输出该值，属性未定义或为空时输出 DEFAULT（缺省为空行），退出码 0。
- sh 支持 `sh -c SCRIPT [NAME ARGS...]`、`sh FILE` 与读 stdin：单/双引号、反斜杠、`$NAME`/`${NAME}`/
  `$?`/`$$`/`$#`/`$0-9`、变量赋值、`< > >> >| n> n>&m n<&m`、管道 `|`、`;`/`&&`/`||`/换行与 `!`；
  内建 exit/cd/echo/true/false/`:`。找不到的命令输出 `sh: NAME: not found` 并以 127 退出，重定向失败
  以 1 退出。复合命令、子 shell、命令替换、here-document 报语法错误（退出码 2，记账 `process.sh.syntax`），
  `&` 按顺序执行并记账，不做通配展开与字段拆分。

## 支持边界

- 只运行注册命令；未注册的可执行文件（含 su 等）与未 root 手机一样返回 ENOENT。getprop 只读，
  不提供 setprop/watchprops；native `__system_property_*` 读取 integration 在 VM 建立时写入的同源快照。
  `/system/bin` 下不发布对应的 VFS 文件节点，`/proc/<pid>` 不列出虚拟进程。
- 仅内置命令支持协作式停续，不抢占宿主代码。wait4 仅报告终止状态，未实现 WUNTRACED、WCONTINUED、终端作业控制、进程组与会话。
