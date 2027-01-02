# 模块：OGPlay 兼容性测试

## 职责

以普通 Android APK 执行可判定的能力探针。界面供人查看、筛查和重跑，JSON 与 `OGProbe` 日志供宿主自动汇总。

## 公共边界

- 版本号写在 manifest 与 `ProbeSession`，两处同步修改；包信息探针据此校验，报告中的版本变化后旧进度和旧报告不再沿用。
- `org.ogplay.probe`，manifest 声明 minSdk 9、targetSdk 19，验收目标为 API 19、`armeabi-v7a`。首页 Activity 声明竖屏；辅助测试 Activity 保留各探针要求的方向行为。
- Java 7 和 framework 控件，英文和简体中文资源随设备配置切换；探针分类名称与分类通过计数固定使用英文。原生探针使用 NDK，静态链接 libc++。
- 探针按设备、服务、运行时、加密、存储、媒体、图形、UI 和原生分类。断言依据 API 19 的实现语义、独立来源的一致性和 runner 下发的配置。Crypto 通过公开 JCA 接口校验，provider 名作为观测，服务清单使用 `info`。
- 默认运行的网络探针仅连接 127.0.0.1 并查询 localhost。访问公网或要求断网的 `network.*` 只在 autorun 的 `network`
  为 `allow` 或 `disabled` 时注册，不进入基线。隔离自检同样由 autorun 显式启用。
- SDK/NDK 经参数或环境变量定位。APK、签名密钥和生成物集中在 `out/`。
- 主 APK 保留 aapt2 生成的资源表。两个固定资源包以 STORED 方式内嵌，包含同一 marker。`runtime.resources.table_control` 加载清零样本，`runtime.resources.aapt2_typespec` 加载新版 aapt2 原始样本，检测宿主是否接受 API 19 读取时忽略的 res1。构建验证两份样本的 res1 和 ZIP 存储方式。静态 libc++ 的 abort 消息在旧 libc 上写入 stderr。

传感器实时页为独立 MotionActivity，供 AVD/真机交互检查 Java/NDK 同源运动输入和方向换轴；
约 2 Hz 的 OGMotion JSON 日志是观测通道，不新增探针 ID 或修改报告/基线。页面暂停或手动停用时释放 Java/NDK 订阅。

### 网络测试

`network.*` 与首页的 NetworkActivity 共用 NetworkTest，判据以 API 19 行为为准，不按宿主平台放宽。联网组比较直接请求与
WebView 的结果：直接请求成功而 WebView 失败才判失败，两者都不可达时为 skip。离线组要求立即失败，不等超时。
证书错误一律取消，不算加载成功。API 19 的 HttpClient 不发送 SNI，公网 HTTPS 服务器可能因此拒绝，故其 HTTPS 结果只记录在 observed，
不参与判定。预置地址须支持 TLS 1.0 且根证书在 API 19 系统库中，否则真机基准无法通过。

页面可检测任意 http(s) 地址，按当前连接状态选择联网组或离线组，不改变 `report.json`、检查点和基线。结果按报告结构写入
`OGPlayProbe/network.json`，可供 `probe_tests.py diff` 使用；每步另有一行 `OGNet` JSON 日志。两者只记录协议和主机名，不记录完整地址与正文。

### 崩溃测试

首页“崩溃测试”供检查宿主的崩溃记录与诊断反馈：选择后在主线程抛出未捕获的 `IllegalStateException`，或在 `libogprobe.so`
中写空指针（SIGSEGV）。它是 Probe 自身的故意错误，不占用探针 ID，不写入报告、检查点或基线，测试运行中禁用。
runner 的崩溃续跑仍由 `selftest.crash` 覆盖。

### xHook

`native.xhook.strlen` 按需加载由 `third_party/xhook` 中的 [上游 C 源码](https://github.com/iqiyi/xHook) 构建的 `libxhook.so` 和独立的
`libogstrlen.so`。只替换后者的 `strlen` 导入，构建时验证 ARM PLT 重定位。同步刷新后，回调调用保存的原函数并将返回值加倍，
再显式注册原函数并刷新以恢复调用。`xhook_clear()` 只用于清理注册和缓存。首页入口复用单项执行与报告。
默认保护下注册成功但刷新失败时，`observed.without_sigsegv_protection` 记录关闭保护的对照，不改变主判定。
此项只覆盖同步 PLT 替换、原函数回调和恢复，不触发真实的 SIGSEGV。

### 3D 性能测试

独立横屏 `BenchActivity` 不占用探针 ID，不写入兼容性报告与基线。它的用途是给 CPU 后端、宿主调用和图形路径的
优化提供接近真实 3D 游戏的参照，因此负载由成熟库和常见引擎写法构成，不放入只为增加指令数的空转循环。

场景代码在单独的 `libogbench.so`（C++17、静态 libc++），探针库不依赖 GLES。`samples/probe/third_party` 子模块
（[OGPlay-probe-deps](https://github.com/poping520/OGPlay-probe-deps)）固定 LuaDist 的 Lua 5.1.5、Bullet 3.25 与 Recast/Detour 1.6.0 中
参与编译的源码，内容与上游一致，适配只写在 CMake 中。它们只编入 `libogbench.so`，不进入 OGPlay 本体。
CMake 将原版 `luaconf.h.orig` 复制到构建目录作为 `luaconf.h`。引擎层与物理库编译为 A32，其余编译为 Thumb-2，
两种指令集的动态占比大致各半。负载分层如下。

- Lua 驱动镜头、交通、人群、空战与事件。`assets/bench/scripts/director.lua` 按帧序号控制 8 个镜头，
  在切镜前后插值各镜头的 `look`，通过 `bench.post` 传入光照、雾和后处理参数。
- native 游戏线程执行 Bullet 刚体、约束与布料、Detour 寻路与避让、车流、战机、粒子、剔除排序和渲染包，
  并与 2 个 job worker 分担动画混合和机甲的 CPU 蒙皮。市民使用 GPU 蒙皮。
- `codegen.*` 在运行时生成 ARM 转向代码并随行为切换改写桩，经 `cacheflush` 生效，覆盖宿主的自修改代码路径。
  生成器属于 guest 程序，与 OGPlay 本体不用 JIT 的约束无关。
- GL 线程执行静态与动态阴影、主场景、云层与粒子、透明、bloom、景深与合成，使用 ETC1 贴图和每帧缓冲上传。
  场景以 `sqrt(c / 6)` 存储 HDR 颜色，合成时恢复线性强度，再做色调映射与调色。
- Java 负责 GLSurfaceView 循环、SpriteBatch HUD、无人机群集与 JNI。OpenSL ES 线程合成音频。

正常播放时，GL 线程每帧请求游戏线程模拟并等待同帧渲染包，拿到后才提交绘制，各层耗时计入同一帧。
内部渲染尺寸固定为 1280×720。模拟和镜头按帧序号推进，2400 帧一轮，轮首重置世界与脚本。
第 1 轮预热，分数取随后各完整轮 FPS 的算术平均。
每秒和每轮分别输出 `OGBench` JSON（`ogplay.bench/3`，`kind` 为 `second` 或 `pass`）。
Intent extra `suite=N`（或 `bench.json` 的 `suite`）改为单独运行脚本、物理、人群、动画、粒子和动态代码各 N 次，
以一行 `kind=suite` 输出各项耗时中位数，用于判断优化作用在哪一类代码，不参与跑分。

负载常量集中在 `bench/config.h`。已发布的负载变化时同步递增 `kWorkloadVersion` 和 Java 的
`BenchNative.WORKLOAD_VERSION`，只比较相同 `workload` 的结果。guest 内分阶段耗时取 CLOCK_MONOTONIC，
在 OGPlay 上随虚拟时钟成段推进，仅作参考。调整负载时保持以下特征，它们决定基准对真实游戏的代表性：
全部线程每帧约 1000 万条 guest 指令；覆盖一半动态指令需要 1500 条以上不同指令，覆盖九成需要 1 万条以上；
主线程单个 native 循环不超过 5%；快速宿主调用每帧数千次。

`BenchActivity` 的 Intent extra `hud` 支持 `compact`（默认）、`full` 和 `off`。指定整数 `frame`（0–2399）
进入定格预览，逐帧推进模拟与相机历史，只绘制目标帧，不参与跑分。首页可从外部存储的
`OGPlayProbe/bench.json` 读取预览参数，可选的 `next` 数组按点击依次推进到严格递增的后续帧。
预览通过 `OGBenchShot` 报告目标帧与镜头编号。

`assets/bench/` 由 Blender 脚本经 `tools/bench_assets.py` 生成并写 manifest，产物随仓库保存，APK 构建按 manifest 校验。
API 19 Bionic 未导出而静态 libc++ 与 Lua 引用的符号由 `bench/api19.cpp` 在库内补齐。

## 不变量

- 探针 ID、scope、调用描述符和状态词是报告接口。JSON 报告为 `ogplay.probe.report/1`，键序固定，结果按 ID 排序。
- 使用具名组合判据的探针在 `observed.failed_checks` 中按判据顺序记录失败项，通过时为数组 `[]`。
- `services.*.api` 探针用 ApiSweep 逐个调用服务方法：`observed.calls` 以 `类名.方法[标签]` 记录每次调用的返回摘要或异常，`failed_calls` 列出意外抛出的调用。任一调用意外抛出时状态为 error，异常字段为第一个抛出的原因；仅判据不满足时为 fail。期望异常（如未加锁释放 WakeLock）只在判据中检查；观测项（如未声明权限的写操作）只记录不判定。设备与用户标识只记录是否存在和长度。调用过的方法追加到 `api`，供 runner 关联 ledger。
- 外部存储的 `OGPlayProbe` 目录保存 autorun、报告和续跑数据。有 `autorun.json` 时自动执行，按相同 session 和安装实例续跑，保留 filter、exit 和 selftest 语义；没有时只恢复展示，等待用户开始。手动运行中断后提示探针 ID，由用户选择继续（活动项记 crash）或重新开始。完整报告或可恢复的逐项结果供首页展示上次汇总。
- 报告根层可选 `completed_at_ms` 为完成时的 Unix 毫秒时间戳，不改变 environment 或各探针结果；完成时间也保存在批次 plan 中，供只剩逐项结果时恢复；旧数据缺失此键时用报告或完整结果日志的文件修改时间展示，时间源不可用时显示“—”。
- 设备信息页进入和刷新时在后台只读采集 framework、procfs/sysfs 及共享的设备读取方法，不依赖探针 observed，也不写入报告 environment。分区独立捕获失败；GL 复用 EGL pbuffer 读取与 finally 释放。卡片为主，原始 JSON 和扩展列表默认折叠；行值可长按复制，剪贴板不可用时提示。
- 写入运行检查点后才执行探针。结果先同步并原子替换，再推进检查点。worker 超时放弃该线程。主线程超时先保存结果，再退出进程以便续跑。
- 单条日志最长 3500 UTF-8 字节。详细异常和大对象优先保留在磁盘报告。
- runner 的 ledger 关联是按描述符、服务名或异常证据的候选匹配。采样结果与各次启动的日志和 run-report 一同归档。

## 验证

构建、配置矩阵、隔离自检和单调基线入口见 [样例 README](README.md) 与 [Probe 操作手册](../../docs/playbook/PROBE.md)。
