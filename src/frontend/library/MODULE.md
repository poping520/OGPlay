# 子模块：frontend/library

游戏库领域，编入 ogplay_library 并由 ogplay_core 的 app C++ 外观导出。拥有 APK 检视、图标提取、Profile 外观、原子导入、全局/实例 schema 与继承、ResolveLaunch。
公开头只含 std 与 app 类型；内核 Profile、Manifest、沙盒及文件锁只在实现内使用。
导入的 APK 必须非空且小于 2 GiB，以适配 guest 有符号 32 位文件偏移。限制只针对 APK 本身，不含外层压缩包和数据包。
检视、图标刷新及安装信息查询借用 HAL 只读文件映射，解析期间由调用方持有映射。

库根 library/.lock：导入、移除、配置写入及运行租约获取持排他锁；读全局/实例设置与运行探测持共享锁。两者有界等待约 2 秒，超时报 busy 并提示重试；List 只非阻塞尝试清理锁，冲突时跳过残留，busy 不得记为条目损坏。配置读取不改写文件，主文件缺失时只读 `.bak`，下次保存重新发布。运行租约在排他库锁内获取实例 run/.running.lock，保持至 RunGame 返回/异常；移除与单实例检查用同一 OS 锁。锁文件不得主动 unlink。
每个实例一个目录 `library/<id>/`：`instance.toml`（导入事实）、`settings.toml`、`input.toml`；`app/`（base.apk、icon.png、apk.sha256 哈希缓存）；
`storage/`（SandboxStore：identity.toml、data/、sdcard/，含复制入库的数据包）；`run/`（last-run.*、.running.lock）；`play/`（游玩记录，见下）。
路径只经 `LibraryApkPath`/`LibraryIconPath`/`LibraryStoragePath`/`LibraryRunPath`/`LibraryPlayPath` 取得。只剩 `storage/`（及 `play/`）、没有
instance.toml 的目录是已删除条目留下的存储，不列出、不可删除，由同包下次导入沿用（ReusableInstallationId 取最小编号，
ADR-0145）；新 id 取库内同包目录的最小空缺编号（首份裸名，后续 `-2`、`-3`）。导入在 `library/.<pkg>.N.importing`
内建 app、存储（SandboxStore::Create）并放入数据包，最后整体改名发布；沿用存储时只移入 app、设置与数据包，instance.toml 最后写入。
删除条目默认只留 `storage/`（存档与复制的数据包）与 `play/`，重新导入后接着累计，`delete_saves` 时整目录删除；引用的外部目录从不删除。
`Replace` 按 installation id 覆盖同包名实例，不校验版本或签名；持排他库锁与实例运行锁，运行中拒绝。
替换 app/ 与 instance.toml（新 APK 无图标则不再有图标），保留存储与其他实例；不带数据包时原样保留设置及数据包位置，
带数据包时 copy/move 合并进存储（同名覆盖、其余保留）并记录新位置，link 写入设置，其他游戏设置保留。
app、instance.toml 与设置先暂存，交换出错则回滚，数据包在交换成功后合并；回滚失败时旧文件保留于条目
`.replace-backup/` 并明确报错，后续覆盖拒绝，需人工恢复。进程在发布中异常退出的自动恢复尚未实现。
`ClearSaves` 在排他库锁内持实例运行锁执行 SandboxStore::Clear（Android“清除数据”），保留复制的数据包、
identity、app、设置与日志；运行中或损坏条目拒绝。settings 校验、未知键和预留字段规则为两个 EXE 的唯一来源：读取 config/settings/instance 文件时跳过未知键，写入与修改请求仍拒绝未知键；ResolveLaunch 产出值，参数格式仅由 FormatGameRunArgs 维护。
SettingDefinition 的 label/pending 为英文（CLI、日志），界面文案只在 Web UI 目录：字段另带 `unit`、`reserved`（预留原因代码）与
`global_only`（只作用于启动器）。分组只在全局定义中写一次：全局表按分组与页面顺序排列，`GameSettingDefinitions`
由全局表中非 `global_only` 的字段原样派生（同组、同标签、同顺序），再按锚点插入仅属单个游戏、无全局值的字段
（数据包目录、挂载位置、临时沙盒、MCP 手动步进）；`general`/`diagnostics` 组全部为 `global_only`。用户可见的库错误（压缩包、数据目录、写入空间）
除英文 what() 外携带 `UiMessage`。
验证：ogplay_app_tests 的库、锁与参数主题；真实 APK 有界复跑。
机型推荐：导入分析与 `ReadApkTargets` 给出 `device_presets`（`session::SuitableDevicePresets`），`RecommendedDevicePreset`
在当前机型已适合时返回空。`LibraryImport::device_preset` 随导入原子写入该游戏的 settings.toml；`Replace` 时实例已单独设过的机型保持不变。

Profile 摘要只含 id，不提供显示名或 required external。显示名称来自
APK；数据目录由实例设置/导入选项提供，目录有效性独立于 Profile。
名称和图标通过 Loader 的唯一资源表核心读取；图标仍按像素面积及密度选择可解码 PNG。
APK label 为资源时，默认配置值为 `display_name`，每个带语言的资源变体都存入 instance.toml
`localized_names.<tag>`，包括与默认值相同者（删去会改变回退结果）；存的是 APK 事实，选名规则只在代码中。
tag 是 BCP 47 子集 `语言[-文字][-地区]`（2–3 位小写语言、首字母大写的 4 位文字、2 位大写字母或 3 位数字地区，
`IsLibraryLocaleTag`）：`values-zh-rTW`→`zh-TW`，`b+zh+Hant+HK`→`zh-Hant-HK`，压缩的三字母语言与数字地区展开
（`fil`、`es-419`），旧代码 in/iw/ji 记为 id/he/yi，其余语言代码原样；带 localeVariant 的变体无法表示，跳过。
`LocalizedDisplayName` 按启动器语言依次取完全匹配、仅语言、同语言其他地区、
默认值；运行窗口标题和 GUI（webui `gameName` 同规则）都按此显示。

数据文件格式（自 0.5.0 固定）：本模块的 config/settings/instance.toml 都是合法 TOML 1.0 的单行 `键 = 值` 子集，
`ParseFlatToml` 拒绝既是值又是点号前缀的键（storage/identity.toml 归 VFS，规则见其 MODULE）。
新增可选键不升 schema：读取跳过未知键；
instance.toml 原地重写（移动数据包）时原样保留未知键（`unknown_values`），导入与替换按新 APK 重写。
只有旧版本无法正确读写的改动才升 schema，发布后升 schema 必须附带迁移。
Windows 的 angle_backend 和 gpu_adapter（稳定 PnP 实例标识）全局默认 automatic，实例缺省继承，显式 automatic 清除本次启动的手动选择。
ResolveLaunch 只在 Windows 将 d3d11/vulkan 写入启动选项。读取旧预留值 hardware-only/software-only 时忽略该项。
解释器设置用 `default` 选择通用默认值，`switch/threaded` 为用户显式覆盖。
应用语言复用 locale 设置：全局默认 ui（跟随本次启动的界面语言），也可选择界面语言的任一标签；
实例值 > 全局值 > 默认，经 ResolveLaunch/FormatGameRunArgs 传递 --app-language。恢复全局删除实例覆盖；
实例显式 ui 即使全局指定另一种语言也跟随界面。旧预留 locale 的空字符串读作无覆盖，新的非法选项明确拒绝。

内置 Demo（`demo_games.h`）：随包数据 `demos/` 下的 *.apk 只放 OGPlay 自己的原创示例游戏；包名与其一致的
条目即该 Demo，不论是自动放入还是手动导入。`SeedBundledDemos` 仅在全局 `show_demo_games`（常规，默认开）
为开时，把库中尚无同包名条目的 Demo 按普通导入（无数据包、/sdcard，沿用残留存档 id）放入库，关时不动游戏库。

画面尺寸（screen_settings）：screen_resolution（分辨率）取 auto、native、480p/540p/720p/1080p/1440p/2160p（短边）或 custom，默认 auto：
auto 和 native（本机）以 720p 加 GameRunOptions.surface_resolution 交给游戏进程，由它按显示器定尺寸（见 game 契约）；
screen_aspect（画面比例）取 screen（跟随屏幕）/4:3/16:10/16:9/18:9/19.5:9/20:9，默认 Android 为 screen、其他平台为 16:9；
预设按横屏给出，长边由 SurfaceLongSide 取偶数（≤4096），以 GameRunOptions.surface_adaptation=limit（screen 为 follow）交给游戏进程按
显示器限制或跟随。custom 才使用 screen_width/screen_height（默认 1280/720，范围 1..4096），且不做任何适配。
旧配置只有宽高时读取即迁移：游戏级宽高、全局非 1280×720 的宽高记为 custom；全局 1280×720（旧默认，保存设置时总被写入）删去，改用预设。
screen_density（屏幕密度）取 auto/custom，默认 auto（GameRunOptions.density_auto，由游戏进程按最终尺寸取标准档）；
custom 才使用 density_dpi（默认 320，范围 72..1280）。没有 screen_density 的旧配置读取即迁移：过去每次保存都写入旧默认，
所以全局 720p 和 320 dpi 改为 auto；全局其他密度和游戏级密度记为 custom，游戏级分辨率不变。supersample 范围 1..4；max_fps（帧率上限）取 30/60/90/120/144/unlimited，默认 60，
转为 GameRunOptions.max_fps（unlimited 为 0）；fps_overlay（默认关）开启时按 fps_overlay_position（右上默认，左上、左下、右下）
转为 GameRunOptions.fps_overlay，GUI 只在开启时显示位置行。均经 EffectiveGameSetting 解析游戏 > 全局 > 默认，GUI 编辑同一 schema；不读取 Profile。
类型模板及 input_template 设置已删除，未知旧设置明确失败。

数据包：复制（copy/move）的数据包放进 `storage/sdcard` 的挂载位置，位置作为导入事实记在 instance.toml
`data_dir`，LoadEntries 解析为存储内路径并标记 owned；它本身就是实例 /sdcard 的一部分，ResolveLaunch 不再挂载。
设置页或挂载提示修改 owned 数据包的 external_guest_dir 时，PatchGameSettings 在运行锁外（运行中拒绝）
经 run/data-move 把文件搬到新位置并改写 data_dir，设置里不存该键。引用（link）的 external_dir 与
external_guest_dir 只存于 settings.toml（/sdcard 不写），ResolveLaunch 仅为它传 --external-dir/--external-guest-dir；
设置另一目录即以引用覆盖，复制的数据包仍留在存储。external_guest_dir 只接受 /sdcard 或其子目录，拒绝越界、
点段、反斜线与控制字符。不依赖 Profile。目录存在性只校验本次修改的值，已引用目录暂时缺失不阻止其他修改。

数据包挂载提示（ADR-0146）：ResolveLaunch 在非 preflight 时传 `run/last-run-missing.json`。
只推断失败运行（end 为 startup_failed/fault/crashed/no_frame）；closed/exited 表示游戏已跑起来，
其缺失视为可选探测，恒为 none。InferDataMount 只比对报告缺失路径与数据目录实际文件（ASCII 折叠）：
`X/r` 中 r 存在则 X 为候选，按解释的不同缺失数、再按 r 深度排序；忽略单条且 r 只有一级的巧合
（r 为 Android 扩展文件 `main|patch.<版本>.<包名>.obb` 时除外）、当前挂载点，以及解释数不超过游戏已从
当前挂载读到的数据包文件数（found 中属于数据包者）的候选。无数据目录时，缺失含扩展文件即为
needs_data（示例与最深共同目录只取扩展文件），否则缺失 ≥3 条才是。SuggestDataMount 只读 schema 2 报告，
`data_mount_hint` 关闭、报告缺失/损坏/旧 schema 或与当前挂载不符时为 none；用户新选目录单独评估。
CLI `library data-hint` 同源。

诊断报告（`app/diagnostic_report.h`）：GUI、CLI 共用 `BuildDiagnosticReport`，生成供 GitHub issue 粘贴的 Markdown，字段名固定英文，
总长不超过 `kDiagnosticReportMaximumBytes`。内容为构建、宿主、游戏与 APK 哈希、非默认设置、最近运行及日志摘录（开头、首个故障前后、末尾，
空间不足时故障优先）；单项读取失败写明 unavailable，不影响其余。用户目录一律写成 `~`，不含账号、计算机名或令牌；只返回文本，不上传。
APK SHA-256 在导入/覆盖时算好存入 `app/apk.sha256`（与 app/ 一同替换），旧条目首次生成报告时补算。
日志保留：运行写文件前由启动方调用 `RotateRunLogs`，`last-run.log/.json` 依次改名为 `last-run.1.*` 等，按全局 `log_retention`（默认 3，含本次）
删除多余；preflight 不轮换。轮换失败只告警，不阻止启动。

运行结果：ResolveLaunch 在非 preflight 时同时传 `run/last-run.json`（`--run-report`）。报告由游戏进程写，
格式、失败判定与列表 JSON（`LastRunJson`）只在 `app/run_report.h` 定义：未完成且无运行锁为 interrupted；
startup_failed/fault/crashed/no_frame、interrupted 或带 exit_error 为失败。schema 1 的 `suggestions` 为通用建议字符串列表，
缺字段视为空；`version` 为运行该游戏的 OGPlay 版本，旧报告没有；读取器忽略未知字段，新增此字段不升级 schema，旧构建仍可读取。LastRunJson 向 GUI/CLI 输出同一列表。
读不出的报告视为无运行信息，不改变条目状态。

游玩记录（`app/play_history.h`）：ResolveLaunch 在非 preflight 时传 `--play-history`，只有持运行锁的游戏进程写，读取方从不写。
- `play/sessions.jsonl` 每次运行追加一行，是唯一不能重建的文件，**行格式冻结**：
  `{"start":1798599089,"tz":480,"end":1798600919,"secs":1800,"exit":"closed","ver":"0.7.0"}`。
  `start` 为首帧时间（UTC Unix 秒，兼作记录标识），`secs` 为单调时钟累计的游玩秒数（不等于 end − start），两者必需；
  可选 `tz`（开始时东偏分钟数）、`end`（关闭或最后存盘时间）、`exit`（closed/exited/fault/crashed/interrupted）、`ver`（OGPlay 版本）。
  已写入的行不改写、不迁移；只能新增可选字段，已有字段的含义与单位不变；读取忽略未知字段，跳过坏行与缺必需字段的行。
  固定样本在 play_history_tests，不得修改。次数、累计、按日汇总等可算出的值不写入。
- `play/current.json` 为进行中的一次，内容即进程此刻消失时应追加的那一行（exit 为 interrupted）；结束时追加进记录后删除，
  遗留的由下次运行首帧时追加。读取时计入总数，与记录末行 `start` 相同则只算一次。
- `play/summary.json` 是记录前 `log_bytes` 字节的累计缓存，格式可改、可随时删除；缺失、不符时重算，落后时只补读新增部分。
  列表只经 `LoadPlayTotals` 读取，不随历史变长而变慢。
- `PlayHistoryJson` 供统计页读完整记录：最长一次、按日汇总 `[日, 秒, 次]` 与最近 1000 次运行。日按每次运行开始时的时区归属
  （记录无 `tz` 时用本机当前时区），跨午夜的运行算开始那天；一个或多个游戏同一格式。
覆盖安装与清除存档不影响游玩记录，`delete_saves` 时随目录删除。

导入前 GuessDataMount 只看宿主路径：最内层 `Android/data|obb|media`、`sdcard`、`emulated/0`
之下的部分映射到 /sdcard 下，目录名等于包名时映射 Android/data（含 .obb 为 Android/obb），其余为
`/sdcard/<目录名>`（Gameloft 早期游戏为 `/sdcard/gameloft/games/<目录名>`）；顶层含 Android/ 或 gameloft/
的 sdcard 副本保持 /sdcard。以 `/sdcard` 开头的路径是设备自身存储（Android 选中的 SAF 目录按卷内路径传入）：其根不算标记，
只认其下的 `Android/…` 与 `gameloft/games`；SAF 目录读不到宿主文件系统，顶层内容改由文件列表判断。

数据包导入模式（ADR-0144）：copy（默认）把所选目录复制进实例存储（见上），不写设置；link 把宿主
绝对路径写入 settings.toml 的 external_dir。复制在库锁外进行：库根 `import-staging/data-N`
由同名 `.lock` 标记存活，导入开始时清理无持有者的残留；逐文件先 hal::TryCloneFile，
不支持时检查剩余空间后流式复制。只接受普通文件和目录，与库根互相包含、符号链接/特殊文件
明确失败。ImportProgress 报告字节并在发布前接受取消（`import_cancelled`）。游戏设置
external_dir 与库内路径不同时即按 link 解析。move 把调用方已解到库卷上的目录（`ImportWorkDirectory`，
库根 `import-staging/work-N`，同样持锁并清理残留）直接改名移入存储，不再复制。

游戏压缩包（`ogplay/app/archive_import.h`）：`DetectImportSource` 只看内容。含根 AndroidManifest.xml
的 ZIP 是 APK，仍由 Loader 读取。其他 ZIP（含 ZIP64）、RAR4/RAR5 和 7z 由
[7-Zip](../../archive7z/MODULE.md) 动态库读取，经 `hal::HostReadFile` 按偏移读入，可直接读 Android SAF
选取的文件描述符。归档内有效 Unicode 名优先，其次使用标为 UTF-8 的名字，其余经 `DecodeArchiveName` 按
UTF-8 有效性和 GBK 码表解码，`\` 视为分隔符。加密、分卷、越界路径（`..`、盘符、控制字符）
与不支持的压缩方法明确失败。解码按索引批量流式写入导入工作目录，支持字节进度与取消；失败时清理工作目录。
存储布局规则只有一份（`data_layout.h`），GuessDataMount 与 PlanArchive 共用：`Android/data|obb|media`、末尾的
`Android`、`sdcard`、`emulated/0`、`gameloft/games`（客体统一小写）之后的部分映射到 /sdcard 对应位置；以包名命名的目录直接含 .obb 文件时挂到
Android/obb/<名>，否则 Android/data/<名>。两者只在取哪个标记、哪些名字算包名上不同：选定目录的宿主路径取最内层标记、
只认所选 APK 的包名；压缩包成员取最外层标记（遇到包名目录即停）、包名形的名字都算。
`PlanDataDirectory` 规划所选数据目录（GUI 导入）：文件按目录在 /sdcard 下的位置（GuessDataMount）放置，Android/<类>
规范拼写；只有 APK 包名（或唯一的其他包名）在 Android/(data|obb|media) 下的目录是数据，挂载点按 `ArchiveMount`
（data 与 obb 并存即 /sdcard/Android）；其余内容（APK 与顶层说明除外）按不含数据的最浅路径分组为 extras。没有包名目录或
有多个其他包名时整目录为数据（与普通复制相同）。`OpenDataDirectory` 把宿主目录作为 ImportSource，按文件克隆或复制，
拒绝与库根互相包含、符号链接与特殊文件。
`PlanArchive` 只看路径：APK 候选按层级浅、文件名不含独立的 mod 优先；根部扩展文件归 Android/obb/<包>；
`Android/` 下其他文件忽略；单层包装目录只在其下识别出数据或 APK 时被看穿，否则作为内容保留；说明/图片/清单等
根部杂项忽略，其余顶层内容为 extras（默认不导入，选中后放在 /sdcard/<路径>，`directory` 区分文件与目录）。
Gameloft 早期游戏（包名含 gameloft，不区分大小写）在没有其他可识别数据时，从顶部逐层的唯一目录（含包装层）中取
与包名某段同名的最内层（GameID 不一定以 Gloft 开头），没有同名时只有一层才取它，作为
`/sdcard/gameloft/games/<GameID>` 的数据；多层且都不同名时不猜。所选目录挂在 `/sdcard/gameloft/games/<名>`
时同理，下层没有同名目录则所选目录本身即游戏目录。`ArchiveMount` 取所选内容最近的公共目录，
深于 Android/<类>/<包> 或 gameloft/games 时截到该层，选了 extras 即 /sdcard。引用（link）模式只在宿主祖先目录
名与挂载点对应时向上引用，否则把所选目录引用在它自己的位置。CLI `library inspect|import <压缩包> [--apk <成员>]
[--include <extra>]…` 同源。

游戏数据（`ogplay/app/game_data.h`）：即 `/data/data/<包名>` 整个目录，不判断哪些文件是存档，不含游戏写在 `/sdcard` 的文件。
导入来源为宿主目录、ZIP/RAR/7z 或 `.tar.gz`（只为钛备份；`archive_tar.cpp` 支持 ustar/GNU 长名/pax，校验 CRC；加密备份与其他格式明确拒绝）。
链接与特殊文件跳过并计数，空目录保留。根目录只认：`data/data/<包>`、`data/user/<n>/<包>` 之下；以包名命名或（穿过一层包装的）来源顶层，
且含 `shared_prefs`/`databases`/`app_*`。只有 `files` 的目录不自动采用（与 Android/data 数据包无法区分），由用户逐级指定。
多个钛备份按文件名取最新；来自其他包名时须显式允许。来源内的备份不计入该压缩包或目录的数据包与 extras（`ExcludeGameData`）。
导入为整体替换：先解到 `import-staging`（同 SandboxStore 的名称、大小写冲突与配额规则），再换入。原数据连同 identity 留一份在条目
`data-backup/` 供撤销，至下次导入或 `ClearSaves` 为止；换入过程用 `data-backup.pending/`，中断时由下次 RunningLease、清空、移除或导入先恢复。
导出为 ZIP：`data/data/<包>/…`（宿主转义名，不含顶层 cache/code_cache/lib）与 `ogplay-data.toml`（schema 1：包名、版本号、
导出时间、ANDROID_ID、serialno）；无 ZIP64，超过 4 GiB 或 65535 项拒绝。导入 OGPlay 导出时默认同时恢复设备标识，可保留现有标识。
全部操作持实例运行锁，运行中拒绝。CLI `library export-data|import-data|undo-import-data` 与 `import --with-game-data` 同源。

图标：入库与导入分析按 API19 设备配置将 application icon 引用链解析到最终 drawable，再从 `sdkVersion` ≤ 19 的全部密度变体中选面积最大且可解码的 PNG（跳过 XML、.9.png），
存方形 RGBA PNG，不放大、超过 kLauncherIconMaxSize（256）才缩小。`RefreshIcons`/CLI `library refresh-icons`
在库锁内按当前规则从各条目 APK 副本重提 app/icon.png，原子替换，读不出的条目保留原图标。
运行中游戏图标：`ComposeRunningIcon` 把条目图标与随包 OGPlay 卡带合成为方形 RGBA，`badge`（默认，圆形角标）或
`cradle`（卡带插槽）；游戏图标不加底，裁透明边/软投影后放大至多 20% 直到 macOS 圆角内无透明像素。全局 `running_icon`
选择样式；ResolveLaunch 仅在条目有 app/icon.png 时传 window_icon 与样式。
Windows 合成使用更紧凑的留白（底板占边长约 91%、卡槽宽度占 98%），与裁透明边后的应用 ICO 保持接近的视觉尺寸，角标保持在画布内；macOS 沿用原有 Dock 网格。设置预览与运行图标使用相同的平台参数。

游戏级 screen_resolution=custom 保存为 surface_size_explicit；预设与全局尺寸保留继承来源，
交由 frontend/game 在建窗前按入口 Manifest 方向调整。GUI 子进程格式化参数也保留此来源。
