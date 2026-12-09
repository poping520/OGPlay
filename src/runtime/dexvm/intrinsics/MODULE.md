# 模块：runtime/dexvm/intrinsics

## 职责与装配

发布 Java core 的 VM/native 边界；纯 Java 算法执行 pinned API 19 BootDex。
依赖、对象/GC 与线程总契约见 [DexVM](../MODULE.md)，平台装配见
[integration](../../integration/MODULE.md)，能力范围见 [capabilities](../../../../capabilities.toml)。

- 每个 Java class 只有一个正式命名空间内的声明函数，声明与 handler 同址。函数名统一为
  `Declare_<Java 全限定名>_<绑定方式>`（`/`、`$` 换成 `_`），绑定方式改变时同步改后缀：
  - `_Class`：intrinsic 定义整个类，BootDex 中的同名副本不使用。
  - `_Natives`：类来自 BootDex，只绑定原版 native 或准入 guest JNI。
  - `_Fields`：类来自 BootDex，只绑定字段，供其他 handler 使用。
  - `_Overrides`：类来自 BootDex，但仍替换 ROM 非 native 方法（含 `<clinit>`），按阶段移除。
  - `_Shell`：只声明合并类壳、不声明成员，BootDex 加载后全部成员来自 ROM。
  - 进程内服务类为 `Declare_local_<服务名>_Class`；多类共用的生成函数为
    `Declare<主题>Class`/`Declare<主题>Natives`。
  物理文件固定为 catalog 加 lang/math/classloading/reflect/io/icu/regex/zip/nio/net/xml/
  concurrent/crypto 13 个 family TU；family 向 catalog.h 暴露单类 Declare_* 或多类 Append*，catalog 不含行为。
- 禁止迁移转发层、misc/common/all TU、字符串 handler id、静态自注册和 android.* 行为。
  flags 只用 access_flags.h 的 kAcc*；反射 modifier mask 使用对应命名常量。
- java.*、javax.net/xml 与 org.xml.sax 归 core；平台事实只经 CoreIntrinsicServices 注入，
  不读取 DexVmAndroidContext 或宿主 locale、环境、网络。XML Pull 的完整接口、工厂与 KXml
  文本解析/序列化实现归固定 API 19 BootDex，不注册 XML Pull class intrinsic。
  SAX intrinsic 提供工厂和 parser 构造，parser 通过 guest 字段持有一个 BootDex XMLReader。
  SAX handler 及其回调全部归 guest，复用 KXml 和 ROM SAX 类型。
- 普通 Java 状态只在 guest 字段/数组；资源交给 per-VM runtime，不重建算法或影子侧表。
  跨 nested guest call 的新引用必须用 RootScope；宿主 VmObjectRef 容器不是 GC 根。
  未支持的方法记账并明确失败，不能用默认值伪造能力。

## lang、线程与退出

- 根类 Object 保留 API19 protected finalize 空实现；覆盖者经 FinalizerReference/Daemons
  自动调度，引用清理、复活与 native 资源收尾遵循 DexVM 的 GC 契约。
- String 与嵌套比较器来自 API19 BootDex，宿主绑定 compareTo、equals、fastIndexOf、intern。
  Charsets 的五个 native 在宿主使用 UTF-16 数组。String 字段和内容经对象模型访问。
  threaded 的 fast_op 仅加速成功调用，异常沿原版方法传播，启用方法 trace 时关闭。
  三个 builder 与 IntegralToString 普通方法归 BootDex，value/count/shared 是唯一可变事实源，
  无 builder map、clone/sweep 或普通方法 overlay。RealToString 仅保留受检 native digit generator；
  scratch 为有界局部值，digits/digitCount/firstK 用绑定字段。Character 及嵌套类的字段、常量、
  UTF-16 与分类算法全部归 BootDex；原版 native 只经 宿主 ICU51，不保留普通方法 handler。
  Number、Boolean、Byte、Short、Integer、Long 的状态、缓存与普通方法均归 BootDex。
  Float/Double 已归 BootDex，仅绑定原版位转换 native；StringToReal 两个解析 native
  在宿主用受检多精度值忠实移植 API19 AOSP 算法，普通方法执行 ROM 字节码。
- String.valueOf(float/double) 与 Float/Double.toString（含实例方法）统一执行 BootDex
  RealToString，复用原版 ThreadLocal 实例与 digit generator；不再用宿主定点格式化。
  String.valueOf(Object) 对非 null 对象虚派 toString，保留返回值与异常。
  regionMatches 两重载按 UTF-16 单元与 libcore 边界规则比较；忽略大小写用
  Character.toLowerCase(toUpperCase(char))，Unicode 简单映射交 宿主 ICU51，非整串 case folding。
- System 与 SystemEnvironment 执行 API 19 原版类。宿主绑定 System 的八个原版 native。
  System.arraycopy 先校验数组与范围；引用拷贝保持重叠安全并逐元素检查赋值兼容性，
  首个不兼容元素前的前缀保留，随后抛 ArrayStoreException。
- Math 与 StrictMath 普通方法/常量/random 归 BootDex，各自的 native 共用宿主 libm 绑定；
  AOSP StrictMath 使用 fdlibm，此处不保证与 fdlibm 逐位一致。
  Throwable/StackTraceElement/异常家族归 BootDex，仅保留两个栈 native；消息虚派、原异常
  身份、cause/suppressed 与输出格式归 Java。PrintStream 来自 BootDex，保存实际 OutputStream
  强边及编码/错误/刷新/关闭。System 由 ROM 创建标准流，应用启动用 ROM RuntimeInit 重定向日志。
- Thread 声明字段和 Java 校验；start 虚派 this.run，基类 run 才虚派 target。
  线程、identity、sleep/join/park/interrupt 只用 VmThreadRuntime/monitor；纳秒向上取整到
  统一 Clock 的毫秒等待接口。priority/daemon 仅为 guest fact，不映射宿主调度或自动退出。
- Thread 字段用预绑定 handle/IntrinsicCall，禁止裸槽和逐调用 descriptor 查找。
  contextClassLoader 受 GC 追踪：root 为 application loader，子线程继承，setter 允许 null。
  已注册 JNI 附加 context 的 currentThread 使用独立、已启动的 Thread；默认名称/priority 5、
  main group、daemon 附加事实及 null context loader 遵循 API19 原生附加构造边界。
  实例 uncaught handler 优先于默认 handler；handler 自身异常按 API19 忽略，无 handler
  保留进程致命诊断。ThreadGroup 保留 system/main，支持按当前组或显式父组构造、查询祖先关系，
  并从唯一线程运行时枚举本组或子树的存活线程；interrupt 虚派子树内存活 Thread 的 interrupt。
  Thread.getUncaughtExceptionHandler 优先返回显式 handler，否则沿用 getThreadGroup 的查询结果。
  线程结束后 getThreadGroup 返回 null。组销毁、daemon 和组优先级未纳入。
  ThreadGroup.uncaughtException 依次虚派 parent、默认 handler；无 handler 时向 System.err 打印线程名前缀和原版 Throwable 栈，ThreadDeath 不输出。APK 无 handler 的工作线程仍走原有进程致命出口。
  线程栈来自本 VM safe-point snapshot，不伪造完整 ThreadGroup/State。
- Runtime 的单例、hook、退出和 finalization 由 ROM Java 执行，nativeExit 保存退出码并停止 VM。
  gc 与内存 native 共用 VM 堆。availableProcessors 经 Posix.sysconf 查询配置核数。
  integration 在 Runtime 两个接受 ClassLoader 的包内加载方法接入现有库加载器；nativeLoad
  明确失败。ProcessManager.exec、Posix.waitpid/kill 经注入的 spawn/wait/kill 服务使用进程内虚拟
  进程，不启动宿主进程；未注入或命令不存在时 exec 抛 strerror 文本的 IOException 并记账，waitpid
  未注入时恒抛 ECHILD。Posix 读写管道前先在释放 VM 执行锁的状态下等待就绪，`available()` 返回缓冲字节数。
- System.gc 显式请求普通 STW；runFinalization 执行原版 sentinel 协议。VMRuntime 普通单例、
  参数校验与已退役 external-allocation 协议执行原版 Java；利用率与 native allocation/free
  更新 JavaObjectModel 的真实配置/计数。无 JIT 的 start/disable 与 4.4 无 JIT 构建相同。
  newNonMovableArray 走统一基本类型/对象数组分配；null 抛 NPE、负长度抛 NegativeArraySizeException。
  addressOf 不检查 non-movable 标记，基本类型数组返回 payload 的 32 位 guest 地址并零扩展为 long；
  非数组抛 IllegalArgumentException，对象数组无 guest payload，记账并抛 UnsupportedOperationException。
  SDK 重配、缓存预加载/VM 标识查询等未接通 native 明确失败。
- System 的 Java Properties 来自 ROM initSystemProperties，依赖 VMRuntime 的启动参数和类路径、
  Posix 的环境与 passwd、guest uname、ICU 版本及 System.specialProperties。环境读取 Bionic
  environ；无进程的调用需要显式注入事实。nanoTime 直接读统一 Clock 的纳秒值。
  Class.desiredAssertionStatus 默认 false，仅独立 run-dex 的 `--enable-assertions` 全局开启；
  ClassLoader.setDefaultAssertionStatus 按 API19 原版为空操作。
- 平台 enum 用 IntrinsicEnumBuilder 在链接前生成字段、$VALUES、clinit、values/valueOf；
  Thread.State 与顶层接口、reflect.Type、Thread.UncaughtExceptionHandler 归 BootDex。
  Enum 已归 BootDex，ROM shared-constants 缓存使用 Class 提供的
  getDeclaredConstructorOrMethod native；Class.getEnumConstants/SharedEnumConstants
  仍按真实静态字段与 ordinal 提供数组，禁止 EnumSet 的 C++ 副本。

Posix 的 getpid/getuid/gettid 仅消费 CoreIntrinsicServices 显式注入的进程/当前线程身份，
不读取宿主进程号或 UID；没有 provider 时保持未实现。平台 Process 的原版 Java 经同一
Libcore.os 接口查询，JNI 附加线程与 Java 线程的 TID 映射由 integration 负责。
Posix.sysconf 支持 39/40（4096 字节页）及 96/97（会话配置核数），其他 selector 记账失败。
Posix.mmap/munmap/msync 经 CoreIntrinsicServices 接入进程的 syscall 映射入口，字节偏移校验后换算为页偏移。
文件映射支持 PRIVATE R/RW 和只读 fd 的 SHARED R，msync 按同一账本校验有效的文件映射区间，
失败按 libcore ErrnoException 传播，ENOSYS 记账。mlock、munlock、mincore 尚未实现。

## 类加载、反射、集合与并发

- ClassLoader、BootClassLoader、BaseDexClassLoader、PathClassLoader、DexClassLoader、
  DexPathList 和 DexFile 的普通方法执行 ROM。VMClassLoader 的 boot lookup、findLoadedClass、
  primitive 与 boot 资源查询由 Facade 和链接器提供。
- DexFile native 经 VFS 打开裸 .dex 或归档的 classes.dex。每次外部打开返回独立 cookie，
  封存 APK 使用主 unit cookie。指定输出路径时写原始 DEX 字节。拒绝重开 boot classpath，
  无法读取、解析或写出时抛 IOException。isDexOptNeeded 对可读文件返回 false，对缺失文件抛
  FileNotFoundException，对不可读文件抛 IOException。
- defineClassNative 只从指定 unit 查找新定义，找不到时返回 null，定义和委托沿用真实 loader
  身份。getClassNameList 查询该 unit。关闭可停用未用 cookie，已定义的类及其 DEX 保活至退出。
  findLibrary 执行 ROM DexPathList 的 VFS 查找，库加载能力沿用现有 integration 后端。
- Class.forName 的调用方和 null loader 归一化由 ROM Java/VMStack 决定；资源名处理归 ROM。
  封存归档资源由 VMClassLoader 或 DexPathList/ZipFile 读取，jar:file URL 的状态由 guest 字段持有。
  完整约束见 [DexVM](../MODULE.md)。
- Class/Method/Field/Constructor/AccessibleObject/reflect.Array 的字段与普通方法执行 ROM Java，
  宿主仅实现 Dalvik 原版 native，委托 linker、ReflectionRuntime、ReflectionCodec 和 typed array store。
  成员按 (declaringClass, slot) 定位；方法与构造器共用 own direct 后接 own virtual 的稳定序号，
  字段按 own static 后接 own instance 的序号；不读写 raw member id。public 聚合按 class→superclass→direct interface；
  nested/enclosing/Throws 只读 Dalvik metadata，禁止名称拆分猜测。Class.getEnumConstants 复用
  `isEnum` 与 `SharedEnumConstants`，返回具体枚举数组类型的浅克隆。Class/Field/Method/Constructor 与参数运行时注解查询
  委托 `AnnotationRuntime`，不继承方法注解，数组每次新建；Method.getDefaultValue 读取声明默认值。
  AnnotationAccess 无 intrinsic，按 Class.getDex 的只读 DEX 映像与真实 methodDexIndex/fieldDexIndex
  读取 Signature/enclosing metadata；泛型执行原版 GenericSignatureParser/Type，无签名回退原始类型；
  宿主不缓存 guest Type 引用；成员泛型缓存由 ROM 字段持有。通用 Proxy 合成仍明确未实现。invoke/实例化/字段读写保留类型转换和原异常引用；Modifier 与对象流普通协议归 BootDex。
- 加载器与反射透传 typed guest linkage failure；Class.forName 保留原异常作为 CNFE cause，
  注解中缺失类型仍按既有 TypeNotPresentException 协议。DexVmError 内部故障不转换为 Java 错误。
- 集合、迭代器、Arrays/Collections、Random、ThreadLocal、普通 atomic/同步器和
  FutureTask/ThreadPoolExecutor/ScheduledThreadPoolExecutor/普通 Executors 都执行 BootDex。
  队列、任务、等待者只存 Java 字段；不恢复宿主集合、任务侧表或独立 executor。
- Unsafe 单例与 caller loader 受检；读写/CAS/数组位置委托 UnsafeRuntime，park/unpark
  复用 Thread，absolute epoch 经注入时间转单调 deadline。无 Clock/溢出明确失败；
  allocateInstance 先 clinit 再跳过构造器。并发 family 只保留 Unsafe 与 AtomicLong CS8。
  Timer/TimerTask 的队列、取消和生命周期归原版 BootDex；TimerImpl 复用 Thread/monitor 与统一 Clock，无宿主任务侧表。

## IO、NIO 与网络

- 普通 stream/reader/writer、File/FIS/FOS/RAF/FileChannelImpl、内存/过滤/缓冲流与对象流归
  BootDex；资源归 IoRuntime，文件调用经 Posix native 子集进入 VFS。
  Posix.chmod 未实现权限变化，记账并抛 ErrnoException(ENOSYS)，不得静默成功；
  原版 FileUtils 将该异常转换为 errno，原子文件普通算法仍由 BootDex 执行。
  FileDescriptor 是逻辑身份；FIS/FOS 通过共享 OpenFileDescription 直连 VFS descriptor，
  同一 FD 的流共享 VFS offset，append 交 VFS 原子选择 EOF，借用/拥有关闭语义一致，不保存宿主句柄。
  Posix 文件入口统一解析 descriptor：非负裸 guest fd 惰性接管，负值 EBADF；close 清为 -1，
  dup 经 VFS Duplicate 返回独立 fd 并共享 offset。fcntl 仅 F_GETFL 查询与 F_SETFL 未变状态受检，
  状态变化及其余选择子记账并以 ENOSYS 失败；不扩展 pipe。fcntlFlock 按 Linux cmd/type/whence、
  64 位范围与访问模式受检；每沙盒只运行一个 guest 进程，进程记录锁不与自身冲突，
  SETLK/SETLKW 成功、GETLK 返回 F_UNLCK；跨进程文件锁待实现。Posix.socket 仅接受
  AF_INET/AF_INET6、SOCK_DGRAM、protocol 0，产生 IoRuntime 管理的本地接口查询描述符，
  只支持三项 IPv4 地址 ioctl 与幂等 close；其他操作记账并明确失败。
  FileChannel 当前受检的 size/position/transferTo/close 复用同一状态；transferTo 以有界缓冲
  复制并恢复源 offset，不用虚假 MappedByteBuffer 冒充文件 mmap。
  RandomAccessFile 的路径/模式、基础字节读写、seek/getFilePointer、length/setLength、FD/channel
  也复用该状态；VFS errno 通过 IoRuntimeError 保真，Java 边界再翻译为对应 IOException。
  File 只消费注入 VFS/工作目录；mkdir/mkdirs 分开，filter 虚派并传播异常，缺 IoFileSystem
  不与 ENOENT 混淆。Posix.access 按 VFS 可写事实检查 W_OK，缺文件系统为 ENOSYS；
  open 的 O_CREAT|O_EXCL 在 VFS 索引锁内判定 EEXIST，不截断已有文件。
  setWritable 沿原版 File 将 chmod 的 ENOSYS 转为 false，不伪造权限改变。
- InputStreamReader 用 Reader.lock 保护固定 ICU 六标准编码的增量转换，close/GC/teardown
  回收。OutputStreamWriter 使用同一编码集合写入真实 OutputStream，并传播 write/flush/close
  异常；PrintStream 保留原版 FilterOutputStream 继承和目标路由，不覆盖普通方法。
  String 的命名字符集范围构造执行 ROM 字节码；日志端点不暴露宿主 FD。基类 bulk
  read/write 必须虚派子类，不能要求任意 guest 流存在宿主资源状态。
  ObjectStreamClass 仅保留六个受检反射原语；ObjectOutputStream.getFieldL、Proxy 生成和
  VMStack 提供 getClasses、getCallingClassLoader（caller2）和 getStackClass2（caller3）；
  其余两个线程栈 native 明确失败。宿主资源不因迁入对象流自动可序列化。
- ZIP32 的 ZipFile/ZipEntry/ZipInputStream 及流算法、条目状态和关闭协议归 API19 BootDex。
  ZipFile 只访问 guest VFS 普通文件；Inflater 文件输入复用 Posix 的 IoRuntime 描述符与共享
  offset，循环读取到请求长度或 EOF，实际字节直接交给宿主 zlib。
  负长度明确失败，IO 失败带 errno 抛 IOException。
  CRC32、Adler32、Deflater/Inflater 全部 native 由 [宿主 ZIP](zip/MODULE.md) 绑定，
  算法固定为带前缀的 AOSP zlib 1.2.8；流为 per-VM 类型化 token，按字段登记接入 GC/teardown，
  保持 -1 关闭标记，不再依赖 guest 自有 JNI 库。不支持 ZIP64、OPEN_DELETE、宿主路径或 JarFile 签名校验。
- NIO 缓冲区家族与 MemoryBlock/NIOAccess/NioUtils 原样运行 ROM；ByteOrder 只绑定
  isLittleEndian，Memory 只绑定原版 native，按 ARM 小端及 swap 参数访问稳定 payload。
  批量传输单次预检后整块复制/交换，memmove 保留重叠语义；没有 HeapByteBuffer 合成类。
  装载统一 guest JNI 的会话执行原版 Charset/CharsetICU，绑定 NativeConverter 到 ICU 51。
  无 guest JNI 的环境仍沿用六种标准字符集的既有 intrinsic；流 adapter 的范围仍为六种。
  File.setLastModifiedImpl 和 Posix chmod/fchmod 转发到 VFS，stat 系列读取同源属主、
  mode 与修改时间。ROM File.lastModified 按 API19 秒精度读取。
  Posix bytes 接口接受 byte[] 或 direct ByteBuffer；定位 IO 使用 VFS ReadAt/WriteAt，
  不移动共享文件位置。
- socket 族 native（socket/bind/connect/listen/accept/sendto/recvfrom/poll/选项/名字）使用会话
  `runtime/net` 栈的 guest 描述符；离线时外部地址不可达。URLEncoder/URLDecoder 与 UriCodec
  原样运行 API19 ROM，字符集查找、百分号处理及异常由原版 Java 决定。ROM Conscrypt 的 TLS native 由
  [conscrypt](conscrypt/MODULE.md) 实现，固定宿主 OpenSSL，密文只经注入的 guest socket 栈。
  SAX 保留构造/handler 身份，未支持 parse 明确失败。
- URL 整类 intrinsic 临时补齐 ROM 的三参、四参、五参 component 构造器，短版本委托五参；
  保留 port、protocol、IPv6、fragment 与 query 规则，非 null 自定义 URLStreamHandler 记账并抛
  MalformedURLException。jar 条目名按 JarURLConnection 原样查找，不校验/解码条目中的百分号，
  仅归档文件路径按 UriCodec.decode 语义解码；Class/ROM 加载器共用原始条目规则。
  另补 toURI/toURILenient（只转义 URI 非法字符）与 URL(URL, String[, handler]) 相对解析（经 ROM URI.resolve），
  供 okhttp 重定向与缓存键使用；http/https 的 openConnection 交 okhttp.jar 的 Http(s)Handler。
  这些构造器、方法和 jar 条目规则是临时补充，随 java.net 批次中 URL 改回 ROM 时删除。
- InetAddress/Inet4Address/Inet6Address、地址缓存、InetSocketAddress 与 NetworkInterface 普通
  行为归 API 19 BootDex；IP 字节、hostName、scope 与 endpoint 字段是唯一状态。Posix 仅保留
  地址解析、经 socket 栈的 DNS/反向查询、确定性 guest uname 及本地接口查询边界。
  NetworkInterface 从会话拓扑派生的只读 sysfs/proc 与同表 ioctl 枚举 lo（联网时另有 wlan0），可在任意
  guest socket 上查询，不探测宿主网卡。未知接口 ENODEV，无 IPv4 EADDRNOTAVAIL；
  其他 ioctl/非 socket 描述符记账 ENOSYS。netlink/getifaddrs/if_indextoname 仍明确失败。
- URI、内部 encoder、URISyntaxException 与 UrlUtils 普通行为归 BootDex；构造、create、
  normalize/resolve/relativize、比较和对象流协议使用原版字段与算法。URL 仍使用现有有界
  intrinsic，因此共用的 C++ URL 解析辅助函数继续保留。
- ProxySelector 只登记无进程代理的薄 shape；getDefault 返回 null，供 API19 Apache
  RoutePlanner 明确选择直连。setDefault(null) 清空无代理状态，非 null 及 select/connectFailed
  明确失败。代理设置不读取宿主配置。

## Locale、ICU、正则与密码

- [宿主 ICU](icu/MODULE.md) 固定使用必需的 ICU 51.1 SDK；common data 由 CoreIntrinsicServices
  经 guest VFS 注入，进程内一次安装且禁止文件回退。NativeBreakIterator 的全部 native 使用
  宿主 ICU，String backing 每次同步借用；Normalizer、Character、Locale/TimeZoneNames、regex、
  decimal 与 converter 已迁宿主，类型化 token 由 Interpreter 独占，guest ICU 自有桥已退役。
- Locale 的类型、字段、常量、构造/规范化、equals/hashCode/clone、默认值/setDefault、
  显示名、ISO3 和区域枚举均执行 pinned core.jar Java，不注册 Locale intrinsic。
  默认值由 System 初始化注入的 user.language/user.region 派生，setDefault 只改 Java 默认值。
  LocaleData、显示名和 ISO3 使用 宿主 ICU51 的资源与回退；未知 ISO3 的异常由 ROM Java 决定。
  ISO 与可用区域枚举读取固定 ICU51 原表，缓存与防御性复制归 Java。
- Date/Calendar/Format/NumberFormat/TimeZone 普通状态和算法归 BootDex；TimeZone default
  只消费注入值且保持 clone/reset。地区时区查询复用原版 ZoneInfo 和 guest 只读 tzdata；
  固定偏移走原版 getCustomTimeZone。ICU 数字/日期能力走固定宿主 ICU，不恢复 java_text TU；
  formatter long/double/digit-list 仅存 per-VM token，宿主管 clone/close/错误，GC/teardown 回收。
  Pattern/Matcher/PatternSyntaxException、Splitter 与 Normalizer 普通协议归 API19 BootDex；
  native 经 宿主 ICU51，String 正则委托同一路径。
  Charset.availableCharsets 读取宿主 ICU 名称表，返回不区分大小写的不可变 SortedMap；
  Charset/Encoder/Decoder 原样运行 ROM，NativeConverter 使用宿主 ICU，不再保留内置 Charset 替换类。
- crypto family 只管 provider、JNI 和资源 owner。AES ECB/CBC 的 NoPadding/PKCS5Padding、
  CBC/ZeroBytePadding 及 CTR/NoPadding 已登记；ZeroBytePadding
  由 guest Java 适配到 CBC/NoPadding，Cipher 普通方法无 overlay。
  AndroidOpenSSL 登记 API 19 RSA KeyFactory、KeyPairGenerator、ECB/None 的 NoPadding/PKCS1Padding、
  NONEwithRSA 和 MD5/SHA1/SHA256/SHA384/SHA512 PKCS#1 v1.5 签名与验签及原版别名。
  裸 RSA 和 OAEP 由 OGPlayCrypto 的 guest CipherSpi 提供，精确匹配继续由 AndroidOpenSSL 处理。
  OGPlayCrypto 的 AES KeyGenerator 和 IV AlgorithmParameters、SecretKeyFactory、PBE 规格与
  PKCS12 SHA-1/AES-256 SPI 同样执行 guest Java。默认 SecureRandom 为 AndroidOpenSSL/SHA1PRNG，
  与 RSA/TLS 共用宿主 CSPRNG；RAND_load_file 仍经 guest VFS 读取并返回实际字节数。
  Crypto Provider 仅发布 API19 Harmony SHA1PRNG，注册构造为平台配置边界；算法及播种/
  counter/输出缓存执行原版 BootDex，状态只在 guest 字段/数组。首次显式 seed 可复现字节流；
  未播种与 generateSeed 通过既有 VFS /dev/urandom 获取熵，失败保真。默认 Provider 顺序不变；
  不发布 Harmony DSA/完整 Provider，不将 Crypto 别名到 AndroidOpenSSL。
- API19 原版 NativeCrypto 是 BootDex 唯一定义；宿主只绑定 native，唯一 Declare 显式汇聚
  conscrypt 子目录的能力族。EVP/MD/PKEY/X509/SSL 使用 per-VM 类型化 token 与 owner 字段的
  GC/teardown 清理，已释放字段同步退役；javacrypto 仅平台库身份，不加载 ELF。
  私有 NativeVerification/NativeKeyStoreCrypto/NativeTrust 同样为宿主 handler。
- Certificate/ASN.1/X.509/PKCS7/CertPath、UUID、MessageDigest 普通协议归 BootDex。
  证书 verify 执行原版方法。RSA 公钥由 KeyFactory 返回含数学参数的 Conscrypt 对象，EC 保留编码公钥。
  VerifySHA224withRSA 和五种 ECDSA Verify* 仍使用 guest 字段缓存公钥与最多 1 MiB 消息，
  其他已登记 RSA 签名使用 Conscrypt 的宿主增量 EVP 上下文。
  SHA-224 摘要由 OGPlayCrypto 复用原版 NativeCrypto 摘要 ABI。
- NativeBN 的 API19 native 由宿主静态 OpenSSL 3.5 BIGNUM 实现；用户确认它属于 libjavacore
  的 java.math，不在 ADR-0066 密码操作范围内。NativeCrypto、RSA、证书与 TLS 的宿主接缝同样使用受检 token。
  `BigIntRuntime` 以 per-VM 受检 token 独占 BIGNUM，GC 的 `native-bignums` 表和 teardown 释放；
  每 VM 延迟创建一个 BN_CTX，全部调用在 VM 执行锁内串行运行，不释放锁。
  零句柄按原版序号消息抛 NPE，陈旧 token 抛 ISE；每次调用清空并在退出时排空 OpenSSL ERR 队列。
  除零和不可逆分别抛带 `BigInteger division by zero` / `BigInteger not invertible` 的 ArithmeticException，
  malloc 错误抛 OOME，其余错误取 OpenSSL 文本抛 ArithmeticException。3.5 的零模数 mod_exp
  失败不写 ERR，入口显式映射为同一除零异常。
  word 参数与余数按 ARM32 uint32 对齐；数组按 32 位 limb 编解码，long 取绝对值低 64 位再施加符号，
  零无负号，负数 bitLength 在绝对值为 2 的幂时减一。hex 输出遵循 OpenSSL 大写整字节格式。
  div、nnmod、mod_exp、mod_inverse、gcd、generate_prime、exp 使用 BN_CTX 临时值，成功后 swap 提交，
  别名安全且失败保留目标；add/sub/add_word/mul_word/shift/mul/copy 直接写目标，仅 OOM 失败可改变目标。
  输入/结果绝对值最多 1 MiB。预算只用长度/BN_num_bits 做 O(1) 预检；超限计算前抛 UOE 并记
  `dexvm.native_bn.budget`。乘/除/幂上限为 4,194,304 个 64 位 limb 乘积，旧 32 位估算除四向上取整；
  十进制转换按完整输入长度（含前导零/后缀）的九位分组保守估算三角工作量。左移预检结果位数，零/右移超出位长及 0/±1 的幂走常数路径。
  nnmod 用输入与模数 limb 乘积，gcd/inverse 用最大 limb 平方乘最大位数，mod_exp 用模数 limb 平方
  乘 (2×指数位数+1)，这些上限为 2^28；判素用 2×位数×limb 平方×max(64,nchecks)，生成用
  目标/约束位数上界×limb 立方×64（safe 时 128），上限为 2^33。准入覆盖 4096 位 RSA 模幂/判素和 2048 位生成。
  素数接口回调为 NULL，RAND 来自宿主；3.5 提高判素轮数下限，与 API19 的 OpenSSL 1.0.1 有预期差异。
  宿主 OpenSSL SDK 是受支持宿主的必需依赖；缺失在配置期失败，Linux 恢复构建须提供对应 SDK。
- 未登记能力明确失败：NativeCrypto 的 ENGINE/EC/CRL/PKCS7/PEM/BIO 长尾、PSS、MD2withRSA、
  DSA/EC KeyFactory/KeyPairGenerator/签名生成、AndroidKeyStore、GCM、其他 Cipher transformation、
  HmacSHA1 之外的 Mac、SHA3、通用 CertPathValidator.PKIX 和撤销检查。BigDecimal 精确解析、
  具名时区历史、privileged executor、完整 ThreadGroup/反射长尾仍不在范围。
  TrustManager 路径验证与只读 AndroidCAStore 由 OGPlayJSSE 提供，loopback 客户端 TLS/HTTPS
  已闭合，SSLEngine/server TLS 明确失败。
- KeyStore/KeyStoreSpi 及公开嵌套类已进入 BootDex；自有 `OGPlayKeyStore` 已注册 BKS 并设为
  默认类型，BKS v0/v1/v2、标准/历史 key PBE、AES RAW、RSA/EC PKCS#8 与 API19 双向互操作
  已受检。CallbackHandler 实际取密码、同 store 双线程、磁盘跨 session 重载及应用沙盒隔离
  已受检；complete 仅指  约定的软件 KeyStore/BKS 与算法集合。提供
  OGPlayJSSE：PKIX TrustManagerFactory、真实路径验证与只读 AndroidCAStore；`SSLContext`/Socket/Session
  归原版 Conscrypt，密码及 TLS native 固定宿主 OpenSSL 3.5，默认信任为宿主根；无 guest 引擎。

## 验证入口

设计背景见 [DexVM](../../../../docs/design/dexvm.md)；定向测试见
[tests/dexvm](../../../../tests/dexvm/)。
行为改动覆盖 switch/threaded；只构建受影响目标，不因文档调整运行构建或测试。

Posix.umask native 与带显式 mode 的 open/mkdir 经 IO filesystem 接口进入同一 VFS，
不调用宿主 umask；FileUtils 的后续显式 chmod 仍覆盖创建权限。
