# 模块：memory

## 职责

管理 32/64 位 guest 地址空间、4 GiB 直接映射、权限、soft-MMU 调试后端与快照。

## 公共 API

- `GuestAddress`：严格 32 位 guest 地址；算术、对齐越界明确失败。
- `GuestRange`：64 位长度的半开区间，可表达完整 4 GiB 地址空间。
- `LowAddressGuard()`：`0x00000000–0x0000ffff` 默认保留区间。
- `AddressSpace`：4 GiB reservation 上的 Map/Unmap/Protect/Read/Write/Validate；
  普通 `Map` 拒绝重叠；`ReplaceAnonymous(range,protection)` 在同一锁内替换目标页及空洞，
  先准备宿主 backing，再仅清零目标 guest 范围，并发布权限、映射账本、直接页表与世代。
  参数或 backing 准备失败不改变已有 guest 映射；范围外页保持数据和权限。
  ReplaceAnonymous/MapAnywhere 可接收有界初始化字节：先准备 backing、清零并拷贝，
  再在同一锁内发布最终权限与世代；初始化超出映射长度在任何变更前拒绝。
  `MapAnywhere(bounds,size,protection)` 在同一账本锁内 first-fit 选址并 Map；默认从 bounds
  低端取最低空闲段，`MapPlacement::highest` 从高端取最高空闲段；两者均
  跳过低地址 guard 和全部已映射页（包括 PROT_NONE），无连续空间抛 bad_alloc。
  复用 Map 的清零、宿主 backing、direct-page-table 与映射世代发布；失败不占 guest 页。
  `RelocateAnonymous(source,destination,new_size,growth_protection,placement)` 在同一账本锁内校验
  源区全部已映射及源/目标不与 protected owner 重叠，准备宿主 backing 后忽略 guest 权限拷贝
  min(old,new) 字节并补零，逐页保留源权限、增长页使用指定权限，原子发布目标并卸载源区。
  destination 与源区必须不相交；无 placement 时精确替换目标页及空洞，有 placement 时在 bounds
  内复用 MapAnywhere 的保留窗口与高/低端空闲选址。校验或 backing 失败不改变两区字节、权限、
  直接页表及世代；成功更新两张直接页表和世代，在锁外通知源、目标两个范围。只拷贝 guest 字节，
  不重映射宿主页；提交后的宿主 backing 回收失败仅保留空闲 backing，不把成功搬移报告为失败。
  `ReserveWindow` 登记页对齐、互不重叠的保留窗口，仅为选址策略：bounds 未完全包含于某个
  窗口时，MapAnywhere/MapProtectedAnywhere 跳过该窗口全部页；bounds 完全在窗口内时
  照常分配。显式 Map 的重叠检查不变。登记不提交 backing、不发布映射世代，不进入
  DescribeMappings、统计或快照内容；RestoreSnapshot 保留窗口配置。ReservedWindows 与
  OverlapsReservedWindow 提供受同一锁保护的显式策略查询，memory 不定义业务地址。
  `ValidateMapped` 只检查映射存在性，映射账本与页权限独立，因此 `PROT_NONE` guard page
  不会被误判为未映射；`DiscardAnonymous` 在同一映射锁内拒绝 owner 保护范围并校验整段已映射，
  不看 guest 页权限清零匿名页，保持权限、映射账本和 backing 地址不变；完整宿主页的连续范围
  至少 64 KiB 时经 HAL 换成零页，避免小范围重置切碎宿主 VM 区域，首尾部分及小范围只清零目标字节；
  固定宽度标量访问在一次锁内完成验证与小端搬运；
  `CStringLength` 在一次锁内逐 guest 页验证并对连续宿主字节使用 `memchr`，越界页仍发布
  精确 fault。上限内未遇 NUL 时抛出 `std::length_error`（包括上限为零）。
  `BoundedCStringLength` 共用逐页扫描，未遇 NUL 时返回上限，上限为零时不访问内存。
  两者均不检查 NUL 或上限之后的页，之前遇到不可读页均抛出 `MemoryFault`。
- `PreflightWrite` 返回绑定地址、大小、线程与映射世代的不可伪造票据；
  `WritePrevalidated` 只在世代未变化时省略重复权限验证，映射或权限变化后必须在写入前
  重新验证。
- `AccessiblePrefix(address, maximum, access)` 在一次加锁内按页查询连续可访问字节数，
  以 maximum 和 4 GiB 边界为限。首页未映射或权限不足时返回 0，结果不保证后续映射稳定。
- `ResolveNativeRange` 在一次权限/边界校验后向同步 native 返回连续 backing 地址；
  调用者必须保活 process/Java owner，并排除使用期间的映射、保护和 restore 变化。
  仅受映射屏障保护的总线内部取指可跨调用保存地址；protected payload 继续沿所属 owner 的稳定寿命。
- `MemoryFault`：携带 guest 地址、访问类型、失败原因和 guest 线程 ID。
- `MemoryBus`：CPU 只依赖的 8/16/32/64 位小端数据访存及 16/32 位取指接口。
- `RegisterMappingBarrier` 为直接访问提供写前屏障。首次注册同步全部页；写方与注册、退役串行，
  在取得账本锁前调用 `Pause` 等待读者离开，映射、内容替换或丢弃成功后以变更范围 `Refresh`，
  最后 `Resume`，失败也恢复。屏障回调不得重入映射，受保护的访存观察器也不得发起映射变更。
  `InstructionPage` 仅供已注册且活跃的读者使用，按 execute 权限验证取指地址所在页，
  仅在下次对应刷新前有效。observer 或无直接取指支持时仍逐次走 `Fetch16/32`。
- `AddressSpace/MemoryBus::ObserveMappingChanges`：显式范围通知；Map、Protect、Unmap、
  匿名替换、搬移、first-fit 映射成功后发布，快照恢复发布完整地址空间。失败校验和普通 guest 写入不发布；内部 WriteMapped 刷新会发布。
  回调在账本锁外、变更返回前执行；订阅退役与正在执行的回调串行化，回调不得重入映射变更或订阅管理。
  mutable bus 必须转发，固定映射 bus 可不订阅；内存层不依赖 CPU 或 syscall。
- `AddressSpace/MemoryBus::CompareExchange8/16/32/64`：自然对齐、小端的强原子比较交换；
  在账本锁内验证 read/write 权限、固定 backing，并使用宿主无锁原子指令与 JIT 直接写
  竞争，禁止拆成独立读取与写入。失配返回 false；权限、映射、对齐错误保留 guest fault。
  未实现的 bus 明确失败。它只比较当前值，不负责 ARM reservation 或检测 ABA。
  observer 在提交并释放账本锁后收到 read，交换成功时再收到 write；fault 不发布事件。
- `CheckedMemoryBus`：完整权限验证和观察器钩子的 soft-MMU 调试后端。
- `DirectMemoryPageTable`：按 4 KiB guest 页索引的稳定数据页表；只有无 observer 的 RW
  非执行页可交给 JIT，其他页和跨页访问继续回退受检 bus。
- `ReadMapped` / `WriteMapped`：忽略 guest 权限读取/写入已映射页，供共享文件映射写回及节点刷新；
  整段先校验，未映射仍抛 MemoryFault，失败不写入。WriteMapped 在账本锁内搬运字节并推进 generation，
  锁外发布范围变更，保证写票据与翻译缓存失效；不临时改变 guest 保护位。
- `DirectReadPageTable`：独立的数据读取页表，仅发布已映射且具有 read 权限的页，
  包含 R/RX；不得用于写入或取指。observer 禁用，两张表使用相同映射发布及恢复边界。
- `DescribeMappings(maximum_ranges)`：同一锁内按地址合并连续同权限已映射页，仅返回
  range/protection；包含 PROT_NONE，超限明确失败，不复制 guest 内容。
  重载 `DescribeMappings(range, maximum_ranges)` 要求起址和长度均按页对齐，否则抛出
  `std::invalid_argument`；仅扫描区间内的页，返回的映射段裁剪到该区间。
- `RegisterProtectedOwner/MapProtectedAnywhere/ResolveProtected/UnmapProtected`：显式 owner
  capability 管理稳定 RW payload 范围；first-fit 复用同一账本，避开全部已占页，不另设固定堆区。
  owner bootstrap 一次验证完整 RW 范围后取得内部 backing 地址，只供上层封装 typed accessor；
  不对业务调用者发布裸 span。AddressSpace 不移动且晚于 owner/所有 view 析构。
  Protect/Unmap/ReplaceAnonymous 在同一映射锁内拒绝任意重叠，失败不改字节/权限/世代；
  错误通过 `ProtectedMappingError` 明确上报，owner 必须注入不重入内存层的 ledger 回调。
  owner 活跃（即使尚未分配）时 restore 在准备和提交前均拒绝并记账，保证 reservation base 稳定。
  payload 与普通 RW 非 X 页一样发布两张直接表，observer 规则不变；typed accessor 的宿主
  访问只做所属 block 边界检查，不经 Read/Write 锁。跨线程遵守既有 guest HB，不新增保证。
- `MemorySnapshot`：带版本、4 KiB guest 页尺寸、映射权限与内容的最小内存快照。
- `CaptureSnapshot/RestoreSnapshot`：合并连续映射并以事务式替换恢复内存状态。

## 不变量

- `0x00000000–0x0000ffff` 默认未映射。
- 越界和权限错误必须产生带地址、访问类型和线程信息的 fault。
- 取指检查 execute 权限；普通读取检查 read 权限，两者不得互相替代。
- 映射状态可序列化。
- Android guest 页固定为 4 KiB，不得暴露或继承宿主 16 KiB 等页面粒度。
- guest 映射与权限按 4 KiB 独立记账；共享同一宿主页的相邻 guest 页不得互相影响。
- 新匿名映射读回零；新提交的宿主零页按需使用，不主动读写整页。已提交页只清零映射范围内
  的交集，保证解除映射后复用及共享宿主页时仍读回零。
- 宿主后备页保持可读写且不可执行；取指、observer、跨页及不满足对应数据权限的访问必须
  经过 `CheckedMemoryBus`。读写直接表只发布 RW 非执行页，独立读表只发布 readable 页；
  两者随映射、保护、匿名替换、卸载和快照恢复同步更新。
- 不完整或不兼容的快照不得改变当前地址空间。
- 页索引和小端编解码必须在 32/64 位宿主及 GCC/Clang/MSVC 严格告警下保持类型安全；
  8/16 位值也必须先在足够宽的类型中移位和合并。

## 禁止

- 不得为兼容性全局扩大低地址映射。
- 不得暴露脱离权限账本生命周期的宿主指针，或让 observer/可执行页进入读写直接表。

## 测试

`tests/memory/` 的边界、权限、并发与快照测试。

`AddressSpace::TrySnapshot` 只 try-lock 扫描固定 4 GiB 页表，按 8 种权限统计已映射页（包括 PROT_NONE），并返回 mapping generation；不访问 guest 内容，锁忙返回 nullopt。
