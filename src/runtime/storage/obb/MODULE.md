# 子模块：runtime/storage/obb

## 职责与依赖

会话内只读 OBB 挂载服务，位于 integration/dexvm_android 与 boundary 之下；只依赖 VFS、base
及已准入 OpenSSL（vold 路径 MD5）。不运行 vold、loop、dm-crypt 或 Binder，不解包到沙盒。
NDK boundary 不直接依赖本模块，由 integration 经 AndroidObbHooks 注入扫描与查询。

`FatImage` 只接受有界定位读取回调、长度及预算预留回调，不依赖 VFS/Java。按 BPB 簇数识别
FAT12/16/32，读取活动 FAT，挂载时索引目录及文件 extent runs；数据在文件 IO 时按区段定位读取。
FAT 与目录循环位图先预留 VFS 资源预算，token 随镜像及 force 卸载后的旧读取源持有。
支持固定根目录、簇链根目录、校验和匹配的 VFAT LFN（UTF-16→UTF-8，含代理对）、NTRes
0x08/0x10 的 shortname=mixed 短名（OEM CP437）及空目录。名称保留拼写，查找/重名判定沿 VFS ASCII
case-fold。目录槽总数上限 `kMaximumEntries`，目录深度上限 `kMaximumDepth`；坏 BPB、越界/
保留/坏簇、循环、文件簇链短于大小、目录共享簇和折叠重名明确失败。与 Linux vfat 一致，LFN 在首个 NUL
处结束、忽略其后填充，簇链长于文件大小时只读到大小为止。LFN 无效回退短名。

FAT 格式依据 [Microsoft FAT Specification](https://academy.cba.mit.edu/classes/networking_communications/SD/FAT.pdf)
的 BPB、FAT、目录与 LFN 章节；本地 Linux 3.4 快照无 fs/fat。Unicode 名称保留原编码；非 ASCII 大小写等价未扩展 VFS 现有规则。

## 服务接口与生命周期

`ParseFooter(tail, length)` 为唯一 footer 纯解析器；`Scan` 经 guest VFS 有界读取，NDK scanner 与
Java 挂载复用。镜像范围为 footer 之前的字节。flags/salt 按 API19 ObbFile 作为不透明值保留。

`ObbMountManager::Mount(rawPath, canonicalPath, key, package)` 以原始 rawPath 为状态键，按 API19
MountObbAction 顺序返回：footer 无法读取或无效 20；包名不属于当前应用 25；已挂载 24；非 null
key（包括空字符串）或镜像/预算/挂载失败 21；成功 1。无加密 OBB 支持，Java 入口对 key 路径记账。
不接宿主设备服务，不从宿主目录直接打开镜像。

源通过 VFS protected positioned lease 固定节点、宿主句柄与文件身份；可写沙盒 OBB 不做全文件快照，
挂载存续期拒绝 VFS 修改/截断及 rename，unlink 后仍读旧节点。宿主外部原地修改不保证快照。
挂载点 `/mnt/obb/<md5 hex(canonicalPath)>`（vold `asecHash` + `Volume::LOOPDIR`）；设备
externalStorageEmulated=false，因此 API19 buildObbPath 的 voldPath 为 canonicalPath。VFS 节点只读，
uid=0、gid=`UserHandle.getSharedAppGid(uid)`（MountService ObbState.ownerGid），权限 0550
（0777 & ~0227），对应 android-4.4.4_r2.0.1 vold `Fat::doMount(..., ro, uid 0, ownerGid, 0227)` 的
`utf8,uid,gid,fmask,dmask,shortname=mixed`。vold 源码不在本地快照，以上取自上游同标签；mountObb 调用
参数为摘要核对，未逐行比对。uid/gid/权限只用于 stat 报告，VFS 访问准入不按权限位与补充组判定。
同一 canonicalPath 的多个 rawPath 共用一个卷：vold 对已挂载路径回 busy，MountObbAction 按成功记录
MOUNTED（先于 key 处理）。卸载任一 rawPath 即卸载该卷，其他 rawPath 仍记为已挂载，但
getMountedObbPath 返回 null（vold 已无此路径）；再卸载时 vold 的 not-found 同样按成功返回 2。

`Unmount(rawPath, force)`：未挂载 23、成功 2、忙/无法卸载 22。非 force 遇 FD、lease、映射或目录 FD
返回忙；force 撤销命名空间，旧 FD/lease/映射持有镜像至释放，状态立即退役。查询与变更受同一 mutex
保护。服务析构统一 force 卸载；owner 必须先停止 guest 线程，后释放 manager，最后销毁 VFS。

manager 由 DexVmGuestBridge 随 guest VFS 唯一创建，并注入 AndroidGuestProcess 供 NDK hooks 查询。
Java 在 LocalMountService 内同步交付 IObbActionListener；ROM StorageManager 已登记 nonce，
由 ObbListenerDelegate 的 Handler 在后续 Looper 消息交付游戏 listener。NDK 查询共用同一 manager；
NDK 异步挂载/卸载所需 guest 工作线程投递留到第二阶段。加密、写入、宿主设备服务不在范围内。
