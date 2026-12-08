# 模块：宿主 Java ZIP native

只绑定原样 API19 CRC32、Adler32、Deflater、Inflater 的 native；公开协议、累加器、
流头尾与条目算法归 ROM BootDex。算法只调用固定 AOSP zlib 1.2.8 的 `ogplay_zlib`，
不调用 guest 或系统 zlib；已回移 CVE-2016-9840/9841/9842、CVE-2018-25032、
CVE-2022-37434 的字节保持修复，来源与逐项取舍见 [zlib README](../../../../../third_party/zlib/README.md)。

`ZipNativeRuntime` 归 Interpreter 独占，以 per-VM 类型化资源表持有 Deflater/Inflater。
token 进程内单调且不复用，不发布指针；表锁保护租约，每流一把锁，执行中的共享租约
延迟实际释放。end、GC 字段资源清理、teardown 使用同一释放入口，VM 析构兜底。
字段登记以原版 endImpl 为身份，宿主回调直接释放，不依赖辅助 guest 类；streamHandle
保持 API19 的 -1 关闭标记。数组受检并分块计算/复制，输入保存请求区间的快照，
字典在 VM 锁内同步借用受检数组，输出 scratch 至多 64 KiB，无累计消息缓存。

setFileInputImpl 复用 IoRuntime 的 guest FD 与共享 offset，按 API19 signed 32-bit off_t
定位并循环读取到请求长度或 EOF，返回实际长度；负长度拒绝，IO 失败带 errno 抛 IOException。
Java 字段 inRead/finished/needsDictionary 与既有 flush/reset/dictionary 错误协议不变。
ZIP32 的 stored/deflated 范围不变；不新增 ZIP64、OPEN_DELETE 或 JarFile 签名校验。
游戏 native 的 libz ABI 由相邻 boundary/zlib Virtual SO 使用同一宿主引擎实现，guest libz 已删除。

验证入口：`tests/runtime/java_zip_native_tests.cpp`（threaded）、payload 与 BootDex 校验。
