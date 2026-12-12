# 子模块：宿主 ICU native

API19 libcore 的类与普通方法原样执行 ROM BootDex；本目录只实现 ICU native 接缝。
算法固定使用必需的 `ICU51::Host`（AOSP ICU 51.1），不调用宿主系统 ICU，不准入 guest JNI。
`java_icu.cpp`、`java_lang.cpp` 与 `java_regex.cpp` 显式汇聚对应族；无动态注册或 ROM 方法替换。

## 数据与资源

`CoreIntrinsicServices.icu_common_data` 由 integration 映射显式注入的 payload
`icu/icudt51l.dat`（与 guest VFS 挂载同一文件），返回 owner + 只读 span 并校验大小；core 不读宿主路径。进程内 `call_once` 按
`udata_setFileAccess(UDATA_NO_FILES)`、`udata_setCommonData`、`u_init` 顺序安装数据。
页对齐映射满足 16 字节对齐要求；映射 owner 永久保留，不复制数据、不调用 `u_cleanup`；后续 VM 首次使用时
核对完整数据一致性。默认 locale 显式固定为同 VM guest ICU 实测的 `en_US_POSIX`，
默认时区显式为模拟设备的初始 `UTC`，不读取宿主 LANG/TZ。Java Locale/TimeZone 的默认值、
修改与隔离归 ROM 字段；native 需要地区、时区时使用显式参数，不随 Java setDefault 修改进程级 ICU 状态。

`IcuRuntime` 由 Interpreter 独占，以类型化逻辑 token 管理 BreakIterator、Pattern、Matcher、
DecimalFormat 与 Converter；token 进程内单调且不复用，不超过有符号 31 位，guest 不持宿主指针。
仅 token 表加锁，查找返回临时共享租约。ROM finalizer 和已登记的 native 字段资源 GC/teardown
经同一关闭入口回收；VM 析构释放所有剩余 peer。资源不保存 guest 对象影子状态。
BreakIterator/Matcher 由 ROM native monitor 串行，DecimalFormat 与 Converter 保留 API19 非线程安全约定。

## 支持边界

- NativeBreakIterator 全部 15 个 native，以 API19 `libcore_icu_NativeBreakIterator.cpp` 为准。
  每次文本操作用 `utext_openUChars` 同步借用 ROM String 稳定 UTF-16 backing（ADR-0152），
  setText 使用 `setText`，其他文本操作使用 `refreshInputText`，调用结束关闭 UText。
  ROM owner 持有 String；不复制文本、不跨 VM 解锁保存借用。next(n) 保留原版正负循环。
- NativeNormalizer 的 normalize/isNormalized 与 Character 全部原版 native 直接调用 ICU51；
  Character 的 Java 数值修正、方向映射与 UnicodeBlock 对象查找归 ROM。
- ICU 的 LocaleData、显示名、ISO/ISO3、likely subtags、script、版本、货币与大小写，
  TimeZoneNames 的 GMT/UTC 名称保持迁移前已准入范围；资源回退来自同一 ROM common data。
  日期样式、相对日、数字符号与字段对象写回原版 LocaleData。具名时区显示名仍明确拒绝。
- Pattern/Matcher 的 input/region、UTF-16 group offsets、bounds、find/matches 与关闭沿用原版
  Java 协议和 ICU51 uregex；Matcher 独占宿主 UTF-16 输入副本，无长期 guest 字符指针。
- NativeDecimalFormat 的 long/double/digit-list、字段位置、符号/属性、clone 和 Long/Double
  解析使用 unum；FieldPositionIterator 通过逐字段查询与分组符号扫描写回，ParsePosition 归 ROM。
  BigDecimal 精确解析明确拒绝，未扩展为完整 ICU 数字 API。
- NativeConverter 的名称、别名、枚举、包含关系、编码/解码、偏移与错误 callback 使用 ucnv。
  Charset/Encoder/Decoder 均运行 ROM，不再以 guest JNI 库是否加载选择替换类。
  malformed/unmappable 的 REPORT/IGNORE/REPLACE 经原版协议传递，关闭及 VM 析构回收 converter。

ICU 通用错误按 API19 `maybeThrowIcuException` 映射；regex/converter 保持迁移前定向验证的错误协议。
null String/数组抛 NPE，错误类型 token 不解引用宿主指针。尚未准入的 NativePluralRules、
NativeCollation、DateIntervalFormat、NativeIDN、AlphabeticIndex 与 Transliterator 保持逐签名明确失败。
guest ICU 自有桥已退役；guest ICU 及其 STLport/gabi++ 依赖库已从 payload 移除，游戏加载会明确失败；ROM ICU 数据仍随包。

验证入口：`tests/runtime/icu_native_tests.cpp` 与 `tests/runtime/icu_break_iterator_tests.cpp`。
语义验证以 macOS threaded 为准；Android 只验证构建与启动，Windows/Linux x64 构建为已记录缺口；
不运行 ICU 上游全量测试。
