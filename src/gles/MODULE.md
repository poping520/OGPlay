# 模块：gles

## 职责

提供 guest EGL/GLES 边界库、IDL 代码生成和 ANGLE 接入，维护可查询的 GPU 指标。

## 公共 API

- `AngleBackendCandidates`：给出 Windows D3D11→Vulkan、Linux Vulkan、macOS Metal
  的稳定硬件顺序，三平台末位软件候选均为 ANGLE Vulkan/SwiftShader。
- `SelectAngleBackend`：依据显式探测结果与 automatic/hardware-only/software-only 偏好
  选择候选；没有可用候选时返回空值。
- `AngleBackendName`：输出可用于配置、日志与 Agent 查询的稳定 renderer/device 名称。
- `EglApi`：不泄漏原生 EGL 类型的最小调用面；生产实现转调 ANGLE，测试可注入确定性
  失败。调用方必须保证 API 对象比使用它的 `EglLifecycle` 存活更久。
- `EglLifecycle::CreatePbuffer`：创建 ANGLE display、RGBA8+D24S8 EGL config、指定 ES 版本
  context 和 pbuffer surface 并设为当前；可传入同 display 的 native share context，
  `NativeDisplay/NativeContext/NativeSurface` 只向上层 EGL registry 暴露强类型整数 identity，
  不向 guest 泄漏 host 指针；`EglContextInfo` 暴露实际 EGL 版本、后端和尺寸事实。
- `EglLifecycle::{ReleaseCurrent,BindCurrentOnCallingThread}`：显式释放并在受控调用线程
  重新绑定同一 context/surface，供 host-managed surface 的 GL currency 合法接力。
- `AngleFrame`：在独占的真实 ANGLE pbuffer 上执行 viewport/color/depth/stencil clear、
  depth-range、line/polygon/stencil scalar state、shader/program、buffer allocation/subrange、
  texture、framebuffer/renderbuffer 生命周期与附着、vertex/uniform、query/state、draw 与
  局部 readback 调用，并以 `GlesApiError` 保留原生 GL error code，供上层回送 guest；以
  受检 RGBA8
  全帧 readback 输出左上原点的确定帧；每个原生 GLES 调用都检查错误。
  `IsCurrentOnCallingThread` 查询实际 ANGLE current Context identity，不绑定 Context 或改变所有权。
  ANGLE Metal 的独立 EGL_READ drawable 由默认 framebuffer 的 ReadPixels/CopyTexImage2D/
  CopyTexSubImage2D 调用局部绑定读 Surface，成功或异常后恢复 draw/read；用户 read FBO 不切换。
- `etc1_codec`：为 ROM ETC1 提供 API 19 块与图像编解码、PKM 头处理。非法差分颜色按 AOSP ETC1 算法截取低 5 位，独立于 GLES 上传使用的 `DecodeEtc1Rgba8`。
- `DecodeEtc1Rgba8`：按 Khronos ETC1 64-bit block 规范解码 individual/differential、flip、
  modifier selector 与边缘部分块，输出受检 RGBA8；尺寸、压缩长度和非法 differential
  color 明确失败。
- `DecodeAtcRgba8`：以固定版本、原样 vendor 的可移植 RGB block decoder 与 alpha 适配层
  解码三种 ATC 格式为 RGBA8；块布局/字节序/精确长度/溢出受检，输出受 64 MiB 搬运预算
  约束。ANGLE 上传共用紧密 unpack scope，PBO 经有界回读，失败恢复绑定；禁止的 ATC 子图
  操作保留 GL_INVALID_OPERATION。扩展与压缩格式数组/计数/查询长度同时发布，见“压缩纹理格式族”。
- `DecodeDxtRgba8` 按 [EXT_texture_compression_s3tc](https://registry.khronos.org/OpenGL/extensions/EXT/EXT_texture_compression_s3tc.txt)
  将 DXT1 RGB/RGBA、DXT3、DXT5 解码到调用方提供的紧密 RGBA8 缓冲。按层独立计算块数，精确校验输入输出长度，
  仅裁剪边缘块。DXT1 三色模式索引 3 的 RGB 结果为不透明黑，RGBA 结果为透明黑。
- `DecodePvrtc1Rgba8`：以薄适配层调用固定 commit、原样 vendor 的 PowerVR Native SDK
  `PVRTDecompressPVRTC`，解码 PVRTC1 2bpp/4bpp RGB/RGBA；适配层验证二次幂尺寸、最小
  编码面、精确压缩长度、输入对齐和所有大小溢出，并输出受检 RGBA8。
  PowerVR vendor 源码、头文件与 license 必须保持上游逐字节哈希；项目差异只能进入薄
  adapter，不得复制、改写或维护第二份 PVRTC 解码算法。
- `CreateNativeAngleEglApi`：ANGLE 启用时创建真实 API；关闭时明确抛出 unavailable，绝不
  回退系统 EGL。
- `data/gles/*.json`：GLES 边界的声明式单一事实源；每个指针显式声明方向、可空性和
  长度表达式，函数名唯一且稳定排序。
- `tools/generate_gles_api.py`：严格验证 IDL，并确定性生成 `ParameterSpec` / `FunctionSpec`
  C++ 目录；构建与测试均检查生成物没有漂移，并与固定 ANGLE `GLES/gl.h` / `gl2.h`
  分别核对 GLES1.1 core 145 项与 GLES2 core 142 项入口集合。
- header subset 模式只允许目录声明固定 header 中真实存在的入口，用于隔离的标准扩展
  catalog；GLES1 扩展目录覆盖 `GL_OES_matrix_palette` 4 项与 `GL_OES_mapbuffer` 3 项。
  可选 `thunk_id` 在名称排序事实源中固定追加入口的分派顺序，必须全量、唯一且从零连续。
- `GuestBuffer::Prepare`：input 由单次 Read 完成验证与复制；output/inout 在 ANGLE 前取得
  带映射世代的 write preflight 并建立有大小上限的宿主暂存；输出只能显式 `Commit`，
  映射未变化时不得重复验证，变化时必须重新验证并 fail closed，对象不可复制。
- `PrepareGuestInput`：对重复 input 搬运复用调用方暂存高水位容量，返回精确长度 span；
  每次调用仍由单次 Read 完整验证并重新读取 guest 内容，禁止把暂存容量复用误作内容缓存。
- `GlesDispatchTable`：从生成目录提供 142 个稳定 GLES2 thunk ID、精确名称/形状查询和
  显式 handler 绑定；未绑定调用抛错并累计可查询线程命中。
- `GlesFunctionCount/FindGlesFunction/DescribeGlesFunction`：以显式 API 选择查询隔离的
  GLES1/GLES2 生成目录；`GlesDispatchTable` 可为任一 API 独立记账未绑定调用。
- `PrepareGles2Call`：按生成参数目录求值字面量、标量、常量乘法和有界 C 字符串，换算
  元素字节并创建 `GuestBuffer`；复杂表达式经 `GlesLengthResolver` 显式注入。
- `GlesTransferState`：保存上下文级 pack/unpack 对齐、array/element buffer 绑定及动态查询
  形状；解析像素、索引和常用查询长度（包括 GLES2 cube-map binding query），并把缓冲
  对象偏移与 client array 标为 deferred。
- `MakeSupersampleLayout` / `ResolveSupersampledRgba8`：验证 1..4× 渲染尺寸并用确定性
  RGBA8 box filter 还原逻辑帧；拥有型 1× readback 原样转移存储，不重复逐像素 resolve；
  NativeActivity pbuffer、viewport、swap 与 CLI 已接入。
- `OGPLAY_ENABLE_ANGLE`：默认开启；启用时只接受清单校验通过的预编译 SDK，并导入
  `ANGLE::EGL`/`ANGLE::GLESv2`。构建后把 SDK `bin/`（含 SwiftShader ICD）暂存到可执行
  文件旁；macOS 额外拷贝 `lib/libEGL.dylib` 与 `lib/libGLESv2.dylib`，因其 install name
  为 `./…`，必须与 ctest 工作目录中的可执行文件同目录。
- `OGPLAY_ANGLE_SDK_ROOT` / `OGPLAY_ANGLE_SDK_CONFIGURATION`：指定平台化 SDK 根目录和
  release/debug 包；CMake 自动匹配宿主平台/CPU并验证所有声明文件。
- `third_party/angle-prebuilt/tools/`：由独立仓库拥有源码构建、SDK 打包和发布自测；OGPlay
  只通过固定 submodule commit 获取工具自测和已发布产物，不拥有生产脚本。
- `third_party/angle-prebuilt`：独立公开仓库的浅 submodule；提供逐字节清单校验的共享头、
  Windows/Linux x64 与 macOS x64/arm64 SDK，不初始化 ANGLE 源码。平台清单中的 GN 参数
  是 SwiftShader 是否可执行黄金帧的唯一构建事实。

## 不变量

- 宿主私有 buffer 名只取保留高位区间 `[0xF0000000, 0xFFFFFFFF]`，删除成功后回收；
  guest 名字不得落入该区间，区间以外的 guest 名字原样传递，不做转换。
- GLES 语义与能力来自 ANGLE，边界函数由 IDL 生成。
- `GlesApiError` 只表达原生 GLES 状态机错误；guest 内存、搬运、生命周期和宿主逻辑故障
  使用原有异常类型，调用方不得把两类失败混为 `glGetError`。
- ETC1 上传优先使用 ANGLE 原生 `GL_OES_compressed_ETC1_RGB8_texture`，其次使用其显式
  lossy-decode 扩展；两者都不可用时才由通用 ETC1 解码器转为 RGBA8 后调用 ANGLE
  `glTexImage2D`。其他压缩格式不得借此伪造支持。
- PVRTC1 上传优先使用 ANGLE 原生 `GL_IMG_texture_compression_pvrtc`；无原生扩展时，
  在兼容策略允许且官方 2bpp/4bpp 软件解码器真实可用时向 guest 发布该扩展，并转为 RGBA8 调用
  `glTexImage2D`。未知压缩枚举不走该回退。
- `glCompressedTexImage2D` 的 `data` 为 NULL 时按驱动惯例只分配该级存储：以 `imageSize` 字节的
  零块走同一上传路径，格式与大小校验不变；`glCompressedTexSubImage2D` 的 `data` 仍为必填。
- IDL 标量不得携带搬运元数据；所有指针必须具有 direction/nullable/count，禁止生成器
  猜测 guest 内存长度。
- GLES1.1/GLES2 core 目录必须分别与固定 ANGLE 头文件的 145/142 个入口完全一致；
  GLES3 delta 目录必须与 API 19 `gl3.h` 相对 `gl2.h` 的 104 个新增入口一致，并保留
  64 位整数、sync identity 与二级指针 ABI 形状；扩展
  子集目录中的每个函数也必须存在于固定 ANGLE extension header；
  API-specific namespace 不得混淆函数 ID；二级指针保留
  indirection，宿主指针返回使用专门返回类型，禁止按 32 位标量误传。
- thunk ID 只在所选 API 的有序生成目录内有效；分派前必须验证参数槽数量，handler 不得
  在分派锁内执行。
  GLES2 扩展由独立 subset 目录发布，保持 core 完全集合与编号不变；OES mapbuffer 三项
  供 boundary 进行 guest mapping，AngleFrame 的 range/flush compatibility 只调用
  native ES3 core 或实际支持的 ES2 EXT，不发布宿主地址给 guest。
- 未绑定 GLES 调用必须记录函数、thunk、命中数与 first/last guest thread 后明确失败。
- 长度求值器不是通用脚本引擎；负数、未知标量、乘法溢出和缺失 resolver 必须在任何
  handler 前失败。二级指针的顶层数组元素固定为 32 位 guest 指针。
- VBO/element buffer 等由 GL 状态决定的地址只能由 resolver 显式标记 deferred，禁止把
  buffer offset 当 guest 地址读取；nullable null 不触发宿主分配或大小限额。
- 像素搬运按调用的真实参数位置读取 width/height/format/type；二维行对齐只作用于相邻
  行之间。未知格式、类型、查询形状、负数或长度溢出必须在 native 调用前失败。
- 动态查询和 uniform 输出长度必须由对象发现路径登记；状态更新先完整验证再提交，失败
  不得污染已有 pack/unpack、buffer 或形状事实。
- shader 源码段数、单段/总字节和符号名必须在宿主分配或 ANGLE 调用前有界；显式长度
  保留内嵌 NUL，负长度按 GLES 规则读取有界 C 字符串。
- buffer/texture 名称数组和资源数据必须通过声明式调用准备器搬运；null 数据只表达
  ANGLE 侧分配，像素字节数由当前 unpack alignment 与真实格式/类型共同解析。
- framebuffer/renderbuffer 名称数组必须完整预检和搬运；绑定、存储、texture/renderbuffer
  附着、完整性查询及 mipmap 生成必须转发当前 ANGLE context 并立即检查原生错误。
- buffer subrange 的 guest offset/size 必须非负，输入 payload 先完整预检再调用 ANGLE；
  `AngleFrame::BufferSubData` 只接受拥有精确长度的受检 span，并立即检查原生错误。
- `AngleFrame::ReadBufferRange` 从当前绑定的实际 Buffer 有界回读，不改变绑定；拒绝
  越界、超搬运预算及已映射对象，返回前解除内部映射。ES2 要求宿主
  `GL_EXT_map_buffer_range`，ES3 使用 core mapping；不向 guest 扩大扩展声明。
- boolean/float、buffer、texture、framebuffer attachment 与 renderbuffer parameter query
  必须调用对应的真实 ANGLE API；输出 storage 在 native query 前完整预检，只在成功后提交。
  compressed/copy texture 继续复用统一 ETC1/PVRTC fallback，不能绕过当前 context。
- vertex pointer 在绑定 array buffer 时把 32 位 guest 值解释为 VBO offset；client array
  延迟到 draw，按实际索引范围经内部 VBO/EBO 暂存后再进入 ANGLE。uniform vector/matrix
  数组按 IDL 形状完整搬运后再转换为宿主标量；shader/program active-variable 与 info-log
  查询来自真实 ANGLE 对象并保留截断/NUL 语义。
- program link 成功后必须枚举真实 active uniform，并按每个 array element location登记
  scalar/vector/matrix/sampler value count；API19 `GL_OES_texture_3D` 的
  `GL_SAMPLER_3D_OES` 与外部纹理 `GL_SAMPLER_EXTERNAL_OES` 同为单值 sampler，
  不得按未知 uniform type 拒绝成功链接；relink/delete
  清除旧 shape。attached shader、source、precision、
  uniform 与 vertex attribute query 使用对应 ANGLE API；`glShaderBinary` 不消费 native GL error，
  unsupported 必须由后续 `glGetError` 原样观察。
- integer query 与 readback 输出必须先按 IDL/transfer state 预检；统一 context 已拥有的
  logical viewport/scissor 与 target-aware texture binding query 从 shared guest state 返回，
  其他 native state 再调用 ANGLE。draw indices 在绑定 element buffer 后作为 offset，未绑定
  则按 guest 索引完整搬运。查询字符串必须来自 ANGLE 并复制到只读 guest 页，禁止返回
  宿主指针或伪造固定文本。
- `AngleFrame::DrawArrays` 直接转发 ANGLE；client staging 由 runtime boundary 在调用前完成。
- texture subimage 像素必须先按 unpack alignment 与真实 format/type 预检，再调用 ANGLE。
- guest 内存参数先验证再搬运；GL 状态可供 Agent 查询。
- GLES1/GLES2 共用的无指针标量状态必须直接进入同一个 ANGLE context；boolean、signed
  integer 与 float 各自保持 JNI/A32 位型，原生 GLES 错误不得被宿主缓存掩盖。
- depth range、line width、polygon offset 与 stencil function/mask/operation 由 `AngleFrame`
  直接调用 GLES2-compatible ANGLE 入口；所有调用必须立即检查原生错误。
- blend color/equation、sample coverage 与 flush 同样直接进入 ANGLE；`glFlush` 只提交待处理
  GL 命令，绝不拥有 surface present、readback 或帧序号推进。
- input 只读 guest，output 不得为初始化暂存而读取 guest，inout 必须同时预检读写；任何
  native 调用前必须完成全区间验证，输出回写不得依赖析构副作用。
- 平台探测事实由下层注入；gles 模块不使用平台宏，也不直接依赖平台 SDK 类型。
- EGL 创建严格遵循 display→initialize→config→bind API→context→surface→make-current；
  失败按已完成阶段逆序回滚，成功析构按 unbind→surface→context→terminate 清理。
- host-managed pbuffer 的默认 framebuffer 必须明确请求 RGBA8、24-bit depth 与 8-bit
  stencil；不得让已启用的 depth/stencil test 因缺失 attachment 静默失效。
- ANGLE backend 选择一般经 `EGL_EXT_platform_base` 的 `eglGetPlatformDisplayEXT` 与 `EGLint`
  属性表进入，使用空 `void*` 表达默认 native display；不依赖部分平台包未实现的 EGL 1.5
  core 同名入口，也不把平台相关的 `EGLNativeDisplayType` 泄漏给扩展入口。唯一例外是下述显式 DXGI Vulkan 设备，
  UUID 地址必须通过指针宽度的属性传递。Vulkan
  缺省声明 `EGL_PLATFORM_VULKAN_DISPLAY_MODE_HEADLESS_ANGLE`，显式可窗口化模式按下文选择。Linux SDK 随包
  交付 Vulkan loader；SwiftShader 请求在 display 初始化临界区以清单限定 loader 并使用
  hardware device attribute，临界区结束后必须恢复调用方环境，且真实 renderer 与
  `EglContextInfo` 都必须保持 SwiftShader 事实。非法的 renderer/device 组合必须在任何
  原生调用前明确失败。
- EGL 错误保留失败操作和原生错误码；无 ANGLE 的构建必须明确不可用。
- ANGLE 原生 `glReadPixels` 必须在边界内输出 `ImageView`/SDL 所需的顶部首行；支持
  `GL_ANGLE_pack_reverse_row_order` 时由驱动直接反向打包并恢复既有 pack 状态，否则
  在宿主内翻转，禁止把坐标系差异泄漏到每个消费者。`glReadPixels` 自身的同步语义已足够，
  全帧 readback 前不得额外强制 `glFinish`。
- 呈现读回（`ReadRgba8` 与 `AsyncAngleReadback::Enqueue`）经 `PresentationReadScope` 取源：非 packed、
  非多重采样的 RGB565 默认读 surface 先在 GPU 上 blit 到私有 RGBA8 framebuffer（ES3 core 或
  `GL_NV_framebuffer_blit` + `GL_OES_rgb8_rgba8`），再按 RGBA8 直读，避免驱动逐像素 CPU 转换；
  guest 读绑定非 0、后端拒绝或缺扩展时保持直读并对该 context 不再尝试。renderbuffer 名字附着后即删，
  scissor/discard/draw/renderbuffer 绑定原样恢复，读绑定在 scope 结束时复位为 0。
- `AsyncAngleReadback`：显式实时窗口优化，Metal/Vulkan + 实际 PBO/map/EGL fence 能力才启用，D3D11 未验证前保持同步。
  两个私有槽各 ≤64 MiB；producer 只读当前 framebuffer、插入 fence 并 flush，collector
  在内部共享 context 等待完成、map/copy。两槽占用时背压，末帧不依赖下一次 swap。
  此宿主 context 不进入 guest registry、不调用 guest；同步 ReadRgba8/ReadPixels 保持原样。
  Stop 唤醒 producer/有限 fence 等待并 join，私有对象/context 在 collector 线程释放。
  NativeContext/Surface/尺寸身份必须匹配；pack 状态及方向完整恢复，错误显式传播。
- Metal 全帧呈现 readback 在 ES3 或 NV PBO/map 扩展满足时可通过私有 pack buffer
  读回并同步 map/copy；buffer 在本次调用内释放，pack binding/alignment/row/skip/reverse
  状态完整恢复，不改变 guest `glReadPixels`、输出像素、方向或完成语义。
- 超采样尺寸、输入字节数和布局必须完整匹配；resolve 使用整数求和与固定四舍五入，
  禁止因宿主浮点或图形驱动产生黄金帧漂移；拥有型 1× resolve 必须保留输入存储。
- GLES dispatch table 只允许在初始化阶段绑定；`Seal()` 发布不可变 handler 表后，
  已绑定调用直接读取 slot 且不获取互斥锁，未绑定调用仍须加锁记账并明确失败。
- SwiftShader 只能作为 ANGLE Vulkan 软件设备使用；hardware-only 不得静默回退软件。
- ANGLE 源码只存在于维护者本地 `angle-prebuilt-repo` 工作区，由该仓库构建脚本固定 commit；
  普通消费端使用独立预编译浅 submodule，清单、平台或哈希不匹配时明确失败，不静默降级
  为源码或系统 EGL/GLES。
- 平台包与共享头清单必须使用同一 ANGLE commit；Git checkout 不得转换任何清单覆盖文件
  的行尾，避免内容逻辑相同但 SHA-256 不同。
- ANGLE GN 参数关闭测试、Null、OpenGL 和 WebGPU 后端；保留各平台既定硬件后端，
  Linux/macOS 同时构建 SwiftShader，Windows/MSVC 的 SwiftShader 留给独立 Clang 产物。
- Windows 禁用 Chromium 自带 libc++，由 MSVC 使用其原生标准库，避免混用编译器 ABI。
- ANGLE 版本必须同时满足项目后端需求与三平台既有工具链；升级 commit 前先验证其固定
  Chromium build 依赖要求，不以静默安装系统 SDK 的方式追随上游。

## 禁止

- 不手写 per-function GLES→桌面 GL 转译。
- 不把 `glFlush` 当 present，不伪造扩展或静默 no-op。

## 测试

`tests/gles/` 契约测试及软件后端黄金帧。


## 对象和搬运契约

- guest registry 保留有界 RGBA/RGB888/RGB565 配置，选择条件不能改写实际属性。RGB 优先用原生
  config；Metal 经 HAL 客户端存储及 ANGLE GL_RGB 表面导入，alpha 位数/读回由 ANGLE 保证。
  无真实 backing 不发布 RGB，客户端 RGB 表面拒绝 texture binding；见 ADR-0090。
- `EglDisplayResources` 共享 display/config；`EglSurfaceResources` 独立拥有像素存储；
  `EglLifecycle::CreateContext` 创建唯一 native Context，`BindSurfaces` 绑定 draw/read。
  `MarkNotCurrent` 仅清除旧对象的 currency 记录，不能解绑已经切换到的新 Context。
- native display initialize/terminate 按实际句柄计数；KHR sync/image 与 texture pbuffer
  调用真实 ANGLE，失败保留 native error，不接受 Android guest native-buffer 裸指针。
- `StateQueryCount` 统一向量和变长查询；uniform 查询每次从当前共享 program 元数据取得
  真实宽度，避免跨 Context/relink/binary 后的旧 shadow 长度导致越界。
- ES3 所有 core buffer target、2D/3D PBO offset 和 pack/unpack row/skip 均有明确分支。
  guest readback 只提交像素行，保留 padding；内部呈现和压缩解码暂时使用紧密 host 布局，
  完成后恢复 guest pixel-store/PBO 状态。
- 依据 [ADR-0063](../../docs/adr/media.md#adr-0063)。验证在 boundary integration 的
  `BND34*`、原 EGL/GLES/ANGLE 定向用例与 catalog gates；不宣称完整 Android 窗口系统。

RGB565 扩展见 ADR-0106：精确 native config 优先；原生候选优先保留模板位数、再保留
深度位数，不因驱动排序丢弃已有 D24S8 backing。Metal fallback 经 HAL 真实 B5G6R5
纹理与 ANGLE EGLImage 导入，私有 draw/read 默认 FBO 映射为 guest 0，FBO 名称隔离，
binding 查询归一化且不允许 guest 改写默认附件。存储独立于 Context/share group，
临时导入成功后才提交，失败恢复 binding/currency；探测实际 bit/量化/alpha 后才发布。
fallback 经真实导入探测可公开 D24S8（否则 D0/S0）；Surface 拥有独立 depth/stencil
Metal texture/EGLImage，非共享 Context 私有 FBO 导入同一内容。仅 GLES1
compatibility/GLES2，不支持 GLES3、texture binding/mipmap；见 ADR-0130。

`MultisampleCount(format)` 是 ANGLE_framebuffer_multisample/blit 的实际渲染、解析与读回探测结果。
`CreateContext(samples)` 使 guest framebuffer 0 的 draw 落在同格式多重采样 FBO（含 D24S8），read 仍为单采样
Surface；FBO 名称隔离与 RGB565 fallback 共用。Metal RGB565 fallback 的多采样颜色附件
在新建时清黑一次，避免空解析覆盖已初始化的 Surface；保留 guest 清屏色、写掩码和裁剪状态。
`ResolveMultisample` 不受 scissor 影响并恢复绑定，
读像素与 copy tex 自动解析，调用方在切换到其他 Context 前显式解析。仅 ES2 native Context。

`AngleFrame::UseExternalTexture` 在实际 current Context 上校验 expected display/context，提供
query/bind、紧密 RGBA→EGLImage→EXTERNAL_OES 上传及 detach 删除。图像尺寸/长度受检，
内部 2D texture/EGLImage 仅作存储导入，绑定后由 external sibling 保有存储；恢复 2D binding 和
unpack PBO/行状态。无 current、失配与缺 external 能力分别明确失败，不新建 Context 或改写 shader。

## 压缩纹理格式族

以 AngleFrame 首次 current 查询冻结的 CompressedTextureCapabilities 为事实：原生枚举与已实现的软件解码
形成 available，进程传入的 CompressedTexturePolicy 只能把它收窄为 published。策略由格式族与 astc 标志组成，
由 [session](../session/MODULE.md) 按 APK Manifest 的 `supports-gl-texture` 选定；没有选出单一厂商族时用设备预设的格式族，
预设也未指定才是 `all`：

| 格式族 | 选中条件 | 发布的厂商扩展 | published 格式 |
| --- | --- | --- | --- |
| `all`（默认） | 没有声明、只声明 ETC1、同时声明多个厂商族，或含未知扩展 | ETC1、PVRTC、ATC | 全部 available |
| `atc` | 只声明 ATC，可伴 ETC1、ASTC | ETC1、ATC | ETC1、ATC、调色板、GLES3 核心 ETC2/EAC |
| `pvrtc` | 只声明 PVRTC，可伴 ETC1、ASTC | ETC1、PVRTC | ETC1、PVRTC1、调色板、GLES3 核心 ETC2/EAC |
| `s3tc` | 只声明 DXT1/DXT3/DXT5/S3TC，可伴 ETC1、ASTC；或 Tegra 设备预设 | ETC1、DXT1、S3TC | ETC1、DXT1/3/5、调色板、GLES3 核心 ETC2/EAC |

ASTC 跨厂商，不是格式族：声明 LDR 或 HDR 即置 astc 标志，使 ASTC LDR 与任一族并存。各格式的来源：

| 格式 | 扩展 | 解码 |
| --- | --- | --- |
| ETC1 | `GL_OES_compressed_ETC1_RGB8_texture` | 原生，其次 ANGLE lossy decode，再次软件 |
| PVRTC1 | `GL_IMG_texture_compression_pvrtc` | 原生，其次软件 |
| ATC | `GL_AMD_compressed_ATC_texture` | 始终软件 |
| ASTC LDR | `GL_KHR_texture_compression_astc_ldr` | 由宿主 ANGLE 提供（含 Vulkan 内置软解），缺失时不发布，GLES1 不公布 |
| 调色板 | `GL_OES_compressed_paletted_texture` | 始终软件；扩展只向 GLES1 公布 |
| ETC2/EAC | GLES3 核心，无扩展 | 仅原生 |
| S3TC | `GL_EXT_texture_compression_dxt1`、`GL_EXT_texture_compression_s3tc` | 逐格式优先原生，其次软件；扩展名仅由 `s3tc` 族公布 |
| ASTC HDR | 不发布 | 无 |

- 扩展名、选中条件、软件解码、公布对象（GLES1 或 GLES2 起）与格式集合由同一张表给出，扩展只在其全部格式都属于 published 时发布。
  反向不成立：`all` 接受 S3TC 和宿主 ANGLE 提供的 ASTC 等格式，但未声明 ASTC 时不发布其扩展，也不公布 S3TC，以免优先探测 S3TC 的应用改变选择。
- DXT 支持 2D、立方体各面、显式 mip 级和 GLES3 二维数组。原生上传的 PBO 偏移直接转交 ANGLE；
  软件路径仅上传或更新时解码，单次展开受 64 MiB 搬运预算限制，恢复 unpack 与 PBO 状态。
  GLES3 不可变存储在软件路径使用 RGBA8。压缩子图起点须按 4×4 对齐，只有贴右边或下边时对应尺寸可不足整块。
  不支持体纹理、自动压缩或从压缩级生成 mipmap。
- D3D11 原生 BC1 只有一种 alpha 语义。宿主提供 ES3 时，DXT1 RGB 二维纹理使用原生压缩上传。
  固定 ANGLE 的 D3D11 通道映射不能覆盖全部立方体面和数组 mip 层，这两种目标的 DXT1 RGB 使用软件解码，
  宿主只有 ES2 时该格式也走软件。
- Vulkan 宿主提供 ES3 和两种原生 DXT1 格式时，二者共用 BC1 RGBA 压缩存储，避免切换基级时
  ANGLE 跨格式重建导致内容丢失。CPU 与 PBO 上传、子图和不可变存储使用同一映射，guest 仍按原格式校验。
  保留各级和各面的格式差异。基级立方体面格式不一致，或当前采样器需要的 mip 链混用 RGB 和 RGBA 时，
  仅在绘制期间给受影响的纹理单元绑定不完整纹理，结束时恢复绑定和活动单元。
- 上述共用 BC1 存储的路径按当前基级把 DXT1 RGB 采样映射中读取 alpha 的通道改为常量 1。
  参数查询返回 guest 设置的映射，切换基级或重新定义格式时重新计算。创建共享上下文用
  `AngleFrame::ShareContext` 同时传递原生句柄和纹理映射状态，纹理 0 由各上下文独立维护。
- 调色板纹理是 GLES 1.1 核心能力，不属于厂商族，任一策略都接受上传。按 Khronos 规范一次定义 `|level|+1` 级，
  索引按行补齐到字节；调色板项按自身的 RGB8/RGBA8/565/4444/5551 无损展开，guest 元数据记录展开后的
  GL_RGB/GL_RGBA。正 level、过短的 imageSize 与非零 border 返回 GL_INVALID_VALUE，较长的 imageSize 接受，
  非 2D target 返回 GL_INVALID_ENUM，压缩子图更新返回 GL_INVALID_OPERATION。
- 格式数组、数量、动态输出长度与 CPU/PBO 的 2D/3D 上传及存储校验共用 published；隐藏格式返回
  GL_INVALID_ENUM。
- 策略创建时固定，无 setter；共享/重建 Context 由上层传入同一策略，不读取 Profile。原生解码路径不受
  其他 Context 策略影响。

## 显式宿主适配器

`AngleBackend::adapter_luid` 可携带上层选定的非零 DXGI LUID，仅允许硬件 D3D11 或 Vulkan。
D3D11 display 通过 `EGL_ANGLE_platform_angle_d3d_luid` 指定。Windows Vulkan 通过 HAL 匹配设备和驱动 UUID，
经 `eglGetPlatformDisplay` 的 EGLAttrib 表传入 UUID 指针，并以 LUID 区分 ANGLE 的 display 缓存。
初始化后通过 EGL device query 取得真实 D3D11 device 或 Vulkan instance、物理设备与函数入口，
再经 HAL 查询实际适配器；
`EglContextInfo::host_device/AngleFrame::HostDevice` 保存独立于 guest GPU 字符串的宿主事实。
显式 LUID 与真实设备不符时清理 display 并明确失败，不能接受 ANGLE 默认设备回退。
同会话的 managed/guest display、呈现器及异步读回 collector 继承同一 backend 身份；
共享 context 不得重新按默认适配器选卡。未指定 LUID 的底层调用保留 ANGLE 原选择。

## 宿主窗口呈现

`EglDisplayMode` 由窗口上层显式注入，缺省 headless。受支持的实时可见原生窗口使用
`window` 配合 `AngleBackend::native_platform`：Vulkan 在 Android 选择
`EGL_PLATFORM_ANDROID_KHR`，X11 和 Wayland 分别选择 `EGL_PLATFORM_X11_KHR` 与
`EGL_PLATFORM_WAYLAND_KHR`，传入 SDL 窗口的原生 display。
系统 Vulkan 与显式 SwiftShader 使用相同窗口契约。Linux 未提供原生 display 时保持 headless。
D3D11 仅在 win32 原生平台窗口化；Metal 保留原 display 属性。
宿主窗口输出的 config 同时要求 WINDOW/PBUFFER_BIT。Linux X11 与 Wayland 的 RGB888、RGB565
源配置按 Vulkan 图像能力单独提供，只要求 PBUFFER_BIT，不用它们创建宿主窗口。
只有命中真实 RGB565 配置时才在浮层混合前按 5/6/5 UNORM 舍入到 8 位，与 CPU 读回一致。
Windows 硬件 Vulkan 窗口使用 ANGLE 默认 Win32 WSI，省略 native platform 属性。仅需 pbuffer 的会话仍显式选择 headless。
`WindowCapable` 与 `EglContextInfo::display_mode` 反映有效模式，不误用 Android 平台。隐藏、离屏与手动会话不改变 display。模式随 `EglContextInfo` 传递，异步读回 collector 必须继承生产者
模式和 `AngleBackend::native_display`，否则跨 display 的共享 Context 会失败。

`WindowPresenter` 在调用 guest swap 的同一宿主线程使用不共享的宿主 Context；它的 program、
shader、texture 和 buffer 与全部 guest share group 隔离，因此不用在 guest 名字空间生成对象，
也不扩大现有私有 buffer 高位机制。切回原 display/context/draw/read 后才返回，guest GL 状态与
错误留在原 Context。窗口 swap interval 固定为 0，不拥有 Clock 或 guest 帧节拍。

窗口 display 上，原生 config 允许时，内部 pbuffer 存储可绑定为纹理；guest 的 surface 属性
仍取 registry 原值。呈现前解析原有 MSAA，再把 pbuffer 直接绑定到宿主纹理，以锐利缩放的 quad
按 `FitDisplayRect` 绘制：源像素内部保持原色，只在跨越边界的一个输出像素内混合，整数倍与最近邻一致，缩小时为双线性；无中间整帧 FBO/CPU 搬运。Android、Windows Vulkan、X11 和 Wayland 已观察到 pbuffer 纹理的纵向
与原读回相反，采样显式翻转；Metal 的方向由 HAL 发布的目标事实指定。D3D11 的
RGBA8888/RGB888/RGB565 原生 pbuffer 均直接绑纹理，实测不翻转；不引入整帧 CPU 搬运。RGB IOSurface
在宿主内部绑定为纹理；packed RGB565 直接导入已有 EGLImage 为宿主纹理，生产者先 flush，
不产生整帧中间拷贝，也不扩大 guest texture-binding 支持。不具备采样入口的存储回到 CPU。
浮层只更新变化的预乘 RGBA 纹理（FPS 小块或含控制提示的整屏纹理）。与源图同密度的浮层使用同一锐利采样位置，避免独立缩放矩形
在非整数比例下移动字形；自带更高像素尺寸的浮层按未锐化的逻辑位置采样，尺寸等于输出时逐像素对应。

窗口 surface 在一次 Present 外始终不 current。维护回调只在当前 GL owner 线程运行，
看到原生窗口代际失效便销毁窗口 surface 并归还 attachment；线程换手前退役旧 attachment，
线程退出后由 owner 清理仍保活的非 current surface。有效目标在普通 guest 等待时一律保留
surface 和 attachment。Android 目标失效时，由失效线程经 `NativeWindow::Attach` 登记的回调在呈现器锁内退役；
由 owner 准备或固定像素尺寸的目标不在失效线程执行 EGL，仍按各平台的交接规则退役。
pacer/VM 锁等待和执行安全点处理失效请求。
维护不获取 VM、graphics 或 SDL 锁。宿主 GL/EGL 错误由上层记录并回退，不进入 guest error 槽。

Metal 目标显式要求在 owner 上准备：GL 线程排入异步任务后继续 CPU 读回，主线程创建
仅颜色附件的 window surface、初始化宿主 Context，并以无绘制的空 swap 应用 interval 0；此初始化不计
呈现。准备完成后由 GL 线程使用，主线程从不等待 guest。已发布 layer 的 bounds/scale 不变，
尺寸变化先失效并退役 surface 再发布下一代，因此 ANGLE 的尺寸检查不在 GL 线程修改 layer。

Windows HWND 目标携带每代固定像素尺寸，D3D11 以 `EGL_FIXED_SIZE_ANGLE`、EGL_WIDTH/HEIGHT
指定尺寸，Vulkan 直接取不可变子 HWND 的客户区大小。二者均创建仅颜色附件的 window surface，按 FitDisplayRect 留黑边。全部 EGL 操作在 GL owner，
UI 不切换此 display 的 Context；UI 只发布/失效 HWND，不能等待 GL。有效固定目标在普通
guest 等待时保留，失效后由 GL 安全点销毁并 Detach，随后 UI 才可重建 SDL 或销毁 HWND。
Win32 Vulkan 的 RGB888 配置若仅公布 RGBA 纹理绑定能力，内部采样按 RGBA 绑定，guest 配置和显式纹理请求不变。
Vulkan 子 HWND 上 RGB565 使用原生采样转换，保持与读回 blit 的位扩展一致。
Windows D3D11 原生 RGB565 pbuffer 的采样值在浮层混合前按 5/6/5 UNORM 舍入到 8 位，匹配
同步 ReadPixels 的输出，避免 D3D11 位复制扩展造成部分分量相差 1；不读取或复制整帧 CPU 像素。
D3D11 仍排除异步读回：固定 SDK 在 RTX 2060 的 ES2/ES3 提供 PBO/map，但未发布
`EGL_KHR_fence_sync`，不满足既有 collector 的同步契约；CPU 路径与按需捕获保持同步。
