# 会话、Profile 与持久沙盒

返回 [ADR 索引](README.md)。本文件只记录现行决定；旧文由 Git 保存。

- [ADR-0020 · 安装实例沙盒、资源 lease 与外部数据](#adr-0020)
- [ADR-0133 · 通用操控映射与游戏进程编辑器](#adr-0133)
- [ADR-0142 · Profile 仅 identity，输入与显示归用户](#adr-0142)
- [ADR-0165 · 宿主呈现帧与 Choreographer 时间基](#adr-0165)

<a id="adr-0020"></a>

## ADR-0020 · 安装实例沙盒、资源 lease 与外部数据

- 状态：Accepted
- 日期：2026-08-12

### 背景

存档要跨会话持久且多安装隔离，大资源也不能靠整文件复制和短期 FD 维持寿命。

### 决定

VFS 是 syscall、Java 文件、Preferences、数据库及媒体的唯一存储语义；APK/OBB 只读，
写入进入本安装实例 sandbox overlay，读取覆盖层优先；外部数据目录（数据包）由游戏原地读写删，
如同真机共享存储（临时沙盒除外）。删除只移除已存副本，不留删除标记。
每个安装实例一个目录 `library/<id>/`（instance.toml、设置、app/、storage/、run/），版本不参与身份；
新安装先沿用只剩 storage/ 且 identity package 匹配的最小编号目录，否则取库内 package、package-2 等最小空缺。
storage/ 只接受 identity.toml 与按 guest 路径镜像的 data/（/data/data/<包名>）、sdcard/（/sdcard）两根，
每实例 ANDROID_ID 持久；未知或旧布局不迁移、不降为空。语义根不可删除，缺根可重建并告警。
配额、文件名编码、大小写索引、原子替换与 flush 集中在 VFS/SandboxStore；真实 IO 失败传播。
普通 guest 路径的 `..` 只在虚拟命名空间内逐目录解析，根的父目录保持根；缺目录/文件作目录
明确失败。挂载条目、沙盒编码与宿主 backing 仍拒绝 traversal，不把原始 guest 路径交给宿主。
node/backing/open-state 分离，耗时读取/CRC/解压不持全局索引锁，FD 各自游标；
lease 固定来源版本和窗口，独立于 Close/unlink/rename，可写捕获受统一快照预算约束。
音视频只经消费者定义的窄 ReadAt 接口使用同一 lease，不反查 host 路径或复制完整编码源。
external_guest_dir 属于实例用户数据，只允许 /sdcard 子树，不改变初始 cwd=/。
数据包导入默认 copy 进实例 storage/sdcard 的挂载位置，先库锁外暂存，发布时加锁；link 为显式绝对路径引用。
只复制普通文件/目录，可用宿主 CoW 克隆，不支持时有界流式复制；不移动原目录。
复制的数据包位置记在 instance.toml data_dir，改挂载位置即在存储内搬移；引用的路径与挂载位置只存 settings.toml。
移除默认保留 storage/（含复制的数据包）与引用素材；显式 delete_saves 删除整个实例目录。
运行缺失路径报告只观察真实查找结果，不改变 guest 结果；只有游戏未能正常运行（启动失败、故障、
崩溃、无呈现帧）时库层才比对实际数据包提出挂载建议，且不建议移走游戏正从当前位置读取的数据包；
GUI 在退出后提示，须用户确认才改实例设置，不在运行中自动重挂。
自动化使用显式临时沙盒保证隔离，持久沙盒是用户数据，不入版本库。

### 后果

存档、平台身份与资源寿命按实例隔离；不提供旧沙盒迁移、数据去重、自动解压或任意同步 IO 抢占。

<a id="adr-0133"></a>

## ADR-0133 · 通用操控映射与游戏进程编辑器

- 状态：Accepted
- 日期：2026-10-13

### 背景

游戏触屏布局与玩家习惯各异，需要通用映射和即改即试，不能逐游戏写代码或合并 GUI/游戏进程。

### 决定

src/input 提供已实现的 direct/button/stick/key/mode 原语，差异只用用户区域、绑定与参数表达。
原语只输出既有触摸/按键通道，不直接调 guest 或读取其内存、状态、画面来驱动映射。
宿主触摸、鼠标、合成与 MCP 共用至多 16 个稳定触点，溢出明确失败；合成 down/up 至少隔一帧。
坐标只换算一次，区域按 guest 逻辑坐标/锚点解析；冲突、未知区域和越界在装载时失败。
按统一 guest 帧边界输出，reset/失焦/后台/切换/尺寸改变闭合 CANCEL 与按键释放。
输入只有内置直通/Esc 与用户 input.toml 两层，具体格式和优先级按 ADR-0142。
编辑器由游戏进程 loopback 服务提供，GUI 打开独立 WebView，无 GUI 时系统浏览器打开。
写 RPC 使用每次启动令牌并校验 loopback Origin；GUI 不跨进程嵌入游戏窗口。
编辑冻结 guest 推进与输入，不合成 Android pause/resume，恢复后重新按键才产生触点。
F1 提示由 frontend 在 guest 合成后绘制，F2 请求编辑；保留快捷键不传 guest，默认截图不含提示。
当前不提供宏/脚本/自动瞄准、画面识别映射、虚拟传感器、配置分享或完整输入法会话。

### 后果

键位由用户维护，编辑依赖游戏运行；未实现 look/swipe/pinch/tilt 不应因旧规划获得支持信用。

<a id="adr-0142"></a>

## ADR-0142 · Profile 仅 identity，输入与显示归用户

- 状态：Accepted
- 日期：2026-10-19

### 背景

入口、资源、预算与个人键位混入精确游戏 Profile 会使通用启动依赖项目维护的游戏配方。

### 决定

只接受 Profile v4，root 除 schema 外仅 identity；按 package 和可选 versionCode/SO hash
精确匹配，不命中走 generic，身份范围交叠失败。旧 schema、input 和未知字段明确拒绝，不迁移。
API19、VM/调用默认预算归通用实现；入口取 Manifest MAIN/LAUNCHER（含 alias），ABI 取 APK inventory。
不恢复 native_call、Java handler 映射、入口/静态字段预置、资源清单预检或 Profile 音乐映射。
OBB 按原文件名只读挂 Android 标准目录，不展开到 Profile 自定义路径；external 挂载由显式实例/
运行选项表达，cwd 固定初始 /，不依赖 Profile。音频只经标准 guest API。
src 中不含精确游戏分支。
输入只合并内置鼠标/触摸直通、滚轮/触控板捏合→主指在光标的双指捏合（INP-9；当前模式绑定滚轮或 look 锁定指针时不生效，INP-10）、Esc→Back（同时放开 look 锁定的指针，INP-10）与用户 input.toml，不提供类型模板或官方游戏键位。
用户 schema 1 只接受 zone/binding；template/input_template 明确失败，不静默忽略或改用户文件。
库实例 input.toml、显式 --input-config 与 sandbox 旁实例配置按既有解析入口选择并保存/热应用。
显示设置 screen_width/height（运行选项 surface 宽高）每边 1..4096，density_dpi 72..1280，supersample 1..4；按游戏 > 全局 >
默认由共享设置与运行选项解析，GUI/CLI 共用校验，不从 Profile 注入。

### 后果

无 Profile APK 仍可通用启动；旧配置须用户自行修改。

<a id="adr-0165"></a>

## ADR-0165 · 宿主呈现帧与 Choreographer 时间基

- 状态：Accepted
- 日期：2026-10-27

### 背景

原版 Choreographer 的动画回调需要一次性 vsync；会话已有统一 Clock，
不能引入独立宿主墙钟定时线程或依赖进程外 Android 显示服务。

### 决定

保留 API19 ROM Choreographer/DisplayEventReceiver Java。三个 native 登记/请求/撤销
逻辑 token，无宿主指针；receiver 弱关联、Java/queued work 保活，dispose/GC/停止撤销。
会话发布逻辑显示帧时，将有请求的 receiver 冻结并清除请求位，经其 ROM MessageQueue 的
native poll 边界交付 dispatchVsync；回调中新请求留到下一显示帧。ROM Choreographer
与 Handler/MessageQueue 决定回调与遍历顺序，session 不执行 Java View 遍历或消息算法。
时间戳=统一 Clock uptime×1e6，与 System.nanoTime 同基；displayId=0、frame 单调。
receiver 绑定创建时的线程和已注册 MessageQueue；dispose/GC/关闭撤销旧 token 与排队引用。
不注入 debug.choreographer 属性，不用只读呈现查询驱动动画；显示热插拔不在支持范围。

刷新率使用可注入逻辑显示事实（默认 60），无效明确失败；不读取宿主刷新率冒充 guest 时钟。

### 后果

原版帧回调、属性动画和 ViewRootImpl 软件遍历共用帧时间基；native 帧源不代表完整显示系统
或硬件绘制支持，真实 context loss、多窗口及跨平台仍待验收。
