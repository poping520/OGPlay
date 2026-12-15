# 模块：API19 libz Virtual SO

发布固定 AOSP zlib 1.2.8 的公开函数、文末 undocumented 函数、zcalloc/zcfree，以及
z_errmsg、两项 copyright、_dist_code/_length_code 数据；每项仅准入 API19。
宏形式的 init 名称归调用方编译展开，ELF 使用带下划线入口。不发布内部函数或编译器
unwind 辅助导出，_Unwind_* 由 libc 解析。inflateBack*、gzprintf/gzvprintf 发布但
RecordUnimplemented 后返回原版失败值。目录以 zlib_exports.h 和 module_catalog 为准。

C 字段描述按 ILP32 推导布局：z_stream 56、gz_header 52、gzFile 公共头 12 字节。
A32 参数只在 zlib_a32.cpp 编组；API19 原库的 *64 别名仍使用 32 位 off_t，CompileFlags
为 0x55。布局描述局限于本模块，未实现 A64，不扩展 GuestAddress。
流归进程内模块独占；state 为 0x78000000 起 16 MiB PROT_NONE 保留区内的单调 token，
不复用、不交给 guest 解引用。每流独立锁、表锁不跨引擎调用；回调重入同流明确失败。
一次入口只读取/提交一次 guest z_stream，一次 inflate/deflate 对应一次宿主引擎调用。
next_in/next_out、compress/uncompress、crc32/adler32 与 gzread/gzwrite 的数据缓冲在入口
按访问权限校验后，由宿主引擎在本次同步调用内直接读写 guest 后备内存，不做快照或回写，
直接指针不跨入口保存；不通过分块改变返回码或 flush。残余风险：引擎访问期间另一 guest
线程 munmap 同一缓冲时宿主页可能已被回收，宿主随之崩溃，等同原生进程中该竞态的 guest
崩溃，不额外加租约。字典、header 与 gzgets 仍使用受检拷贝。

零长度缓冲不验证地址。空指针保持为空，非空指针使用非空宿主哨兵，写回 guest 指针只计实际进度。
`inflate`、`inflateSync`、`uncompress` 的输入及流式、单次压缩解压和 `gzread`、`gzgets` 的输出
按连续可访问前缀限制容量。非空缓冲请求非零且首页不可访问时立即报 MemoryFault。
压缩输入（含 deflateParams、gzwrite）、校验和与字典仍整段校验。gzread/gzwrite 超过 INT_MAX
时由引擎直接报错。流式调用保留引擎返回码，avail 按原值扣除实际用量，耗尽前缀后再次访问才报错。
单次 compress、compress2、uncompress 输出截短且返回 Z_BUF_ERROR 时在前缀末尾报 MemoryFault，
失败保留原 destLen；uncompress 输入截短沿用引擎结果。gzread 填满截短前缀或 gzgets 填满而未遇换行
同样报错。gzgets 成功时写回含内嵌零字节的完整行及终止符，返回空指针时保持缓冲不变。

快速边界逐次判定：gz 系列（I/O 错误读取 guest strerror）与 zcalloc/zcfree 恒走慢速路径；
流操作及 copy 仅在 z_stream 使用自定义分配器（zalloc 非空且非 zcalloc thunk）时走慢速
路径，以便在引擎分配点重入 guest；其余调用走快速路径。

默认分配器字段发布 zcalloc/zcfree thunk，实际引擎内存归宿主；直接调用 thunk 经
注入 hooks 执行 guest libc malloc/free。自定义分配器在原版引擎的分配/释放时机执行，
保留 items/size，只将宿主 state 大小换成原 ELF 的 7116（inflate）或 5828（deflate）；
guest 内存只用于协议，不供宿主算法访问。复制得到新 token，并保留分配器对应关系。
gzip header 保存 guest 地址和受检容量镜像。copy 共享镜像和锁，按各流调用前的引擎状态独立判断：
inflate 已登记头且 mode 尚未越过 HCRC 时同步，完成当次仍写回，inflateReset* 后停止。
deflate 仅在 gzip 包装已登记头且处于 INIT、EXTRA、NAME、COMMENT 或 HCRC 时读取，
deflateReset 后恢复。来源流退役不使镜像悬空。

只读区 0x71f00000–0x71f10000 保存完整 CRC 表、数据导出和已登记 msg 字面串；未知 msg
明确失败。gzFile arena 为 0x7a000000–0x7b000000，最多同时打开 256 个文件，每槽 64 KiB，
错误串容量 65520 字节（含结尾零）；超限走原版 Z_MEM_ERROR 路径，不截断消息。
关闭后槽可复用；公共头 have 始终为 0，gzgetc 宏回落导出。gz 算法使用同 revision
源码，所有 open/read/write/seek/close 经窄回调到 guest VFS，使用同一 cwd/沙盒；gzdopen
借用 fd 并在 gzclose 时关闭。模块 teardown 释放所有流与 gzFile，不访问宿主文件；此时
guest 已停止执行，自定义分配器流只释放宿主内存，不再回调 guest free。
第三方修改与安全回移见 [zlib README](../../../../../third_party/zlib/README.md)。

验证：tests/runtime/boundary/integration/android_boundary_zlib_tests.cpp、既有 catalog/保留区
检查、title_preflight 的动态导入与 My Boy! basic 场景（en-US、隔离的原始 ROM 夹具）。跨平台实际
构建/运行缺口见 KNOWN-ISSUES；不把符号可解析等同于已调用验证。
