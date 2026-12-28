# DexVM 与 ROM Java 执行

DexVM 让应用 DEX 和 API19 ROM Java 在同一个对象模型中解释执行。
它提供类链接、调用、异常、线程和 GC，平台服务通过 integration 注入。
这里 ROM Java 指随附 jar 中的原版实现，BootDex 是启动类路径及其构建加载机制的惯称。
目标是执行游戏进程依赖的字节码，范围不包括完整 Dalvik/ART、DEX JIT 或 AOT。

保留 Java 算法的意义在于副作用也能自然发生。
例如一次 ROM 布局构造会读取资源、创建子对象、注册监听器并排队工作，
这些都不适合用宿主按游戏手工重放。
[有界解释器决定](../adr/dexvm.md#adr-0017)因此选择复用字节码，
代价是 VM 和 native 边界需要提供被调用的真实语义。

## 装配与启动类路径

```text
core / Android catalog → 启动类路径 DEX → 应用 DEX
                                ↓
                      惰性链接与成员物化
                                ↓
                解释执行 / intrinsic / native bridge
                                ↓
                    同一对象图、异常与 GC
```

catalog 是平台类型和绑定的目录，intrinsic 是宿主实现的方法处理器。
装配先登记目录，再按 `bootdex.jar` 的 DEX 条目顺序登记 OGPlay 和原样 API19 ROM DEX，最后一次性登记有序应用 DEX 组。
ReadBootClasspath 读取单个归档，BootClasspathDexFiles 按顺序提取 DEX。Boot 定义
遵循启动路径顺序。应用 DEX 组预登记时保留 parent-first 结果，同名描述符以最早的应用 DEX 为准，
后续副本不会向已有类混入成员、层级或注解。之后 DexFile 可以从 VFS 打开裸 DEX 或归档中的 classes.dex，解析和校验后发布
独立 unit cookie。ROM DexPathList 和自定义 ClassLoader 按需用 cookie 定义类。封存 APK 在 API 19 下默认按 ART 语义预登记 classes.dex 与连续编号的 classesN.dex，
遇首个缺号即停止；启动时解析校验，非法次级条目带名称明确失败。主 unit 的整数 cookie 覆盖整组，
去重枚举并按组顺序定义，次级 unit 不单独开放 cookie。ROM Java、dexElements 与 Dalvik 1.6.0
身份保持不变。MultiDex 追加仅影响外部 unit 可见性，重复定义复用同一 loader 的已有类。

每个类定义由 defining loader ID 与描述符定位。bootstrap 和 application ID 固定，其余 ROM
ClassLoader 对象按需分配 ID，VM 保活对象、unit 和类。数组从组件 Class 获取 defining loader
和精确的组件身份。JNI 以同样的身份和父类/接口关系发布类，因此不同 loader 的同名 Class、
数组、字段和方法可以同时存在。

常量池索引在所属 DEX 内有意义，解析缓存再按引用类的 defining loader 划分。链接器从引用
类的 loader 查已 initiate 的类，应用 loader 还可直接命中 boot 和应用 DEX 组。未命中时进入 ROM
loadClass，委托由 Java 执行，VM 记录成功结果。未找到的名字可在 dexElements 更新后重试。
链接器在执行锁内维护类表，Java 加载暂时释放执行锁时，其他线程等待同一定义的结果。
首次链接失败保留原异常，此后该定义解析抛 NoClassDefFoundError；经 defineClassNative
动态定义的类链接失败时从 loader 类表撤下，重试会重新定义并报原错误。类初始化检查不同 loader
的覆盖方法和接口实现是否解析到相同的签名类型。

## 一次对象方法调用怎样完成

以 DEX 调用一个对象方法为例，解析器先按 caller 所属 unit 找到类与完整 descriptor。
DexClassLinker 建立父类、接口、实例字段布局、vtable 与 iftable；
vtable 是虚方法分派表，iftable 保存接口调用关系。
方法身份包含名称、参数和返回类型，访问及 static/virtual 种类在对应阶段核对。

若调用要求类初始化，VM 先进入独立初始化状态机。
同 context 可重入，其他线程释放执行锁等待；首次失败保存错误，后续使用按失败类状态传播。
因此缓存命中也不能绕过 caller 权限或失败状态。
类链接与初始化分开，使“知道这个类有哪些方法”不会无条件执行它的 clinit。

调用目标最终进入解释、intrinsic 或 native bridge。
缺失实现记录能力命中并失败；缺类、缺成员和种类错误则按 Java linkage error 表达。
内部坏句柄或执行控制错误保持 VM 故障身份，
以便区分应用能 catch 的异常和需要中止兼容层执行的故障。

方法结构预检检查 opcode、寄存器、wide pair、分支和 payload。
wide pair 是占用两个 DEX 寄存器的 64 位值，payload 在这里指 switch/数组等指令附属数据。
这是一项有界结构检查，不是完整 Dalvik 数据流 verifier。
当前装配和加载支持边界见 [DexVM 契约](../../src/runtime/dexvm/MODULE.md)。

## 两种解释内核为什么共用语义

switch 内核逐条解释 DEX。默认的 threaded 内核从已预检字节码建立 FastCode，
即用于快速分派的派生指令缓存；GCC/Clang 使用 computed goto，MSVC 使用稠密 switch。
原 DEX 不改写，FastCode 不生成机器码，也不保存 guest 对象引用。

两种内核共用调用、异常、类初始化、对象和安全点逻辑，FastCode 保留回到 DEX PC 的映射。
这样加速的是分派，不需要维护第二套对象语义，catch 范围和诊断位置仍能指向原字节码。
常用指令从 opcode 入口直接执行，寄存器类别仍逐次检查。数组访问在一次对象查询中完成检查和读写。
字段指令缓存槽号，静态字段待声明类初始化完成才启用缓存。无法确定成功时，当前指令回到检查路径，
沿用已记录的 tick 和 trace。bridge 路径保留逐条执行原始 DEX 的能力。

两个内核的定位不同。threaded 是生产内核，执行层的性能特化（如 String 快路径、调用点缓存）只做在这里。
switch 是参考内核，保持逐条解释原始 DEX，用作语义基准、差分对照和排障时的切换后端，因此不接任何性能特化。
对象模型、运行时这类与分派无关的改进放在共享层，两个内核都受益。
默认使用 threaded，switch 需显式选择。

每个执行上下文按需分配寄存器块。帧记录自己的寄存器范围和块内结束位置，退栈后由上一帧
恢复分配位置。增长时保持活动寄存器地址不变，复用前清零，GC 只扫描活动帧内带引用 tag 的槽。

threaded 在同一次 Run 中直接切换解释帧，普通调用按参数类型复制寄存器。virtual/interface
调用点用接收者类匹配上次选中的方法，super 可复用固定目标。命中后仍读取方法的当前种类和绑定。
调用方 PC 保留在 invoke，正常返回后才推进。异常统一交给 Run 展开，native 重入和类初始化
各自以嵌套 Run 的入口深度为返回边界。Interpreter::Call 向调用者返回结果或未捕获异常。

## 对象图与 native peer

JavaObjectModel 使用非移动逻辑句柄，零表示 null。
实例和静态字段保存普通 Java 状态的唯一权威，对象数组由共享 store 保存元素身份。
JNI 字段访问、Java 字节码和反射因此能够看到同一个对象，而不需要同步 C++ 影子字段。
数组协变由元素实际类型判断，对象数组不会仅按声明 component type 生成错误对象身份。
clone 创建新身份并浅拷贝引用，host-backed 对象另有显式清理策略。

native peer 指 Java 对象关联的下层资源，例如文件、Canvas 或媒体播放器。
owner 是负责该资源寿命的对象；state table 是登记这类关联状态并参与 trace/sweep 的表。
[所有权决定](../adr/dexvm.md#adr-0029)选择“owner 存活才追踪 child”，
避免仅因为 C++ 表以对象为 key，就反过来永久保活 owner。
为此每个持有 guest 引用的附属状态都要有 trace，owner 表都要有 sweep；
trace 枚举可达引用，sweep 在回收时释放附属状态。

回收与关闭不是同一个动作。GC 判断 Java 可达性，显式 close 表达应用释放资源，
进程 teardown 则终止剩余使用者并收尾所有资源。
这三条路径（以及 finalizer）可能先后到达同一个 native peer，
所以它们共享关闭事实而各自保留触发条件，同一资源也不会被重复释放。

## 稳定 payload 为什么不复制写回

primitive array 的 payload 指数组元素实际占用的字节。
JavaPayloadProvider 在 guest 地址空间分配稳定 backing，
数组记录、长期 typed view、Java/JNI 和 NIO 共同使用这份存储。
对象头、逻辑句柄和 GC 仍由 VM 管理，并不引入完整 Dalvik heap ABI。

如果每次 JNI Get 都复制，native 长期借用与 Java/NIO 访问就可能观察到不同内容。
[稳定 backing 决定](../adr/dexvm.md#adr-0152)因此选择直接共享字节，
代价是需要保护映射寿命并正确处理 pin，而不是依靠 Release 时的覆盖写回。
共享字节没有额外承诺无同步数据竞争的顺序。

pin 是将对象作为 GC 强根的借用登记，borrow 则保活 backing 和其 owner。
设想应用建立一个 primitive array，传给 native，随后再用 Java 读取：
数组对象身份保存在 VM，native 得到的是 JNI 引用；
GetByteArrayElements 才借用实际 payload 并登记 pin，
Java 数组指令与 native 指针最终访问同一份字节。

```text
Java array handle ─→ 数组记录 ─→ stable payload ←─ JNI Elements 地址
          ↑                          ↑
       GC 强根 / pin             Java / NIO 访问
```

图中的数组引用、借用地址和保活关系各不相同。
GetByteArrayElements 返回数组 payload 地址。GetStringChars 返回 value payload 加 offset 个码元。
同一数组重复借用分别计数；
Release 解除一次 pin，既不把字节复制回第二个数组，也不恢复借用前内容。
Modified UTF-8 是另一种编码表示，需要编码副本与配对释放，
可见“共享对象”并不等于所有表示都能零转换。
零长对象也可以有合法借用地址，空长度与 null 身份分别表达。

如果 native 忘记 Release，GC 仍将对象视为强可达，真实内存会一直保留；
不能为了让内存数字下降就回收仍被 native 使用的 backing。
诊断把逻辑堆、后备提交、地址空间和 pin 分开计量，以便区分压力来源。

String 执行 API19 ROM 布局，value、offset、count 表示 char[] 中的有效区间，hashCode 缓存 Java 哈希。
公开 char[] 构造复制输入，包内构造和 substring 共享 value，builder 按原版规则共享并在后续修改时复制。
String 到 value 是普通 GC 强边，JNI 的 UTF-16 借用 pin 住 value 数组。
NIO 缓冲区家族原样执行 API19 ROM，cursor、字节序、只读状态及视图关系均在 Java 字段中。
MemoryBlock.allocate 与 NIO view 共用真实数组 backing；外部 DirectByteBuffer(long,int) 地址是非拥有借用。
NioBufferAccess 缓存链接后的字段槽，向 GL、Bitmap、JNI 和 Posix 提供共享 payload 的受检访问；
宿主没有 Buffer 状态侧表。Memory 原版 native 负责整块复制与字节交换，threaded 的调用点
只加速确定成功的标量和游标操作，其他路径执行原方法。Charset 自身继续使用既有 intrinsic。
这些路径的精确 Release、映射保护与收费规则留在
[JNI 契约](../../src/runtime/jni/MODULE.md)和[装配契约](../../src/runtime/integration/MODULE.md)。

## GC 怎样找到仍在使用的对象

GC 使用分配驱动的精确 STW mark-sweep。
STW 表示收集时暂停相关 Java 执行，mark 沿强根标记对象，sweep 回收不可达对象及附属资源。
根包括执行 frame、静态字段、JNI、线程、类镜像、intern 和 integration 明确登记的活动对象。
嵌套调用用 RootScope 保护临时引用，普通宿主局部变量不会自动成为根。

静态引用扫描只读取已分配槽，不为 GC 主动物化类。
这避免回收意外触发链接和初始化副作用，也使惰性装配与 GC 边界一致。
精确扫描要求 frame 中引用 tag 和各 state table 的 trace 完整，
新增附属对象状态时需要同时明确其可达关系。

VM Reserve 是 Java 堆的唯一收费入口。initial target、growth limit 与 maximum 分别表示
初始目标、通常增长上限与最大上限；先尝试回收，再按策略增长。
JNI 创建与导入复用这份账本，payload provider 只管理后备提交，
避免逻辑对象和实际存储各自重复收取一份堆额度。

[堆档位决定](../adr/dexvm.md#adr-0172)让默认限制与虚拟 API19 设备事实一致，
Manifest largeHeap 按 ROM 绑定应用顺序放开活动上限。
这避免按某个游戏临时扩堆；应用真实 OOM 则需要保留分配证据，不能回退更大旧档位。

Weak、Soft、Phantom 与 finalizer 按既定顺序处理。
FinalizerReference 的登记和队列留在 Java，对应 Daemons 在真实线程执行；
runFinalization 走原版 sentinel 协议；API19 队列为 LIFO，与真机一样不保证等完已排队的旧任务。
finalizer 需要真实线程执行并可能调用其他对象，不能在 sweep 中同步重放 Java 回调。
把 finalizer 图留在 ROM、把 native sweep 留在资源层，多了一个交接协议，
但收集器不必反向依赖任意 guest 执行；native sweep 也独立承担资源安全回收，
不寄望 Java finalizer。

## Java 线程与执行锁

一个 guest Thread 对应一个宿主线程和 execution context，即该线程的 VM 执行身份与栈状态。
Java 字节码由可重入 VmExecutionLock 串行解释，阻塞时释放全部递归深度，恢复后重建。
这允许其他线程在当前线程等待 I/O 或 native 时进入 Java 回调，
同时控制对象图并发修改的复杂度，理由见[真实线程决定](../adr/runtime.md#adr-0004)。

monitor 用 context token 标识持有者，wait 释放并恢复全部重入层数。
notify、interrupt、shutdown 与 timeout 保留不同唤醒原因，
非持有者操作按 Java 规则抛 IllegalMonitorStateException。
期限来自统一 Clock，关闭预算不会因重复等待被续期。

JNI attach 登记已有宿主线程，不再新建线程。
释放执行锁不改变 context 的宿主归属，类初始化等待、monitor 和 native 阻塞都遵守同一锁协议。
停止先发布 stop/wake，再 join，最后销毁 context，
以免仍在等待的线程观察到已释放的 VM 状态。

## 异常、反射与加载边界

throwable 保存对象身份、类、消息和 DEX 栈位置。
catch 按类型匹配，跨帧展开与 JNI pending 交接使用同一异常对象。
Method.invoke 对目标 Java 异常进行标准包装，宿主控制故障继续沿控制路径传播。
诊断读取 cause 不执行 guest，避免观察异常本身又引发新副作用。

ReflectionRuntime 是成员 metadata 与 wrapper 的唯一工厂，
反射 Method 只是成员身份的一种 Java wrapper。
反射、JNI 和字节码共享元数据工厂与调用逻辑，访问检查、参数适配与目标异常的差异
限制在各入口协议中，而不是为每个入口再实现一次方法体。
定向查询只解析候选，枚举时再物化完整集合；调用复用访问检查、装箱、拆箱与数值 widening。
Class 镜像保留代表类型的 VM 身份，实例槽存储 ROM 字段并参加 GC 扫描。
Class 与 AnnotationAccess 的普通方法执行 ROM。Class.getDex 首次访问时将所属 DEX 映射到
只读 guest 页，交给 ROM Dex.create，并按 DEX 单元保活结果。泛型 Signature 由原版 Java parser 处理。
Proxy 使用 ROM 校验和有序接口缓存，AnnotationRuntime 仍有受限合成路径，
其统一类身份缺口见[已知问题](../state/KNOWN-ISSUES.md#执行与平台)。

应用 PathClassLoader 标识封存 APK，父链为 boot→null。
Class.forName 与 findLoadedClass 使用 ROM 传入的 loader。反射签名、注解值和 Proxy
方法按声明或引用它们的类解析。JNI FindClass 使用当前 native 方法的 defining loader，
JNI_OnLoad 沿用加载库调用传入的 loader，附加线程无 native 方法时使用 ROM system loader。
classpath stream 读取已封存的资源归档，平台库加载仍由现有后端处理。动态 DEX 的可选输出是
原始 DEX 字节，ClassLoader.defineClass(byte[]/ByteBuffer)、dexopt 和类卸载超出支持范围。

## 存量 intrinsic 与支持边界

ROM 普通方法默认执行原样 Java，宿主实现 native 和进程内服务。
catalog 现存整类替换和普通方法覆盖由链接器先登记及 merge 路径生效，按阶段移除。
禁止新增整类替换，非 native 方法仅允许符合 [AGENTS.md](../../AGENTS.md) 的宿主加速。

核查入口是 CLI 的 `dexvm dump-surface`，导出实际绑定后对照 ROM class_def、
own method flags 与 catalog，区分 native、abstract 声明和真正覆盖的方法体。
类可链接、表面 implemented 与实际行为是三个不同事实，
[未实现成员决定](../adr/dexvm.md#adr-0147)要求在实际执行边界明确暴露缺口。

精确命令见[工具入口](../../tools/README.md)，未闭合替换与验证范围见
[ROM 替换问题](../state/KNOWN-ISSUES.md#rom-replacements)。
本文解释的是当前执行机制，不是完整 API19 或游戏兼容验收声明。

## DownloadManager 的进程内接缝

DownloadManager 的请求构造、ContentResolver 调用和 CursorTranslator 状态转换继续执行 ROM。
AMS 把 downloads authority 解析到宿主本地 IContentProvider；它持有会话内 SQLite 行和唯一下载 worker，
由 runtime/net 服务流执行 HTTP GET，写入同一 VFS。worker 只发布状态并唤醒主队列，主 Looper 再通过
IContentService 和 AMS 分发观察者通知与完成广播。会话关闭先取消并 join worker、关闭表，再退役 VFS。
支持范围及权限、重试、存储边界见 [downloads provider 契约](../../src/runtime/integration/dexvm_android/MODULE.md#进程内-downloads-provider)
与 [HTTP 下载器](../../src/runtime/net/MODULE.md#http-下载服务)。

## 契约、决定与操作

- [DexVM](../../src/runtime/dexvm/MODULE.md)、[intrinsics](../../src/runtime/dexvm/intrinsics/MODULE.md)
- [JNI](../../src/runtime/jni/MODULE.md)、[装配](../../src/runtime/integration/MODULE.md)
- [有界解释器](../adr/dexvm.md#adr-0017)、[对象图](../adr/dexvm.md#adr-0029)
- [稳定 payload](../adr/dexvm.md#adr-0152)、[堆策略](../adr/dexvm.md#adr-0172)
- [开发参考与验证](../playbook/DEV-REFERENCE.md)、[缺口](../state/KNOWN-ISSUES.md)
