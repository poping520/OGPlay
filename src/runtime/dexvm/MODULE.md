# 模块：runtime/dexvm

## 职责与边界

有界 Dalvik 解释器（ADR-0017、`docs/design/dexvm.md`）：负责类链接、Java 对象模型、
switch/threaded 解释、异常、线程/monitor、反射及 `java.*` core intrinsic。只加载应用 DEX
与 API 19 启动类路径；不提供完整 Dalvik/ART、动态 classpath、JIT 或 Android 服务。

## 核心契约

### 链接、类加载、反射

- 装配顺序固定为 `RegisterIntrinsics → RegisterBootDex（按启动类路径顺序逐个 DEX）→
  RegisterDex → Link`。各 DEX unit 保存自己的常量池缓存，解析使用方法所属 unit。
  同一描述符以先注册者为准，后续 boot DEX 副本忽略；应用 DEX 父优先。
  DexUnit 字节只读：应用及动态 DEX 持有 vector，boot DEX 可通过 owner + span 借用只读文件映射，
  owner 随 unit 保留；解析、链接和执行均不得原地写字节。
  intrinsic 默认是整类定义，boot DEX 同名类被忽略；声明 `MergesBootClass` 或
  `AdmitBootNativeMethods` 时，第一个 boot DEX 定义并入该声明：DEX 提供 class/field/
  hierarchy，带 handler 的同签名 intrinsic 覆盖方法体，无 handler 的声明让位 DEX 字节码。
  无绑定的 boot native 调用时记账并抛 `UnsatisfiedLinkError`。
  IntrinsicMethodDecl.adapter_review 是可选的诊断来源引用，随绑定保留至 LinkedMethod；
  dump-surface 同时标 implementation_source=adapter 与 review 引用，origin/binding 仍为
  handwritten/intrinsic。DEX 字节码接管该方法时清除。

  DEX 解析失败保留 loader 的 reason/offset，并标识 boot/application 来源及输入字节数。
- APK class_def 经同源重复校验；已登记 bootstrap 身份按 parent-first 胜出，不登记或混合
  APK 副本的层级、字段、方法、注解与 clinit，不要求字节码相同。常量池经现有惰性解析
  指向同一父类身份；同包 APK 独有类仍归 application。层级/布局/vtable/iftable 懒链接。
  启动时登记 ROM 类身份并校验 DEX 结构。非 overlay 的 ROM 成员及方法体按类物化，
  运行期受 VM 执行锁保护。GC 只扫描已分配的静态引用槽，不为扫描物化类。
  未触达可选类不阻断启动；触达后
  缺失层级、循环继承、非法覆盖只使触达的类及其依赖类不可用。bootstrap 未提供的类型
  即使位于 android.* 也从应用 DEX 加载；数组按需合成并支持引用协变及 Object/Cloneable/Serializable 关系。
- vtable 按名称和完整签名匹配继承槽，允许重写缩小可见性；父方法 private 不构成重写，
  按 Dalvik 4.4 b/7301030，包私有方法跨包/loader 仍覆盖同名同原型父槽。
  intrinsic 父类遵循相同规则；构成重写时仍拒绝 final 方法及未准入的 intrinsic 覆盖。
  不可访问的覆盖通过注入 Logger 以 first_and_count 限流记录双方类和方法；
  Interpreter.SetLogger 同步给 linker，早期链接的警告暂存并在首次注入时发布。
  调用解析仅找到相反 static/virtual 类别的方法时，经两后端统一转为 guest
  `IncompatibleClassChangeError`，供 Java catch 处理。
- ADR-0150：guest 链接/解析失败使用独立 JavaLinkageError，两后端共用 Java 异常展开，
  `Call` 同样返回真实 throwable。首次类链接失败传播原错误，再使用抛 NCDFE；成员解析失败
  只影响当前指令。缺方法/字段为 NSME/NSFE，种类不符为 ICCE、不可访问为 IAE，
  new abstract/interface 为 InstantiationError，abstract 分派为 AME；惰性结构预检为 VerifyError。
  Dalvik 4.4 final 方法覆盖失败经链接 bail 抛 VirtualMachineError（Class.cpp:2848）。
  成功缓存不得绕过 caller 访问校验或失败类状态。内部 handle/布局/受审 intrinsic 契约破坏、
  无法解析的 DEX 输入与受限执行器故障仍为 DexVmError，禁止按其消息猜测 Java 异常。
  survey 沿用既有显式记账/替身策略，不为这些失败添加中性返回。
- `SelectJniInstanceTarget` 单独提供 API19 `dvmGetVirtualizedMethod` 语义，不复用字节码
  invoke 的继承检查。private/构造器原样返回，接口按已实现接口映射、普通实例方法按虚表槽选取；
  ICCE/AME 为 JavaLinkageError，static 及槽越界为明确宿主契约错误，越界含声明类、分派类和槽位。
- `PrecheckMethod` 懒校验 opcode、寄存器/wide pair、invoke 参数、branch/payload 与
  move-result；对照 API 19 `CodeVerify.cpp`，不做全量数据流。
- 类由（defining loader ID、描述符）唯一标识。ROM BootClassLoader 单例对应 bootstrap，
  APK 的 ApplicationLoaders 返回应用 PathClassLoader。独立 run-dex 以 ROM system loader
  定义主 DEX。APK 进程的 system loader 通过封存 APK 路径查资源，主 DEX 定义由应用
  loader 提供。其余 ClassLoader 对象各获独立 ID，并由 GC 根保活至 VM 退出。
  基本类型的 Class loader 为 null，数组的 defining loader 来自其组件类。
- 应用 DEX 组在 Link 前一次性按顺序预登记，主 unit 保持为整数 cookie；同名类先到先得，
  后续副本不混入层级、成员或注解，所有应用 unit 同样遵循 parent-first。DexFile 打开外部
  VFS DEX 或归档时登记独立 unit，定义延后到 ROM DexPathList 或自定义 loader 调用
  defineClassNative；ROM MultiDex 追加 dexElements 只影响这些外部 unit 的可见性。主 cookie
  的定义与去重类名枚举覆盖整组，次级 unit 不作为独立 cookie，也不能被单独关闭。
  同一 loader 经另一个 unit 再次请求已存在的类时复用已有身份。动态定义的类链接失败时按 dvmDefineClass 从该
  loader 类表撤下，重试重新定义并报原错误。unit 与类保活至 VM 退出，支持关闭未用 cookie，不卸载类，
  不接受 ClassLoader.defineClass(byte[]/ByteBuffer)，不做 dexopt。
- 常量池缓存按（DEX unit、引用类的 defining loader）隔离。非 bootstrap 解析先查已 initiate
  的名字，再调用真实 loader 的 ROM loadClass 并记录成功结果。应用 loader 对 boot 或应用 DEX 组
  命中保留直连路径。findLoadedClass 只读当前 loader 的已加载记录，按 Dalvik 接受斜杠名字。
  懒链接和目录修改由 VM 执行锁串行化，等待其他线程链接时释放执行锁。
  父类、接口、反射签名和注解按相应声明或引用类的 loader 解析，跨 loader 的覆盖签名在类
  初始化前验证类型身份。宿主的无 loader FindClass 保留 bootstrap 后 application 查询。
- VMClassLoader 按启动类路径顺序查询资源，ROM ClassLoader/ZipFile 提供 APK 资源与
  Enumeration。jar:file URL 读取已封存的 guest 归档，条目名保留原文，只解码归档路径。
- Class 与 AnnotationAccess 的字段和普通方法归 ROM；Class 仅绑定 pinned core.jar 的原版 native。
  Class.forName 的 Java 层决定 null loader 的归一化（当前 pinned libdvm ROM 为 system loader），
  classForName 只消费传入的 loader 身份；Class.newInstanceImpl 跳过 ROM newInstance 帧检查 caller。
  Class.getDex 按所属 DEX unit 惰性缓存 ROM Dex.create(ByteBuffer) 的结果。完整映像经既有
  guest direct-memory 分配器放入 guest 地址空间，先经 JNI 同用的 ROM DirectByteBuffer(long,int) 构造器建立 buffer，
  再发布只读视图并用 AddressSpace.Protect 将页设为只读；不复制到 Java byte[]。
  cache 的 ByteBuffer/Dex 是 GC 根，映像由 VM 所属 process 持有至 teardown；无 DEX 的合成类、
  intrinsic-only 类、数组和 primitive 返回 null。未注入 guest 内存接口的独立 VM 明确失败。
- `ReflectionRuntime` 是 Method/Constructor/Field metadata 与 wrapper 的唯一工厂；cache 不持
  guest ref，wrapper 可回收。`getMethod/getDeclaredMethod` 按名称和参数沿本类、父类、
  接口定向查找，只解析同名候选，命中后才解析返回/异常类型；`getMethods` 等枚举接口才建立
  完整 metadata。JNI ID 转 Method 通过完整 descriptor（含返回类型）定向查找，不解析
  无关方法的类型。反射方法和构造器按 Dalvik 的成员标志检查 caller/loader/package，方法检查虚派目标；
  Class.newInstance 另查声明类，protected 字段另查 receiver。invoke 统一处理可赋值、unbox/
  widen、虚派、boxing 与原异常身份包装。

- 运行时注解的 class/field/method/parameter 与默认值均来自本成员所属 DEX unit，统一由
  AnnotationRuntime 物化；Method/Constructor 注解不继承，参数有 item 时按原始 list.size
  发布独立二维数组（含显式 0），无 item 时才按原型发布空矩阵，不补 synthetic 参数。
  Signature 为 system 元数据，由原版 libcore GenericSignatureParser 与 Type 实现解析，
  支持 class/field/method/constructor 泛型、type variable、wildcard 和 generic array；无签名
  回退原始类型，畸形/缺失类型保留原版 Java 异常。enclosing declaration 从受检元数据取得，
  不按名称猜测。通用 Proxy 执行原版 Java 校验/loader 有序接口缓存，生成类继承 Proxy；
  intrinsic 方法通过真实 Method/boxing 转发 handler，异常按声明交集传播或包装。注解仍用受限合成类，
  私有 throws 字段只保留形状，完整统一迁移未完成。

线程运行时通过显式 shutdown observer 唤醒上层注册的 native 阻塞点，随后 join 宿主线程。
Android MessageQueue 的队列等待由此在 VM 线程回收时展开。

### 对象、GC、执行

- Posix.statvfs 经 IoRuntime/IoFileSystem 查询 GuestFileSystemStats，检查计数不变量与
  API19 long 范围后调用原版 StructStatVfs 构造。errno 穿透；未知统计后端记账失败。
  StatFs 的快照/restat/异常转换/字节算法与旧 int 截断执行 BootDex，不提供 fstatvfs。
- AllocateJniObject 使用当前调用线程 context，按 API19 拒绝不可实例化类，运行类初始化
  与分配安全点后创建真实继承布局的零值实例，不执行实例构造器或自动创建 native peer。
  clinit/堆预算/宿主分配错误返回 Java throwable；成功和异常均交给 owner 发布引用。
- `JavaObjectModel` 提供 session 级非移动句柄（0=null）；VM 实例/Object[] 自有存储，
  primitive array 复用 JNI store。JavaObjectInterop.resolve_class_mirror 由 bridge 注入；FromIdentity 在普通
  对象导入前恢复已有 ClassObject，因此原生 Class[] 元素与直接 jclass 保持同一类镜像。
  clone 生成新 identity 并浅拷贝；host-backed 对象必须显式声明
  clone/destructor 策略。同一 Object[] 的区间复制由对象模型委托共享 JNI store 或本地存储，
  先验证范围，再重叠安全地批量移动既有引用；跨数组仍逐元素校验并保留失败前缀。
  JNI primitive array 导入时通过显式 interop callback 取得 kind 对应的真实数组类，
  不将数组声明成 Object 或按元素宽度合并类型；无 VM interop 的独立 store 不推造类 ID。
  Class 镜像保留原 class_object 身份与 represented-class 缓存，但同时按链接后的 java.lang.Class
  布局分配实例槽；ROM name/dexTypeIndex/dexClassDefIndex/dexIndicesInitialized 只有这一份状态。
  GC 与普通实例一样扫描 tagged 引用槽（包括 name），回收时退役槽板；不改变 ClassOfClassObject。

- primitive Record 缓存与 store 共持的长期 typed view；aget/aput 只做 Record/边界检查和
  下标读写，无 store map/锁、accessor 构造、AddressSpace Read/Write 或单元素 vector。
  Java 多线程对同一数组允许普通数据竞争，store 不再串行化元素访问；long/double backing
  至少 8-byte 对齐，发布仍依赖 monitor/volatile/pthread/futex，不承诺多元素一致快照。
  sweep 先退役 Record view，再由 store 退役 entry view/释放 backing。VM Reserve 是唯一
  堆账本；native New 创建即收费，import 不重复收费。
- BorrowByteArray 在 VM 锁内为宿主消费者借用稳定 byte[]。最后一份借用释放前，数组是
  GC 强根且 backing 不移动。消费者释放借用时丢弃所有指针和跨度，借用必须早于 VM teardown 退役。
- GC 是分配驱动的精确 STW mark-sweep；roots 包括 frame、结果/异常、static、JNI、Thread、
  intern/Class 与 integration roots。JNI 强根中的未登记对象数组在标记前按 identity 导入，数组中未登记的
  元素在标记到该数组时导入，只被死数组引用的元素也登记，以便同次回收。
  持 guest ref 的 intrinsic 状态用具名 state table trace/sweep。表用 `owners` 列出有状态的对象，或用 `owns_type`
  声明状态由哪些类的字段定位，GC 只对这些对象回调；两者都不提供时逐对象询问。漏报的对象不会被 trace 或 sweep。
  嵌套调用的新引用用 `RootScope`。Weak/SoftReference、JNI weak、intern 与 identity hash 遵循
  API 19；异常构造的 64 KiB 应急区按执行上下文计，用深度计数和 RAII 恢复，嵌套不补额度；
  其他上下文的普通分配一律走普通堆账本。allocation context 在 VM 执行锁内通过显式
  budget source 查询应急预算，primitive store 将该事实传给 provider，允许使用预提交 backing 应急池；不靠
  全局/TLS 推断 owner。provider 应急池耗尽明确失败，不再次构造 OOME。
- guest native 资源字段回收规则显式指定无效 token（默认 0，API19 ZIP streamHandle 为 -1）；
  未初始化的 0 不登记资源，GC/teardown 清字段时写回对应关闭标记并调用静态释放入口；
  实例 native 的宿主实现可登记直接清理回调，以原版方法为资源身份，回收后不再借用 owner。
  宿主单调 token 的显式释放只记 cleanup/token 标记，GC 扫描时跳过并写回对应关闭标记；
  guest JNI 通过登记的 owner 候选索引即时清零并保活，失败时恢复，不在 free 时全堆扫描。
  资源清理保存并 root VM 原异常/结果，通过 NativeMethodBridge 清理 scope 隔离 native
  pending，退出恢复原状态；失败及未尝试资源回队列，普通 JNI pending 行为另见 ADR-0153。
  外部宿主 GC 遇到绑定到其他宿主的默认 execution 时只扫堆，将 guest 清理留队，
  由合法 execution 所有者的后续 GC/退出释放，不借用活动 Java 栈。
- System.gc/Runtime.gc 显式调用同一 STW 收集器，普通回收保留 SoftReference、压力回收清软引用。
  weak/soft 清理先于 finalizer 保活。复标记只从 finalizer 保活的对象继续，phantom 在其后清理/入队；入队唤醒原版队列等待者，
  无队列的引用同样清空。新 invoke 前废弃旧 result 槽，不能将过期返回值当强根。
- 对象模型完成实例分配后通过显式 observer 调用 FinalizerReference.add，解释器只识别真正
  覆盖 finalize 的类；Java referent/zombie/list 是唯一状态。原版 Daemons 用真实 guest/host
  守护线程执行 finalize，异常记录后吞掉；复活对象不再第二次自动登记。runFinalization
  按原版 LIFO 队列执行 sentinel 协议，与 Dalvik 一样不保证等完已排队的旧任务，VM 不改写队列。
  watchdog 使用统一 Clock 的 10 秒阈值，原版 handler/guest exit(2)
  不终止宿主进程。详见 ADR-0151。
- native 关闭在释放 VM 锁前按已登记 cleanup/token 占有 owner 字段并保活；成功退役、异常恢复。
  与 Java finalizer、GC/teardown 共用关闭事实，不能重复关闭 peer，也不将非法 token 伪作成功。
  摘要类的浅克隆不取得原上下文的所有权，Java clone 通过 EVP_MD_CTX_copy 为新对象安装独立 token。
- Thread runtime 核对对象身份而非可复用 handle；死 Thread 的 host/context tombstone 延至
  teardown 回收，新 identity 可合法复用其句柄，不重启旧 Java Thread。
- Runtime maxMemory 是当前 growth limit，totalMemory 是已提交目标（至少 allocated），
  freeMemory 为 total-allocated；VMRuntime 的利用率按 Dalvik 1024 刻度并限制于 0.2..0.8，
  普通设备 memory class 保留初始 growth limit；clearGrowthLimit 将活动上限升至 maximum，native allocation/free 独立计数并按堆配置驱动 GC/
  finalization 水位。不查询宿主剩余内存。
- 堆按 ADR-0172 采用 API19 1 GiB 设备档位，区分 initial target、growth limit 与 maximum：安全分配点越过当前目标先 GC，再增长，
  越过增长上限时执行 before-OOM GC 后才失败；GC 后按 live set、利用率和 min/max free 调整目标。
  非安全点分配抬高软目标时登记 GC 请求，在分配或字节码轮询安全点执行。
  min free 取该档位的 max free（8 MiB）而非原值 512 KiB，以减少停顿次数。
- 停顿内完成标记、引用处理、state table/monitor/JNI weak 清理和记账，死对象的句柄与 identity 立即失效。
  安全点分配触发的 GC 和 Runtime.gc 将宿主存储留给 `ReclaimStorage`，在后续分配中分批释放，句柄此后才可复用；
  下次标记前清完剩余部分，payload provider 拒绝分配时先清完再重试一次。其余显式 GC 在返回前清完。
- Throwable 栈以方法身份与 DEX PC 保存，物化时读取同 DEX unit 的 source/debug_info；无调试信息保留未知位置，真实 native 入口保留 Native Method 帧。check-cast 的 CCE 消息使用可读类名与数组维度。
- `Interpreter::Call` 返回值或未捕获 Java 异常；寄存器带类别 tag，默认 512 帧。invoke 只有
  interpreted/intrinsic/native bridge 三路；缺实现记账失败。致命故障附有界 guest stack、指令、
  target/参数诊断，不依赖 trace，也不输出 host 地址。
- `FastCode` 只从已预检字节码派生，不改 DEX、不持 guest ref。默认 threaded；threaded 在
  GCC/Clang 用 computed goto、MSVC 用稠密 switch；两者共用 target/shape/异常/clinit 语义，
  `force_all_bridge` 是永久等价门禁。String 与 NIO 方法在链接时按方法身份记录 fast_op，
  threaded 在唯一目标调用点缓存该标记，多态调用点在选中目标后读取。仅加速确定的成功路径，
  需抛异常或无法判定时执行原版方法，启用 trace 时关闭快路径。
- threaded 的直达指令保留寄存器 tag 检查，共用同一套 opcode 实现。无法确认成功时在原 PC
  进入检查路径，不重复计 tick 或 trace。数组访问不跨指令持有对象记录。字段只缓存已验证的槽号，
  静态字段在声明类初始化完成后才可命中，每次从类记录取得当前存储。
- 每个执行上下文按需分块复用寄存器。活动帧的寄存器地址固定，新帧清零，GC 仅扫描活动帧的
  寄存器范围。threaded 在同一次 Run 内切换解释帧，保留调用方 invoke PC 至正常返回。
  到达该次 Run 的入口深度或需要异常展开时交回 Run，离开前同步 tick 和指令计数。
- virtual/interface 调用点按接收者类缓存最近一次成功选择的目标，super 按调用方固定目标。
  链接器以 deque 保存已发布的类和方法，追加不移动已有记录，VM 存续期内不卸载。
  缓存仅引用这些稳定记录，方法种类及 native 绑定每次调用重新读取。
- 内核定位：threaded 是生产内核，依赖分派或调用点的性能特化只做在 threaded，游戏场景与性能门禁以它为准；
  switch 是参考内核，作为纯字节码语义基准、差分对照和排障后端，只接受语义修复，不接任何性能特化。
  与分派无关的语义和性能改动放在共享层；opcode 层的语义修复两个内核同步修改。一致性套件两个内核都要跑。
  默认后端为 threaded，switch 需显式选择（run-apk `--dexvm-interpreter switch`、run-dex `--backend switch`）。
- `VmExecutionLock` 是可重入全 VM 单写/STW 边界；阻塞按原深度释放/恢复。锁序固定为
  execution→thread runtime→context table；自动堆 GC 只在安全点触发。
  锁竞争按 FIFO 准入；普通字节码每 1024 tick 的稳定安全点可向等待宿主让出，保留
  guest monitor、完整递归深度及 frame roots，不发布真实阻塞或重置总 tick 预算。
  可嵌套的宿主线程防线作用域 `VmYieldForbiddenScope` 跳过公平性让步，显式阻塞释放则抛出带锁名的 `internal_invariant`。

### 线程、monitor、时间

- 一个 guest Thread 对应一个 host thread、execution context、A32 CPU、guest stack、Bionic
  TLS/JNI local frame；解释仍由全 VM 锁串行。同步 worker 等待可显式维持 Clock 停摆区间，
  短暂重取 VM 锁不重置起点，补时仍受该区间真实耗时限制。start 虚派真实 `run()`；interrupt/join/sleep/
  park/uncaught handler/ThreadGroup 使用唯一 runtime。priority/daemon 不映射宿主调度或退出。
- tick 预算只约束 `ExecutionTickBudget::per_entry` context 的顶层入口（主 Looper 每次 pollOnce
  续期，JNI 附加线程按调用计）；Java worker 的 `run()` 与 Android 一样不设指令预算，
  忙等或长循环只由 teardown stop 与 Clock 截止时间终止。
- execution scope 经显式 CpuTimeProvider 取得进程共享线程账户；仍沿已有 token/TID 映射，
  不另建线程身份表。外层进入/离开绑定运行区间，VM 锁排队、monitor/Object.wait、sleep/join、
  park、clinit 与 timed-park 补时使用 base off-CPU 作用域；执行 native 算法的解锁不一概停止计时。
  独立 VM 未注入账户时不记账。原语覆盖及未覆盖的宿主等待见 base MODULE。
- monitor owner 是 context token；wait 完全释放并恢复 recursion，notify/interrupt/shutdown/
  Clock 唤醒。Java 时间查询可读取纳秒值，等待仍使用从同一读数派生的毫秒。非 owner 操作抛 IllegalMonitorStateException。deadline 只用注入 Clock；无 Clock
  明确失败，禁止读取宿主墙钟。
  存在 entry waiter 时，guest monitor 按 FIFO 交接，释放者不能插队。释放 monitor 仅在仍有 entry waiter 时广播，
  notifyAll 仅在等待集非空时广播。monitor 与 sleep/join 在释放各自条件锁前登记等待，
  Clock 发布后在登记锁内只通知已到期的等待者。跟随模式下 wait、sleep、join 和 park 按距 guest 截止时间的
  剩余时长做宿主限时等待，到点自行复查，读数未变时恢复至少 10 ms 的复查间隔。手动步进仍须发布通知。
  `BlockingOwnerDeadlineMillis` 仅在直接持锁者处于限时等待集时返回其 guest uptime 截止值，不代替等待或派发回调。
  ADR-0171：生命周期停摆时由最早到期的限时等待者每隔至多 4 ms 复查并补时，离开时交接。
  补时上限为起点 uptime 加注入的真实流逝时间及自身截止时间，恢复后不补时、不回拨。
  有界生命周期 scope 另使用统一 Clock 的 steady deadline；Java 指令、monitor/睡眠与
  clinit 等待检查同一不可续期预算。到期以非 Java 控制故障退出、移除等待账本，
  不返回伪造通知；正常 Java wait/异常仍按原规则恢复 monitor。
- 原生信号可发给正在执行或等待 Java 的线程，handler 只在该线程上运行。monitor 进入、Object.wait、
  join、sleep、clinit 等待和 MessageQueue 轮询把 NativeSignalDeliverable 纳入唤醒谓词，取回 VM 执行锁后
  DeliverNativeSignals 再继续原等待（MessageQueue 如 epoll EINTR 返回重轮询）；字节码在周期安全点投递。
  SignalDeliverable 会在等待锁内调用，不得取 VM 执行锁。网络、管道与子进程等待不投递。
  通过 ROM 主 Looper 异步派发的进程关闭可以从宿主设置默认 execution 的截止时间，
  由其所有者退出 Looper 后清除，再运行资源清理。
- execution context 进入时验证活动宿主归属；阻塞释放 VM 锁不解除归属，禁止异宿主
  重入或删除活动 context。JNI 附加线程注册既有 context，不创建宿主线程；Thread 身份
  按需初始化并使用 JNI attachment 的可选名称，存活期间进入 GC roots，detach 后终止并唤醒 join。
  root Thread 在 APK 生命周期中存活到 Shutdown；只有独立 run-dex 在 main 返回后调用
  `FinishRootThread`，按 dalvikvm DetachCurrentThread 使 root 死亡并唤醒其 joiner。
  生产 bridge 还将默认 root execution 绑定到创建宿主，空闲时也禁止由后台借用。
  Java worker 的 run 与未捕获异常分派共用其 execution scope；分派期间的异常引用
  显式保活，处理器中的 Java/native 调用不回落到默认 root。
  `Thread.run` 的目标异常保留 throwable 身份，未处理的 worker 故障报告附 cause 链和每层可用的首帧。
- stop 每指令检查；shutdown 先 stop/join 再展开 context。class init 对同 context 重入，其他
  context 释放执行锁等待，完成/失败/teardown 均唤醒。
- host lifecycle 的 worker-progress 等待使用显式 wall-time 上限，且不获取 execution lock；
  常驻 runnable guest 不能阻断 Surface 等后续平台事件发布。普通 guest `Thread.yield()`
  仍使用既有 `Yield()` 语义。

- System 标准流由 ROM 初始化，Posix 标准输出经进程诊断出口记录，run-dex 可显式注入
  `SetConsoleSink` 按原字节接收 fd 1/2，支持独立 stderr sink。System.setOut/setErr 由 ROM
  改写各自静态字段。
  `InterpreterConfig::enable_assertions` 只对应 dalvikvm `-ea` 全局开关，APK 运行保持关闭。

### Core intrinsic 与专用 runtime

- `Runtime.availableProcessors` 与 `Posix.sysconf` 的 API19 核数 selector 96/97 消费同一
  `CoreIntrinsicServices.cpu_cores`（由 bridge 注入进程配置）；不从 VM 锁或宿主硬件推导。
  页大小 selector 39/40 返回 API19 的 4096 字节，其余 selector 记账并明确失败。

- `CoreIntrinsicCatalog(services)` 按 family TU 聚合拥有型 handler；非 Android 类只能在 core，
  平台事实只经 `CoreIntrinsicServices` 注入。Builder 只声明 own members，override 必须显式，字段
  经 bound token 访问；flags 统一来自 `access_flags.h`。
- 手写 intrinsic 的可覆写性必须与 AOSP 4.4 ROM 一致，以 `framework_contract` 的 A1 为门禁；
  ROM final 类的方法不计 A1。已实现的模板方法对 this 的调用须经既有 VM 虚分派入口，
  默认被调 handler 保留原有 C++ 行为，应用覆写与 super 调用分别进入覆写和原 handler。
- 集合、并发、IO/对象流、日期、framework 值类、Throwable、Uri、UUID/JCA、Cipher/证书等普通
  Java 逻辑归 BootDex；字段/数组是唯一状态。native 仅保留受审边界，不得恢复重复 C++ 算法。
- ROM Java 拥有字段和普通方法，宿主实现 native 与进程内服务。存量替换和覆盖按阶段移除，
  禁止新增整类替换，非 native 方法仅允许符合 [AGENTS.md](../../../AGENTS.md) 的宿主加速。
  ROM Looper/Handler 管理消息协议，宿主只提供 native poll/wake。
  DatagramPacket 与 DatagramSocket 状态归 ROM（PlainDatagramSocketImpl 经 Posix 收发）。InputSource 的值状态和 Appendable 接口归 ROM；SAX 使用 [BootDex 文本流适配器](../../guest/xml/MODULE.md)。
- `IoRuntime` 只持文件资源、本地接口查询描述符与增量解码状态，文件仅走注入 `IoFileSystem`；API 19
  File/FIS/FOS/RAF/FileChannelImpl 普通算法来自 BootDex，Posix 文件 native 是唯一入口。
  Posix.open 经 VFS `DecodeArmLinuxOpenFlags`；IoRuntime::OpenFile 与 IoFileSystem::OpenHandle
  传递完整 VfsOpenOptions 及独立的 close-on-exec 位，不丢弃 sync/direct/no_atime、目录与非阻塞状态。
  O_PATH/访问模式 3 抛 EINVAL 的 ErrnoException，并按解码结果的 id 记账。FIS/FOS 的
  OpenFileDescription 保存隔离的 VFS descriptor 与访问模式，同一逻辑 FileDescriptor 共享
  VFS offset；未登记的非负 guest fd 可按 HandleInfo/HandleFlags 惰性接管，不复制数据或移动 offset。
  DuplicateHandle 共享 VFS offset，关闭互不影响；GC sweep 只移除登记，不关闭 fd。
  IoFileInfo 的 device/inode 由文件系统的路径与句柄查询同源提供，Posix.stat/lstat/fstat
  通过原版 StructStat 构造器报告 st_dev/st_ino；VFS adapter 与 native stat/目录项共用身份。
  接口查询描述符不对应 VFS/host fd，只允许同拓扑表的地址 ioctl 与幂等 close；
  其他操作记账失败，不能惰性接管为普通文件。接口事实经 CoreIntrinsicServices 显式注入。
  FileChannel 的当前受检操作也只消费该状态，定位传输保持源 offset 且不伪造 mmap。
  RandomAccessFile 的定位、长度与截断同样走该 descriptor；IoFileSystem 错误携带真实 VFS errno。
  `Posix.mkdir/remove/rename` 不经 bool 降级，VFS 的 ENOENT/EEXIST/EACCES/ENOSPC 等原样构造
  `ErrnoException`，使原版 `File.mkdirs()` 能在 ENOENT 时递归创建父目录。
  相对路径不读 host cwd，逻辑 FileDescriptor 不存 host fd。`ZipRuntime` 复用严格
  ZIP parser/inflate。
- `NetworkRuntime` 只持有会话注入的 `runtime/net` 栈，不保存 socket 状态。
  `libcore.io.Posix` 的 socket/socketpair/bind/connect/listen/accept/getsockname/getpeername/
  sendtoBytes/recvfromBytes/poll/shutdown/getsockopt*/setsockopt* 与 getaddrinfo/getnameinfo 直接
  使用该栈的 guest 描述符号（与 ARM syscall 同一 FD 表），ROM `PlainSocketImpl`、`IoBridge`、
  `Socket`/`ServerSocket`/`DatagramSocket` 与 `SocketFactory` 原样运行。阻塞调用释放 VM 执行锁，
  数据经临时缓冲复制，不跨解锁持有 Java 数组。F_SETFL 只改 O_NONBLOCK（IoUtils.setBlocking）。
  getaddrinfo 按 AI_NUMERICHOST/AI_ADDRCONFIG 与 family 提示筛选，失败一律 EAI_NODATA（与 Bionic
  代理解析一致），关闭的 FileDescriptor 上的操作报 "Socket closed"。`AsynchronousCloseMonitor`
  无需额外动作：关闭 socket 即令阻塞操作失败。未注入栈时 socket 族 native 返回 ENOSYS 并记账。
- `ProxySelector` 使用 ROM `ProxySelectorImpl`（无 http.proxyHost 等属性时为 DIRECT）。
- URL 仍是现存整类替换：解析与组件、`toURI`/`toURILenient`、`URL(URL, String)` 相对解析由其提供；
  http/https 的 `openConnection` 按 API19 `URL.setupStreamHandler` 交给 okhttp.jar 的
  `HttpHandler`/`HttpsHandler`，HTTP 协议、重定向、缓存与 HttpsURLConnection 默认工厂/校验器均为
  ROM 原样；jar: 仍走封存 classpath 的只读连接，file: 明确失败。
- `System.lineSeparator` 在 ROM 类初始化时冻结。Java Properties 由 System 持有，宿主读取
  属性经 ROM getProperty。specialProperties 从已注入的 guest VFS 取得 `user.dir`。
- NIO Buffer、类型化数组/字节视图、MemoryBlock、ByteOrder、NIOAccess/NioUtils 与 Memory
  的字段、普通方法和构造器原样运行 API19 ROM。只绑定 ByteOrder 与 Memory 原版 native；
  不再有 NioRuntime 或 Buffer 状态侧表。MemoryBlock.allocate 的 byte[] 是普通 GC 强边，
  外部 DirectByteBuffer(long,int) 是非拥有借用。FileChannel.map 经 Posix 与 native 共用文件映射，
  ROM MemoryBlock 使用原有 direct memory 读写入口。
- NioBufferAccess 只缓存链接后的字段槽，按 ROM 字段取得 cursor、字节序、只读性、backing 与
  当前 guest 地址。宿主同步借用数组 payload，调用者保证 reachability 和 VM/映射寿命；
  primitive array 的 Bytes 不复制、不 pin，不允许跨 VM 解锁或 GC 保存跨度。
  GuestMemoryRuntime 仅提供受检同步地址解析和调用期临时存储，不持 Buffer 引用。临时存储由
  `Borrow` 租约必定归还：不超过 1 MiB 的块按 2 的幂分级，归还后保持映射供后续调用复用，
  空闲总量有上限，arena 耗尽时先收回；更大的请求每次映射和释放。调用者只能依赖请求长度内的内容，
  不能保留归还后的地址。
- threaded 的 NIO 成功调用快路径覆盖 Buffer 游标/基础构造、具体 Buffer 标量与 Memory
  标量 native；类型/越界/只读/mark 等无法证明成功时执行原方法。测试可单独关闭 NIO 快路径；
  trace 时关闭，switch 不接入。状态只写回 ROM 字段，浮点保留原始位型。
- `UnsafeRuntime` 使用逻辑字段令牌；访问校验类型/对齐/边界，CAS 要求执行锁，引用写入保留
  GC tag/assignability。令牌不是地址或 GC root。
- ICU 固定为 ICU4C 51 与 `/system/usr/icu/icudt51l.dat`；已准入族均下沉宿主，由 Interpreter 独占的
  [IcuRuntime](intrinsics/icu/MODULE.md) 管理宿主类型化 token，ROM finalizer 与 VM 析构回收。
  原样 ROM 的算法与字段不变，guest ICU 自有桥已退役；Java ZIP native 也已下沉 [宿主 zlib](intrinsics/zip/MODULE.md)，guest 自有 JNI SO 已删除。
  `BigIntRuntime` 独占宿主 OpenSSL BIGNUM，保持 per-VM 受检逻辑 token 与 owner/GC 生命周期，
  并延迟创建一个 BN_CTX。NativeBN 全部 API19 native 在 VM 执行锁内执行，遵循
  [intrinsics](intrinsics/MODULE.md) 的错误、ARM32 word、失败提交与预算契约；token 不是地址。
  NativeCrypto 与私有密码 native 同样下沉宿主 OpenSSL，支持范围见
  [Conscrypt](intrinsics/conscrypt/MODULE.md)；ConscryptRuntime 的 per-VM 类型化 token 接入字段资源 GC/teardown。
  宿主 OpenSSL SDK 为必需依赖，缺失在配置期失败；Linux 恢复构建须提供对应 SDK。
- PM 值类闭包归 BootDex；PackageManager 方法查询不依赖无关签名。
- 本地 Binder、IBinder/IInterface、Parcel、ResultReceiver/IResultReceiver 的普通 Java 协议归
  BootDex；integration 只覆盖 Binder 身份/线程策略 native 与 Parcel 字节/引用 native 边界。
- ArraySet/LruCache/Pools/Property、Point/Rect、MathUtils/Patterns 与 framework exception
  归 BootDex；Point、Rect、AndroidException 不保留普通方法 overlay。
- API19 Settings 与 NameValueCache 执行 ROM，包括 moved-key 路由、数值转换与异常；
  有界存储经进程内 Settings provider 与 IContentService，不使用非 native overlay 或 Binder IPC。
- API 19 ext.jar 的 Apache HTTP 与 Commons Logging 原样在 BootDex；socket 经 ROM
  `PlainSocketImpl` 进入同一 guest socket 栈，HTTPS 走 ROM Conscrypt 与宿主 TLS；SSLEngine 与 server TLS 明确失败。
- API 19 `Animation$AnimationListener` 作为独立嵌套接口进入 BootDex，只提供类型、访问标志
  与三个抽象回调签名，供应用类链接和接口分派；不纳入 `Animation` 本体或动画执行。签名中的
  `Animation` 仅作类型描述符，不因此承诺动画框架。

## 文件分工与不变量

- linker：`class_linker.cpp` 注册/布局/vtable，`class_linker_resolve.cpp` 解析/type relation，
  `method_precheck.cpp` 预检，`fast_code.cpp` 构建缓存。`DefineRestrictedAnnotationClass`
  只在 `Link()` 之后按已加载 annotation interface 追加实现类。
- interpreter：`interpreter.cpp` 主循环，`interp_threaded_*.inc` threaded，
  `interpreter_context.cpp` context/锁，`diagnostics.cpp` 诊断，`vm_threads.cpp` 线程。
  穿出 intrinsic handler 的 MemoryFault 由 `runtime.dexvm.intrinsic_fault` 记录故障字段、方法、context token 与最多 64 帧 Java 栈；只记录不包装，同一异常在最内层边界记录一次，内部已捕获的访问故障不记录。
  `annotation_runtime.cpp` 物化受限注解实例与成员取值。
- intrinsic：`intrinsics/catalog.cpp` 显式聚合固定 family TU；每类唯一声明函数与实现同址（命名规则见 intrinsics MODULE）。
  禁止静态自注册、misc 巨石、空 handler、平台事实反向依赖。
- 依赖仅指向 base/loader/runtime-jni；平台 provider 经注入获得。guest 输入全部受检，未实现必须
  记账并失败。缓存不得跨可能扩容操作保存 class/member 引用或 host pointer。
- 固定 BootDex 类可按类显式准入其原版 native 声明到 guest JNI；准入不定义类或复制成员，
  未导出的符号仍明确失败。该机制用于 API 19 `NativeConverter`、校验和与压缩流 native，
  并由制品审计校验签名集合。
- Gap survey 默认关闭；开启后类层次、常量、成员声明与正常模式一致，仅对被调用的未实现
  方法/构造器（intrinsic、BootDex 声明，含 JNI/反射入口）、被访问的非恒定未实现字段及 API19 未声明成员生成
  0/null/void 并记账（来源、通道、首次序号/时间/前 5 帧栈、次数）；结果永远不是兼容性结论。

## 尚未实现与测试

Field 与 Class 共享运行时注解查询：runtime-visible 递归 encoded value、AnnotationDefault、
`@Inherited` 超类继承与受限实现类成员分派。Method.getDefaultValue 读取声明默认值。
Method/Constructor/参数注解与泛型查询由运行时元数据及原版 Java parser 提供；
注解合成类尚未统一到 Proxy，私有 throws 字段仅保留形状。
反射字段、方法、构造器元数据按成员类别独立按需构建；字段查询不得解析无关方法签名。
未实现 defineClass/DexClassLoader、多 classpath namespace、完整 Charset/PKIX/TLS
及完整 Java/Android 平台。

定向测试位于 `tests/dexvm/`：interpreter/fast-code/linker、reflection、GC、thread/monitor、IO/
network/NIO/Unsafe、BootDex 后端参数化（默认只跑 threaded）与 dexasm readback。只构建受影响目标并运行相关用例；完整
验收与 title gate 按顶层约定执行。

### Runtime shutdown

Runtime singleton、hook List、shuttingDown 与 add/remove/exit/halt 普通方法由 pinned BootDex
拥有；不得建立 C++ hook 注册表。nativeExit 保存 per-VM 有符号退出码，停止所有已有 execution
context，通过 thread_stopped 展开而非 Java Throwable；退出后 Call 明确拒绝。RequestShutdown
只发布停止和唤醒，不 join；进程所有者在 guest 栈退出后负责 Shutdown/join。Thread 未捕获
异常仍走现有 handler/进程失败策略，不为 hook 吞异常。宿主取消不等于 Runtime.exit。

### Builder

AbstractStringBuilder/StringBuilder/StringBuffer、IntegralToString 与 RealToString 的普通 Java
逻辑执行固定 API19 BootDex；前三者及 IntegralToString 无 intrinsic overlay。builder 的
value/count/shared 是唯一状态。String 内部构造按 ROM 规则共享 char[]；GC 追踪 builder.value，
Java 自行维护 shared/COW 与序列化 hooks。
RealToString 只保留 bigIntDigitGenerator native，字段经绑定 handle，临时数值不跨调用保存。

`Interpreter::TrySnapshot` 只尝试 VM 执行锁，复制堆边界、对象/登记类/已链接类与已有调用计数；忙时立即返回 nullopt。method_calls 是解释调用，不是三路总数；GC 暂停使用统一 Clock 累计实际 mark/sweep/资源回收区间，不含等待执行锁的时间。

直接 native 调用将 VmJavaThrow 转为 VmCallOutcome，保留原异常身份和消息。

诊断 `DexClassLinker::DumpSurfaceJson` 对专用装配实例执行链接（不初始化类），导出实际成员、
启动类路径来源、父类/接口、encoded/intrinsic 常量和逐类链接错误。implemented 表示有 handler、
字节码或 abstract 契约；动态 guest JNI 没有静态绑定证据时保守标 unimplemented-ledger，
并附 guest-jni-unverified，不等价于证明目标后端不存在或全部行为已实现。

### 未实现成员（ADR-0147）

无 handler 的 intrinsic 方法、构造器与未绑定的 boot native 调用时进入既有能力记账及
UnsatisfiedLinkError。带 is_unimplemented 的字段，switch/threaded 的 sget/sput/iget/iput
在访问存储前记 `dexvm.field.*` 并抛 UnsatisfiedLinkError；不会返回默认零/null。
Survey 下未实现方法/字段命中时记账（仍写 ledger）并返回 0/null/void，字段读写落在零初始化槽位；
仅 API19 不存在的成员/类沿用合成中性桩。关闭 survey 即恢复上述失败语义；该模式不代表兼容支持。
JNI/反射查询与枚举复用真实 own-member 表面和修饰符；存在但未实现的成员查找成功。
解释器、反射和 JNI owner 共用 `RequireImplementedField`，禁止非常量字段回落零值存储。
JNI 缺成员挂起 NoSuchMethodError/NoSuchFieldError，反射查询抛对应 NoSuch*Exception；
Method.invoke/Constructor.newInstance 将未实现目标的 UnsatisfiedLinkError 包为 InvocationTargetException。
未注册的类在首次解析时按 Dalvik 明确失败。Unsafe/序列化等其余字段访问通道不在此项验收范围。

ADR-0153：类初始化的 post-clinit 检查可经显式 owner pending source 交接同线程 JNI
throwable，按 Dalvik Class.cpp:4485–4497 将类标 failed，非 Error 包装并保留 cause、Error
保留身份；已初始化类不消费外部 pending。回调只在检查点调用，停止执行后撤销，不引入
JNI 环境反向依赖。普通 Call/NewObject 不预先清除 JNI pending。

String 使用 API19 BootDex 普通实例布局。启动链接 String 与 [C 后校验四个实例字段槽。
宿主直接构造 String 与 char[]，<clinit> 仍按 Java 语义运行。两对象分别计费并由普通 GC 追踪，
StringChars 视图在 String 可达时有效；hashCode 缓存与 ROM 字段共用。强/弱 intern 集合
按 VmObjectRef 保存、按 payload 内容查询，weak 在回收引用前移除。JNI Chars/Critical
借用 value+offset 并按 value 数组计 pin，MUTF-8 由 Region 导出独立快照，不登记 lease 或 GC 根。

DiagnosticThrowableCause 只读固定 ROM InvocationTargetException.target、
ExceptionInInitializerError.exception、ClassNotFoundException.ex，否则读取 Throwable.cause；
DescribeThrowableCauses 与 JNI bridge 共用，不执行 guest、不改异常身份或 pending。
DescribeThrowableCauses 附带 ROM 保存的首栈，最多16层，循环与截断明确标注；无 cause 返回空串。
此诊断接缝不改变 ThrowableCause 的基类字段访问语义。

VM 锁竞争及字节码安全点可服务当前宿主线程显式登记的 HAL 窗口维护回调。竞争时仅在
登记了维护回调的线程使用短 wait_for；回调在 VM 锁内部 mutex 之外执行，不获取 VM 执行权，
不改变 FIFO 竞争次序、递归深度、guest monitor、Clock 或阻塞观察事实。
