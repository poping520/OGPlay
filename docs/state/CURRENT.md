# 当前状态

更新：2027-01-02。

本文件是项目当前状态的快照：只写“现在怎样”，不写过程。修改时覆盖对应行，不追加流水；
跨会话在办事项写入任务单，完成后的过程、验证明细及证据留在提交说明中。能力见 [capabilities.toml](../../capabilities.toml)，
契约见各模块 MODULE，任务见 [任务总览](../tasks/README.md)。

当前启动类路径为单个 `bootdex.jar`，依次包含 OGPlay 与原样 API19 ROM DEX。应用与 ROM 共用 DexVM/JNI 对象模型，
ROM ActivityThread、主 Looper 和 ViewRootImpl 驱动启动、生命周期、配置派发/relaunch 与软件绘制。
宿主提供进程内 AMS/WMS/IMMS/通知等服务及 native：资源基于本地 framework-res.apk 和唯一资源表核心，
Java/NDK 共用 AssetManager；软件 Canvas 使用 Skia，EGL/视频 Surface 经 WindowSystem 合成后交付宿主。
Java EGL 生产者与会话 Clock 双向同步。退出、原生 EGL Clock、历史画面及跨平台验收缺口见 [P3-window](KNOWN-ISSUES.md)，
应用核心差异、并发画面和长时音频边界见 [P4-myboy](KNOWN-ISSUES.md)；跨会话问题见 [KNOWN-ISSUES](KNOWN-ISSUES.md)。

宿主库迁移：
- Conscrypt 由宿主 OpenSSL 承载（必需依赖）。
- ICU51 相关 native 全部下沉宿主，guest ICU 代码已删除；macOS 与 Android Release 已验，Windows/Linux 未构建。
  边界见 [宿主 ICU](../../src/runtime/dexvm/intrinsics/icu/MODULE.md)，证据 `.local/icu-host-b/`。
- Java ZIP native 与 API19 libz Virtual SO 改用宿主 zlib 1.2.8，guest libz.so 与 libogplay_jni.so 已删除；
  macOS 与 Android Release 已验，证据 `.local/libz-stage2/`。

Linux x64 第一阶段：release CLI 与 dev 单元测试可构建，HAL、WebView proxy、ANGLE/EGL/SwiftShader、Conscrypt 定向通过
（本机 Vulkan 为 llvmpipe）；物理 GPU、其他回归与 hosted CI 未验。入口见 [BUILD-LINUX](../playbook/BUILD-LINUX.md)，
证据 `.local/linux-phase1-20261205/`；额外反射断言失败见 KNOWN-ISSUES。

## 游戏进度

只列最近两天推进的游戏；更早的游戏记录见 git 历史与提交说明，仍未闭合的问题见 [KNOWN-ISSUES](KNOWN-ISSUES.md)。
“到达点”指最近一次原 APK 实测，只是 reached-fault 证据，不代表 title gate、全关卡或跨平台验收。

| 游戏 | 平台 | 到达点 | 阻塞 / 待办 | 任务 |
| --- | --- | --- | --- | --- |
| Angry Birds 8.0.3 (`com.rovio.angrybirds`) | Android | Release 存档副本，一加 13 联网与离线均进入教学关，渲染线程不再等待身份会话锁（原约 58 秒） | 完整关卡与长时运行未验，证据 `.local/ab35/fix/` | — |
| Green Farm 3 4.2.1 | macOS | Release 临时沙盒启动 `S800x480.GloftGF2F`，呈现 60 帧，退出 0 | 主菜单、交互、声音、长时运行及跨平台未验 | — |
| Green Farm 3 4.2.1 | Android | Release 存档副本，一加 13 进入收割教学场景，约 60 FPS，GPU 直呈，单次 GC 约 20 ms | 联网与断网反复切后台均能恢复；旋转和长时运行未验。证据 `.local/gf2f-phase2/`、`.local/gf2f-resume/` | — |
| Sandstorm 3.1.1 (`com.gameloft.android.GAND.GloftMCHP`) | macOS | Release/threaded 沙盒副本，片头后到达“TOUCH THE SCREEN TO CONTINUE”标题页，呈现 1,637 帧，退出 0 | 主菜单、关卡内贴图与光照、跨平台未验。证据 `.local/gloftmchp-texcoord/` | 无 |
| Machinarium (`air.net.machinarium.Machinarium.GP`) | macOS | Release/threaded 全新沙盒触发 Play 登录后进入标题页，8～14 秒呈现计数从 793 增至 1,941，退出 0 | 关卡和跨平台未验。证据 `.local/machinarium-black/after-fix/` | — |
| Fruit Ninja THD 1.2.0、Backbreaker THD 1.1.0 | Android | Pixel 8 Pro，Tegra 4，独立测试入口加载 Release 原生库，DXT 软解恢复前者菜单、计时模式切水果与得分，后者进入球场，两者退出 0 | 未验完整关卡和长时运行。证据 `.local/dxt/` | — |
| The Escapists 2 1.10 (`com.team17.escapists2`) | macOS | Release/threaded 存档副本，回答 checkLicenseV2 后越过许可等待黑屏，进入标题，点击开始后显示云存档需登录的提示，呈现 2922 帧、退出 0 | 恢复 V2 验签的重签 APK：关闭授权辅助时验签失败停在许可检查并生成开启建议，开启后本地验签命中 1 次、进入标题；原版签名 APK、关卡与长时运行未验。证据 `.local/escapists2-license-v2/`、`.local/escapists2-license-v2-compat/` | — |
| 英雄城堡 1.00.14.4 (`com.foursakenmedia.heroesandcastles`) | Windows | Release/threaded 存档副本，显式 Vulkan 恢复 ASTC 贴图，进入战役首关并触发攻击，呈现 2350 帧，其中 GPU 直呈 2347 帧，退出 0 | 默认自动选择 Vulkan，菜单贴图正常（`.local/winvk/auto-hc.png`），手动 D3D11 仍缺贴图，未验通关及长时运行。证据 `.local/winvk/field.log`、`stage5.png` | — |
| 英雄城堡 1.00.14.4 (`com.foursakenmedia.heroesandcastles`) | macOS | Release/threaded 存档副本，按清单声明公布 ASTC 后主菜单贴图恢复，进入战役选人，呈现 732 帧、退出 0 | 只带 ASTC 贴图，Linux 未测。macOS 关卡与长时运行未验，本地无线联机不支持。证据 `.local/heroes-astc-phase1/` | — |
| Raging Thunder 1.2.2 (`com.polarbit.rthunderlite`) | macOS | Release/threaded 全新沙盒，调色板贴图上传恢复，主菜单文字、标题与背景车辆正常，呈现 3164 帧、退出 0 | 比赛与长时运行未验，Windows/Linux 未测。证据 `.local/rthunderlite-text/fixed/` | — |
| 青璃 1.0.11 (`com.netease.qingli`) | Windows | Release/threaded 离线存档副本已写入 TinyDB，进入欢迎页并触发登录。关闭网络提示后达到 1550 帧上限，退出码 0 | 离线时 MPay 报访问网络出错，关闭后仍在欢迎页。后段约 3 帧/秒，PhysX 报布料模拟超时。在线登录、主菜单和玩法未验。证据 `.local/qingli-owner-20261222/dialog/` | — |
| Red Ball 4 1.0.75 (`com.FDGEntertainment.redball4.gp`) | macOS | Release/threaded 联网全新沙盒，开启 Google Play，未再触发 GMS 定位连接失败引起的 NPE，呈现 900 帧、退出 0 | 画面、关卡与长时运行未验。证据 `.local/gms-location/redball4.log` | — |
| Stick Hero 1.5 (`com.ketchapp.stickhero`) | macOS | Release/threaded，内购可用，未再触发商品详情为空引起的 NPE，呈现 600 帧、退出 0 | 画面、关卡、商店与长时运行未验。证据 `.local/play-sku-details/sku-com.ketchapp.stickhero.log` | — |
| Biofrenzy (`com.zozogame.biofrenz`) | macOS | Release/threaded 原 APK 加载引擎库并停在标题 “TAP SCREEN TO CONTINUE”，约 45 秒后正常退出（`.local/biofrenz-mmap-20261222/`） | 未点击进入，玩法与 Play 许可检查未验 | — |
| Minecraft (`com.mojang.minecraftpe`) | macOS | Release/threaded 存档副本 3 次均未见 `libminecraftpe.so+0x997c24` 调用 strcmp 崩溃，1 次呈现 600 帧、退出 0（`.local/ams-gc-es2/mc*.log`） | 另 2 次命中 [libsupport.so 偶发崩溃](KNOWN-ISSUES.md#title-validation)，玩法未验 | — |
| Looney (`com.zynga.looney`) | macOS | Release/threaded 存档副本，12～50 秒抓帧序号从 63 增至 76，57 秒仍为 76，60 秒超时结束（`.local/ams-gc-es2/summary.log`） | 未满 300 帧，章节地图尚待手动验证 | — |
| NFS Shift (`com.eamobile.nfsshift_row_wf`) | macOS | Release/threaded 存档副本 5 次均呈现 600 帧、退出 0，无卡死（`.local/ams-gc-es2/nfs*.log`） | 比赛与长时运行未验 | — |
| Asphalt 7 (`com.gameloft.android.ANMP.GloftA7HM`) | macOS | Release/threaded 联网存档副本，未再触发 Parcel underflow，呈现 900 帧、退出 0 | 比赛与长时运行未验。证据 `.local/batch1-startup-fix/asphalt7.log` | — |
| ME Infiltrator (`com.ea.games.meinfiltrator_gamepad`) | macOS | Release/threaded 联网存档副本，越过带路径的系统库依赖装载，呈现 600 帧、退出 0 | 关卡与长时运行未验。证据 `.local/batch1-startup-fix/me.log` | — |
| Swing Copters (`com.dotgears.swing`) | macOS | Release/threaded 联网全新沙盒连续 10 次均触发 Play 登录，均呈现 180 帧、退出 0 | 操作与长时运行未验。证据 `.local/batch1-startup-fix/swing-01.log` 至 `swing-10.log` | — |
| Hill Climb Racing (`com.fingersoft.hillclimb`) | macOS | Release/threaded 存档副本进入 COUNTRYSIDE 选关主菜单，点击 MORE → Share 后返回菜单，正常退出 | 系统分享框按 UI 降级忽略。GetJar 初始化数组越界和域名解析失败未阻塞游戏。证据 `.local/hill-intent-fix/` | — |
| Sprinkle Islands (`com.mediocre.sprinkle2`) | macOS | Release/threaded 全新沙盒，点击第 1 关进入热带岛屿，关闭关卡提示后显示消防车和火场，退出 0 | 无 CreateAudioPlayer 失败，未验证通关和听感。证据 `.local/opensles-api19-players/sprinkle/` | — |
| Granny Smith (`com.mediocre.grannysmith`) | macOS | Release/threaded 全新沙盒，从标题进入选关地图，退出 0 | 无 CreateAudioPlayer 失败，未验证关卡和听感。证据 `.local/opensles-api19-players/granny/` | — |
| 泽诺尼亚 5 (`com.gamevil.zenonia5.global`) | macOS | Release/threaded 联网新沙盒，点击标题到 CREATE ID，退出 0 | 未创建账号，未触发可确认的 FD 播放器创建。证据 `.local/opensles-api19-players/zenonia/` | — |
| PAC-MAN 256 (`eu.bandainamcoent.pacman256`) | macOS | Release/threaded 全新沙盒，Google Play 开启，越过 Logo，关闭 Google Play 服务提示后显示 PLAY 主菜单，退出 0 | 仍有服务提示，未验证关卡。证据 `.local/pac256-package-fix/pac256/play.png`、`.local/pac256-package-fix/pac256/run.log` | — |
| PAC-MAN (`com.namcobandaigames.pacmantournaments`) | macOS | Release/threaded 全新沙盒，6 秒和 12 秒均显示中文服务条款弹窗及动态背景 | 未点击接受，未验证后续流程。日志有许可签名校验失败和网络解析错误。证据 `.local/pacman-gles-routing/` | — |
| Sonic 1 (`com.sega.sonic1px`) | macOS | Release/threaded 联网使用存档副本，年龄页确认 20 后返回主菜单，画面持续更新，18000 帧退出 0 | 未验证关卡。证据 `.local/sonic1px-agegate-fix/` | — |
| Sonic 2 1.2.0 (`com.sega.sonic2.runner`) | macOS | Release/threaded 联网使用存档副本，从标题点击进入主菜单，奇异 modelview 告警一次，退出 0 | 禁网停在联网提示，未验证关卡。证据 `.local/sonic2-singular/menu.png`、`.local/sonic2-singular/run.log` | — |
| BB Racing 1.2.25 (`com.vectorunit.purple.googleplay`) | macOS | Release/threaded 使用存档副本，越过封面，截图确认标题菜单有 Play 按钮，呈现 3000 帧、退出 0 | 未验证比赛、长时和跨平台。证据 `.local/egl-batch1/menu.png`、`.local/egl-batch1/run.log` | — |
| Inotia3 1.4.5 | Linux X11 / Wayland | Release/threaded，关闭 Play、联网、不限帧，存档副本到中文条款并可滚动，分别呈现 74 / 82 帧、退出 0 | 开启 Play 时启动等待链未处理，标题和游戏流程未验。证据 `.local/linux-egl-rgb/` | — |
| Wind-up Knight 2 1.8 (`com.robotinvader.knightmare2`) | macOS arm64 | Release/threaded 使用沙盒副本，`libmono.so+0x2cd994` 读取 `0x3079af00` 时投递 SIGSEGV，呈现 1,800 帧、退出 0 | 无新终止首错，交互、声音、长时及跨平台未验。证据 `.local/knightmare2-fix/` | — |
| Flappy Birds Family 1.0.4 (`com.dotgears.flapfire`) | macOS | Release/threaded 使用存档副本，捕获 `DOTENGINE: Atlas=`，越过原第 2 帧 GLThread 字符串长度错误，呈现 600 帧、退出 0 | 无新终止首错；交互、长时和跨平台未验。证据 `.local/flapfire-liblog-fix/` | — |
| The Blockheads 1.7.6 (`com.noodlecake.blockheads`) | macOS / Android 4.4.4 参考 | 同 APK 真机正常；通用 eventfd/eventfd2、OpenSL 非整帧入队及即时预取接通。已有存档副本到 CREATE WORLD，菜单、OFFLINE/ONLINE 点击及 MCP 暂停恢复后共 16 段约 2 秒采样：消费 43,660–44,179 源帧/s，欠载帧与次数增量均为 0；最终 1,262 帧、退出 0，截图非黑且无 guestFault | 无 Enqueue 失败或关闭超时；用户听测按钮音效正常。`Failed waiting for AudioManagerService!` 为原版主线程等待所致，真机同样出现且服务随后连上（`.local/blockheads-audiofocus-20261211/`）。定向回归通过，证据 `.local/blockheads-opensl-prefetch-20261211/run-03/`；原存档未改，完整游戏、跨平台未验 | — |
| Clannad hz01 (`jp.vmotto.novel.clannad_hz01`) | macOS / Windows | ROM Reader/Writer 经宿主 ICU，越过 SJIS 异常及 GetStringChars 空引用崩溃；Windows Release/threaded 开启授权辅助后呈现 600 帧、退出 0，本地授权验签命中 1 次；macOS Release/threaded 关闭辅助时 13 帧退出 0、检测拒绝并生成建议，开启后 600 帧退出 0、建议为空 | 开启后原 `LicenseValidator: Signature verification failed` 消失，未出现新终止首错；GUI 提示、画面交互、完整游戏与其他平台未验。检测证据 `.local/play-license-hint/`，授权证据 `.local/lvl-compat/`，原 SJIS 证据 `.local/clannad-sjis-reader-fix/` | — |
| Radiation Island 1.2.4 | macOS | 进程内只读 FAT OBB 挂载接通，native 从 `/mnt/obb` 读取资源；Release 45.8 秒 7,200 帧、退出 0，用户实测有画面 | 无新终止首错；交互、声音、长时、跨平台未验；NDK 异步挂载、加密 OBB 不支持。证据 `.local/radiationisland-obb-mount/` | — |
| ProjectY 1.0.71.gf | macOS | 进程内 downloads provider 承载 DownloadManager，联网下载地图 zip、收到完成广播并解压入 addon；4,992 帧、退出 0 | 无新终止首错；完整游戏、长时、跨平台未验；游戏 Cursor 未 close 的 GC 警告仍在。证据 `.local/projecty-download-20261210/provider-verification/` | — |
| Azkend 1.2.7 | macOS | Release 开启及关闭 Google Play 均可点击 START 进入主菜单，正常退出 | 关卡、跨平台未验。开启时证据 `.local/azkend2-1217/gms-menu.png`、`.local/azkend2-1217/gms.json` | — |
| Azkend 1.2.6 | macOS | OpenSL ANDROIDFD 编码播放接入，START 到主菜单；7,200 帧、退出 0，用户实机听测声音正常 | 无新终止首错；关卡、长时、跨平台未验。证据 `.local/azkend-opensl-fd-20261209/` | — |
| Oceanhorn 1.0 | macOS | Service 解析、glGetError、NativeActivity 回调分派与 mremap 修复后，60 秒 2,695 帧、退出 0 | 无新终止首错；画面交互、声音、长时、跨平台未验。证据 `.local/oceanhorn-native-callbacks-fix/`、`.local/mremap/` | — |
| Xenowerk 1.6.1 | macOS | libGLESv3→libGLESv2 别名越过启动 fault；clock_getres 接入后主菜单约 60 FPS、退出 0 | 内购 queryProductDetailsAsync 的 unknown Unsafe field offset（游戏已捕获）；游戏内交互、长时、跨平台未验。证据 `.local/mutant-analysis-20261209-clock-getres/` | — |

## 未闭合问题

- [DVM-260](KNOWN-ISSUES.md) 五阶段 macOS 已验收（JNI 双后端 399/399、dalvik 85/91、九场景 6/9）；Windows 未验证。
- 退出顺序：GC 全周期、直接写入 ABA、直接访存卸载 quiescence 未验收；MCP shutdown 稳定性待验。
- 门禁：[WU7-T](KNOWN-ISSUES.md) 后不再全绿，受影响主题 ogplay_tests 31 个失败/崩溃、app 测试 DIAG-4 失败，见 [DVM-369](KNOWN-ISSUES.md)；未跑全量。
- 一致性：dalvik/tests 双后端 86/91、threaded 89/92（[DIAG-7](KNOWN-ISSUES.md)、DVM-259/369）；JNI 双后端 399/399、
  静态覆盖 233/233（[DIAG-8](KNOWN-ISSUES.md)）；Framework 分类见 [DVM-268](KNOWN-ISSUES.md)。
- `--ephemeral-sandbox` 下 Dungeon Hunter 约 106 帧抛 `Invalid path: /sdcard`；持久沙盒不复现。
- 跨平台：近期修复多只在 macOS 实跑；[VFS-07](KNOWN-ISSUES.md) macOS 待验证。

## 支持边界与未验收项

- Profile（[APS-15](KNOWN-ISSUES.md)）：仅接受 v4 identity；API 19、入口、ABI、VFS 与音频走通用路径。
- VFS：语义根删除返回 EBUSY、缺失自动重建（证据 `.local/sandbox-roots-{tests.log,proof.json}`）。多实例需显式
  installation-id；PackageManager 安装清单仅含当前 APK；多 ROM 未验收。
- GUI/Dashboard（[GUI-10](KNOWN-ISSUES.md)）：C++ 外观与共享游戏库，桌面/CLI 各自拥有交互，macOS 已验证；
  Windows Release/原生 GUI 待复验，Linux WebKitGTK 启动器及 Ubuntu amd64 DEB 已接入，见 [Linux 桌面](../tasks/LINUX-DESKTOP.md)。macOS 交付 ad-hoc 签名 OGPlay.app（[GUI-11](KNOWN-ISSUES.md)）。
  同包导入可覆盖或另加副本；数据包默认复制入库（[GUI-12](KNOWN-ISSUES.md)）；退出后提示缺失路径挂载位置
  （[GUI-13](KNOWN-ISSUES.md)）；运行结果记 last-run.json，失败归入“待排查”（[GUI-23](KNOWN-ISSUES.md)）。
  以上 GUI 向导/App 内点击未实测；Windows 单例与托盘已实测（[GUI-21](KNOWN-ISSUES.md)）。
- 图形：ROM 图形、软件 Canvas、效果、NinePatch 与 Camera 已接 Skia；整形与双向重排降级，WebP 编码、Parcel blob 有缺口。
  macOS arm64 已验证，x64 仅交叉链接，Windows/Android 未实跑；context-loss、多窗口/透明 Activity 未验收。
  SurfaceTexture 外部采样在 macOS arm64 Metal 与 SwiftShader 已验，MediaPlayer 与 MediaCodec 已接入；NDK producer 未接入（[APS-14](KNOWN-ISSUES.md)）。
- 音视频（[DVM-189](KNOWN-ISSUES.md)）：视频用裁剪版 ogplay_ffmpeg（[VID-1](KNOWN-ISSUES.md)），macOS arm64 CG 正常，
  ROM MediaExtractor、MediaCodec 与 MediaCodecList 已接入。Comix Zone 片头在 macOS arm64 Metal 上画面正常，可进入 AgeGateScene。
  Windows CG 未验；raw-resource 完整链、手动音频写入、媒体主时钟与影音同步未验收。
- 输入/显示（[INP-8](KNOWN-ISSUES.md)、ADR-0142）：内置直通/Esc + 用户 input.toml；显示宽高、密度、超采样经游戏 > 全局 > 默认解析
  （[WU-PERF-17](KNOWN-ISSUES.md)）。滚轮/触控板捏合合成双指（[INP-9](KNOWN-ISSUES.md)）已手测；FPS 准星
  （[INP-10](KNOWN-ISSUES.md)）待实机验；Windows/Linux 未实跑。
- [FastArm](../../src/fastarm/MODULE.md) P8 已完成 macOS arm64 复审。M1 Pro 上，《Wild Blood》国王村教学、MC3 第一关屋顶的帧率分别达到 Dynarmic 的 84.9% 和 79.0%。
  完整测量记录见提交 `ae6228ec6` 中的 `docs/tasks/FASTARM.md`，验证边界见[已知问题](KNOWN-ISSUES.md#fastarm-performance)。
- [Probe 3D](../../samples/probe/README.md#3d-性能测试) 已重做为接近真实 3D 游戏的负载（`workload=2`，与旧成绩不可比）。M1 Pro 基线：
  Dynarmic 约 105 FPS，FastArm 约 78 FPS。
- iOS（[ios](../../ios/MODULE.md)）：普通签名默认使用 [FastArm](../../src/fastarm/MODULE.md)，iPhone 15 Pro Max（17.3.1）无调试器实测《糖果铺》和《神庙逃亡 2》交互、退出与同进程再启动。
  同机 FastArm Release 运行 MC3，越过 EGL 选配置错误，显示 Gameloft 片头，600 帧后按测试设置退出，退出码 0；菜单与关卡未验（`.local/ios-mc3-fix/mc3.log`）。
  TrollStore/越狱 Dynarmic 移植已验收（2026-12-19），`ios/scripts/package_ipa.sh` 支持普通版和 TrollStore 版，普通版 IPA 重签安装待验；缺口见 [IOS-1](KNOWN-ISSUES.md#ios-host)。iPhone 11、iOS 16.2 经 TrollStore Open with JIT 启动《糖果铺》，
  标题、触摸、声音和切后台恢复已验，TLS、CoreMotion、离屏 WKWebView 自检通过。手机启动器已真机导入并启动 Azkend 和 The Blockheads，
  The Blockheads 平放启动可自动转为横屏，左缘右滑确认退出后返回竖屏启动器，同进程再次启动已验。详情页可见正常结束或中断记录。
- Android（[AND-1](KNOWN-ISSUES.md)）：一加 7 Pro 上 Demo 标题画面与触摸已验，退出、切后台、屏幕方向未验。
  启动器为 WebView 承载的 webui（[AND-LAUNCHER](../tasks/AND-LAUNCHER.md)），导入（含 ZIP/RAR）、设置、启动与退出回报已实测；
  Android 只含触屏布局（手机竖屏，平板横屏分栏待真机验）。游戏压缩包用 7-Zip 动态库，真机待验。
- 性能（基准 `tools/perf_bench.py`，计数见 Dashboard `perf`）：Wild Blood 1.1.5 主菜单 M1 Pro 720p：JNI 快速宿主调用
  101→133.7 FPS，导出解析按长名缓存 130.3→154.8，Dynarmic 直接映射表 149.5→161.1（各为单项对比）；一加 13 1080p Vulkan 读回异步化后 19.6→60.3 FPS；D3D11 仍同步读回。
  MC3 一加 13 限 60 帧：到帧即呈现后，宿主呈现 47.4–52.4→60.1 FPS，覆盖帧约 600 帧中 77–126→1，上屏 47.6→60.0 FPS（`.local/mc3-frame-pacing/after/`）。
  Android Vulkan/macOS Metal 单一全屏不透明 EGL 图层已接 GPU 直接呈现、GPU 提示浮层与按需源帧读回。
  MC3 限 60 帧：一加 13 instructions 降 21.31%、task-clock 降 19.92%（配对 95% CI 下界 20.93%/12.51%）；
  macOS 标题页 20 秒 CPU 时间 6.57→5.00 s（降 23.9%）。按需读回本步与同会话 HEAD 配对 4.85→4.93 s（+1.65%，小于 5% 阈值）；
  macOS 窗口交互已手测；Windows 已接高性能选卡与 D3D11 子 HWND 直接呈现，MC3 确认 RTX 2060；4 对启动 CPU 降 55.9%（95% CI 51.7%–60.1%），46.6→60 fps、内存下降；缺 EGL fence 的 CPU 回退/捕获保留同步，窗口交互待手测，SDK 缓存缺陷未修复（见 [任务](../tasks/GPU-PRESENT.md)）。
  Windows 默认仅对纯 ASTC 声明尝试 Vulkan，其余用 D3D11，GUI 和 CLI 可指定后端。RTX 4060 Ti 上 MC3 标题页限 60 FPS，两对启动的稳定段共直呈 7200 帧、零读回，进程 CPU 相比 Vulkan 读回平均下降 68.2%。已验缩放、全屏和最小化恢复，跨 DPI 未验。证据 `.local/winvk/REPORT.md`。
  Linux X11 与 Wayland 已接入 Vulkan 直接呈现，Xvfb 和 Sway 下验证 llvmpipe、SwiftShader 和 SDL 回切。物理 GPU 未验，多图层与独立呈现线程尚未接入，见 [GPU 呈现](../../src/frontend/game/MODULE.md)。
  APK native 库映像共享，footprint 约 1170→950 MB。`UObject::execLetBool` 读 0x64 为游戏自身竞争
  （[应用差异](KNOWN-ISSUES.md#title-validation)），未修。
- WebView（[契约](../../src/guest/webview/MODULE.md)）：macOS W1–W3 已收口；Windows WebView2/WGC 定向通过；Android 普通持久沙盒
  已接入并经原 APK 验证（证据 `.local/webview-host-android/`），private/临时沙盒回退。Linux 已接入 WebKitGTK 离屏引擎、认证代理与沙盒存储，
  X11 与 Wayland 的像素、交互、Bridge、SSL 和离线定向测试通过。TextToSpeech 未实现。
- NDK Looper 支持 pipe 的 ident 和 callback 轮询；非 pipe fd、完整 mmap/lock 待验收。网络见 [runtime/net](../../src/runtime/net/MODULE.md)：
  默认离线，联网经宿主出口与宿主 TLS。
