# 子模块：runtime/vfs

## 职责

提供唯一 Android 路径索引、节点/backing/打开状态、定位与顺序 IO、目录操作，以及按安装
实例持久化的 `SandboxStore`。核心使用标准库，宿主文件仅通过 HAL 的窄定位读取接口；ZIP/OBB、媒体、Java 与 syscall 只能从
上层注入或调用，VFS 不反向依赖它们。

## 核心模型与公共边界

- `File` 是稳定节点：拥有进程内唯一 `node_id`、来源、权限、尺寸、`generation` 与
  overlay 归属；路径只是可替换的名字。`OpenFile` 独立拥有 offset、权限和操作锁，FD 表
  保存其 `shared_ptr`。Close 先移除表项，再等待旧打开状态的在途操作；复用同一数字不会
  将旧结果提交到新 FD。
- `VfsFileInfo.device/inode` 是 guest 的 st_dev/st_ino，与字符设备的 device_number（rdev）
  分开。inode 非零且限于 32 位，文件、管道和惰性目录身份共用受索引锁保护的 node_id
  分配序列，耗尽明确 EOVERFLOW；不用路径哈希或宿主 inode。普通节点身份随 rename，
  写入/截断/元数据更新/落盘不变；unlink/覆盖后旧 FD 保留旧节点，同名重建另取身份。
  目录身份按规范路径缓存，不参与存在性判断；rmdir 退役缓存，旧目录 FD 保留冻结身份。
  ListDirectory 与 OpenDirectory 的冻结条目 inode 按解析别名后的子路径查询，与 Stat 一致；
  子项自身 Stat 报错（目录墓碑残留、别名目标缺失等）不影响列举，仍给出非零 inode；
  条目相等比较仅考虑名称及类型。管道两端共享身份，不同管道独立；流端点仍无元数据。
- 内存、小文件、宿主文件和上层注入的 APK/OBB backing 共用 `Read`/`ReadAt` 数据面。
  `PutReadOnlyFile` 发布 runtime 来源只读节点，字节由调用方经 `read_at` 持有，VFS
  不复制；读取、lease 与映射均走 `read_at`，仅需自有内容的路径才整份物化。
  `ReadAt`/`WriteAt` 不移动 offset；普通 Read/Write/Seek 在同一打开状态串行，同一节点
  的读写/截断由节点锁排序。失败未交付字节时不推进 offset。要求有界定位读的打开方式
  拒绝生成节点、字符设备及只能整份物化的 backing，允许已在内存中的普通文件。
- 路径 `Truncate(path, size)` 与 fd 截断共用节点尾部：作用于该路径当前节点，已打开的 fd 立即看到新尺寸，
  增长部分读为 0，脏数据在 fsync/close/FlushAll 落盘。不存在 ENOENT、目录 EISDIR、字符设备 EINVAL、
  系统分区 EROFS、只读或生成节点 EACCES，超配额 ENOSPC。
- create+exclusive 在同一索引锁内检查存在并创建，已存在路径返回 EEXIST，早于截断/写入。
  新建文件要求别名解析后的父目录存在，含隐式目录。父目录不存在返回 ENOENT，
  父路径为文件返回 ENOTDIR。
- 沙盒根下的 WebKitGTK 仅允许为真实目录，属于宿主网页存储，不作为 guest 文件枚举。
- 可写挂载的各级目录及宿主空子目录是显式目录，子文件删空后仍存在，可 rmdir；登记不写沙盒。
  PutFile 的目录仍为隐式目录；只读 lazy 挂载可用 directory 条目显式发布空目录。
- `DecodeArmLinuxOpenFlags` 是 guest ARM Linux open 标志的唯一解码入口，返回打开选项、独立的
  close-on-exec 位及未实现原因 id；未知位与 open 时 FASYNC 忽略，__O_SYNC 补齐 O_DSYNC。
  O_EXCL 在 create 时生效；O_PATH/访问模式 3 由调用方以 EINVAL 拒绝并记账，id 分别为
  `syscall.open.path` / `syscall.open.accmode3`。`ArmLinuxOpenStatusFlags` 统一编组 ARM F_GETFL。
- append 是共享打开状态，可由 `SetAppend` 改变；每次非空 Write 在节点锁内选当前
  EOF、写入并提交 offset，先 seek 不解除追加。WriteAt 对 append fd 按 Android/Linux
  pwrite 行为忽略请求位置并追加，但不移动顺序 offset；其他 fd 保持定位写。
  空写不改位置/尺寸/generation，配额失败不推进位置；别名/独立打开共用节点锁与 overlay。
- `DescriptorStatus` 在 FD 表锁内读取访问模式、append/nonblocking、directory、large-file/no-follow，
  以及 sync（none/data/full）、direct、no_atime；不返回创建/截断/close-on-exec。
  Duplicate 共享同一打开状态。append/nonblocking/direct/no_atime 可由对应 setter 修改，使用原子字段，
  其余状态打开后不变；关闭或非法 FD 返回 EBADF。VFS 不保存 ARM 数值标志。
- O_DSYNC/O_SYNC 普通文件的非空 Write/WriteAt 在返回前按“写入提交 → 释放 VFS 锁 → 共享映射
  changed 通知 → 与 Flush 相同的映射读屏障及落盘”执行。落盘持有原打开状态，不重新查找可能复用的 fd；
  未挂沙盒时与 Flush 一样不伪装落盘。data/full 当前共用同一落盘实现，状态仍区分以便 F_GETFL 回报。
  direct 只保存状态，不实现对齐/绕过缓存；no_atime 不接宿主 atime。
- 宿主目录挂载在发布前拒绝 symlink、特殊文件与大小写歧义；不含文件的根目录挂为空目录，
  `.__ogplay_tmp__` 后缀文件不发布。单个 OBB 宿主文件可按原文件名只读挂载。挂载只索引元数据，
  首次 guest Open 绑定打开对象身份。
- 宿主目录挂载默认 `VfsHostWrites::in_place`：挂上沙盒后，挂载根下的文件内容在 flush 点经
  同目录 tmp + HAL 原子替换写回宿主文件，mkdir/unlink/rmdir/rename 立即作用于宿主目录；
  不计沙盒配额，挂载根 rmdir 返回 EBUSY。宿主名取节点拼写，已有中间目录沿用宿主目录名；
  新建名须能在各宿主原样保存（拒绝控制字符、`<>:"|?*\`、结尾点/空格、保留设备名），否则 EINVAL。
  装载沙盒时跳过挂载根下的沙盒条目，宿主目录为准（库内复制的数据包在存储里，不经此挂载）。`overlay`（临时沙盒）不写宿主，改动进沙盒，
  删除只在本会话生效。未挂沙盒时两种模式都只改内存。
  所有宿主挂载共用 `host_file_handle_budget`，默认 128；空闲句柄 LRU 回收，独立
  FD/dup 打开状态、只读 lease 与在途读取强引用保活，不能淘汰。全部占用返回 EMFILE。
  回收后重新打开复核身份与挂载大小，变化失败；挂载至首次 Open 之间不保证原身份。
  不通过无界重开或提高 OS/CRT 上限兜底。小读不触发全文件物化；宿主外部
  原地修改不承诺快照，截断造成短读时明确 `-EIO`。
- `CaptureMappingSource` 按 open-state → node → metadata 锁序捕获普通节点的动态 positioned reader、
  访问模式、规范 guest 路径及 device/inode；来源独立于 fd 关闭、复用和路径 rename/unlink，持有节点与 backing。
  `snapshot(offset,length)` 在节点锁内一起捕获尺寸和字节，资源预算只预留实际复制内容，不冻结并发变更。
  所有共享映射登记 `VfsMappingObserver`，其弱 token 随来源 lease 退役；不因映射拒绝节点写入、截断或 rename。
  Write/WriteAt/Truncate/O_TRUNC 在获取 VFS 锁前调用 before_mutation，沿读屏障先提交可写页，
  外部同步 guard 保留至变更提交、释放全部 VFS 锁并通知 changed(node,offset,length,new_size) 后。
  通知在调用返回前完成；注册代际在节点锁内复核，新增观察者时释放锁并重试，避免遗漏首次映射。
  syscall 的 mapping_mutex 必须先于 open-state/node/metadata；VFS 不依赖 syscall，回调经显式接口。
  可写 fd 另得 `VfsMappingWriter`，按节点写回且不扩展 EOF；它不触发读屏障或变更通知，防止递归。
  read barrier 在 Read/ReadAt/read lease/Flush/FlushAll 取锁前运行，随 writer 退役。
  `CapturePinnedReadLease` 供 OBB 等不可变源保活节点、宿主句柄与身份，不做整份快照；
  其活跃期间变更/截断/rename 返回 EBUSY。这是不可变消费者契约，普通文件映射不登记此保护。
  不拦截宿主在 VFS 外对 backing 的修改。
- `VfsReadLease` 固定节点来源版本与窗口，独立于 FD offset/Close/unlink/rename。只读
  backing 共享拥有状态，并将每次读取的取消 token 传到上层注入的区间 reader；lease
  不提供无预算的全量复制接口。可写来源捕获时在统一资源预算内复制窗口，超限 `-ENOSPC`。
  `VfsConfig::resource_memory_budget_bytes` 默认 128 MiB，也覆盖归档缓存和可写 lazy
  backing 物化及后续扩容；调用方必须先取得 `ReserveResourceMemory` token，再分配并在
  资源存活期持有。`IoStatistics` 发布 backing 读取、全量物化、总预算/快照及宿主句柄
  当前值、高水位与淘汰数。
- 全局锁只用于路径、FD 表和必要元数据；backing 读取、CRC/解压均在锁外。锁序为
  open-state → node → global metadata；不得持 global 等待 backing/node IO。同步沙盒
  fsync/Close/rename 仍允许阻塞落盘，本模块不创建后台预读或线程池。
- `ListDirectory` 合并显式/隐式目录，按 ASCII 折叠键排序去重，条目名保留发布、创建或改名时的拼写。
  沙盒重载从现有落盘名称或同一路径的底层节点恢复拼写。`OpenDirectory` 的 cursor 在打开时冻结。
  通用 mmap、跨进程锁、WAL 与通用 POSIX 扩展不在本模块范围。

## 可信宿主服务的沙盒身份

`AttachSandbox` 可标记宿主服务数据是否允许持久化（缺省 true）。`SandboxDirectory` 只供可信上层
建立宿主服务存储身份；未挂沙盒或临时 overlay 返回空，不向 guest 暴露宿主路径。普通 guest 文件
仍经 VFS；此接口不允许网页绕开 guest VFS 读取本地内容。前端对 --ephemeral-sandbox 传 false。

## umask、proc 魔法链接与时间设置

umask 与 cwd 同为 VFS 进程级 fs 状态，以索引锁保护。`SetUmask(mask)` 保存 mask&0777、返回旧值；
虚拟 fork 与现有 cwd 一样继承共享状态。初值 0077 的来源为 AOSP android-4.4.4_r2.0.1
system/core/init/init.c service_start：服务子进程执行 umask(077) 后 exec；rootdir/init.rc:497
把 zygote 注册为 init 服务。app_process/Zygote 的应用 fork 不改 umask；
ZygoteInit.java:472 的 umask(S_IRWXG|S_IRWXO) 仅属于 system_server 分支。
system/core 未在本地 .aosp 中，此来源按已核对的 API19 原文记录。

Open 的可选 creation_mode 与 CreateDirectory 的可选 mode 仅在新建时应用 mode&~umask，
包括 syscall open/openat/mkdir/mkdirat 和 Java Posix 经 DexVmIoVfsAdapter 的入口；
已存在节点、chmod/fchmod 与未显式给 mode 的 VFS 自有合成节点不受影响。
AF_UNIX bind 当前只登记 socket 栈地址，不创建 VFS 节点，未扩展其范围。

`ReadLink(path,pid,executable,alias)` 接收 owner 的进程身份与可执行目标，使用当前 FD 表/cwd；
PID 与 exe 来自 AndroidProcessIdentity 和与进程 application_name 共用的 app_process 事实。
无 symlink、路径别名透明的契约不变：普通节点返回无目标并报告 alias，syscall 转 EINVAL；
proc self/exe/cwd/fd/N 是只读魔法链接查询，不创建链接节点或改变 stat/open 语义。
/proc/<pid> 与 self 同源；cwd 被删除时及普通文件/目录 FD 在 unlink 后加 ` (deleted)`。
FD 目标用规范 guest 路径；pipe/socket 使用同一节点 inode 的 pipe:[ino]/socket:[ino]；
epoll/inotify 用 anon_inode:[eventpoll]/anon_inode:inotify，描述符对象可提供不可变 ProcLinkName
（eventfd 为 [eventfd]）。stdio EOF/输出端点等价 /dev/null，日志端点保留
/dev/log/* 身份；关闭的 fd 返回 ENOENT。不会调用宿主 /proc 或宿主 readlink。

`SetTimes(path|fd, optional_mtime, explicit_times, uid)` 在同一索引锁下校验卷与属主/可写事实，
只写 guest mtime，向下截到毫秒由 syscall 完成；无 mtime 时仍执行权限检查和既有 IN_ATTRIB。
fd 直接持有打开节点，unlink 后不通过路径重新查找；目录 fd 的快照与存活目录元数据同步。
atime 仍不保存，stat64 报 mtime 的秒/纳秒投影；不设置宿主时间、不变更沙盒格式。

## 独立只读卷

`MountLazyReadOnly` 的可选 `VfsReadOnlyVolume` 原子发布独立只读卷及根目录（包括完全空镜像），
携带上层提供的统计、uid/gid/权限；VFS 不解释镜像格式。directory 条目显式发布空目录，read_at-only
文件无需整份读取回调。独立卷根不能覆盖已有目录或挂载；卷内禁止写入、元数据变更及嵌套挂载。
普通 APK/宿主 OBB 文件挂载行为不变，所有路径继续使用现有 ASCII case-fold。

`UnmountReadOnly(root, force=false)` 在索引锁内撤销卷根及其全部节点、目录身份和统计登记。
FD、lease、映射及目录 FD 持有时非 force 返回 EBUSY。force 只退役名字，打开文件及其读取源
保留节点与 backing，仍可读/fstat，目录 FD 保留冻结条目；重挂产生新节点。旧文件 FD 的卷统计与
属主/权限随节点保留。上层服务负责会话结束时统一撤销卷。

## 文件系统统计

`StatVfs(path)` 在索引锁内解析别名、cwd 与 `..`，校验路径存在性，再按规范路径的最长卷前缀
返回统计。合成卷块大小和分片大小均为 4096 字节；独立只读卷使用上层注入的簇大小。

| 规范路径 | 文件系统类型 | 容量及条目 | flags |
| --- | --- | --- | --- |
| `/data`（含 APK 与 native 库） | ext4 (`0xEF53`) | 沙盒配额 | 0 |
| `/sdcard`（含映射至此的别名、宿主目录及 OBB） | FUSE (`0x65735546`) | 与 data 共用沙盒配额 | 0 |
| `/mnt/obb` | vfat (`0x4d44`) | 独立卷的容量/簇大小与条目由上层注入，未挂卷时为 0 | `ST_RDONLY` |
| `/system` | ext4 (`0xEF53`) | 已索引节点总字节数向上取整为块数，条目为可见文件与显式目录数，可用块与条目为 0 | `ST_RDONLY` |
| `/proc` | procfs (`0x9FA0`) | 计数为 0 | 0 |
| `/dev` | tmpfs (`0x01021994`) | 计数为 0 | 0 |
| 其余路径（含 `/`） | ramfs (`0x858458F6`) | 计数为 0 | `ST_RDONLY` |

data 与 sdcard 共用安装身份 fsid。总量按配额向下取整，剩余容量扣除持久数据与脏数据后向下取整。
条目预算含持久项及新脏文件，排除不可变基底与原地写回的宿主文件。名称上限为编码后的 backing 名称上限，
转义与辅助文件可能提前耗尽该上限。未挂沙盒时这两个卷返回 ENOTSUP，其他卷照常回答。
配额范围与账本异常明确失败。其他卷的 fsid 按卷名稳定派生，名称上限为 255。
统计使用虚拟配额与 VFS 元数据，不查询宿主磁盘。

st_dev 与上述统计共用唯一规范路径卷分类，按 rootfs/data/sdcard/system/proc/dev/pipefs/obb
分别使用 Linux makedev(0, 1..8)。身份查询不依赖沙盒挂载；StatVfs 的 ENOTSUP 保持不变。
打开节点按最后的规范路径确定卷，unlink 不丢失该路径。身份仅保证会话内稳定，不写入沙盒格式。

`StatVfs(fd)` 在 FD 表及索引锁下按打开节点当前的规范路径查询，unlink 后继续使用该节点最后的路径。
目录和字符设备按路径归属，管道返回 pipefs (`0x50495045`)，块与条目计数为 0。无效 FD 返回 EBADF。

## 生成的只读文件

stat 与 fstat 通过同一 VFS 元数据报告属主、权限位和修改时间。SetApplicationOwner 绑定
`/data/data/<包名>` 时，同步将 `/sdcard/Android/data/<包名>` 和 `/sdcard/Android/obb/<包名>`
及其子树的默认 uid/gid 派生为会话应用 UID。其他形式的私有根只绑定自身子树。按别名解析后的
规范路径逐段匹配，独立只读卷的属主优先，其余共享存储沿用 AID_MEDIA_RW。绑定和改名时
同步存活文件、目录 FD，已解除链接的节点保留原属主。重新挂载后按当前会话派生。
chmod/fchmod 及文件时间设置仅更新已存在的可写节点，随进程结束丢弃。mode 用于报告，
I/O 准入继续遵循 VFS 写域，
宿主权限和持久化格式不参与。`/system` 的显式和隐式目录均只读，写打开、创建、
删除、文件重命名和 chmod 返回 EROFS。其他只读节点 chmod 返回 EPERM。

`RegisterGeneratedReadOnly` 注册有界 provider，stat 大小为 0；每次 open 先预留最大输出
预算，再在 VFS 锁外生成独立不可变快照。read/readAt/seek/fstat/lease 共用既有 FD 语义；
fstat 报当前快照大小。每份快照保留独立 node_id 供 lease/缓存/诊断使用，但继承 provider
的 inode，stat、各次 fstat 与目录项报告同一身份。write/create/truncate/unlink/rename 拒绝，回调不得递归打开自身。
注册句柄销毁同步等待正在生成的调用并撤销 provider；新 stat/open 返回 ENOENT，
已有快照继续可读，close/lease 释放回收预算。退役路径可重新注册，不允许覆盖活跃节点。
VFS 不依赖 provider 所属上层模块，也不调用宿主 procfs。

Chown/Fchown 在同一 VFS 元数据锁下校验普通应用 fsuid/egid 与更新节点，先拒绝只读卷
EROFS；uid/gid=-1 表示不变。无 CAP_CHOWN 时 uid 只允许属主设为原值，gid 只允许属主设为
当前 gid 或 egid，不支持补充组。gid 覆盖与权限位属于会话元数据，stat/fstat 与打开目录
快照共用，unlink 后 FD 继续作用于原节点。非目录清除 setuid；setgid 仅在 group-executable
时清除（Linux 3.4 notify_change），目录不清除。成功发 IN_ATTRIB，不调用宿主 chown，
不改变既有写域准入或持久化格式。

## 字符设备

`RegisterCharacterDevice` 注入按次读取的 reader、guest device number 与可选属性；
`RegisterReadOnlyCharacterDevice` 保留为无可选属性的只读特例。
设备共用稳定节点、FD 和操作锁；`Duplicate` 共享打开状态，关闭一个 FD 不影响其副本。
read 不使用 size/offset 推断 EOF，每次非空读取调用 reader；空读返回 0。
reader 在全局锁及节点锁外执行，由设备锁串行，短读与 `VfsError` 原样传播，其他标准异常
转为 EIO，超长返回拒绝。注册句柄析构等待在途 IO、撤销回调；旧 FD 后续读写返回 EIO，
新 stat/open 返回 ENOENT，重新注册不会使旧 FD 指向新设备。

stat/fstat 发布字符设备类型、size=0 和 rdev；目录条目保留 DT_CHR。只读设备维持 0444，
写入丢弃设备报告 0666，允许读/写/读写打开；O_CREAT/O_TRUNC 不改变该设备（O_EXCL 仍检查存在）。
写入丢弃直接返回请求长度，不进入可写命名空间检查、overlay 或 backing 物化，不改变 offset/尺寸。
`ZeroDeviceMappingReadable` 只读查询 fd 是否为零页设备及是否可读；普通字符设备的
`CaptureMappingSource` 仍返回 ENODEV。`/dev/zero` 的可读 fd 支持任意保护位、忽略 offset 的
私有零页映射，按匿名映射处理，不捕获文件快照、不登记文件映射、不回写；不可读 fd 返回 EACCES。
`/dev/zero` 的 MAP_SHARED 由 syscall 作为 shmem 处理，初始 WRITE 要求 fd 可写；`/dev/null` mmap 返回 ENODEV。
只读设备 write/create/truncate 拒绝；所有设备 ftruncate/unlink/rename/替换拒绝。
seek 默认 ESPIPE，`/dev/zero` 与 `/dev/null` 按 Linux 返回 0；pread 返回 ESPIPE，lease 返回 ENOTSUP，
fsync 返回 EINVAL。普通文件与目录接受 O_NONBLOCK 并记入打开状态，IO 不受影响（同 Linux）；
只读目录打开不要求 O_DIRECTORY。字符设备由 reader 自身负责就绪策略；本层不创建熵池或等待队列，
也不扩展 PipePollEvents 的非 pipe 轮询范围。回调不得递归读/撤销自身。
随机设备的 HAL 装配与具体策略见 [ADR-0129](https://github.com/poping520/OGPlay/blob/6beee68524f76d4a90e4957c9433171f30784425/docs/adr/runtime.md#adr-0129)。

## 进程内 inotify

`OpenInotify(non_blocking, close_on_exec)` 创建描述符对象，`AddInotifyWatch(fd, path, mask)` 返回
实例内从 1 递增的 wd，`RemoveInotifyWatch(fd, wd)` 撤销并排队 IN_IGNORED。watch 以会话内
node/inode 身份关联，文件、目录及其子树 rename 不改变 watch；同实例同节点替换 mask，
IN_MASK_ADD 合并。路径不存在 ENOENT，缺读权限 EACCES，无事件位 EINVAL，IN_ONLYDIR
用于非目录 ENOTDIR；无效 fd EBADF，非 inotify fd 或无效 wd EINVAL。VFS 尚无符号链接/
硬链接节点：IN_DONT_FOLLOW 对现有节点无差异，路径别名仍按普通命名空间规则解析；未来
引入链接节点时须在相同创建/链接数事件入口接入，不在这里另造路径监控。

普通文件 open/read/pread/write/pwrite/truncate 与目录 open/getdents 分别产生 OPEN/ACCESS/
MODIFY；最后一个共享打开状态退役时按访问方式产生 CLOSE_WRITE/CLOSE_NOWRITE。
chmod/fchmod/时间设置产生 ATTRIB；创建（含宿主 PutFile/PutReadOnlyFile）给父目录 CREATE。
unlink/rmdir 给目标 ATTRIB、父目录 DELETE；无链接且最后打开状态退役后才给目标 DELETE_SELF，
再给 IGNORED 并撤销 watch。覆盖 rename 对旧目标走删除入口；旧/新父目录 MOVED_FROM/TO
使用同一个非零递增 cookie，源节点 MOVE_SELF。父目录事件携带保留拼写的子名，目录子项带
ISDIR；对象自身 name 长度为 0。目录 OPEN/ACCESS/CLOSE/元数据事件也带 ISDIR，
MOVE_SELF/DELETE_SELF/链接数 ATTRIB 按 Linux 3.4 不带 ISDIR。

每条记录为小端 `{s32 wd; u32 mask; u32 cookie; u32 len; char name[len]}`，名字含 NUL 并补零
到 16 字节倍数；read 只交付完整记录，首条放不下 EINVAL，非阻塞空队列 EAGAIN，阻塞 read
复用现有 readiness 等待及 VfsIoContext 中断谓词（EINTR）。write 返回 EINVAL。
相邻完全相同记录合并；每实例队列限 16384 条，超出只追加一次 wd=-1 的 Q_OVERFLOW，
消费该记录后可再次报告溢出。ONESHOT 首个匹配事件后撤销并排队 IGNORED；EXCL_UNLINK
抑制已 unlink 子项的后续文件 IO 事件。FIONREAD 返回队列字节数，队列非空为可读，
poll/select/epoll、dup/fork/cloexec/O_NONBLOCK 均复用描述符对象路径。

`guest_inotify_limits.h` 是 VFS 及 guest procfs 的共享常量表：每 VFS（游戏进程）最多 128 个
实例（EMFILE）、合计 8192 个 watch（ENOSPC）、每实例 16384 条队列记录。实例最后打开状态
关闭时撤销全部 watch；外部保留对象引用不会保留 watch 或占用实例额度。
`VfsDescriptorObject::StatMode` 可覆盖完整 st_mode；inotify 报匿名 inode 的 0600（无 S_IFMT），
默认仍沿用 socket/epoll 的 S_IFSOCK|0777。

命名空间变更在 VFS 元数据锁内向事件中枢排队，锁序为已有 open/node → VFS → 中枢叶子锁；
中枢不回调 VFS，read/poll 只取叶子锁。readiness 通知延迟到释放 VFS 锁之后。
无 watch 时变更事件入口只检查原子标志，不获取中枢锁。不产生共享 mmap 写回、生成文件、
/proc 文件及字符设备 IO 事件；不监控 OGPlay 进程外对沙盒的修改，不调用宿主目录监控。
`/proc/self/fd/N` 已提供 readlink 魔法链接，重新打开与 stat 链接类型仍未接入。

## 安装实例存储

`SandboxStore::Open(directory, installation_id, package)` 直接打开实例的存储目录（库内为
`library/<id>/storage`），不分配编号；`Create` 要求目录尚不存在。id 只用于统计与校验属于 package。
宿主布局固定为：

```text
<directory>/
  identity.toml   # schema 1：package、ANDROID_ID、serialno
  data/           # /data/data/<package>
  sdcard/         # /sdcard（含 Android/data/<package>、Android/obb/<package> 与复制入库的数据包）
```

`identity.toml` 校验 package，`ANDROID_ID` 与 `serialno`（`ro.serialno`）各取独立 64 位熵，均为 16 位
小写十六进制，缺失时首次启动生成并写回；`SetIdentity` 供游戏数据导入恢复原标识。缺 identity、未知 schema/键、未知顶层项（含旧 `meta.toml`、
`internal/` 等布局）明确失败，不迁移、不以空存储降级；顶层 tmp 残留清理并计数。

映射唯一集中在 `SandboxStore`：`/data/data/<package>/...` → `data/...`，`/sdcard/...` → `sdcard/...`，
其他路径 EINVAL。宿主名按段转义；已有目录沿用其宿主拼写（ASCII 折叠匹配），新名取 guest 拼写，
写入时把新建的中间目录登记为条目。反向枚举两个宿主名折叠后同一 guest 路径即拒绝。
存储文件以 `HostPath` 按区间读取（VFS 挂沙盒时为其建宿主 backing），不整份载入。
语义根为 `/data/data/<package>`、`/sdcard` 与包的 `Android/data`、`Android/obb`：挂载时即为目录，
不可删除（Remove/rmdir 返回 EBUSY），CreateDirectory 幂等且不计配额；`data/`、`sdcard/` 缺失时重建并由前端记 warn，
被文件替换仍失败。`Clear(keep)` 按 Android“清除数据”清空 `/data/data/<package>` 与
`/sdcard/Android/data/<package>`，keep 列出的子树（库内复制的数据包）、其余 `/sdcard` 与 identity 保留；
中途失败留下合法的部分清空存储，再次清空即可完成。
删除只移除存储中的副本，不记录删除标记；Remove 对不存在的路径直接返回，对非空目录返回 ENOTEMPTY。
文件名转义、越界拒绝、tmp 原子替换、16 GiB/65536 项配额继续保留。close/fsync/pause/shutdown 落文件内容；
mkdir/unlink/rmdir/rename 立即落元数据。unlink/覆盖后的存活句柄不得复活旧路径。
沙盒与 in-place 写回共用 HAL 同目录原子替换；Windows 允许共享删除的存活读取/映射保留旧对象，
不共享删除的宿主句柄在有界重试后仍占用则明确报 EIO，不提交新配额账目；
错误保留 guest/host 路径与原生错误码。POSIX 仍使用 rename，不改变 guest 文件身份与落盘点。

目录子树 rename 支持沙盒内部显式及隐式目录，保留文件节点和目录 inode、子项拼写及
目录元数据；存活文件 FD 的属主、目录 FD 路径和 cwd 跟随换名。相同路径成功；移入自身
子树 EINVAL，目标为文件 ENOTDIR、非空目录 ENOTEMPTY，空目录按 rmdir 语义替换并退役
旧 cwd/目录 FD。缺父目录 ENOENT，中间文件 ENOTDIR；根、语义根（含源子树中的语义根）及
宿主挂载根 EBUSY。只读、生成或字符设备子项 EACCES，系统分区 EROFS，超出可写命名空间
EACCES，不可变 pinned lease 的源节点 EBUSY（普通映射允许移动）。与 `host_write_roots_` 相交的源/目标子树返回 EXDEV；
沙盒内 `/data` 与 `/sdcard` 之间移动沿用文件 rename 行为，不因跨卷返回 EXDEV。

移动先在索引锁内校验并拍摄子树快照；锁外逐文件取节点锁物化 backing，重新加锁复核，
子树变化或节点忙时有限重试后 EBUSY，不持索引锁等待节点锁或读取 backing。
通过现有 PersistDirectoryLocked、FlushFileLocked、PersistRemovalLocked 组合落盘：先自上而下
创建新目录并复制全部文件，失败则清理新副本、恢复被替换的空目录，源命名空间保持完整；
随后内存换名，最后自下而上删除旧副本。SandboxStore 不增加 rename 接口。
复制使字节及条目额度临时增加，接近配额时可能 ENOSPC；不提供整树崩溃原子性，中途崩溃或
最后删除失败可能留下新旧两份，但不丢数据。未挂沙盒时仅移动内存命名空间。


安装层（frontend/library）分配 id 与目录；GUI 启动传递选中 id 与其存储目录；裸 CLI 默认使用
`<用户数据>/library/<id>/storage`，零/一个实例时分配或复用，多实例要求 `--installation-id` 消歧。
SandboxStore 与 guest platform facts 始终传递同一 id；版本字段不参与身份判定。

## 不变量

- `FileSpelling(path)` 在索引锁内按 `CanonicalPath` 同一规则解析 cwd、别名与 `..`，返回已存在
  文件节点的发布/创建/改名拼写；缺失返回 ENOENT，目录返回 EISDIR。只读查询不读取 backing，
  不改变 `CanonicalPath` 的折叠身份语义。
- 路径索引按 ASCII 大小写不敏感；guest 查找中的 `..` 逐目录解析并停在虚拟根，
  挂载条目、沙盒编码与宿主 backing 仍拒绝 traversal、别名歧义和事务挂载的部分发布。
- `generation` 只随内容写入/截断变化；路径替换创建不同节点身份。alias 与 canonical
  路径共享同一节点、锁、SQLite identity 和 overlay。
- 底层 APK/OBB 与 overlay 模式宿主目录永不反写；写入只进入内存可写节点、attached overlay
  或 in_place 宿主目录挂载。
- 未实现能力返回稳定 errno/异常。

## 测试

- `tests/runtime/vfs_tests.cpp`：大虚拟/宿主来源的小窗口读取统计、全局锁隔离、FD
  close/reuse、同 FD 顺序、ReadAt/WriteAt、并发截断、lease 身份/快照/预算、宿主物化预留。
- `tests/runtime/sandbox_store_tests.cpp`、`tests/runtime/vfs_sandbox_tests.cpp`：两根映射与拼写、
  双实例隔离、未知布局拒绝、ANDROID_ID、清除数据、配额、宿主目录原地写回、存活句柄和跨会话落盘。
- syscall/Java 文件与 SQLite 定向回归验证定位 IO、alias 锁身份、空库/空 BLOB、journal
  恢复和 ENOSPC。

`TrySnapshot` 分别 try-lock 全局元数据、打开状态与资源预算；挂载/FD 各最多 128 项。打开状态忙时该 FD 标 busy，offset/node_id 未知，不等待 backing IO；总数和 partial 显式返回。`TryDescriptorNode` 仅尝试读取稳定节点身份。flushes 只累计挂载沙盒成功完成的 FlushAll，不把未挂载算成功落盘。

## 描述符表与流端点

- 每个（虚拟）进程一张 FD 表，表 0 是游戏进程且永久存在。`ForkDescriptorTable` 复制表项并共享
  打开状态（Linux 无 CLONE_FILES 的 fork 语义），保留 close-on-exec 位；`ReleaseDescriptorTable`
  按 Close 语义关闭全部表项。所有按 int fd 的操作作用于调用线程经 `VfsThreadBinding` 绑定的表，
  未绑定线程使用表 0；绑定可嵌套，已释放的表返回 EBADF。元数据遍历（目录 unlink、rename 归属、
  快照）覆盖全部表。
- `DuplicateTo` 实现 dup2/dup3：先替换目标表项，再在锁外按 Close 语义退役被替换的打开状态；
  close-on-exec 是表项属性，`CloseOnExecDescriptors` 只关闭当前表带该位的项。新 FD 仍从 3 起取最小空号。
- `VfsStreamEndpoint` 是上层拥有的字节流（stdin/stdout/stderr、Android log），与文件共用表、dup、
  close 及继承；读返回 EOF，写交给端点回调，不可定位/租约/截断，`DescriptorInfo` 保持 EBADF。

## guest flock

`Flock(fd, operation, non_blocking, wait)` 只操作 guest 锁表，不调用宿主文件锁。锁表归 VFS，
以 guest device/inode 为冲突对象，以共享 `OpenFile` 的打开状态为 owner；独立 open 的 owner
不同，dup/dup2/dup3、fork 继承共享 owner。同一 owner 重复同类型立即成功，不同 owner 的
SH/SH 可共存，有一方为 EX 就冲突。它与进程归属的 fcntl 记录锁互不影响。
SH/EX 转换先移除旧锁并 notify，放开表锁后重新竞争，因此失败或中断也不恢复旧锁；
UN 无锁也成功。冲突的非阻塞请求返回 EAGAIN。

锁表由独立的叶子锁保护，条件变量与表共用此锁；转换、UN、最后打开状态强引用释放都在
同锁内移除锁并唤醒等待者。表不持有 owner 强引用，不延长锁寿命；最后一个 dup、子进程
FD 表释放、cloexec 或表项替换均经打开状态退役自动释放。与 Linux fget/fput 一致，正在执行的
Flock 持有打开状态，关闭最后 FD 不取消该在途调用，其强引用退役才做最终释放。
不持索引锁或打开状态操作锁等待。`VfsFlockWait` 注入中断谓词（缺省沿线程绑定）和可选
owner 剩余等待片；每片至多 10 ms，信号/退出中断 EINTR，owner 预算归零 ETIMEDOUT。
返回 `VfsFlockResult{error, waited}`，只有实际调用条件变量等待后 waited 为真；VFS 不依赖
syscall/signal，也不负责 watchdog 分类或超时记账。

普通节点、生成文件快照、目录、pipe、socket、epoll、inotify 都使用已有 guest 节点身份。
无 stat 元数据的流端点采用最接近匿名 inode 的规则：为每个端点对象分配会话内稳定的合成
inode，同一对象的独立打开参与冲突，dup/fork 仍共享 owner；此内部身份不改变其 fstat EBADF
契约。LOCK_MAND 的 Windows 共享模式不在此锁表支持范围，syscall 在进入前拒绝。

## 管道

管道是 64 KiB 有界缓冲，读写端按打开状态计数（dup 与跨表共享不增加端数）。读：有数据即返回并丢弃
已读字节，空且仍有写端时阻塞，写端全部退役后 EOF；写：≤4096 字节原子写入，缓冲满时阻塞，无读端
EPIPE（不产生 SIGPIPE）；pipe2 的 O_NONBLOCK 端以 EAGAIN 代替阻塞。阻塞不持打开状态操作锁，
以 10 ms 片检查绑定的中断谓词，未绑定线程不可中断。已写入部分数据时返回短计数。
零进度中断通过 VfsError::RestartableInterrupt 保留可重试信息，直接调用者仍得到 EINTR。
是否重启 guest 系统调用由 syscall 层决定。

## 描述符对象

`OpenObject` 把上层拥有的 `VfsDescriptorObject`（socket、epoll 实例）装入调用线程的 FD 表：
编号、dup、fork 共享、close-on-exec 与 O_NONBLOCK 归 VFS，读写、就绪与关闭语义归对象。读写
在不持 VFS 锁时调用对象并传入 `VfsIoContext`（O_NONBLOCK 与线程绑定的中断谓词），可阻塞；
`PipePollEvents`/`PipeBuffered` 转为对象的 `PollEvents`/`Available`；fstat 报 S_IFSOCK|0777；
定位、租约、截断沿 pipe 规则失败。最后一个共享打开状态退役时对象收到一次 `OnLastClose`。
`SetNonBlocking` 改写共享打开状态的 O_NONBLOCK（F_SETFL），`NotifyReadiness` 递增就绪计数，
供对象在状态变化后唤醒 poll 等待方；对象自身不在 VFS 锁内回调 VFS。
VFS 自身析构、实现已退役时的 NotifyReadiness 为空操作，允许最后关闭回调通知就绪。

PipePollEvents 是不消费数据的快照查询：返回读/写/错误/挂断/无效位，普通文件或目录返回不支持。
读端有数据或无写端为可读，无写端同时报挂断；写端无读端报错误，剩余空间 ≥4096 才报可写。
PipeReadinessGeneration 是进程内单调计数，管道读写、端退役后递增并唤醒 WaitPipeReadiness；
等待方先取计数再查询，再以该计数等待，变化不会丢失。计数只表示“可能变化”，等待方必须重新查询；
其锁是叶子锁，持有时不进入其他 VFS 锁。

## 查找观察（ADR-0146）

`SetLookupObserver` 只为诊断报告只读查找（Stat、非创建 Open、OpenDirectory）的规范路径（别名已解析）
及结果：成功为 found，ENOENT 为 missing，其他错误不报。ListDirectory 对不存在目录返回空，只报 ENOENT。
在索引锁外、调用线程上通知；未挂观察者时成功路径只读一个原子标志。观察者异常被吞掉，guest 结果
不变；观察者不得重入 VFS，空函数解除。

## 进程工作目录

初始 cwd 为 /，由同一 VFS 的 guest 线程共享；路径或目录 FD 的 SetWorkingDirectory
原子校验并更新，失败不改变 cwd。路径形式逐目录检查，支持绝对/相对路径、点段与 ..，
根的 .. 保持根；缺目录 ENOENT，文件充当目录 ENOTDIR，坏 FD EBADF。
目录 FD 保留打开路径与删除事实，dup 共享；删除后同名重建不重绑旧 cwd/FD，
WorkingDirectory 报 ENOENT。cwd 以折叠路径解析，getcwd 返回 guest 所用拼写（仅 ASCII 大小写
可不同；经别名的前缀取规范拼写）。根目录作为文件打开 EISDIR，rmdir/rename 根 EBUSY。
普通数据路径同样逐目录解析 `..`，中间缺目录 ENOENT、文件作目录 ENOTDIR；
别名先解析到 guest 规范目录再取父目录，权限校验与 backing 读取只接收规范路径。
挂载条目仍拒绝 `..`，不对宿主文件系统执行 chdir 或路径探测；
无 symlink。别名祖先参与目录存在性判断，挂载点与内容同样折叠大小写。
