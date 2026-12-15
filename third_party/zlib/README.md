# OGPlay 宿主 zlib 1.2.8

来源：[AOSP platform/external/zlib](https://android.googlesource.com/platform/external/zlib/+/a5c7131da47c991585a6c6ac0c063b6d7d56e3fc/)，
revision `a5c7131da47c991585a6c6ac0c063b6d7d56e3fc`，与 API19 source-manifest.xml 一致。
版本串仍为 `1.2.8`。普通目录入库，只收录核心算法 C 源码、所需头文件和原版 NOTICE；
不收录 contrib、工具、测试；gz 文件 IO 经下面的窄回调进入 guest VFS，不访问宿主文件。`ogplay_zlib` 为必需静态库，runtime 私有链接，
消费者只经 `ogplay_zlib.h` 使用，不调用宿主系统或 Chromium 的 zlib。

以下是相对该 revision 的全部本地修改；未升级压缩算法，不启用 TRUNCATE_BLOCK。

| 修改 | 取舍与输出影响 |
| --- | --- |
| `zconf.h` 前缀 | 固定启用原 Z_PREFIX 映射，将 `z_` 改为 `ogplay_z_`，补上内部数据 `z_errmsg`；类型也一并隔离。新增包装头 `ogplay_zlib.h`。不改变算法。 |
| Darwin 构建适配 | `zutil.h` 的经典 Mac OS 分支只检查 `MACOS`，不再以现代 Darwin 头文件的 `TARGET_OS_MAC` 误选经典系统并把 fdopen 宏定义为 NULL；Darwin 使用 Unix 默认值，不修改 ZIP deflate 算法。 |
| MSVC 构建适配 | `zconf.h` 在 MSVC 下不定义 `Z_HAVE_UNISTD_H`，避免包含不存在的 Unix 头文件；其他宿主保留原配置，不改变算法。 |
| CVE-2016-9840 | 回移 [6a043145](https://github.com/madler/zlib/commit/6a043145ca6e9c55184013841a67b2fef87e44c0)：inftrees 改为合法数组下标，避免构造数组前指针；相同码表、相同 inflate 结果，不涉及 deflate。 |
| CVE-2016-9841 | 回移 [9aaec95e](https://github.com/madler/zlib/commit/9aaec95e82117c1cb0f9624264c3618fc380cecb)：inffast 只用后增指针，去掉数组前指针；访问的字节及更新后的指针相同，不改变解压结果。 |
| CVE-2016-9842 | 回移 [e54e1299](https://github.com/madler/zlib/commit/e54e1299404101a5a9d0cf5e45512b543967f958)：inflateMark 对无符号值移位，消除负数左移 UB；不涉及压缩或解压字节。 |
| CVE-2018-25032 | 回移 [5c44459c](https://github.com/madler/zlib/commit/5c44459c3b28a9bd3283aaceab7c615f8020c531)，适配 1.2.8 的上下文：距离与 literal/length 改用三字节 symbol 缓冲，避免 pending 覆盖尚未消费的符号。每块符号数仍为 lit_bufsize−1，匹配选择、树频率、编码顺序和 flush 条件不变；有效输入的 deflate 字节不变，原越界破坏的输出不属于可保持的行为。上游删除的 TRUNCATE_BLOCK 本来就未启用。 |
| CVE-2022-37434 | 合并回移 [eff308af](https://github.com/madler/zlib/commit/eff308af425b67093bab25f80f1ae950166bece1) 与其 NULL 修复 [1eb7682f](https://github.com/madler/zlib/commit/1eb7682f845ac9e9bf9ae35bbfb3bad5dacbd91d)：只在额外头字段目标容量以内复制，保留 head 为 NULL 的短路；不改变输入消费、校验或解压字节，不涉及 deflate。 |

五项均满足字节保持条件，全部回移。与上游补丁的差异仅为旧版上下文适配、上述前缀及 Darwin/MSVC 构建适配。
验证：`nm -g` 检查静态库全部已定义外部符号均为 `ogplay_z_`；Java 迁移等价验证见
`tests/runtime/java_zip_native_tests.cpp`。API19 guest `libz.so` 已退役，游戏 native 经 Virtual SO 进入同一引擎。


阶段 2 补丁（同 revision 的 gzlib.c、gzread.c、gzwrite.c、gzclose.c）：

- `ogplay_header_state.c` 提供只读查询 `ogplay_z_inflate_header_active` 和
  `ogplay_z_deflate_header_active`，供 boundary 判断各流是否仍会访问 gzip 头。
  只检查内部状态，不改变算法和输出。
- 新增 `ogplay_gz_io.h/.c` 的 per-file IO 函数表；打开时从线程局部作用域取得所属表，
  gz_state 持有表指针。open/read/write/lseek/close 全部改经该表，文件错误文本由所属
  guest VFS 提供。打开标志在 gzlib.c 使用 Android/Linux 常量，保持 r/w/a、x/e 语义；
  无宿主 open 或 errno 回退。额外的 memory-error helper 只调用原版 gz_error 失败路径。
- zutil.h 固定 gzip 头 OS 字节为原版 ARM/Linux 的 3，避免 Windows 宿主写出不同字节；
  只固定平台字节，不改压缩选择、数据编码或流格式。
- 公共 gzFile 由 boundary 单独编组为 ARM32，宿主结构不跨 ABI。
  算法及缓冲策略保持原版，排除的 printf/back 导出由 boundary 明确记账失败。
