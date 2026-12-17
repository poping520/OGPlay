# Android guest 系统库数据目录

发行版按 API 目录存放来自 AOSP 源码构建的系统库。当前已纳入 Android 4.4.4/API 19
的 `aosp_arm-user` 四个 Bionic 库、AOSP OpenSSL 构建的 `libcrypto.so`/`libssl.so`。ICU 数据 `icu/icudt51l.dat` 与许可证 NOTICE 仍随包，供宿主 ICU 经 guest VFS 读取；
`run-apk` 根据所选 Profile 自动读取 `19/lib/`，不接受
外部系统库目录。

`19/manifest.json` 是发行 payload 的机器可读事实源，保存构建、逐库 ELF/哈希、依赖和
NOTICE 映射，以及启动类路径归档的哈希和各 DEX 的来源与哈希；`19/source-manifest.xml` 固定
参与构建的源码 revision。Bionic-only 构建没有生成 build fingerprint，因此清单以 `null`
明确表示未知，不以推测值代替。

`19/framework/bootdex.jar` 是 API 19 启动类路径。首个 DEX 包含 OGPlay 的 guest Java 和进程内服务实现，
后续 DEX 保留 AOSP 原版字节，归档也保留 ROM JAR 的非 DEX 资源。资源 native 读取本地
`framework-res.apk` 与应用 APK，共用唯一资源核心。生成命令为
`python3 tools/bootdex/build_bootdex.py build`，运行时按顺序加载归档中的 DEX。该目录不入库。
构建要求见 [工具说明](../../tools/README.md)。

`19/priv-app/PrebuiltGmsCore.apk` 是 OGPlay 自制的纯资源包，随仓库交付。更新 PlusOneButton
资源时，设置 `ANDROID_HOME` 并使用 Android Build Tools 36.0.0，先准备上述 framework-res.apk，
再运行 `python3 tools/build_gms_resources.py` 同步归档和清单。该包不含 DEX 或原生库。

提交或发布前运行：

```text
python tools/validate_android_payload.py --root data/android/19
```

校验器要求精确的四个 pinned Bionic 库与 `libcrypto.so`/`libssl.so` 的闭集，复核体积、SHA-256、ELF32/little-endian/ARM/DYN 身份、
并逐库解析 SONAME/DT_NEEDED，复核目标 AOSP tag、构建目标、源码仓库 clean/tag 状态和 NOTICE；同时复核
`bootdex.jar` 归档布局、DEX 顺序及 ROM 来源和 DEX 的固定哈希。

通常设备提取物只作为开发期 ABI oracle。`libcrypto.so` 已替换为 AOSP
`platform/external/openssl` 在 `android-4.4.4_r2.0.1` 的
`dd1da36b0baa39942f0aef42c4712ef0ad628a83` 源码构建产物；其 hash、许可证（`libcrypto.so` 与
`libssl.so` 共用 OpenSSL NOTICE）、
来源和 pinned manifest 的 `libraries` 条目共同记录。构建器只消费
显式准备的 `data/android/19/lib/libcrypto.so`/`libssl.so`，不从 `.local` 或设备提取目录自动复制。

Java ZIP、ICU 与密码 native 均由宿主实现；guest 自有 JNI 库和 guest `libz.so` 已删除，API19 游戏 native 的 libz ABI 由宿主 Virtual SO 提供。

本地 oracle 使用 `tools/import_bionic_oracles.ps1 -SourceRoot <目录>` 导入到被 Git 忽略的
`.local/bionic-oracle/`。工具只保存 API、相对路径、ELF 类型、体积和 SHA-256，不记录
提取设备、外部绝对路径或凭据；`-ValidateOnly` 可复核导入结果。
