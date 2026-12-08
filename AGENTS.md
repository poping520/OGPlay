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
5. AOSP API 19 参考源码在 `.aosp/api19/`（android-4.4.4_r2.0.1，目录与 AOSP 仓库路径一致，只读）， 
   常用位置见 `.aosp/api19/README.md`。

## 范围边界

OGPlay 是安卓老游戏兼容层，不是 Android 模拟器。只实现游戏进程（含其中运行的 ROM
framework 代码）会直接调用的能力，进程外的系统组件不实现。
允许进程内的本地 Binder 对象和 AIDL 服务实现（ServiceManager 返回本进程的服务对象，
不经 Parcel 传输）；禁止 Binder 驱动、跨进程通信、system_server 进程、Zygote、完整
ART/Dalvik、现代支付/社交/反作弊能力。允许进程内虚拟进程：fork/vfork/execve/wait
由 runtime/process 在游戏进程内模拟，exec 只运行注册的内置命令（宿主代码），不启动宿主进程。Google Play 与 GMS 的模拟范围见
`src/runtime/integration/dexvm_android/MODULE.md` 的“Google Play 环境”。网络由进程内 socket 栈提供（AF_UNIX、回环与 netd
`dnsproxyd` 端点在进程内实现），只有 `network_policy=allow` 时经宿主 socket 与宿主解析器真实联网，
启动器设置默认 allow，CLI 默认离线；TLS 由宿主 OpenSSL 引擎与宿主信任根承担。
guest WebView 以对齐 API 19 系统 WebView 为目标：页面由宿主系统 WebView 引擎（macOS WKWebView、
Windows WebView2、Android 宿主 WebView）在游戏进程内离屏渲染并执行 JS，Linux 暂缓，无可用引擎时回退离线引擎，
范围见 `src/guest/webview/MODULE.md`。范围有争议时先与用户确认；用户已明确
同意的决定不再补写 ADR，结论直接写进本文件或相关 `MODULE.md`。

## 架构规则

- 受编译宿主是 macOS、Windows、Android、Linux x64；Linux 基线为 Ubuntu 24.04、glibc ≥ 2.38、
  Clang 加系统 libstdc++，本体与全部 prebuilt 同基线构建，不随包携带 libstdc++。
  Linux 当前只提供 CLI 与核心运行时，GUI 与 guest WebView 引擎待后续阶段。
  不为缺失依赖引入可用性宏、降级桩或“不可用时失败”分支；第三方 SDK
  对受支持宿主是必需依赖，缺失即在配置期失败。
- ROM 类整类原样运行，宿主只实现 native 和服务接口；不替换 ROM 类，也不用 intrinsic
  覆盖 ROM 的非 native 方法。现存的替换和覆盖按阶段计划移除，新代码不得再引入。
- guest 层做薄，能力下沉宿主：guest 代码经 DexVM 解释或 ARM 动态翻译执行，越厚越慢。
  OGPlay 自有实现默认写在宿主：ROM Java 与原版 native/服务之间的接缝（JNI native、进程内 AIDL
  服务）由宿主 C++ 直接实现，算法交给宿主库（如 OpenSSL 3；ICU 用与 ROM 基座同版本的宿主静态库，
  API19 为 51.1，数据只读 ROM 自带文件，不用宿主系统 ICU）；不新增 `src/guest` 的 Java/C 实现，
  不为宿主 native 再包一层 guest Java。只有接缝本身必须是 guest 对象时（如 Provider/SPI 注册、
  ROM 无 native 接缝的 Java 适配）才写 guest 代码，限于薄胶水，并在 MODULE 写明不能下沉的原因。
  现存 guest 实现（OGPlayJSSE 等自有 Java 栈；guest native 桥 `libogplay_jni.so` 已迁完并删除）按能力族
  逐步迁到宿主：一次迁一族，行为以 API 19 原版 native 源码为准，复用迁移前的定向测试证明等价，
  完成后删除被替代的 guest 代码，不长期双轨。ROM 类、真实 Bionic 及游戏会加载的 guest 系统库
  不在此列，照常原样运行。
- 依赖方向只能由上层指向下层；回调必须通过显式接口。
- 每个生产代码目录必须有 `MODULE.md`；契约与代码冲突时以契约为准。
- guest 指针必须使用强类型包装。
- 优先保证游戏能运行。未实现的 UI 展示类属性和无返回值的 UI 设置忽略并记录警告
  （`RecordUiDegraded`），不抛异常；游戏逻辑依赖的返回值，以及文件、内存、GL、线程、音频等
  底层能力继续记账并明确失败；Android 本身会抛的异常照常抛出。密码掩码等忽略后有实际危害的
  属性不降级，不用 null 冒充应返回的对象。
- 进程内本地系统服务（AIDL）按一份统一的模拟设备状态回答：取“普通手机、用户关闭了相关功能”
  这类老游戏测试过的现实状态，行为按 API 19 系统服务源码在该状态下推出。服务实现的每个 AIDL
  方法都必须有声明（如实实现，或审定后显式拒绝并记账），不得留下未绑定的抽象方法。不接入宿主
  真实服务（定位、电源、电话等），确有需要时另行确认；网络只经 `runtime/net` 的宿主出口，连接性
  服务按同一模拟状态回答（联网即已连接 Wi-Fi），不读宿主网卡与网络状态。
- guest WebView 是宿主服务、网络与 Clock 规则的显式例外：页面加载、渲染与 JS 由宿主系统 WebView 引擎承担，
  macOS 14+ 与 Windows 的 HTTP(S)/WebSocket 经进程内认证代理和 `runtime/net` 出口，上游 TLS 由宿主 OpenSSL 校验；
  macOS 13.x 仍由引擎直连（TLS 由引擎负责）。离线时拦截全部远程请求；本地内容只经 guest VFS
  或 guest 回调提供，网页存储按沙盒持久化；页面内 JS 计时使用引擎自身时钟。ROM `WebView` 原样运行，
  宿主引擎只经 `WebEngine` 接缝与 HAL 离屏网页接口接入。
- guest WebView 代理是“不监听宿主端口”的窄例外：HAL 仅在 IPv4 回环地址的随机端口接受回环连接（macOS/Windows 为 `127.0.0.1`，Android 为每生命周期随机的 `127.a.b.c`，避开 `127.0.0.0/24`），
  runtime 在认证后才服务 WebView 引擎；每次代理生命周期生成随机凭据，不对局域网开放，不改变 guest socket 的进程内回环规则。
- 所有时间源必须通过统一 Clock（上条 WebView 页面计时除外）；线程模型为一个 guest 线程对应一个宿主线程。
- 图形使用 ANGLE，窗口与输入使用 SDL3；禁止重新引入手写 GLES 到桌面 GL 转译。
- 禁止在 `src/` 裸用 `printf`、`std::cout`、`std::cerr`；使用结构化日志。

## 按改动选择最小工作流

目标是以最少必要工作交付可验证结果，不以文件数、测试数或文档量证明完成。
Agent 自行按实际风险分级，无需为常规分级向用户确认；出现新依赖或架构变化时再升级。
本节统一约束操作手册中的收尾要求，不把手册列出的文档当作每次必改清单。

| 类型 | 默认工作范围 |
| --- | --- |
| 配方/数据扩充 | 固定来源原版类或既有数据加入现有机制：修改配方及必要生成产物，复用现有校验；不默认新增 C++ 测试、任务单或修改 MODULE |
| 局部行为修复 | 最小实现及直接相关回归；已有测试能证明修复时复用，不为每个方法另建任务 |
| 新能力/架构变化 | 明确支持范围，需要跨会话推进时建立任务单；按真实契约变化更新 MODULE，仅范围、跨模块架构、外部依赖、准入政策类决定写 ADR（用户已明确同意的不再补写） |
| 纯文档 | 仅 UTF-8、链接及差异静态检查，不构建、不运行代码测试 |

- 小改动直接执行，不先写长计划。不得顺带重构、整理历史或修复下一独立问题；用户要求
  连续推进或下一问题是本次验收的必要依赖时除外。
- 任务单只用于需要跨会话推进的工作，按通用能力组织，写明目标、依赖和验收边界。
  完成后删除任务单，结论按事实归属写进 `MODULE.md`、ADR、`KNOWN-ISSUES.md` 或
  `CURRENT.md`，过程留在提交说明中；简单配方和局部修复无需新建任务单。
- 测试按能力主题归属，新增回归先找对应主题文件；文件名应能直接定位能力，不使用数字
  分片或 misc。以 500～1,500 行为参考，超过 2,000 行应审视并拆分主题；完整用例不为
  凑行数拆开。共享夹具限制在对应测试族，声明放头文件，非平凡实现放 `.cpp`，仅单文件
  使用的辅助代码留在本地，不把大文件搬进公共头。

## 验证与停止条件

- 每个行为变更需要机器可判定的验证证据，不等于每次必须新增测试代码。优先复用现有
  定向测试、制品检查或有明确失败判据的复现；新增逻辑或现有检查覆盖不到的风险才补测试。
  未修改的原版算法不自动要求新增完整语义测试。
- 只构建受影响目标，Windows 使用 `windows-msvc`。只有配方/运行时数据变化且现有二进制
  可直接加载时，不重编译 C++。无用户明确要求禁止全量测试；不运行与改动无关的门禁。
- DexVM 解释器默认只验证 threaded 后端：`ogplay_tests` 中按后端参数化的用例经
  `ogplay::test::InterpreterBackends()`（`tests/interpreter_backends.h`）只跑 threaded，
  Probe/JNI/Dalvik 一致性 runner 默认也只跑 threaded。switch 或双后端
  （`OGPLAY_TEST_BACKENDS=all`、`--backend switch`、`--interpreter switch`）仅在用户明确要求时运行。
- 运行 APK、Probe 和一致性 runner 使用 release 构建（`cmake --build build/release --target ogplay-cli`），
  debug 只用于排查；单元测试在 `build/dev` 定向构建。Probe 按改动用 `--filter` 只跑相关分类，
  完整未过滤运行和基线更新仅在用户要求时执行。
- 格式化放在最终验证之前：对改动行执行 `git clang-format`，不对整个文件 `clang-format -i`；
  随后构建并跑一轮定向验证。不为格式化重复整轮测试，也不在报告前重跑已通过的检查。
- BootDex 配方扩充：核对依赖/native/overlay 冲突，build/check，并按需要复用已有链接或
  加载检查。出现新 native、未满足依赖或行为适配才升级为代码开发；不为类数变化重写测试。
  若已有硬编码检查确需更新，只做必要维护，不在小任务中重构测试框架。
- 修复运行首错时，优先复现相同触发路径一次，记录原错消失及下一首错；这是 reached-fault
  证据，不等于游戏兼容验收。只有正式 title gate/golden 验收才要求 Scenario 三轮复跑。
- 相关检查通过且无新疑点后停止，不重复 build/check 或扩大测试矩阵。无法验证时明确缺口，
  不用无关测试替代。长任务可记录各阶段耗时，便于区分实现、构建和复现成本。

## 文档按事实归属更新

- `MODULE.md` 只记录职责、接口、不变量及支持边界；这些发生变化才修改。不要将新增类名、
  类数、测试计数或修复历史同步抄入多个 MODULE。未改契约的模块不更新。
- 设计文档描述当前实现；子系统结构或关键流程变化时，在同一次改动中更新对应设计文档，
  局部修复和新增方法无需更新。与 `MODULE.md` 或代码冲突时，以契约和代码为准并修正设计文档。
- 不再新增 roadmap 类规划文档；新方案讨论写在任务单里，随任务完成删除，形成的决定
  按规则写进 ADR、`MODULE.md` 及受影响的设计文档。
- 类集合以配方为准，制品哈希/大小/类数以生成 manifest 为准，文档不重复维护这些数值。
- `capabilities.toml` 仅在能力范围、状态或验证入口变化时更新，优先维护现有条目；配方增加
  几个原版类不默认新建能力项。核对不等于必须修改，未验证能力不能标为完成。note 只写当前
  范围与缺口（不超过 300 字），过程留在提交说明中；test 只写可执行入口，格式见账本文件头；
  能力退役时删除条目。改动后运行 `tools/capabilities.py check`。
- `CURRENT.md` 只在运行状态、当前阻塞或重要里程碑变化时做最小更新，不顺手压缩其他历史；
  纯工作流文档修改无需更新运行快照。简单修复的一条记录可同时交代改动、验证和下一首错。
- 最终简洁说明改动、实际验证及剩余缺口。禁止因“同步文档”批量触碰无关文件。
