# DexVM、BootDex 与 Java 平台边界

返回 [ADR 索引](README.md)。本文件只记录现行决定；旧文由 Git 保存。

- [ADR-0017 · 有界 DEX 解释执行与平台边界](#adr-0017)
- [ADR-0029 · Java 状态与宿主资源的唯一所有权](#adr-0029)
- [ADR-0066 · 密码、KeyStore 与 TLS 的宿主 native 边界](#adr-0066)
- [ADR-0068 · SQLite Java 栈与唯一 VFS 上的宿主引擎](#adr-0068)
- [ADR-0147 · 未实现平台成员明确失败](#adr-0147)
- [ADR-0152 · Java primitive/String 的稳定 guest backing](#adr-0152)
- [ADR-0167 · Locale 的 ROM Java 归属与单一设备语言地区](#adr-0167)
- [ADR-0172 · Dalvik 堆默认值对齐 API19 1 GB 设备档位](#adr-0172)
- [ADR-0175 · ICU native 下沉宿主与按 ROM 基座固定的宿主 ICU](#adr-0175)

<a id="adr-0017"></a>

## ADR-0017 · 有界 DEX 解释执行与平台边界

- 状态：Accepted
- 日期：2026-08-11

### 背景

应用自身已有 DEX，手工重放生命周期会遗漏副作用，使适配成本按游戏增长。

### 决定

应用与 API19 ROM Java 方法在同一 DexVM 中解释执行，启动类路径为包含 OGPlay 与原样 ROM DEX 的 `bootdex.jar`。
ROM ActivityThread、主 Looper、ViewRootImpl 执行应用启动、生命周期与软件绘制；宿主提供 native
和进程内服务接口，不启动 system_server、Zygote 或 Binder IPC。禁止新增整类替换，非 native 方法仅允许
符合 [AGENTS.md](../../AGENTS.md) 的宿主加速。存量替换和覆盖按阶段移除，查询方法见 [平台边界](../design/dexvm.md)。
只提供稳定 application/boot loader 与封存类路径，不开放动态 classpath、自定义加载权限、
完整 verifier、DEX JIT/AOT、odex/quickened、JDWP 或 instrumentation。
JNI 与 Java 共用对象身份、字段、数组/String payload 及 GC；不能复制一套宿主 Java 状态。
Dalvik 4.4 固定源码作为语义参考，不编译链接其完整对象模型、GC、线程或 JNI 实现。
未实现的指令、方法与平台边界记账并明确失败，禁止伪成功。

### 后果

平台普通算法可复用一次，游戏胶水无需人工翻译；这仍是有界解释器，不是完整 ART/Dalvik。

<a id="adr-0029"></a>

## ADR-0029 · Java 状态与宿主资源的唯一所有权

- 状态：Accepted
- 日期：2026-08-29

### 背景

将 owner-map key 当 GC root 会永久保活对象，并把普通 Java 值与宿主资源混为一谈。

### 决定

普通 Java 字段、数组、容器、异常及协议由 BootDex/VM 对象图唯一拥有，不保留 C++ 影子算法或状态。
宿主资源状态分三类：
1. session/process root，由 owner 明确枚举 Application、活动组件、scheduler work 等根；
2. owner-attached state，以 VmObjectRef 为 owner，经具名 state table 注册 trace/sweep；
   仅 owner 存活时 trace child，回收 handle 前 sweep，禁止反向强根保活 owner；clone 默认关闭；
3. thread token、window ID、resource id、路径及 process singleton 等非对象 identity，按自身寿命管理。
声明含 guest 引用的 state 必须有 trace，所有 owner 表必须有 sweep，不能用兼容 root 绕过。
Java 字段中的 native 逻辑 token 按显式字段/cleanup 登记，别名共同持有资源，最后 owner 才释放。
GC、Java 显式 close、finalizer 与 teardown 共用关闭事实，不能重复释放或伪造非法 token 成功。
已准入的 finalizer 图与队列归 Java，GC 保活后由真实 guest daemon 执行；不借 finalizer 代替
宿主资源必须具备的 sweep/退出回收。

### 后果

句柄复用不会继承旧状态；新增 API family 先确认权威 owner，再选择引用边与资源释放协议。

<a id="adr-0066"></a>

## ADR-0066 · 密码、KeyStore 与 TLS 的宿主 native 边界

- 状态：Accepted；按用户决定落实 AGENTS.md 的“guest 层做薄”。
- 日期：2026-09-16；当前边界修订于 2026-12-05。

### 背景

公开安全 API 需要真实算法、API19 Java 语义和可回收资源，同时避免经解释器和 ARM 翻译
运行自有密码算法及重复维护 TLS Java 栈。

### 决定

JCA、证书、KeyStore 与 JSSE 的普通方法执行原版 ROM Java，宿主实现 NativeCrypto 的
已支持 native、TLS 与 X509 native，以及 OGPlay 私有验签、KeyStore 和路径验证 native。
算法复用现有 OpenSSL::Host 静态 SDK，不引入第三方依赖。SDK 为必需依赖，缺失在配置期失败；Linux 恢复构建须提供对应 SDK。
未绑定的 CRL、PKCS7、PEM、BIO 输入流及其他长尾保持 UnsatisfiedLinkError。

ROM OpenSSLContextImpl/OpenSSLSocketImpl 是唯一 TLS Java 路径。宿主 HAL 通过内存 BIO
交换密文，收发只经 runtime/net 的 guest FD；阻塞释放 VM 执行锁。握手后的证书链交给
Java TrustManager，默认信任根由宿主提供，显式 KeyStore 仍执行真实路径验证。
SNI、链验证、HTTPS 主机名验证与 network_policy 分别生效。会话缓存由 ROM 管理。
自有 OGPlayJSSE 仅保留 PKIX TrustManagerFactory、PKIX KeyManagerFactory、只读 AndroidCAStore
及必要 SPI 胶水。guest TLS 引擎与 tls_mode/--tls 已退役。

BootDex 中的 API 19 原版 BouncyCastle Provider 提供 BKS、PBE、PBKDF2 等服务。
ECDSA 和 ECDH 默认使用 ROM 原版 OpenSSLProvider 注册的 Conscrypt 实现。
BKS 条目和 SPI 状态留在 Java 对象图，持久化只经调用方流/VFS，宿主不维护条目副本。
密码 native 的资源为 per-VM 类型化逻辑 token，接入 GC/teardown；guest 不持宿主指针或 FD。
统一 libogplay_jni.so 只包含 ZIP 桥，JNI_OnLoad 归 ZIP 侧；它不链接 ICU 或 libcrypto/libssl。
可追溯的原版 ARM libcrypto/libssl 仍在 payload 中供游戏 native 库自行加载。

AndroidKeyStore、通用 PKIX、撤销联网、SSLEngine 和 server TLS 不在支持范围；非 RSA
X509 公钥按 ROM KeyFactory/OID 路径保留编码兜底。详细契约见
[宿主 Conscrypt](../../src/runtime/dexvm/intrinsics/conscrypt/MODULE.md) 和
[guest SPI](../../src/guest/crypto/java/MODULE.md)。

### 后果

项目维护 API19 native 行为与 OpenSSL 3 差异，以及必要 SPI 格式互操作；不再维护自有
SSLSocket/SSLContext/Session Java 栈或 guest crypto native 双轨。真实游戏结果仍按到达点
记录，不把回环或 reached-fault 证据写成 title gate。

<a id="adr-0068"></a>

## ADR-0068 · SQLite Java 栈与唯一 VFS 上的宿主引擎

- 状态：Accepted
- 日期：2026-09-18

### 背景

自定义数据库格式和 C++ Java facade 难以提供真实 SQL、事务与 Android 生命周期。

### 决定

原版 API19 SQLiteDatabase/OpenHelper、连接池/会话、语句与 Cursor Java 栈进入 BootDex。
固定 SQLite amalgamation 在宿主执行，所有主库、rollback journal 与临时文件只经 guest VFS/
SandboxStore，不接受宿主路径；只保管 connection/statement/window 资源，不复制 Java 事务栈。
Java native 字段保存受检逻辑 token；Clock、线程、取消、GC 与释放使用统一边界。
主库、journal 与锁共用 VFS 规范文件身份，路径别名不能产生独立锁。
支持 rollback-journal 与进程内并发；WAL、ATTACH/DETACH、跨进程共享和动态扩展不提供。
文件格式由 SQLite 判断；不保留旧格式识别、迁移或回退，损坏按 API19 默认处理器处理。

### 后果

不重写 SQL 引擎，但承担 VFS 同步/锁与版本差异验证；不承诺完整 API19 SQLite 等价或断电耐久性。

<a id="adr-0147"></a>

## ADR-0147 · 未实现平台成员明确失败

- 状态：Accepted
- 日期：2026-10-20

### 背景

平台类型与成员存在，不证明行为已实现；静默返回零值会让游戏走进错误分支且难以定位。

### 决定

启动类路径从 `bootdex.jar` 按固定顺序加载 OGPlay 和原样 API19 ROM DEX。Payload 校验器核对归档哈希与 DEX 条目。
ROM 类的方法、字段及初始化执行原版字节码，native 和本地服务边界由宿主绑定。
类可链接不代表全部行为已实现；未绑定 native 调用记账并抛 UnsatisfiedLinkError。
未实现的存量 intrinsic 方法/构造器及非常量字段访问明确失败，不返回默认 null/0。
真实常量保留原值，不生成伪 clinit、空成功构造或替代对象状态。

JNI/反射区分“成员缺失”与“存在但未实现”：合法查找可成功，执行/字段访问才暴露行为缺口；
缺成员或缺类按 Dalvik 发布对应 NoSuch*/NoClassDefFound 错误，不能把未实现伪装成不存在。
未绑定 native 明确失败，诊断 surface 必须报告真实来源。

无返回值的纯显示设置按 AGENTS.md 忽略并调用 `RecordUiDegraded` 记录警告，不抛异常。
ROM 方法照常执行；native/服务入口只对符合降级边界的展示请求使用该规则。
监听器注册、层级变更、输出参数、密码掩码和所有返回值不降级，继续遵循真实状态或明确失败。

### 后果

缺类与未实现行为分别诊断；运行完整 ROM jar 不表示提供完整 Android 系统服务。

<a id="adr-0152"></a>

## ADR-0152 · Java primitive/String 的稳定 guest backing

- 状态：Accepted
- 日期：2026-10-22

### 背景

JNI 长期借用、Java 访问和 NIO 必须看到同一 payload；复制写回不能提供 Dalvik 的直接可见性。

### 决定

生产 primitive array 使用进程 AddressSpace 内稳定 typed block/view，Java/JNI/NIO 共用字节。
String 是原样 API19 ROM 实例，字段为 value、offset、count、hashCode。value 指向普通 char[]；
内部构造、substring 与 builder 按原版规则共享 value。对象与数组各自计费和接受 GC，
宿主按 offset/count 读取稳定的 UTF-16 视图。
integration 拥有 allocator 并注入 JNI 数组 store，注入 VM 提供的 JniStringBackend。
固定长度、ARM 小端、至少 8-byte 对齐，零长有有效地址；页内池与大块分配不预占整堆。
provider 范围受映射账本保护，部分重叠的 unmap/protect/replace/mremap 先拒绝并记账；
活跃 provider 拒绝独立 restore，AddressSpace base 稳定且晚于 owner/view 析构。
页照常进入受保护 JIT 数据表；typed accessor 保活 block，单次验证后只做边界检查。
Java/JNI New 与 import 共用唯一 VM 收费与失败回滚；逻辑堆、实际提交、VAS、pin 分别计量。
Elements/Critical 借用数组 backing。String Chars/Critical 返回 value payload 加 offset 个码元。
两者均为 isCopy=FALSE，重复获取同址并按数组身份各加一次跨线程 pin，detach 不解除。
Release 忽略 pointer/kind，String 重新读取 value 后 unpin。数组 COMMIT 无操作，其余 mode
各减一次 pin。无配对只 warn/ledger，首次 pin>10 告警一次。pin 在 mark/weak 前保活数组。
MUTF-8 复制并返回 TRUE，复制区独立配对释放。
allocateDirect 创建真实 byte[] 并与所有 NIO view 共享地址/GC；JNI 外部 direct 地址非拥有、无数组。
先停止/join guest 线程与 CPU，再退役 pin/backing；长期未 Release 不得偷偷回收。

### 后果

借用避免 O(N) 复制，但漏释放会形成真实 pinned live set；不承诺额外内存序、stale write/ABA
检测或完整 VM save-state，单独页快照不能当作游戏存档。Windows 生产路径仍待验证。

<a id="adr-0167"></a>

## ADR-0167 · Locale 的 ROM Java 归属与单一设备语言地区

- 状态：Accepted
- 日期：2026-10-28

### 决定

java.util.Locale 的字段、常量、构造、默认值及 setDefault、显示名、ISO3、枚举和复制协议
统一执行 AOSP android-4.4.4_r2.0.1 core.jar 原版 Java；删除宿主 Locale intrinsic 与 ISO3 注入。
ICU 准入扩展至显示语言/国家/变体、ISO3 语言/国家及可用区域枚举，使用固定 ICU 51.1 与同一
icudt51l.dat（guest/宿主归属见 ADR-0175）；未知代码、空串和 MissingResourceException 决策保持
ROM 语义。未准入 native 仍逐签名明确失败。

DexVmAndroidContext 的 locale_language（默认 en）和 locale_region（默认 US）是唯一设备事实。
对齐 AndroidRuntime.readLocale 的两个字符语言/地区输入：仅接受小写两字母语言及大写两字母地区，
非法输入拒绝；不读取宿主 locale。System 初始化经既有服务写 user.language/user.region，
boundary 的 AConfiguration 经显式 provider 读取同源投影。Locale.setDefault 仅修改 Java 进程默认值，
不改变设备事实；Resources.getConfiguration 每次读取当前 Java 默认值。

后续设置项与 persist.sys.* 必须接入同一设备事实；本次不接设置 UI、不改 Bionic 属性区、
旧 headless FrameworkLocaleHle 或资源 locale qualifier。

### 后果

Java 算法与缓存没有宿主副本；设备语言地区与应用可修改的 Java 默认 Locale 各有明确归属。
验证入口及范围见 [Android 平台契约](../../src/runtime/integration/dexvm_android/MODULE.md)。

<a id="adr-0172"></a>

## ADR-0172 · Dalvik 堆默认值对齐 API19 1 GB 设备档位

- 状态：Accepted
- 日期：2026-10-30

### 背景

虚拟设备内存快照为 1 GiB，旧 Dalvik 64/512/1024 MiB 默认堆不匹配。
Runtime.maxMemory 会影响应用按比例预分配；Manifest 的 largeHeap 必须与实际活动堆上限一致。

### 决定

采用 AOSP android-4.4.4_r2.0.1 的 frameworks/native/build/
phone-xhdpi-1024-dalvik-heap.mk：start 8 MiB、growth 96 MiB、maximum 256 MiB，
target utilization 0.75、min free 512 KiB、max free 8 MiB。六个参数均复用现有模型。
普通设备 memory class 保留初始 growth limit，clearGrowthLimit 仅改变活动分配上限。
Manifest 解析 application largeHeap，ApplicationInfo.flags 发布 FLAG_LARGE_HEAP=0x00100000；
依 ActivityThread.handleBindApplication 顺序，在创建 Application 前调用原版
VMRuntime.getRuntime().clearGrowthLimit()，将活动上限放开至 maximum。
不新增 Profile 堆覆盖，不对单个游戏放宽。

### 后果

普通应用 maxMemory=96 MiB，largeHeap 为 256 MiB；getMemoryClass 始终 96，
getLargeMemoryClass 为 256。Native guest 内存不纳入 Java 堆上限。
跨游戏 OOM 需保留分配栈与所需大小并停止，不能静默回退旧档位；不改变 1 GiB 设备事实。

<a id="adr-0175"></a>

## ADR-0175 · ICU native 下沉宿主与按 ROM 基座固定的宿主 ICU

- 状态：Accepted；按用户决定落实 AGENTS.md 的“guest 层做薄”。
- 日期：2026-12-05

### 背景

ROM libcore 的 ICU native 原由 libogplay_jni.so 的 guest C 桥调用 guest ICU51，经 ARM 翻译执行；
NativeBreakIterator 等族未准入，Zenonia 4 的字体初始化因此失败。断词规则、字典、排序与资源包
的数据格式随 ICU 版本变化，ICU 只能可靠读取同版本数据；通用新版 ICU 需另带数据并偏离 ROM 行为。

### 决定

宿主 ICU 版本绑定 ROM 基座。API19 使用与 ROM 同源的 ICU 51.1（AOSP android-4.4.4_r2.0.1
external/icu4c，U_ICU_VERSION 51.1.0.1，无源码补丁）；以后的基座使用其自带版本（如 Android 9 的
60.2），各版本以 ICU 自带的符号后缀与 `icu_NN` 命名空间在同一二进制共存。不使用宿主系统 ICU
（libicucore、icu.dll、Android 系统 ICU），不为上游修复升级版本。

SDK 由固定预编译 submodule `third_party/icu-prebuilt`（OGPlay-icu-prebuilt）按“ICU 版本 × 平台”
提供静态库与 manifest，四个受支持宿主必需，缺失或校验失败在配置期失败。消费方定义
U_STATIC_IMPLEMENTATION 与 U_USING_ICU_NAMESPACE=0，保持版本改名；UChar 为 uint16_t。

SDK 不带数据。宿主只读 ROM 自带的 `/system/usr/icu/icudt51l.dat`（经 guest VFS），校验后在任何
ICU 调用前以 udata_setCommonData 安装并设 UDATA_NO_FILES；数据进程内只装一次，存活至进程结束。
默认 locale 与时区由模拟设备状态推导后显式设置，不读宿主 LANG、TZ 或系统 locale。

新准入的 ICU native 族一律由宿主 C++ 实现，行为以 API19 libcore native 源码为准，可直接使用
ICU C++ API。资源为 per-VM 类型化逻辑 token，接入 GC/teardown，guest 不持宿主指针。
libogplay_jni.so 的存量 ICU 族已逐族迁到宿主，以迁移前后的同组定向测试验证；guest ICU
代码与注册已删除，同一族不双轨，libogplay_jni.so 仅含 ZIP 桥。未准入 native 仍按
[ADR-0147](#adr-0147) 逐签名明确失败。

### 后果

宿主使用原 guest 桥同一 ICU 版本和同一份 ROM 数据；guest ICU 及其 STLport/gabi++ 依赖库已从 payload 移除，游戏加载会明确失败；ROM ICU 数据仍随包。ICU 51 上游安全修复不回移；
输入来自同进程游戏，信任边界不变。新增基座须同时提供对应版本 SDK 与该基座的 native 族；
按基座划分的 native 实现不跨版本复用，版本无关的只有数据安装、token 与异常映射等接入层。
