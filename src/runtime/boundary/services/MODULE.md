# 子模块：boundary services

向 concrete module 提供显式依赖接口与共享状态，不依赖 facade 或上层 session。
GraphicsBoundaryContext 使用显式 owner/callback 连接组合层；GuestGlContext 保存单个
Context 的 GL shadow，可共享的对象元数据用独立共享所有权保存。FrameService 发布统一
拥有型帧；WMS 共享帧携带当前逻辑显示尺寸，允许配置变化后交换宽高；多图层合成以 `LayeredFrame` 发布，不在此混合，后续空白帧沿用已发布的合成尺寸；回收帧按自身尺寸校验，允许配置变化前后的帧异步归还并复用字节存储；graphics dispatch 搬运 guest 数组与输出，native 调用由底层 ANGLE 执行。

BufferMappingService 统一 GLES1/2 OES 与 GLES3 core 的映射记录及 32 MiB guest arena。
注册以 EGL share group + current ANGLE buffer 名称为键，删除/最后 Context 退役释放记录，
访问复核实际 mapped 状态与 native 指针，重分配的旧记录在再次访问时退役。
guest 指针为强类型地址；API 调用在 graphics execution lock 内串行，不暴露宿主地址。
旧内容通过合法 READ|WRITE 内部 lease 或预取保存，查询发布原 guest flags/range，
explicit flush 只回写指定区间，unmap 不再覆盖它。GLES1 CPU buffer 缓存通过显式 observer
同步；WRITE_ONLY host lease 的回调数据从 guest arena 读取。UNSYNCHRONIZED 的必要预取
不承诺无等待性能；EXT range 新导出与脏区优化尚未纳入。

GLES2/3 浮点纹理扩展按当前 ANGLE 上下文的完整扩展 token 条件发布；线性过滤依赖
基础浮点支持。字符串、已支持的索引与数量查询共用同一清单。浮点纹理采样不声明
浮点颜色附件支持；GLES1 保持独立固定管线扩展范围。
`GL_OES_packed_depth_stencil` 也按当前原生完整 token 发布，D24S8 storage/双附件
与 framebuffer status 仍直接使用 ANGLE 的真实结果。
`GL_OES_depth_texture` 同样按当前原生完整 token 发布，深度纹理的 storage、附件与采样
直接使用 ANGLE 的真实结果，GLES1 不发布该扩展。

GLES2 混合 client 属性与 element Buffer 绘制按实际 Buffer 的索引区间回读并计算最大索引，
再预检/暂存 guest 属性；索引 offset 不解释为 guest 地址。临时 array binding 在成功与
异常路径均恢复；实际 Buffer 是权威数据源，不维护另一套可能过期的索引内容镜像。

图形状态不能以进程全局变量替代 Context/share-group 生命周期。内部固定管线临时状态必须
恢复 guest 的 framebuffer、VAO、整数属性与 buffer binding。测试：boundary integration
图形用例和 BND34 回归。其余服务遵守父级 MODULE 契约。

FrameService::TryStats 只 try-lock 复制 GPU 标量统计，不复制 draw_targets，不执行 GL 或读取渲染对象；忙时 nullopt。

FrameService 接受显式上层 readback filter，在不持有帧存储锁时查询。认证覆盖时仅省略
宿主 present 的 ANGLE 读回；guest 绘制、readPixels 与统计仍执行。未认证立即恢复读回。

GL 错误诊断由每次 A32CallFrame 的独立结果传递给 FrameService；一次边界返回错误的
调用计数一次，trace 保留精确 GLenum。它不取代 Context 的首错锁存，不额外调用
glGetError，也不覆盖未在边界捕获的原生错误、宿主异常或完整 GLES 验证。

FrameService 的 async_present_readback 为显式实时选项，默认 false；可用 Metal 后端首帧
同步发布，随后只发布 collector 已完成数据。帧序号按实际发布递增，队列预热不重复计数。
context/surface/尺寸变更、软件帧、覆盖及关闭退役旧读回代际，旧 callback 不得覆盖新帧。
回调只锁 frame store，不查询 UI/guest；Reset/析构不持有此锁 join。显式路径传播 worker
错误，析构仅兜底清理；同步和不具备实际能力的路径保持原完成语义。
空白基帧与其他软件帧共用帧序号和读回退役规则，只在取帧时生成黑色 RGBA8，
优先使用已回收的逻辑尺寸存储，保留提交时指定的 alpha。

压缩纹理的扩展发布取自 AngleFrame 压缩能力快照，native、Java 及 GLES1/2/3 的
扩展/格式查询共用策略结果；GLES1 的其他固定功能扩展保持独立支持边界，压缩扩展取快照的 GLES1 列表。
DXT 由共享纹理对象按面、mip 级保留原压缩格式、尺寸及数组层数，供 GLES1/2/3 共用。
压缩子图搬运前校验目标、格式、范围、块边界和字节数。仅在定义成功后提交，普通重定义和删除清除对应记录。
策略声明了 ASTC 而宿主不能提供时，首次绑定的 Context 记 warn，不静默。
`glCompressedTexImage2D` 的格式未发布时，除 GL_INVALID_ENUM 外按 Context 与格式记一次 warn。
GraphicsBoundaryContext 承接创建前固定的强类型厂商格式策略与 Logger，不读取 Profile。
每个首次绑定的 Context 记录 native/software/available/published/masked 格式，查询日志
不要求跨线程执行 GL；未绑定仍遵守原错误与 null 语义。各族的发布内容见
[压缩纹理格式族](../../../gles/MODULE.md#压缩纹理格式族)。

SharedGlState 的 texture object 元数据还保存成功定义的 level-zero 尺寸与
OES_draw_texture crop；跨 share group 引用共用，删除时清理，Context 切换不丢失。
GLES API19 无驱动回退共用显式 logger/ledger 服务，不拥有会话或图形状态。

AndroidBoundaryServices 的 DeviceLocale provider 由上层显式注入，只向模块返回经严格校验的
两字母语言/地区投影；服务不保存第二份设备配置，不反向依赖 integration。

`DirectPresentation` 接收显式 compositor 认证及前端 CPU 消费者事实。状态为 CPU、申请
GPU、GPU、等待 CPU 首帧；认证包括合成、holder 与消费者代际。GPU 首次成功才允许停止
读回，认证变化或消费者出现先恢复读回，首帧准备好才退役窗口。窗口实际成功 swap 独立
累计，即使随后代际失效也不倒退。宿主呈现错误锁存到认证/窗口/消费者变化后再重试，
切换和 CPU 原因以结构化日志发布。此服务不以帧是否 shared 或宿主平台判定覆盖；原生目标的异步准备期间保留 CPU 读回，
无 drawable 的初始化 swap 不计呈现，首次真实 GPU 成功后才停止读回。
原生窗口准备失败与呈现器失败共用回退和重试规则。CPU 首帧就绪后，GL owner 在状态锁外
退役呈现器，期间保持等待 CPU 首帧状态，允许 UI 查询和更新消费者；退役完成才交还窗口。
窗口同时只能有一个生产者，交接期间没有画面，因此同一 EGL 生产者、场景与 holder 须以不超过 100 ms 的间隔连续
swap 3 次才申请；单独一帧（长时间加载前的封面）留在 CPU 路径。申请后尚无 GPU 成功呈现而生产者停止 swap 超过
250 ms 时，SDL owner 以 `ReclaimStalledHandoff` 非阻塞收回窗口，由前端呈现其保留的最新 CPU 帧；下次申请所需
次数按 4 倍递增（上限 192），GPU 成功呈现后复原。GL 线程正在使用呈现器时不收回；仅原生目标尚未就绪而生产者
仍在 swap 不算停顿。
申请或持有窗口的 EGL 生产者被 guest 销毁时不会再有 swap，销毁线程按同一顺序退役并交还窗口，
不等待 CPU 首帧；其他 surface 的销毁不影响状态。
实际 WindowPresenter 还要求 display 的有效模式可窗口化；显式或回退的 headless display 以 `backend_not_window_capable` 明确保留 CPU 路径，不尝试创建 HWND surface。

GPU 每次成功呈现也从 FrameService 的同一序号源分配帧号，通过显式 handler 发布尺寸/序号。
元数据与像素 handler 在启动生产者前配置，运行中不改写；可分别从 GL/collector 线程调用，
消费者必须活到 collector join 之后，handler 不执行 guest 或等待 UI。
一次性请求由原子标记合并，在下一次成功 GPU swap 取走；编辑器短期冻结租约覆盖该边界已在途
swap，直至其最新呈现与像素序号一致。没有请求/租约时不创建或提交额外 GL 读回。
CaptureAngleFrame 优先使用独立的 AsyncAngleReadback，缺实际能力时同步读取同一 guest backing；
collector 按捕获的尺寸/序号发布 consumer_only 帧，不走 WindowSystem 像素 hook，不影响图层认证。
collector 通过显式 consumer handler 立即发布不可变共享像素，不等窗口/UI 线程轮询；
未上屏的较新 CPU 合成只能占用 FrameService 邮箱，不得拦掉消费者交付。
它与常规 CPU 管线分开，持续 GPU 的 ResetReadback 不取消已提交的捕获；新请求退役旧管线，
关闭前 join collector。读回错误记录日志，不进入 guest EGL 错误槽；请求按有界超时规则处理。

GPU 呈现已成功时可显式释放空闲 CPU 读回存储；仍被窗口/消费者持有的帧 lease 保持有效，
回退的同步首帧按需重建缓存，不保留 GPU 期间不会使用的整帧容量。
