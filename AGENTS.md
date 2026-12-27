# OGPlay 开发约定

## 开始工作前

1. 使用 UTF-8 读取代码和文本。
2. 先读 `docs/state/CURRENT.md`、`docs/state/KNOWN-ISSUES.md` 和相关 `MODULE.md`；
   有在办任务单时读它，只在涉及跨模块接口时读相邻契约。设计文档面向人类读者，
   只在需要了解子系统背景时读。同一会话已读且未变化的内容不重复读取。
3. 用 `python3 tools/capabilities.py show|find|list` 查询 `capabilities.toml` 确认能力现状，
   不凭猜测补实现。
4. 适配新游戏、跑测试或排查症状前，先读 `docs/playbook/` 下对应的操作手册
   （总览 `docs/playbook/README.md`），按既有流程做，不要另起一套。
5. 只读参考源码：AOSP API 19 在 `.aosp/api19/`（android-4.4.4_r2.0.1），Linux 3.4 内核在
   `.aosp/linux-3.4/`（Nexus 5 hammerhead KitKat MR2，syscall 语义以它为准）；目录与上游仓库路径
   一致，常用位置见各自 README。

## 范围边界

OGPlay 是安卓老游戏兼容层，不是 Android 模拟器：只实现游戏进程（含其中运行的 ROM framework
代码）会直接调用的能力，进程外的系统组件不实现。

- 允许的进程内替身：本地 Binder 对象与 AIDL 服务（ServiceManager 返回本进程对象，不经 Parcel）、
  虚拟进程（`src/runtime/process`，exec 只运行注册的宿主内置命令）、socket 栈与宿主网络出口
  （`src/runtime/net`）、宿主引擎承载的 guest WebView（`src/guest/webview`）、Google Play/GMS 模拟
  （`src/runtime/integration/dexvm_android` 的“Google Play 环境”）、本地 downloads provider
  （DownloadManager 后端，宿主下载经 `src/runtime/net` 联网策略）。各自边界以对应 `MODULE.md` 为准。
- 禁止：Binder 驱动、跨进程通信、system_server 进程、Zygote、完整 ART/Dalvik、现代支付/社交/反作弊能力。
- 范围有争议时先与用户确认；用户已明确同意的决定不补写 ADR，直接写进本文件或相关 `MODULE.md`。

## 架构规则

- 受支持宿主为 macOS、Windows、Android、Linux x64（Linux 基线与阶段见
  `docs/playbook/BUILD-LINUX.md`）和 iOS（普通签名 FastArm、TrollStore/越狱 Dynarmic，范围见 `ios/MODULE.md`，暂不发布版本）。第三方 SDK 是必需依赖，缺失即在配置期失败；不引入可用性宏、
  降级桩或“不可用时失败”分支。
- ROM 类整类原样运行，宿主只实现 native 和服务接口；不替换 ROM 类。现存的整类替换和非 native
  覆盖按阶段移除，新代码不得再引入。唯一例外是对 ROM 非 native 方法的宿主加速，须同时满足：
  有性能数据证明是热点；只做纯计算，不回调 guest，不涉及锁和生命周期；状态只存于 ROM 字段，
  宿主不留副本；遇到异常或无法判定时执行原版方法；可单独关闭并与原版结果对照，switch 后端始终执行原版。
- guest 层做薄，能力下沉宿主（guest 代码经解释或翻译执行，越厚越慢）：OGPlay 自有实现默认写在宿主，
  ROM Java 与原版 native/服务之间的接缝由宿主 C++ 直接实现，算法交给宿主库，不为宿主 native 再包一层 guest Java。只有接缝本身必须是 guest 对象时（如 Provider/SPI 注册、
  ROM 无 native 接缝的 Java 适配）才写 `src/guest` 薄胶水，并在 MODULE 写明不能下沉的原因。
  现存可下沉的 guest 实现按能力族迁到宿主：行为以 API 19 原版 native 源码为准，复用迁移前的定向测试
  证明等价，完成后删除旧代码，不长期双轨。ROM 类、真实 Bionic 及游戏会加载的 guest 系统库照常原样运行。
- 依赖方向只能由上层指向下层；回调必须通过显式接口。
- 每个生产代码目录必须有 `MODULE.md`；契约与代码冲突时以契约为准。
- guest 指针必须使用强类型包装。
- 优先保证游戏能运行：未实现的 UI 展示类属性和无返回值的 UI 设置忽略并 `RecordUiDegraded`，不抛异常；
  游戏逻辑依赖的返回值，以及文件、内存、GL、线程、音频等底层能力继续记账并明确失败；Android 本身
  会抛的异常照常抛出。密码掩码等忽略后有实际危害的属性不降级，不用 null 冒充应返回的对象。
- 进程内本地系统服务按统一的模拟设备状态回答，不接入宿主真实服务，规则见
  `src/runtime/integration/dexvm_android/MODULE.md` 的“模拟设备状态”。
- 所有时间源必须通过统一 Clock；线程模型为一个 guest 线程对应一个宿主线程。guest WebView 是宿主服务、
  网络出口、Clock 与“不监听宿主端口”规则的唯一窄例外，边界见 `src/guest/webview/MODULE.md`。
- 图形使用 ANGLE，窗口与输入使用 SDL3；禁止重新引入手写 GLES 到桌面 GL 转译。
- 禁止在 `src/` 裸用 `printf`、`std::cout`、`std::cerr`；使用结构化日志。

## 按改动选择最小工作流

目标是以最少必要工作交付可验证结果，不以文件数、测试数或文档量证明完成。Agent 自行按实际风险分级，
无需为常规分级向用户确认；出现新依赖或架构变化时再升级。本节约束操作手册中的收尾要求，
不把手册列出的文档当作每次必改清单。

| 类型 | 默认工作范围 |
| --- | --- |
| 配方/数据扩充 | 固定来源原版类或既有数据加入现有机制：修改配方及必要生成产物，复用现有校验；不默认新增 C++ 测试、任务单或修改 MODULE |
| 局部行为修复 | 最小实现及直接相关回归；已有测试能证明修复时复用，不为每个方法另建任务 |
| 新能力/架构变化 | 明确支持范围，需要跨会话推进时建立任务单；按真实契约变化更新 MODULE，仅范围、跨模块架构、外部依赖、准入政策类决定写 ADR（用户已明确同意的不再补写） |
| 纯文档 | 仅 UTF-8、链接及差异静态检查，不构建、不运行代码测试 |

- 小改动直接执行，不先写长计划。不得顺带重构、整理历史或修复下一独立问题；用户要求连续推进
  或下一问题是本次验收的必要依赖时除外。
- 任务单只用于需要跨会话推进的工作，按通用能力组织，写明目标、依赖和验收边界。完成后删除任务单，
  结论按事实归属写进 `MODULE.md`、ADR、`KNOWN-ISSUES.md` 或 `CURRENT.md`，过程留在提交说明中。
- 测试按能力主题归属，新增回归先找对应主题文件；文件名直接定位能力，不用数字分片或 misc。
  以 500～1,500 行为参考，超过 2,000 行审视拆分，完整用例不为凑行数拆开；共享夹具限于对应测试族，
  不把大文件搬进公共头。

## 验证与停止条件

- 每个行为变更需要机器可判定的验证证据，不等于每次必须新增测试代码。优先复用现有定向测试、
  制品检查或有明确失败判据的复现；新增逻辑或现有检查覆盖不到的风险才补测试，未修改的原版算法
  不自动要求新增完整语义测试。
- 只构建受影响目标，Windows 使用 `windows-msvc`；仅配方/运行时数据变化且现有二进制可直接加载时
  不重编译 C++。无用户明确要求禁止全量测试；不运行与改动无关的门禁。
- 运行 APK、Probe 和一致性 runner 用 release 构建，单元测试在 `build/dev` 定向构建，debug 只用于排查。
  解释器默认只验证 threaded 后端，Probe 按改动用 `--filter`；switch/双后端、完整未过滤运行和基线更新
  仅在用户要求时执行（细节见 `docs/playbook/DEV-REFERENCE.md`、`PROBE.md`）。
- 格式化放在最终验证之前：对改动行执行 `git clang-format`，不对整个文件 `clang-format -i`；
  随后构建并跑一轮定向验证，不为格式化重复整轮测试。
- 修复运行首错时，复现相同触发路径一次，记录原错消失及下一首错；这是 reached-fault 证据，
  不等于游戏兼容验收（正式验收见 `docs/playbook/NEW-TITLE.md`）。
- 相关检查通过且无新疑点后停止，不重复 build/check 或扩大测试矩阵。无法验证时明确缺口，
  不用无关测试替代。

## 文档按事实归属更新

- `MODULE.md` 只记录职责、接口、不变量及支持边界，这些变化才修改；不把类名、类数、测试计数或
  修复历史抄入多个 MODULE。模块细节写进对应 MODULE，不写进本文件。
- 设计文档描述当前实现；子系统结构或关键流程变化时同次更新，与契约或代码冲突时以契约和代码为准。
- 不新增 roadmap 类规划文档；方案讨论写在任务单里，形成的决定按规则写进 ADR、`MODULE.md` 及设计文档。
- 类集合以配方为准，制品哈希/大小/类数以生成 manifest 为准，文档不重复维护这些数值。
- `capabilities.toml` 仅在能力范围、状态或验证入口变化时更新，优先维护现有条目（配方加几个原版类
  不默认新建能力项，能力退役时删除条目），未验证能力不能标为完成；note 只写当前范围与缺口（不超过 300 字），格式见账本文件头。改动后运行 `tools/capabilities.py check`。
- `CURRENT.md` 只在运行状态、当前阻塞或重要里程碑变化时做最小更新，不顺手压缩其他历史。
- 最终简洁说明改动、实际验证及剩余缺口。禁止因“同步文档”批量触碰无关文件。
