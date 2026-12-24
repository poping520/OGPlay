# 子模块：EGL

实现 EGL core 和明确发布的 KHR 扩展，维护 per-thread error/current、Context、Surface、
share group 与 guest sync/image identity。一个 Context 只拥有一个 native Context，Surface
独立拥有存储；deferred destroy 到最后 current 引用释放后执行。最后 share group 退役通过
GraphicsBoundaryContext 显式回调清理 guest map/sync 记录，禁止依赖 GLES 模块内部实现。
每次成功 initialize 增加 Display 引用，terminate 仅在最后一次释放时退役资源，计数为零时仍成功。
销毁后句柄立即失效，current 查询和 GL 仍可使用原绑定，直到解绑时回收；Display 终止后仍允许全零解绑。
除 eglGetError 外，EGL 入口先清除本线程旧错误；GL 图像入口不改变 EGL 错误。
线程退出在所属宿主线程复用 eglReleaseThread 清理绑定、错误和 API 路由，只释放自己持有的 managed surface。
解除 current 和销毁沿用 ANGLE 的提交语义。Metal 的隐式托管回退，以及存在其他 guest context 时绑定 pbuffer 的
context，没有 swap 提交点，在 GLES 调用释放共享图形锁前以 `glFlush` 提交，使跨线程 EGL context 可继续使用
同一 display 的命令队列。
Java EGL10/EGL14 查询与 native 共用实际扩展字符串；native EGL 错误和 EGL10 wrapper 显式报告的错误
写入同一线程错误槽。EGL14 的 Java 参数检查失败直接抛异常，不调用 native EGL，也不改写错误槽。

依赖 boundary core/services 和底层 gles。扩展必须按实际 ANGLE 能力发布，guest 指针先受检，
禁止把 guest native-buffer 或 image 数值直接当 host 指针。测试：integration `BND34 EGL*`
与原 EGL lifecycle/thread/proc 用例。完整边界见父级 boundary MODULE 和 ADR-0063。

配置身份为有界 RGBA、实际支持的 RGB888/RGB565；choose 最低条件不改写属性。context/surface
使用选中配置，draw/read 与 context 格式失配返回 EGL_BAD_MATCH。Java EGL10/14 共用事实；
RGB565 仅在真实存储探测通过后发布；Metal fallback 为 5/6/5/0，depth/stencil 经真实
Surface 图像导入探测可为 D24S8（否则 D0/S0），GLES1 compatibility/GLES2；
纹理 binding/mipmap 与 fallback GLES3 失败，完整驱动配置集合未发布。
配置固定按 RGBA8888、RGB888、RGB565 排列，单采样在前，不按请求的颜色位数重排，这是有意保留的差异，原因是避免默认降到 16 位色。
三种颜色格式各有一个 4x 多重采样配置，经真实渲染与解析探测通过才发布，排在单采样配置之后；
只支持 GLES1/GLES2，不支持 texture binding。绘制进入 Context 私有的多重采样 FBO，swap、读取默认
framebuffer、切换 Surface 或 Context 以及解绑前解析到单采样 Surface。采样缓冲按 Context+Surface 保存，
另一 Context 绑定同一 Surface 时看到解析结果，但不继承采样缓冲。
依据 [ADR-0106](https://github.com/poping520/OGPlay/blob/6beee68524f76d4a90e4957c9433171f30784425/docs/adr/media.md#adr-0106)；Java/native 共用格式事实。实现依据 [ADR-0090](https://github.com/poping520/OGPlay/blob/6beee68524f76d4a90e4957c9433171f30784425/docs/adr/media.md#adr-0090)。

每个 native/managed Context 的 GL_DITHER 初始启用；创建时继承进程已冻结的压缩纹理策略；share 参数不覆盖策略。
首次合法绑定可生成并记录能力快照，切换线程、Surface 或重建 Context 不改变策略。
窗口表面属性最多读取 64 words，仅支持 EGL_RENDER_BUFFER=EGL_BACK_BUFFER；NULL/空表沿用默认双缓冲，single buffer、其他属性/值或未终止表返回 EGL_BAD_ATTRIBUTE 并记账。

API19 lock/unlock surface 校验 display、初始化和 surface；无 ANGLE lock backing 时
返回 FALSE/EGL_BAD_DISPLAY 并记账，不读取属性指针。NV system-time 两入口按
GPU 身份决定：vendor 为 NVIDIA Corporation 且 renderer 以 NVIDIA Tegra 开头时公布 EGL_NV_system_time，频率固定为 1 GHz，时间取注入的统一 Clock 单调纳秒；
其他 GPU 按 4.4 无驱动入口的行为安静返回 64 位零并设置 EGL_BAD_DISPLAY，不记日志、不记账。
presentation-time 校验后保存 surface 的有符号 64 位生产者时间戳并返回 TRUE，
与 4.4 wrapper 忽略 native-window setter 返回码一致；不改变时钟/调度，未发布该扩展。
这些入口不适用 GL gl_unimplemented 的错误模型。

托管 window surface 通过显式 native-window geometry hook 获取独立 buffer 尺寸；创建、
EGL_WIDTH/HEIGHT 和实际 ANGLE backing 一致。尺寸变化在下一次 swap 发布旧 buffer 后，
重新分配并绑定下一 buffer；成功后 query 返回新尺寸，GL viewport 保持 guest 自己的状态。
分配/绑定失败传播真实 EGL 错误，不冒充 resize 成功。NDK getter 可先于 EGL dequeue 变化。
EGL window surface 通过同源窗口 hook 持有 holder 代际的生产者连接，连接冲突返回 EGL_BAD_ALLOC。
最后一个 current 引用释放且 surface 销毁后归还连接。
托管 holder 同步读取本次 swap 的 draw buffer，按 supersample 解析到 buffer 尺寸。
`async_present_readback` 开启且 `AsyncAngleReadback` 能力受检通过时，每个 window surface 首帧同步发布，
之后 swap 只提交读回与 fence 即返回（两槽占满时背压），collector 完成后解析并经同一像素 hook 发布；
窗口/代次/尺寸/倍率或 context、backing 变化时先 join 旧管线再同步发布新首帧，surface 销毁与模块析构
同样先 join。晚到帧由像素 hook 的代次复核丢弃，不向 guest 报错；手动步进保持同步读回。
显式纯像素 hook 共享帧所有权，1× 读回仅在最后一个消费者释放后复用 RGBA8 存储。
发布及 queue 通知复核 swap 捕获的窗口代次，尺寸变化不使已出队的旧尺寸 buffer 失效。
普通 standalone/NativeActivity 无 holder 时继续使用 FrameService。

guest 代码发起且成功的 window swap 在帧发布并释放全部模块锁后，先询问显式 `AndroidSurfaceHooks::pace_swap`：
上层把该 swap 计入登记生产者的显示帧时由它等待，不再套用帧率上限。未处理时，
`AndroidBoundaryOptions::frame_period_ns` 非零则按该 surface 自己的 `hal::FramePacer` 等到槽位再返回，相当于真机等下一空闲 buffer；pbuffer、失败 swap 与
宿主构造的调用帧（`A32CallFrame::HostInvoked`，即 Java EGL 外观，已由生命周期帧节拍）不等待。

window swap 成功后经显式 native-window 身份回调通知 buffer queued；创建 surface、
失败 swap 与 pbuffer 不发送该通知，Java EGL 与 native window 共用此路径，不获取 VM 锁。

实时原生窗口会话可注入 `DirectPresentation`。Windows Vulkan 与 Linux X11、Wayland 的窗口 display 在建立 guest 资源前若遇 EGL 初始化或配置错误，
记录原因并用同一后端重试 headless，由原有 CPU 读回路径呈现。重试失败照常报告 EGL 错误。
swap 在既有 guest GL 线程解析 MSAA 后查询
合成认证，成功 GPU swap 且认证代际仍有效才跳过该层的 PBO/同步读回；成功呈现后停止并 join 旧
collector，再次复核认证，防止旧回调改变代际；持续 CPU 路径沿用原异步管线。holder 与 standalone 共用该入口：前者按
WindowSystem 的 EGL 图层认证，后者须唯一 EGL window、逻辑显示尺寸匹配且合成器无附加
有效像素。该规则不依赖 FrameService 帧存储的共享/独占形式。

回到 CPU 先退役异步读回并清掉旧帧，恢复同步首帧发布；首帧提交后才归还原生窗口。
eglDestroySurface/eglTerminate 在释放模块锁后把被销毁的 window surface 通知 `DirectPresentation`，
使 Activity 切走等生产者退役场景不依赖下一次 swap 交还窗口。
宿主窗口丢失、零尺寸、原生窗口错误只影响呈现状态，不映射为 guest EGL 错误或终止游戏。
原有 backing swap、buffer queued、PaceEglSwap/FramePacer 与 Clock 的调用次序不变。

GPU 呈现同时收到一次性像素请求时，在本次 swap 的 guest draw backing 上、默认读 FBO 绑定且
MSAA 已解析的相同接缝提交读回，再恢复 guest 绑定并返回；下一帧绘制不能改变已排入 PBO 的像素。
复用原 ReadRgba8/AsyncAngleReadback 的方向及 RGBA/RGB888 IOSurface/RGB565 EGLImage 转换，
不读取宿主输出窗口 surface，浮层因此不进入像素。结果只经 FrameService 交付消费者，
不再次上屏、排队 holder 像素或通知 buffer queued。失败不影响已成功的 GPU 呈现。
