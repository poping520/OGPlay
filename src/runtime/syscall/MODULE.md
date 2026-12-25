# 子模块：runtime/syscall

## 职责

实现 Android ARM Linux syscall 目录、SVC bridge、ARM kernel helper、VFS syscall 适配，以及
exit/exit_group/clear-child-tid 所需的 guest 线程生命周期状态。

## 依赖

依赖 `cpu`、`memory`、`hal`、`runtime/vfs`、`runtime/net` 与 `runtime/process`；不得依赖 Bionic、JNI、
framework、execution 或 integration。

## 不变量

- `A32SyscallDispatcher::SetDiagnosticObserver` 在 `DispatchOutcome` 分类完成后发布 frame、
  result 与 progress；它与既有业务 observer 分离，未注入时不改变 syscall 行为。
- 未实现和未知 syscall 统一返回 `-ENOSYS` 并可观测。
- syscall 除 Linux 返回值外必须发布 watchdog 进展类别；正字节 read/pread/write/pwrite/sendfile 与
  真实驻留的 futex wait 为 advanced，查询、EOF/零字节、wake/yield、内存管理及默认均为
  idle。类别清单集中在 dispatcher，未知 family 禁止自动续期。
- guest 地址必须经受检内存访问。带 DexVM 的 Android 会话注入同一个纳秒 uptime；
  CLOCK_MONOTONIC、CLOCK_BOOTTIME 与 System.nanoTime 同源，CLOCK_REALTIME、
  gettimeofday 与 System.currentTimeMillis 共用会话的墙钟原点（生产会话为启动时的宿主 UTC，
  测试默认 `kAndroidWallEpochMillis`）加 uptime。独立 native 入口读取注入的 Clock。
- `clock_gettime`(263) 与 `clock_getres`(264) 共用时钟分类：0 REALTIME / 8 REALTIME_ALARM
  读墙钟，1 MONOTONIC / 4 MONOTONIC_RAW / 7 BOOTTIME / 9 BOOTTIME_ALARM 读统一 uptime，
  分辨率均为 1 ns。5 REALTIME_COARSE / 6 MONOTONIC_COARSE 分别读墙钟 / uptime，向下取整到
  `TICK_NSEC` 整数倍，分辨率也为 `TICK_NSEC`；`guest_thread_lifecycle.h` 的唯一模拟内核常量 HZ=250 推出 4 ms tick。
  2 PROCESS_CPUTIME_ID / 3 THREAD_CPUTIME_ID 读取共享线程状态的进程/当前线程 run_ns。
  负数编码继续由 classify_clock 校验 pid/type/线程位，按线程位选进程或线程；SCHED 返回原始
  纳秒，PROF 返回 user+system 的 tick 粒度值，VIRT 返回 user 的 tick 粒度值。getres 不变：
  SCHED 1 ns，PROF/VIRT 4 ms；不再记 syscall.clock_gettime.cpu_clock。
  负数 id 解码 pid 只接受 0、进程 identity.pid 或调用线程 tid；不查询宿主进程。
  fd 类型（低两位 3）、id≥10 与其他非法 id 返回 EINVAL。getres 的 NULL 输出对合法 id 成功，
  非 NULL 输出先校验完整 8 字节写权限，坏指针 EFAULT；非法 id 即使输出为 NULL 仍 EINVAL。
- 非固定 `mmap2` 按 Linux ARM 自顶向下布局，在 `[0x60000000,0xb7000000)` 内从高端调用 memory 的原子
  first-fit 映射，新映射通常紧贴已有映射下沿；该区耗尽后回退为 `[0x60000000,4 GiB)` 自底向上。
  依据真实账本避开已占区（包括 TLS/栈/PROT_NONE）及 owner 注入的保留窗口；无单调游标或独立空闲表，
  munmap 后空洞自动可复用，失败不消耗地址。brk 状态用独立锁串行化。
  上述为默认 `GuestMmapLayout::top_down`。进程选择 `legacy` 时对应 Linux 3.3 之前 ARM 唯一的布局：在
  `[0x40000000,0xbf000000)` 内自底向上 first-fit，耗尽返回 ENOMEM，不再回退。布局由绑定时传入、进程内不变，
  mmap2 与 mremap 共用 `PlaceGuestMmap`。
  非固定 hint 仍为可忽略建议；匿名私有 MAP_FIXED 调用 `ReplaceAnonymous` 原子替换，
  长度向上对齐到 4 KiB，成功返回请求地址；未对齐/非法参数返回 EINVAL，低地址 guard
  返回 EPERM，范围溢出或 backing 失败返回 ENOMEM。文件映射沿用相同选址/替换原语。
  guest MAP_FIXED 与任意保留窗口相交时，整次返回 ENOMEM 并以
  `memory.map_fixed_reserved_window` 记账，不提交或修改任何页；优先于文件快照读取。未注入窗口的独立 runner 保持原行为。
  brk 的宿主显式 Map 仍可在其保留窗口中扩展；munmap/mprotect/madvise 的语义不变。
- 匿名私有映射与 `/dev/zero` 私有映射都忽略 offset，支持任意有效保护位。
  `MAP_SHARED|MAP_ANONYMOUS` 按 Linux 3.4 shmem 实现：同一地址空间内每个视图（线程、进程内 fork）看到的页
  本就相同，页面用匿名内存，另记一条 `/dev/zero (deleted)`（设备 00:04、每次映射一个合成 inode、offset 从 0
  按拆分推进）区间供 `/proc/self/maps` 显示；mprotect 可增减执行，DONTNEED 保留其内容只清零私有匿名页，
  msync 成功。经 fd 的 `/dev/zero` MAP_SHARED 复用 shmem 路径，要求 fd 可读，初始 WRITE 另要求 fd 可写。
  mmap2 在区分匿名/文件映射前检查 pgoff 加对齐后页数的 32 位溢出，回绕返回 EOVERFLOW。
- 文件 mmap2 的 pgoff 单位为 4096 字节；PRIVATE/SHARED 支持 NONE、R、W（ARM 隐含 R）、RW。
  fd 必须可读，SHARED 初始 WRITE 还必须可写，否则 EACCES；非普通文件 ENODEV，坏 fd EBADF。
  rw fd 的 SHARED R 保留 writer，后续 mprotect 可以加写；只读 fd 的共享区间加写返回 EACCES。
  文件执行映射和 mprotect 加执行仍 ENOSYS；同节点重叠共享区间任一可写时 ENOSYS，
  重叠只读视图允许，但 mprotect 加写会重新检查别名冲突。
  在节点锁内一次读取尺寸与初始内容，尾页补零；失败不消耗地址或破坏固定目标。
  映射可覆盖 EOF 外整页，包括空文件或起点超过 EOF；这些页保留映射账目、实际权限为 NONE。
  区间另记请求保护位和 EOF 门控，mprotect 拆分区间并更新请求位，不能开放 EOF 外页。
  访问门控页沿 native 内存故障路径报告 `file mapping access beyond EOF (Linux SIGBUS)`、路径及文件 offset，
  不投递 SIGBUS，也不把它转成 SIGSEGV。PRIVATE 为捕获时快照；共享区间随节点增长开放新页、补零尾部，
  缩小时清零跨 EOF 页尾部、清零并关闭 EOF 外整页；重新开放时使用最近请求的保护位。
  所有共享区间登记 VFS 观察者并保活节点/backing；Write/WriteAt/Truncate/O_TRUNC 返回前按节点刷新映射，
  fd 写入只覆盖所写字节，尺寸增长同时填充新文件字节；rename 不改变映射的节点身份。
  SHARED rw 来源在 msync、munmap、固定覆盖前，以及 VFS 读取、变更或落盘节点前，仅把与节点不同的
  字节段写回；不扩展文件，EOF 后的尾页不写回，PROT_NONE 页也写回。普通 fd 写入不会被旧页反向覆盖。
  观察者在无 VFS 锁时进入，锁序为 mapping_mutex → node → VFS metadata。
  fd 变更的外部 guard 从写回持有到通知刷新结束；注册代际检查关闭首次 mmap 与在途变更的竞争窗口。
  mapping_mutex 可同线程递归以容纳同节点多只读视图的通知及读屏障；WriteMapped 不触发屏障/通知，避免互相重入。
  文件绑定通过 dispatcher 共享间接状态提供同一个 VFS，先后绑定次序均支持。
  Java Posix.mmap/munmap/msync 和 native syscall 共用同一进程映射入口、地址空间、VFS fd 和区间账本。
  所有文件映射捕获打开节点的规范 guest 路径及 guest device/inode，另存字节 offset 与共享属性；
  关闭 fd 不影响记录，rename 后继续报告捕获时路径。部分 munmap/MAP_FIXED/mprotect 拆分推进右段 offset。
  `GuestMemoryMappings::describe` 在映射锁内返回按地址排序的值快照，不暴露内部状态；
  munmap/固定覆盖先准备拆分，再提交内存与区间账本，最后区间退役释放节点保护。
  msync 校验对齐和标志，匿名私有、shmem、PRIVATE/只读共享文件区间成功，可写共享区间回写。
  MS_INVALIDATE 不逐出内容，遇 mlock 页 EBUSY；空洞跳过，其余区间仍处理，最终 ENOMEM。
  MapAnywhere/ReplaceAnonymous 当前清零整个映射，宿主物理内存会随 mapsize 实际触碰；
  VFS 临时快照预算只计本次复制的文件字节，EOF 外长度不计入该预算。
  mmap2 接受本模型无可观察差异的提示位 DENYWRITE/EXECUTABLE/LOCKED/NORESERVE/POPULATE/
  NONBLOCK/STACK（bionic pthread 栈带 NORESERVE）；GROWSDOWN、HUGETLB 与未知位 ENOSYS 记账。
  私有快照复制在节点锁内完成，并发 VFS 写入等待该锁，不返回映射 EBUSY。
  madvise 的 advice 0–4、12–15 只要求范围已映射，与页保护无关；DONTNEED 清零匿名页并保持原有保护属性；与文件映射
  区间重叠的 DONTNEED 返回 ENOSYS 记账（Linux 从文件重填，快照无来源），其余 advice 如实成功。
- memory 登记的 provider 保护范围：munmap/mprotect、madvise DONTNEED 和 MAP_FIXED 任意部分重叠均返回
  `-EPERM` 并由 owner ledger 记账，整次操作不改映射。mremap 检查原区与 FIXED 目标，
  命中保护范围同样 EPERM；检查覆盖整段原区，即使缩小或等长也不绕过 provider 策略。
  errno 沿用本模块低地址/策略拒绝 EPERM、非法参数 EINVAL 的约定。
- ARM mremap(163) 以 Linux 3.4 do_mremap 为语义依据，整次持映射锁。长度按 ARM 32 位
  PAGE_ALIGN 向上对齐至 4 KiB；未知 flags、原地址未对齐、新长度为零、FIXED 缺 MAYMOVE、
  FIXED 目标未对齐/越界/与原区相交返回 EINVAL。返回地址按 bit_cast<int32_t> 编码，只有
  -4095..-1 为 errno。匿名私有与 /dev/zero 私有支持缩小、原地增长、MAYMOVE 和 FIXED 搬移。
  非 FIXED 缩小/等长不校验 VMA，复用 munmap 尾部卸载（空洞无操作），等长直接返回原址。
  VMA 近似为连续已映射、同保护、同锁定状态且同种类的最大区间：匿名私有、同一文件映射记录或同一 shmem
  记录。扩大/搬移的源地址未映射或旧长度越过该 VMA 返回 EFAULT；FIXED 缩小时仅校验保留前缀。
  文件 pgoff 加扩大后页数回绕返回 EINVAL。只有原区延伸至 VMA 尾部且增长区空闲、不越界、
  不碰保留窗口时原地 Map，补零并继承 VMA 保护；否则无 MAYMOVE 返回 ENOMEM，带 MAYMOVE
  复用 mmap2 的进程布局选址，通过 memory 原子搬移；只移动 VMA 中指定的源片段。
  FIXED 目标低地址 guard 返回 EPERM，保留窗口返回 ENOMEM 并记 memory.map_fixed_reserved_window。
  文件与 shmem 的非 FIXED 缩小/等长沿用 munmap，包含记录拆分、SHARED RW 写回与读保护释放；
  扩大或搬移 ENOSYS，分别记 syscall.mremap.file / syscall.mremap.shmem；old_len 为零的复制
  语义 ENOSYS，记 syscall.mremap.duplicate。PR_SET_VMA 注解仍只追加，搬移不清理或迁移注解。
  VM_LOCKED 随源页搬移并扩展至增长页；扩大后 locked_vm 超过 RLIMIT_MEMLOCK 返回 EAGAIN，
  不记未实现。缩小/目标覆盖同步退役锁页；RLIMIT_AS 无限，不实施 may_expand_vm 限额。
  Linux mremap_to 先卸目标与缩小尾部再校验源，失败可丢映射；OGPlay 先完成校验和准备，
  再提交替换，校验或 backing 失败保留目标与原区，此差异仅在出错路径可观察。
- `read/write/pread64/pwrite64` 共用 `file_transfer.h`，以 64 KiB 临时缓冲分块，
  不再因请求超过 16 MiB 返回 `-EINVAL`；单次请求截到 `0x7ffff000`。
  短传输即停止，后续块的内存/VFS 错误返回已完成字节，首块错误返回 errno。
  定位 IO 沿用 seek/restore（不承诺并发原子性），错误路径同样恢复原 offset。
- `lseek`(19) 结果超出 32 位返回 EOVERFLOW；`_llseek`(140，bionic lseek64) 按高/低字拼有符号
  64 位偏移，whence 超过 SEEK_END 或目标超出 loff_t 返回 EINVAL，其余 errno 来自 VFS Seek；
  结果以小端 8 字节写回，同 Linux 先移动位置再写回，写回失败返回 EFAULT 且位置已改变。
- API 19 `nanosleep` 受检读取 32-bit timespec；绑定 signal runtime 时，未屏蔽信号或线程退出
  可中断 host 等待，返回 EINTR，按需写回剩余 timespec；信号留给目标 CPU 安全边界投递，
  SA_RESTART 不重启睡眠。成功时不访问 remainder。只有实际等待后报告 advanced，
  零时长、等待前中断及参数错误为 idle；宿主等待计时使用统一 Clock，不推进 guest ticks。
  可选睡眠记账回调在等待结束后收到实际睡眠时长（中断时为已睡部分）。futex WAIT 的可选
  超时记账回调只在非零超时到期时收到该超时；被唤醒、值不符与零超时不上报。
  可由进程 owner 注入非零睡眠准入回调，在实际 sleep 前拒绝超出退出预算的请求；
  控制失败原样展开，不伪造睡眠成功，默认无回调时语义保持。
- API 19 futex wait 的 timeout 是 guest 32-bit 相对 timespec，清理 scope 可施加更短的时限；超时返回 `-ETIMEDOUT`，
  非法 timespec 与坏指针分别明确返回 `-EINVAL`/`-EFAULT`。
- guest `mmap/mprotect` 可表达解释执行所需的逻辑 RWX；AddressSpace 的宿主 backing 不授予
  execute。`ARM_cacheflush(start,end,0)` 验证范围已映射；SVC bridge 对成功的非空范围
  调用 `Cpu::InvalidateCodeRange`，发布到同进程所有代码缓存后才恢复 guest。非法请求
  和空范围不失效缓存；解释器直接取指。见 [ADR-0088](https://github.com/poping520/OGPlay/blob/6beee68524f76d4a90e4957c9433171f30784425/docs/adr/runtime.md#adr-0088)。
- ARM kuser v5 提供真实 DMB 屏障、32/64 位 compare-exchange 及 TLS；compare-exchange
  包含前后屏障，失去 reservation 时重试，r0 为零且 C=1 当且仅当交换成功。
  64 位入口使用自然对齐目标和 guest 栈，保存非 clobbered 寄存器；访存错误保留 CPU fault。
- `pipe`/`pipe2` 必须先验证完整两元素输出数组，再原子创建 VFS descriptor pair；发布失败回收
  两端，不泄漏半完成状态。
- `inotify_init`(316)、`inotify_add_watch`(317)、`inotify_rm_watch`(318)、`inotify_init1`(360)
  随 BindAndroidFileSyscalls 装配（syscall_inotify.cpp），会话/headless/NativeActivity 共用。
  init1 仅接受 ARM IN_NONBLOCK(04000)/IN_CLOEXEC(02000000)，其他位 EINVAL；路径经共享
  guest_path_reader 读取，坏指针 EFAULT，其余错误直接转换 VFS errno（EBADF/EINVAL/
  ENOENT/EACCES/ENOTDIR/EMFILE/ENOSPC）。事件 ABI 与队列语义归 VFS。
  描述符对象的 read 单次进入对象，不因恰好填满 syscall 暂存缓冲再次阻塞；允许短读。
  ioctl FIONREAD/FIONBIO/TCGETS 经公共描述符 binder 随文件绑定，独立 file runner
  同样可查询 inotify 队列；fstat64 使用对象可选完整 mode，inotify 为 0600、无 S_IFMT。
- `eventfd`(351)/`eventfd2`(356) 随 BindAndroidFileSyscalls 装配（`syscall_eventfd.cpp`，poll 组），
  会话/headless/NativeActivity 共用宿主描述符对象，语义依据 Linux 3.4 fs/eventfd.c。
  eventfd 等价 eventfd2(initval,0)，initval 为 u32；eventfd2 仅接受 SEMAPHORE(1)、
  NONBLOCK(04000)、CLOEXEC(02000000)。VFS 管理 fd、dup/fork 共享计数器与 fd CLOEXEC，
  每次 IO 使用打开描述当前的 O_NONBLOCK（可由 F_SETFL 修改）。读写至少 8 字节，每次仅传输
  前 8 字节小端 u64；普通读取出全部并清零，SEMAPHORE 读返回 1 并减 1。写累加，UINT64_MAX
  返回 EINVAL，不能使计数超过 UINT64_MAX-1；写 0 合法。空读/溢出写非阻塞 EAGAIN，
  否则先取 VFS 就绪代数再检查条件、按至多 10ms 片等待同一代数变化并复查中断。
  阻塞 IO 的信号中断沿用 pipe 的 SA_RESTART 规则，线程退出仍返回 EINTR。
  读写成功及最后关闭均通知就绪；不引入关闭后的特殊 IO 语义。
  count>0 可读，count<UINT64_MAX-1 可写，保留 count==UINT64_MAX 的错误位供现有 poll/select/epoll
  映射。fstat64 mode=0600（无 S_IFMT），proc fd 链接为 anon_inode:[eventfd]；无 fdinfo count。
  Available 保持 nullopt，公共 FIONREAD 返回 ENOTTY；lseek 沿用 VFS 对象路径。
- `poll`(168)/`ppoll`(336) 随文件绑定装配（`syscall_poll.cpp`），共用同一 VFS 与诊断端点表。
  先整表受检读入（nfds 上限 1024，超出 EINVAL，坏表 EFAULT），每轮先取 VFS 管道就绪代数再
  评估，未就绪时在该代数上等待，pipe 写入/关闭即时唤醒，不丢通知。pipe 按 PipePollEvents
  映射 POLLIN|RDNORM、POLLOUT|WRNORM、POLLERR、POLLHUP（挂断时读端同报 POLLIN）；其他 VFS fd
  报 DEFAULT_POLLMASK；未打开 fd 报 POLLNVAL；负 fd 跳过；端点按访问模式报读/写。结果按
  events|ERR|HUP|NVAL 掩码，只回写各项 revents。已就绪优先于信号；否则绑定 signal runtime 时
  未屏蔽 pending 信号或线程退出返回 EINTR，按 10ms 片复查。超时与 owner 时限沿 futex WAIT：
  到期且请求超时非零时调用 account_timeout，owner 时限先到按普通超时返回、不记账。只有实际
  等待后报告 advanced。ppoll 受检读取 32-bit timespec（NULL 无限、非法 EINVAL），返回时回写
  剩余时间；非空 sigmask 需 sigsuspend 式换掩码，返回 ENOSYS 记账。
  `_newselect`(142) 与 epoll(250/251/252/346/357) 共用同一掩码与等待：select 按 Linux POLLIN/OUT
  集合回写三个 fd_set 与剩余 timeval，未打开 fd 返回 EBADF。epoll 实例是 VFS 描述符对象，兴趣表
  按创建表的 fd 号登记（ARM EABI epoll_event 16 字节、data 在偏移 8）；普通文件/目录 EPERM，
  关闭的 fd 不再上报；EPOLLONESHOT 上报后停用，EPOLLET 按电平触发上报（排空到 EAGAIN 的调用方
  不可区分）；epoll_pwait 非空 sigmask 返回 ENOSYS 记账。
- `BindAndroidSocketSyscalls`（`syscall_socket.cpp`）把 ARM socket(281)–recvmsg(297)、accept4(366)
  绑定到 `runtime/net` 栈；socket 与 VFS 文件同表，read/write/close/poll/dup 通用。
  sockaddr/msghdr/iovec 全部受检读写，单次传输上限 256 KiB（可返回短计数），地址按 Linux
  move_addr_to_user 截断后回写完整长度；sendmsg 的 SCM_RIGHTS 等辅助数据 EOPNOTSUPP。
  文件绑定提供的 ioctl 支持 FIONREAD/FIONBIO，TCGETS 返回 ENOTTY，其余 ENOSYS 记账。network 组与 file/poll 组
  一样在分派时绑定 FD 表与信号中断谓词。
- 线程状态只能按 running → exit-requested → exited → reap 前进。exit-requested 必须持久保存
  来源（host/exit/exit_group）、requester、退出码和 syscall PC/LR；进程组退出的每个受影响
  线程共享同一请求事实，供即时错误与后续诊断读取。宿主失败通知可由已 exited 但未 reap
  的线程发起，终止其余存活线程；syscall 来源仍要求活跃调用者，已退出状态不回退。
- 进程 signal runtime 共享 dispositions 与 shared_pending，按线程保存 mask/private pending/
  备用栈；旧与 RT action/suspend/return ABI 独立编组。tkill 只接受当前进程活跃 TID，
  tgkill 额外校验当前 PID，仍只进入线程私有 pending；kill 本进程进入 shared_pending。
  两类标准信号在各自集合内合并，保留首次来源。共享信号首选未屏蔽且 running 的主线程，
  否则按 curr_target 在线程身份顺序轮转；全屏蔽时滞留共享集合，解除屏蔽/目标退出后重选。
  仅选中线程将共享 pending 纳入 Ready/Deliverable（不以宿主调度决定归属）。安全边界先取
  本线程私有 pending，再取 shared pending；sigpending/rt_sigpending 返回两者并集与 blocked
  的交集。mask 更新、线程退役及发送后通知等待谓词，sigsuspend/futex/poll/sleep 同源中断。
  保留原 syscall/PC/LR 归因，kill 不再递归改写成 tgkill。发送成功后在状态锁外通知 SetSendObserver，
  供上层唤醒停在宿主等待里的目标线程；Deliverable 只对运行中且未屏蔽的 pending 为真。标准信号合并，
  由目标线程安全边界投递，禁止发送方改写目标 CPU。细节与未支持边界见
  [ADR-0079](../../../docs/adr/runtime.md#adr-0079)。SIGABRT 与 SIGALRM 默认终止整个线程组，
  exit_request 的 signal_source 区分 thread/kill/itimer，原 origin 仍为 signal_termination。
  kill 的 RT siginfo 为 SI_USER、guest pid/uid；定时器 SEND_SIG_PRIV 为 SI_KERNEL、pid/uid=0。
  已支持标准信号沿原默认忽略（17/23/28）或终止行为，不模拟 core dump；实时队列和应用自身的作业控制
  （18..22）仍 ENOSYS，未实现 rt_sigqueueinfo。
- 应用的直接虚拟子进程经共享 pending 投递 SIGCHLD，标准信号合并保留首次事件。
  RT siginfo 含 CLD_EXITED/KILLED/STOPPED/CONTINUED、子 pid/uid 和解码后的退出码或信号号，CPU 时间为零。
  退出时 SIG_DFL 保留 wait 状态，显式 SIG_IGN 自动回收且不发通知。SA_NOCLDWAIT 自动回收并保留
  通知语义。默认处置下主线程已屏蔽的 SIGCHLD 可留待解除屏蔽，重新设置 SIG_DFL 或 SIG_IGN 清除 pending。
  SA_NOCLDSTOP 仅抑制停止和继续通知，不影响终止、回收或唤醒等待者。
- Java handler 投递沿既有 bridge 边界：已准备 native 上下文的线程可在执行/等待安全边界运行
  handler；只有生命周期 TID、尚无 native 上下文的 Java-only 线程可持有共享 pending，但 handler
  延后到 native 上下文可用。本次不扩展其惰性上下文准备协议；默认组终止不依赖 native 上下文。
- 同步 SIGILL 仅投递给未屏蔽的用户 handler，与异步信号共用帧和 flags 语义。RT siginfo
  为 ILL_ILLOPC 并携带故障地址，保存故障 PC/CPSR，不消费异步 pending 或触发默认终止。
- 同步 SIGSEGV 适用于所有 guest 代码的数据访问故障，投递条件与 SIGILL 相同：RT siginfo 为
  SEGV_MAPERR/SEGV_ACCERR 和出错地址，sigcontext 填 trap_no、error_code（页级 DFSR 与写位）和
  fault_address。未对齐、取指、宿主函数内的访存故障及文件 EOF 门控页保留原 CPU fault 诊断。
  guest 首次成功安装 SIGSEGV 用户 handler 时，bridge 在恢复 guest 前要求 CPU 后端保留精确寄存器现场，
  此后不撤销；从未安装 handler 的进程不承担该开销，其故障诊断中的寄存器可能滞后。
- signal return 通过 syscall outcome 显式恢复整个 CPU 状态，bridge 不再覆盖其 r0。
  返回无宿主活动帧依赖，从当前 8 字节对齐 SP（RT 为 SP+128）读取 guest ucontext/VFP 和掩码，
  TLS、线程身份沿用 syscall 入口。坏帧明确失败。备用栈按 ARM 的 `base < SP <= base + size` 判定，
  siglongjmp 可直接离开。rt_sigreturn 按恢复后的 SP 应用 uc_stack，配置被拒时保留原栈并继续返回，
  读取 uc_stack 失败仍按坏帧处理。
  嵌套由可写栈空间限制，栈溢出报告信号、线程和地址。clone mask 继承与线程退役由上层通知。
- 进程保留最近 8 次成功同步投递的 CPU 停止现场，线程退役不清除。按线程和 ucontext 地址
  标记已观察到的 sigreturn，仅供诊断。有 logger 时前 8 次逐条记录，此后只记录累计数为 2 的幂的投递。
- ARM `sigaction` 与 `rt_sigaction` 按 Linux 3.4 原样保存并回读全部 `sa_flags`，未知位不导致注册失败。
  SIGKILL/SIGSTOP 只允许查询。SA_RESETHAND 仅重置 handler；SA_RESTORER 将自定义地址原样写入 LR，
  执行权限由实际取指检查。
  SA_NOCLDSTOP 与 SA_NOCLDWAIT 仅作用于 SIGCHLD。
- 信号通知不制造 futex WAKE token。系统调用通过 A32SyscallOutcome 声明重启策略，默认不重启。
  wait4（不论 rusage）和未传超时的 futex WAIT 允许重启。仅当有 CPU 现场且投递的处理器设置了
  SA_RESTART 时，在信号帧中恢复 SVC 地址与原参数。信号在投递前被丢弃时直接重试可重启的调用。
  带 guest 超时的 WAIT 和普通中断保留 EINTR。
  sigsuspend 退出请求可取消。
- fd 0/1/2 与 `/dev/log/*` 是装入 VFS FD 表的流端点（按 kind 识别本层端点），随 dup、dup2、close
  与虚拟进程继承；stdin 是 EOF 端点，stdout/stderr 的 `write`/`writev` 先受检搬运 guest bytes，再以
  写入线程交给上层 sink；经 VFS 写入（内置命令）的端点字节以线程 0 进入同一 sink。单次 payload
  上限 1 MiB，iovec 上限 64；close 后返回 EBADF，不提供端点的 fstat/终端 ioctl，lseek 为 ESPIPE。
- 每次 file/poll 组分派都按 `descriptor_table_binding` 为调用线程绑定 VFS FD 表（vfork 子进程用其
  子表），阻塞管道 IO 以 signal runtime 的 Pending 作为中断谓词。read/write、writev、sendfile(64)
  仅在管道或 eventfd 报告可重启中断且累计传输为零时允许 SA_RESTART，已有进度则返回短计数。
  不通过 fd 号重查对象类型。inotify、socket 的普通 EINTR 保持原样。
- `BindAndroidProcessSpawnSyscalls`：vfork(190) 与 fork(2) 都在调用线程上进入子进程模式：保存父
  A32 状态与信号掩码，分配虚拟 pid 并复制 FD 表，返回 0；子进程与父进程共享同一 guest 内存。fork
  另按 TLS 槽 1 指向的 API19 `pthread_internal_t.attr` 栈基址/大小保存调用线程 `[sp, 栈顶)`（上限 8 MiB），
  恢复父进程前写回，使父进程的 fork() 栈帧与 TLS 不受子进程影响；子进程在 exec 前对堆和全局变量的写入
  父进程仍可见，记账 `syscall.fork.shared_memory`，栈界无法确定时不保存并记账 `syscall.fork.unknown_stack`。
  子进程模式下 getpid/getppid 返回子/父 pid，gettid 不变，
  期间送达的信号按该线程现有规则投递。execve(11) 受检读取路径与 argv/envp（共 1024 项、128 KiB），
  相对路径按 VFS cwd 解析；未注册命令等失败返回 -errno 且子进程继续执行；成功后关闭 cloexec、启动
  内置命令并以 `restored_state` 恢复父状态，r0 为子 pid。子进程模式下 exit/exit_group 结束子进程并
  同样恢复父进程，不终止父线程。非子进程调用 execve 返回 ENOSYS。wait4(114) 阻塞等待子进程（WNOHANG、
  EINTR、ECHILD），仅收集到子进程时回写状态并清零 rusage；kill(37) 发给本进程时进入 signal runtime 的共享 pending；发给虚拟子
  进程走内置命令的协作停续或终止，init 为 EPERM，pid ≤ -1 为 EPERM/ESRCH。clone 的 CLONE_VFORK 未接入。

## 调度、线程属性与 prctl

`GuestThreadLifecycle` 是 guest 调度与 nice 的唯一状态源：每个 running TID 保存 policy、RT priority、
reset_on_fork、nice、cpus_allowed、16 字节 comm 与 PDEATHSIG；初始 NORMAL/0/false、nice=0。owner 经
`thread_state_binding` 显式注入，绑定顺序不影响 handler；无 DexVM 的 headless 与 NativeActivity
沿同一生命周期入口装配。Java 只分配身份时也登记生命周期，不分配 CPU/TLS/JNI；准备 native
上下文时沿用该状态。活跃判定与 tkill 同为 lifecycle 的 running 状态；pid/tid 0 为调用线程，
本进程 PID 对应内部主线程身份，其余只接受活跃 TID，不查询宿主。

ARM sched_setparam/getparam/setscheduler/getscheduler(154–157)、get_priority_max/min(159/160)
按 Linux 3.4 kernel/sched/core.c 校验：NORMAL/BATCH/IDLE 的 priority=0，FIFO/RR 为 1..99；
非法策略/priority、负 pid、NULL param 为 EINVAL，坏非 NULL 指针 EFAULT，未知/退役线程 ESRCH。
普通应用无 CAP_SYS_NICE，权限取 kGuestResourceLimits：RTPRIO=0 禁止进入 RT，离开 IDLE 受
can_nice 检查，不能清除已有 reset_on_fork；getparam 只写一个 int。clone 继承调度/nice/comm，
reset_on_fork 按 sched_fork 使 RT 回落 NORMAL/0、负 nice 归 0，并清除子线程 reset 位；PDEATHSIG
在 clone 清零。CompleteExit 清除属性，Reap 删除状态。不驱动宿主调度器或线程名。

getpriority/setpriority(96/97) 与 Java Process 优先级共用该 nice。PRIO_PROCESS 按 TID，
PGRP/USER 的 who=0 或本进程 pgid（identity.process_id）/uid 匹配全部 running 线程，其他 ESRCH；
nice 钳到 [-20,19]，降低 nice 按 RLIMIT_NICE=40 判断；get 返回匹配集中最大的内核原始值
20-nice，Bionic 自行换算。Thread.setPriority 不联动 nice；sched_rr_get_interval(161) 未实现。

prctl(172) 保留 PR_SET_VMA；SET/GET_NAME 最多读 15 字节/写完整 16 字节，尾部 NUL。
主线程 comm 初始取应用进程名，ROM Process.setArgV0 同步；长度 ≥16 取末 15 字节，来源为
API19 frameworks/base/core/jni/android_util_Process.cpp 的 setArgV0→libcutils set_process_name
规则（system/core 不在本地参考树）。Java Thread 的 Dalvik setThreadName 尚未同步 comm；
`/proc/self/task/*/comm` 不实现，Bionic 为其他线程改名时 ENOENT。
DUMPABLE 为进程共享状态，初始 0，仅可设 0/1：依据 API19 Zygote 非 debugger 分支和
kernel/cred.c→fs/exec.c 的 suid_dumpable=0。PDEATHSIG 为每线程 0..64，父进程 zygote 永不退出，
不触发信号。TIMING 仅 STATISTICAL。Linux 3.4 ARM 的 UNALIGN/FPEMU/FPEXC/ENDIAN/TSC 宏
及未知选项 EINVAL，不记账；认识但未实现的 KEEPCAPS、SECCOMP、CAPBSET、SECUREBITS、
TIMERSLACK、PERF_EVENTS、MCE_KILL、SET_MM、CHILD_SUBREAPER 返回 ENOSYS，记
`syscall.prctl.<十进制选项号>`；保留 switch 直接执行的 MCE 参数 EINVAL 检查。

## 身份、CPU 亲和性与 sysinfo

getresuid32(209)/getresgid32(211) 按 Linux 3.4 kernel/sys.c 依次写三个 32 位值，
real/effective/saved 均来自 AndroidProcessIdentity 的 uid/gid；后一次写入 EFAULT 保留先前写入。

sched_setaffinity/getaffinity(241/242) 的核数由 owner 从 GuestCpuEnvironment 注入，
与 /proc/cpuinfo、/sys/devices/system/cpu 同源；模拟设备 possible/present/online/active 均为
[0, cores)，nr_cpu_ids=cores（1..32）。按此设备推出 NR_CPUS≤32、ARM BITS_TO_LONGS×4，
cpumask_size=4 字节。初始 cpus_allowed 表示全部设备 CPU，随 clone 继承并随线程退役清理。
set 读取 min(len,4) 字节，短掩码补零，与设备 cpuset/active 相交；无交集 EINVAL。
get 要求 len×8≥nr_cpu_ids 且 len 为 4 的倍数，只写 cpus_allowed & active 的 4 字节并返回 4；
剩余字节由 Bionic 包装清零。线程定位沿已有 sched 规则，未知或非 running TID 为 ESRCH，
坏指针 EFAULT。此状态只影响 guest 查询，不调用宿主 affinity，不改变并行度限制。
未注入 CPU 事实返回 ENOSYS，分别记 syscall.sched_setaffinity.device_facts /
syscall.sched_getaffinity.device_facts。

sysinfo(116) 编组 ARM32 linux/sysinfo.h 的 64 字节：uptime@0、loads@4、totalram@16、
freeram@20、sharedram@24、bufferram@28、totalswap@32、freeswap@36、u16 procs@40、
u16 pad@42、totalhigh@44、freehigh@48、mem_unit@52、末尾 8 字节补零。
uptime 来自时间 binding 的统一 uptime（与 CLOCK_BOOTTIME 同源），纳秒余数向上进 1 秒。
owner 注入与 /proc/meminfo 相同的 GuestMemorySnapshot，total/free/buffers 分别报告
MemTotal/MemFree/Buffers；shared/swap/high 为 0。按 do_sysinfo 的全量缩放：总 RAM 字节
可用 u32 表达时 mem_unit=1，否则保留内核页单位（4096），内存字段除以该单位。
loads=0、procs=本进程 running 线程数，是模拟值；不查询宿主负载或进程数。
缺内存、uptime 或 lifecycle 事实返回 ENOSYS，记 syscall.sysinfo.device_facts；坏指针 EFAULT。

## 进程 ITIMER_REAL

setitimer/getitimer(104/105) 随统一时间 binding 装配，REAL(which=0) 由 GuestSignalRuntime
拥有的 GuestRealTimer 持有 expiry（会话 Clock uptime 纳秒）与 interval；与 Java AlarmManager
无关。虚拟子进程的宿主内置命令不复制或驱动它，fork 子模式不另建真实定时器。
which=1/2 均 ENOSYS，outcome.unimplemented_id 分别为 syscall.setitimer.virtual/.prof 或
syscall.getitimer.virtual/.prof；其他 which EINVAL。CPU 时间已具备逐线程 utime/stime 与进程
汇总，VIRTUAL/PROF 可基于该记账实现，本任务仍未支持。

ARM itimerval 为 16 字节（interval.sec/usec、value.sec/usec，各 s32）；set 先完整读取新值，
两个 timeval 均要求 sec≥0、0≤usec<1000000，否则 EINVAL。NULL value 等价全零；value 为零
解除并清 interval。非零 value 相对当前 uptime 布防；ovalue 返回修改前的剩余值/interval，
按 Linux 在定时器改变后复制，坏 ovalue EFAULT 不回滚新定时器。get 的 NULL value 先 EFAULT，
其余坏指针也 EFAULT。正剩余纳秒截成微秒；已到期而共享 SIGALRM 尚未出队时按 Linux
`itimer_get_remtime`（hrtimer 已 INACTIVE）报告 0，周期定时器在出队时才重新布防。

首次非零布防才创建一个进程级宿主辅助线程；它没有 guest TID/CPU/JNI，不运行 guest 代码，
不绑定 CPU 记账，不发布 watchdog progress。条件变量按至多 10ms 片复查统一 Clock，Clock
暂停/步进/倍率决定到期，宿主等待时长只决定复查节奏。set 修改时 notify；NotifyClockChanged
允许 Clock owner/定向夹具立即唤醒。到期只经公开 SendProcess 接口发 SIGALRM，不修改目标 CPU。
Linux 3.4 it_real_fn 返回 HRTIMER_NORESTART，周期重载在 shared SIGALRM 出队后按 hrtimer_forward
从旧 expiry 跳到 now 之后的首个间隔；错过多周期只保留一个标准信号，不累计回补。信号若被
忽略不排队；解除不撤回已 pending 的 SIGALRM。SIG_IGN 与默认动作沿信号契约。

timer 与信号状态锁分离：到期先标记 callback 在途，在 timer 锁外送信号；set 等在途 callback
结束后再替换，shared SIGALRM 出队在信号锁外 forward，避免互相反向取锁。异常保存在 timer
中，由后续查询/设置显式展开。ShutdownTimers 先停止、唤醒并 join，幂等且禁止重新布防；
进程 BeginTeardown/Stop 与 rootless/native/headless 析构都接入，GuestSignalTimerScope 在依赖
退役前处理构造失败展开。Clock/lifecycle/futex 及观察者须存活到 shutdown 返回。当前没有完整
运行进程/定时器快照恢复协议，不序列化 helper；内存快照不改变此进程状态，不另造宿主时间基准。
Bionic alarm() 原样经 setitimer 工作，旧剩余秒数按 alarm.c 对非零微秒向上取整。

## guest CPU 时间与资源用量

`GuestThreadLifecycle` 与 sched/nice/comm/affinity 同源持有每线程 CpuTimeAccount，创建初值为 0，
不继承父 CPU 时间。native runner 与 Java execution 经已有 token→TID 映射绑定该账户；线程
尚未执行时不累计，CompleteExit 冻结并并入进程已退出总量，Reap 不丢失该总量。进程读数为
活跃线程与已退役线程之和。时间来自 BindAndroidTimeSyscalls 注入的同一 Clock uptime，
不读取宿主 CPU 时间，不新增 HAL 时间源；缺登记的独立宿主调用不记账。

syscall dispatch 用 SystemCpuScope 标记 handler，阻塞点用 base off-CPU 原语；其余执行时长
归 user。原始 run_ns/user_ns/system_ns 为纳秒，CpuTime/CpuTicks 可供后续 CPU timer 直接复用。
HZ=250 与 COARSE/CPU PROF/VIRT 分辨率共用一份常量。CpuTicks 按 Linux 3.4 task_times /
thread_group_times 将 run_ns 截成 tick，再按原始 user/system 比例拆分，分别保留前次最大值，
保证单调。阻塞覆盖与未覆盖点见 base MODULE；不模拟 runnable 线程多于核数时的分时，
未覆盖的宿主等待会使 CPU 时间偏高。ITIMER_VIRTUAL/PROF 尚未实现。

times(43) 的可空 tms 指针写 16 字节 ARM32：进程 scaled utime/stime 由 HZ=250 换算到
USER_HZ=100，cutime/cstime 为 0（虚拟子进程只运行宿主内置命令，不计 guest CPU）。返回值
按 Linux jiffies_64_to_clock_t：jiffies_64 初值是零扩展 u32(-300*HZ)，再加会话 uptime 的
kernel ticks，乘 TICK_NSEC/10ms 后截成 32 位；不抵消 INITIAL_JIFFIES。允许成功值落在
-4095..-1，outcome.force_success 避免把其中 -ENOSYS 误记账，返回寄存器仍照实保留原始值；
API19 ARM Bionic times.S 依旧按该寄存器的 errno 范围判断，不另改 guest 包装器。

getrusage(77) who 只接受 SELF(0)/CHILDREN(-1)/THREAD(1)，其他 EINVAL。先完整预检 72 字节
ARM rusage（坏指针 EFAULT），utime/stime 为 scaled ticks 转 timeval（秒/微秒）；CHILDREN
全零。ru_maxrss（KiB）近似为查询时观察到的 guest ARM 映射页数峰值，与现有虚拟提交内存
快照的 ARM 部分同源，不含托管 Java 堆或宿主 RSS；采用原子最大值，后续 unmap 或忙快照
不降低已知峰值，不保证捕获两次查询间的短暂峰值。无事实初值 0。其余 rusage 字段
（包括 nvcsw/nivcsw、fault、块 IO 等）固定 0，不伪造真实内核统计。

## 锁定内存

mlock/munlock/mlockall/munlockall(150..153) 按 Linux 3.4 mm/mlock.c 维护 guest 锁页集合，
locked_vm 直接取集合页数。与映射账本共用 mapping_mutex；munmap、MAP_FIXED 覆盖、brk 收缩、
mremap 缩小/搬移/增长在同锁内更新。只改变 guest 状态，不调用宿主 mlock。
start 向下页对齐、len 连同页内偏移用 ARM32 PAGE_ALIGN 对齐；回绕遵循 32 位无符号运算。
RLIMIT_MEMLOCK 来自 kGuestResourceLimits（64 KiB），非零满足 can_do_mlock。
mlock 先按整段页数加 locked_vm 检查，不扣已锁重复页；超限 ENOMEM。逐页应用时遇空洞 ENOMEM，
已完成前缀保留；munlock 解除锁定。DONTNEED 遇到锁页 EINVAL，不丢锁页状态。
mlockall 的零/未知 flags 为 EINVAL；CURRENT 的 total_vm 超限 ENOMEM，否则锁定现有页。
需要 FUTURE 语义而通过前置检查时返回 ENOSYS，记 syscall.mlockall.future，不留下状态；
尚未支持后续 mmap 自动 VM_LOCKED 及其超限 EAGAIN。munlockall 清空锁页。
既有 mmap MAP_LOCKED 提示仍不建立锁页；此任务不扩展该映射分支。

## sendfile 与所有权

sendfile(187)/sendfile64(239) 经 file_transfer.h 共用 64 KiB 分块缓冲与 MAX_RW_COUNT 上限。
in 必须可读、out 必须可写（EBADF）；普通文件按定位读取，非定位输入的显式 offset 为 ESPIPE，
非普通输入（pipe/socket/字符设备/目录等）按 splice_direct_to_actor 返回 EINVAL；不新增输入
splice 后端。有数据传输时 O_APPEND 输出 EINVAL。显式 offset 分别是有符号 32/64 位，受检读入并在结束时
写回（包括传输错误），不改变 in 的 f_pos；NULL offset 只按 out 实际接受字节推进 in 的 f_pos。
非 LFS 显式 offset 上限为 INT32_MAX，其他为 loff_t 上限；越界按 rw_verify_area / do_sendfile
返回 EINVAL/EOVERFLOW 或截短至上限。非阻塞管道/socket 写满，零进度 EAGAIN；已有进度则
返回字节数；socket 经同一 VFS 描述符转交 runtime/net，不丢弃短写未接受的数据。
顺序位置更新沿既有 VFS seek 约定，不承诺与其他线程共享同一 fd 的并发传输原子性。

chown32/fchown32/lchown32/fchownat 使用 Bionic 的 212/207/198/325，旧 182/95 不在目录中，
命中按未知号 syscall.arm.N 记账。旧 select 82 同样不声明，Bionic 的 _newselect 142 进入既有实现。
chown 族复用 VFS Chown/Fchown 原子元数据入口；只读卷先 EROFS，-1 保留相应 uid/gid。
普通应用无 CAP_CHOWN：改 uid 要求调用者为属主且目标为当前 uid；改 gid 要求调用者为属主，
目标为当前 gid 或 egid。本进程组集合仅 egid，getgroups32 与补充组仍未实现。
非目录成功后按 notify_change 清除 S_ISUID，以及带 S_IXGRP 的 S_ISGID；目录保持权限位。
路径别名跟随，VFS 无 symlink，lchown 与 chown 解析一致；fchown 保留 unlink 后 fd 节点。
fchownat 沿已有 *at 目录约定，只接受 AT_SYMLINK_NOFOLLOW，其余 flags EINVAL；
路径/FD/指针错误分别 ENOENT/EBADF/EFAULT。ROM Posix 的 chown/fchown/lchown native 仍未接入。

## 创建权限、魔法链接与文件时间

umask(60) 与 ROM Posix.umask 共用 VFS 状态；open/openat、mkdir/mkdirat 把显式 mode 交给
VFS 应用 mask，chmod/fchmod 不应用。初值与进程内 fork 继承规则见 VFS 契约。
readlink/readlinkat(85/332) 经 VFS 解析 proc 魔法链接：self、exe、cwd、fd/N，普通存在路径
EINVAL、不存在 ENOENT；路径别名保持透明，普通别名 EINVAL 并记 `syscall.readlink.alias`。
此子键经 outcome.unimplemented_id 记账，允许伴随 EINVAL，不能把 Linux 错误改成 ENOSYS。
bufsiz≤0 为 EINVAL；只写截断后的目标字节、不写 NUL，坏路径/输出指针 EFAULT。
绝对路径与 AT_FDCWD 支持，其他 dirfd 的相对路径 ENOTSUP。未支持 fd 链接重新打开、
stat/lstat 的 S_IFLNK 或 Java File.readlink/realpath intrinsic；eventfd 本身仍未实现。

utimes/utimensat(269/348) 按 Linux 3.4 fs/utimes.c 顺序处理，32 位 timeval/timespec 完整受检，
usec/nsec 越界 EINVAL；两个 UTIME_OMIT 在路径/flags 检查前直接成功。
utimensat 仅 AT_SYMLINK_NOFOLLOW；NULL filename 且 dirfd≠AT_FDCWD 为 fd 路径，
此时 NOFOLLOW 为 EINVAL，已 unlink 的打开节点仍可更新。NULL times/UTIME_NOW 使用
BindAndroidTimeSyscalls 注入的同一会话墙钟，UTIME_OMIT 保留 mtime；只读卷 EROFS，
显式时间要求属主，“现在”要求属主或可写。VFS 只保存毫秒 mtime，atime 校验后丢弃，
不扩展 inotify，继续发送现有 IN_ATTRIB；不设置宿主文件时间。

## 测试

对应 `tests/runtime/syscall_tests.cpp`、guest thread lifecycle 与 SVC bridge 测试。

## 文件元数据与目录（ADR-0020）

VFS 字符设备使用 ARM stat64 的 S_IFCHR、st_rdev（偏移 32）与 DT_CHR；文件大小为 0
不限制 read。open/openat 共用 VFS 的 `DecodeArmLinuxOpenFlags`，按 Linux 3.4 ARM 位值解码：
未知位、O_NOCTTY（无控制终端）与 open 时的 FASYNC 忽略，__O_SYNC 补齐 O_DSYNC；
O_EXCL 仅在 O_CREAT 时检查存在。O_PATH 与访问模式 3 返回 EINVAL，分别经 outcome 记账
`syscall.open.path` / `syscall.open.accmode3`。普通文件、目录与字符设备接受 O_NONBLOCK。
openat 绝对路径忽略 dirfd，AT_FDCWD 相对路径经 VFS 的进程 cwd 解析；其他 dirfd 相对路径 ENOTSUP。
dup(41) 共享 VFS 打开状态。
fcntl(55)/fcntl64(221) 共用 F_GETFL：按真实 VFS/端点状态返回 ARM O_ACCMODE、O_APPEND、
O_NONBLOCK、O_DIRECTORY、O_NOFOLLOW、O_LARGEFILE、O_DSYNC/完整 O_SYNC、O_DIRECT 与 O_NOATIME，
不含 O_CREAT/O_EXCL/O_TRUNC/O_NOCTTY/FD_CLOEXEC；F_GETFD/F_SETFD 读写
表项的 FD_CLOEXEC。open/openat 的 O_CLOEXEC、dup3 的 O_CLOEXEC 与 pipe2 的 O_CLOEXEC/O_NONBLOCK 同样生效；
dup2(63)/dup3(358) 替换目标表项，dup3 拒绝相同编号与其他标志（EINVAL）。
F_SETFL 按 Linux 3.4 SETFL_MASK 改变共享打开状态的 O_APPEND/O_NONBLOCK/O_DIRECT/O_NOATIME，
忽略访问模式、创建、O_DSYNC/O_SYNC 与其他位。O_DIRECT 只保存状态，不模拟对齐或绕过缓存；
O_NOATIME 不接宿主 atime。置 FASYNC 返回 ENOSYS 并记 `syscall.fcntl.fasync`，不提交其他修改；
清除 FASYNC 无操作。未知/已关闭 fd 优先返回 EBADF。
fcntl/fcntl64 均支持 F_GETLK/F_SETLK/F_SETLKW（5/6/7，16 字节 flock：s16 type@0、
s16 whence@2、s32 start@4、s32 len@8、s32 pid@12）；仅 fcntl64 支持 12/13/14 的
F_GETLK64/F_SETLK64/F_SETLKW64（32 字节 ARM EABI flock64：s16 type@0、s16 whence@2、
s64 start@8、s64 len@16、s32 pid@24，含填充）；fcntl 收到这些 64 位命令返回 EINVAL。
先验证 fd，再受检读取结构；GETLK 仅接受 RDLCK/WRLCK，成功将 type 改为 UNLCK，
其余字段及填充保持不变并整结构回写（不可写 EFAULT）。SETLK/SETLKW 接受 RDLCK/WRLCK/
UNLCK，读/写锁分别要求 fd 可读/可写，否则 EBADF；解锁不检查访问方式。
SEEK_SET/CUR/END 分别相对 0/共享打开状态偏移/文件大小，不推进 offset；负 len 表达
[start+len,start)，负起点或非法 type/whence 返回 EINVAL，越过相应 32/64 位有符号 offset
范围返回 EOVERFLOW；零长度延伸至 EOF。非寻址 inode 的 f_pos 为 0，pipe/socket/epoll/
inotify/流端点走同一校验路径，不以 ESPIPE 拒绝记录锁。
POSIX 记录锁归属进程、同进程互不冲突；当前只有一个运行游戏代码的 guest 进程，虚拟进程
exec 只运行内置宿主命令，不参与 guest 记录锁竞争。因此校验后 SETLK/SETLKW 立即成功，
GETLK 返回无冲突，不建锁表或等待器；若将来支持多个运行游戏代码的 guest 进程，必须改为
按真实进程身份的锁表。OFD 锁不属于 Linux 3.4。其他 fcntl 命令继续 ENOSYS 并记账。

flock(143) 复用 VFS 打开状态锁表，先验证 fd（EBADF），取出并去掉 LOCK_NB(4)。
非 UN、无 LOCK_MAND 且 fd 既不可读也不可写时 EBADF；只读 fd 可以加 EX。普通命令仅接受
SH(1)/EX(2)/UN(8)，其余 EINVAL。含 LOCK_MAND(32) 时 ENOSYS，经 outcome.unimplemented_id
记 `syscall.flock.mand`（该模式跳过访问方式检查，未知附加位也按 Linux translate 的 MAND 分支处理）。
NB 冲突 EAGAIN/EWOULDBLOCK，无 NB 在 VFS 条件变量上等待。绑定的 signal runtime 出现未屏蔽
pending 或线程退出时 EINTR，按至多 10 ms 的片复查，不按 SA_RESTART 重启。owner 的 wait_limit
按统一 Clock 截短等待，耗尽按 futex 返回 ETIMEDOUT，不伪造获锁成功；没有 guest 请求超时，
不调用 account_timeout。只有实际驻留等待才报告 advanced；立即成功、NB 冲突、等待前中断、
零 owner 预算及参数错误均为 idle。锁转换及最终关闭释放规则见 VFS 契约。
Java Posix.flock 尚无宿主 native 绑定；ROM FileChannel.lock 仍走 fcntl 记录锁。
open/openat 显式解码 ARM O_APPEND=0x400，传入 VFS 打开状态，不由 syscall seek 模拟。
writev 完整预检向量/输入，在共享资源预算内合并后只提交一次 Write；向量上限 64，
每段至多 1 MiB，坏输入/超预算在写入前失败。大于 64 KiB scratch 的 append write/
pwrite64 也在共享预算内一次暂存并提交，保持整条追加记录的节点锁；非 append IO
沿用原分块/短 IO 语义。pwrite64 保持顺序 offset，append fd 使用 Linux EOF 写入规则。
不提供跨进程/NFS 追加、O_PATH、访问模式 3 或 FASYNC/SIGIO。

`BindAndroidFileMetadataSyscalls`（`syscall_file_metadata.cpp`）把
mkdir/rmdir/unlink/rename 及其 `*at` 变体、stat64 家族、`statfs64`/`fstatfs64`、`getdents64`、
`access`、`truncate`/`ftruncate`、`fsync`/`fdatasync` 与 `pread64`/`pwrite64` 绑到与
`BindAndroidFileSyscalls` 同一个 VFS。`struct stat64` 按 Android ARM 自然对齐
布局（104 字节，非 x86 的打包布局）编组：`st_mode` 在 16、`st_size` 在 48、
`st_blksize` 在 56、`st_blocks` 在 64、`st_ino` 在 96，44 处的填充必须保持 0。
stat64/lstat64/fstatat64/fstat64 统一报告 VFS 的设备与 inode：st_dev 位于偏移 0（8 字节），
__st_ino 位于 12（4 字节）并与偏移 96 的 st_ino（8 字节）相同；getdents64 的 d_ino
使用目录打开时冻结的 VFS 条目 inode，与对应 stat 身份一致。
guest libc 的 `__swhatbuf` 就是从 104 字节栈帧的偏移 56 读 `st_blksize`；若按
96 字节打包布局编组，guest 读到的 64 位 `st_size` 高位字会是我们的
`st_blksize`，`fopen`+`fread` 会把每个文件都看成 TB 级并 malloc 失败。
`linux_dirent64` 记录 8 字节对齐且只发完整记录；两者偏移由机器测试锁定。guest `open(O_DIRECTORY)` 取得快照目录 fd；open flags 按
ARM EABI 布局解码（`arch/arm` 的 `O_DIRECTORY=040000`、`O_NOFOLLOW=0100000`、
`O_LARGEFILE=0400000`，不是 asm-generic 值），bionic `opendir()` 的真实组合由
机器测试锁定。记录装不下时回退 cursor 并返回当前页，下一次继续。`fstat64` 直接查询 descriptor 元数据，
不改变文件 offset，目录 fd 的 fsync/fstat 也有明确语义。stat64 家族报告 VFS 的 uid、gid、
mode 和显式设置的 mtime。chmod/fchmod 共用 Java Posix 的 VFS 元数据更新。`chdir(12)`/`fchdir(133)` 共用 VFS cwd，
`getcwd(183)` 写入含 NUL 路径并返回字节数；缓冲不足 ERANGE，非法 guest 地址 EFAULT，
已删除 cwd ENOENT。`*at` 的 AT_FDCWD 相对路径使用同一 cwd；其他 dirfd 相对路径
仍明确 `-ENOTSUP`。`truncate(92)` 的长度按 API 19 bionic 的 32 位有符号 off_t 解释，负值 EINVAL，
路径错误来自 VFS 路径截断；API 19 无 truncate64。`flock` 已接入 VFS 锁表；`inotify*` 见前述事件绑定；
`*xattr` 维持 `-ENOSYS` 记账。

`statfs64(266)`/`fstatfs64(267)` 读取 VFS 卷统计。ARM EABI 接受 bionic 对齐后的 88 字节和内核
打包布局的 84 字节两种 size，其他 size 返回 EINVAL。成功时预检并以小端写入前 84 字节，
bionic 结构末尾 4 字节保持原值。旧 32 位 `statfs(99)`/`fstatfs(100)` 维持 ENOSYS。

已实现的 descriptor 家族（file/poll/network）、native futex WAIT 和非零 nanosleep 在
可能阻塞前服务当前宿主线程的 HAL 窗口退役回调；不改变 syscall 结果、超时、futex 进展
分类或 Clock。未登记窗口维护的线程不执行资源操作。
