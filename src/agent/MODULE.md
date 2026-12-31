# 模块：agent

## 职责

把内核结构化状态暴露为无传输依赖的 Control Service；后续 JSON-RPC/TCP/UDS/MCP
适配器只负责协议编解码。

## 公共 API

- `ControlService::Request`：session/run/sym/hle/log/gpu 的传输无关分派。
- `DashboardService::Request` / `ControlService::RequestDashboard`：只读 `dash.overview`、
  `dash.snapshot {sections?}`、`dash.events {since_sequence, limit?, kinds?}`、
  `dash.thread {guest_tid}`；JSON-RPC 支持同名分派，envelope/params 闭合校验。
  `DashboardSources` 注入结构化来源，必须比服务存活更久；回调必须 atomic/有界 try-lock，
  不允许执行 guest、写盘或调用会等待锁的普通 GPU/AudioTrack 快照。
  默认 ControlService 只连接 logger/ledger；frontend 负责运行进程装配与 HTTP 路由。
  Dashboard 能力面板合并 DexVM ledger 与进程 `process_unimplemented` try-snapshot，逐项用
  `ledger=dexvm|process` 标明来源；同名缺口的计数观测按来源区分，`hle.unimplemented` 沿用原账本。
- `JsonRpcAdapter::Handle`：逐行 JSON-RPC 2.0 编解码，可由 stdio/TCP/UDS 共用。
  支持同步 `RequestHandler` 注入供独立 GUI 复用协议封装；JSON view 只在调用期间有效，
  注入模式拒绝额外 envelope 字段，不依赖前端或创建运行时 session。
- `FrameSnapshotStore`：独立保留最近成功呈现的尺寸/序号和最近一次 RGBA8 像素及其自己的序号。
  GPU 每次成功呈现更新元数据，输入对齐使用它；迟到的像素不使元数据倒退。
  元数据使用带版本的原子快照读取，尺寸与序号一致，窗口轮询不与 GL 生产者竞争像素锁。
  发布以移动所有权返回旧缓冲供前端回收，不在每帧编码、复制或混合截图；图层帧只核对尺寸，读取像素时才压平。
  实时截图在 HTTP worker 请求下一次 swap 的一次性读回，最多等待 500 ms；到期时像素序号
  等于最新呈现序号可直接复用，否则请求临时 CPU 首帧再等最多 1,500 ms。仍失败明确报
  capture timeout，不将旧帧冒充当前帧或报告假的无帧。未注入请求器（含 headless 手动步进）
  保持原只读语义。等待不持仓库锁调用请求器，不执行 guest。
- `McpProtocolAdapter::Handle`：实现 MCP initialize/ping/tools/list/tools/call 最小协议面；
  `frame_capture` 只读工具缺省以 quality 85 编码为 MCP `image/jpeg`，也接受显式
  `format: "png"`；可选 `overlay: "coordinates"` 在截图副本上绘制 guest 像素网格，并返回
  精确格式、网格状态、序号和尺寸；`click` 排队一次 tap；`swipe` 以最近帧的 guest 整数
  像素端点和 1..120 个 motion 步数排队一次确定性主指针滑动。
- `DrawCoordinateOverlay`：在严格匹配尺寸的 RGBA8 缓冲上绘制每 100 px 主线、每 25 px
  边缘刻度和顶部/左侧坐标标签，供截图编码前的临时副本使用。
- `McpInputQueue`：跨 MCP worker 与 guest 主线程传递最多 64 个 pointer gesture；click 在连续
  两次 take 中输出 down/up，swipe 按请求的 1..120 个确定性步数输出 down/move/up，整个手势
  保持同一请求与起始帧序号，网络线程不直接调用 guest。
- `ControlEditorChannel`（ADR-0134）：把按键编辑器的 `control.*` 请求从 loopback worker 交给
  guest 主循环执行并取回结果；最多 16 个待处理请求，默认 2 秒未答复返回 “busy” 并撤回该
  请求（不会在客户端收到失败后才生效），`Close` 后拒绝新旧请求。`EncodeFrameJpeg` 复用帧
  截图编码。
- `McpSessionControl`：跨 MCP worker 与 guest 主线程交换原子 lifecycle/frame/ticks/
  presented-frame/movie/process-exit/guest-fault/shutdown 快照，并以最多 64 项 FIFO 传递
  step/suspend/resume/shutdown 命令；`step` 只接受 1..1,000,000 帧。
- MCP `session_state` 只读同一份原子状态；`step`、`lifecycle`、`shutdown` 只确认命令排队，
  返回请求序号和起始 frame，不把排队伪作 guest 已执行。
- `presentedFrame` 是最近已呈现源帧的序号，丢帧时可能跳号；`successfulPresents` 是
  frontend 注入的实际成功宿主 present 次数（未连接为 null）。FPS 使用后者，不能以源
  序号差替代；Dashboard 对应字段为 `successful_presents`。
- MCP `diag.snapshot` 调用注入的有界快照 handler 并返回 JSON 路径；未启用或超时明确失败，
  它不是主循环停滞时唯一触发路径。
- 协议编解码只通过 base `JsonDocument`/`JsonWriter`；MCP initialize 与工具 schema 按
  JSON-RPC 对象作用域验证，不扫描嵌套文本。
- `gpu.stats/render_targets/capabilities/trace`：从可选 `GpuStateProvider` 序列化强类型
  快照；capability limit 保留 provider 的有符号 64 位值，未连接 provider 明确失败，
  trace 限额为 1..1000。
- M6 增加 frame/fs/mem/cpu 分组。

## 不变量

- 返回结构化结果，不返回供正则刮取的自由文本。
- 查询与副作用操作分开；未知方法明确返回错误。
- MCP 截图不得推进 guest、消费输入或伪造无帧成功；无最近帧时返回显式 tool error。
- 坐标网格不得改变截图尺寸或写回 `FrameSnapshotStore`；省略 `overlay` 必须保持干净截图，
  未知 overlay 和未知字段必须明确失败。
- MCP pointer gesture 的每个 down/move/up 阶段必须由独立 take 取得；整数插值包含精确终点，
  单个 swipe 不得超过 120 个 motion 阶段，待处理手势不得超过 64 个。
  `CancelPending` 清空输入队列；调用方负责同时取消已交给 session 的手势。
- MCP click 必须在最近帧边界内、参数完整且队列可用时才确认排队；队列满、无帧、负数、
  越界、未知字段和未接输入均返回显式 tool error。
- MCP swipe 的起点和终点必须不同且都在最近帧边界内；五个参数完整、步数受限且队列可用时
  才确认排队，响应必须返回请求序号、起始帧序号、端点和步数。
- MCP session 工具的 input/output schema 必须 closed；未连接控制面、命令队列满、额外字段、
  非法 lifecycle 或越界 step 明确失败，网络线程禁止直接进入 guest lifecycle。
- MCP 图像最大 64 MiB RGBA8，尺寸、字节数、JPEG/PNG/Base64 输出必须在发布前完整受检；
  两种编码均使用仓库固定 commit 的官方 `stb_image_write`，禁止退回 stored-block PNG。
- 调试接口与 CI 断言读取同一份状态。
- Dashboard 响应附带真实宿主 `process_id`，供启动器核对所跟踪进程，避免端口冲突误连。
- Dashboard schema 1 的 section 为 session/diagnostics/gpu/vfs/audio/capabilities/log/dexvm/jni/memory/cpu/libraries/ui/video/perf，携带
  status/captured_at_steady_ns/generation；未连接、忙碌、异常为 unavailable + null，部分来源
  与截断为 partial。无来源 generation 沿用诊断约定 0，不冒充 frame。overview 保留 session
  顶栏数据，其余只给状态；thread 用 guest_tid/context_token 关联，pacer/lifecycle 为共享状态。
  perf 为 `base::PerfSnapshot` 的进程级单调累计（CPU 退出原因、快速宿主调用、native 调用与耗时、
  呈现读回/上传次数与耗时），速率由两次快照之差除以 captured_at_steady_ns 之差得出。
- Dashboard 事件环默认 4096（上限 4096），每次最多 1000；sequence 是服务观察顺序，
  source_sequence 保留来源序号。支持 syscall/native/dexvm/lifecycle；gc/gles_error/audio_underrun/capability_miss/vfs_flush
  来自累计计数观测差值，显式 observed_only/observed_at_steady_ns/delta，首次从零基线观测。
  缺 frame/steady_ns 返回 null，不把观测时间当作事件发生时间；计数身份缓存最多 4096 项。next_sequence 用于独立客户端续读；未来游标拒绝，覆盖
  返回 gap/dropped，来源环丢失另计并保留 source section 状态。stream_id 为服务创建的
  steady 时间戳；服务重建或 stream_id 改变时客户端清除旧历史并从游标 0 开始。
- Dashboard 响应最大 1 MiB；常规集合最多 128、事件最多 256、Java 栈最多 32 层；
  日志尾部最多 128 条/每条 32 fields/文本 512 bytes。超预算显式 -32003，竞争请求立即
  -32002，禁止等待 VM 执行锁；不承诺跨 section 原子快照。
- `sym.resolve` 使用 base 的 provider；`hle.unimplemented/null_calls` 直接读取运行时账本。
- `gpu.*` 不接受 provider 生成的 JSON；过滤与限额经结构化参数传入同一快照接口。
- 协议错误使用 JSON-RPC 标准错误码；内核状态错误放在 server error 范围。
- JSON 语法错误与无效 request 分别映射 -32700/-32600；重复键、超限和错误类型明确失败。

## 禁止

- 不直接依赖 TCP/平台 socket 或前端。
- 不以环境变量增加一次性调试开关。

## 测试

`tests/agent/` 的方法分派和错误契约测试。

- GPU provider 明确声明 GL error 是否已记账；未记账时字段为 null、计数事件 unavailable，不把默认值当成已验证的零。

Dashboard audio 快照沿用统一 PCM 诊断路径，包含 AudioTrack STREAM/STATIC 和 OpenSL
buffer_queue，以 kind 区分；三者的欠载计数均参与 audio_underrun 观测，查询只用 try-lock。
