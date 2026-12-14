# 模块：OGPlay 兼容性测试

## 职责

以普通 Android APK 执行可判定的能力探针。界面供人查看、筛查和重跑，JSON 与 `OGProbe` 日志供宿主自动汇总。

## 公共边界

- `org.ogplay.probe`，manifest 声明 minSdk 9、targetSdk 19，验收目标为 API 19、`armeabi-v7a`。首页 Activity 声明竖屏；辅助测试 Activity 保留各探针要求的方向行为。
- Java 7 和 framework 控件，英文和简体中文资源随设备配置切换；探针分类名称与分类通过计数固定使用英文。原生探针使用 NDK，静态链接 libc++。
- 探针按设备、服务、运行时、加密、存储、媒体、图形、UI 和原生分类。断言依据 API 19 的实现语义、独立来源的一致性和 runner 下发的配置。Crypto 通过公开 JCA 接口校验，provider 名作为观测，服务清单使用 `info`。
- 网络探针仅连接 127.0.0.1 并查询 localhost。隔离自检由 autorun 显式启用。
- SDK/NDK 经参数或环境变量定位。APK、签名密钥和生成物集中在 `out/`。
- 主 APK 保留 aapt2 生成的资源表。两个固定资源包以 STORED 方式内嵌，包含同一 marker。`runtime.resources.table_control` 加载清零样本，`runtime.resources.aapt2_typespec` 加载新版 aapt2 原始样本，检测宿主是否接受 API 19 读取时忽略的 res1。构建验证两份样本的 res1 和 ZIP 存储方式。静态 libc++ 的 abort 消息在旧 libc 上写入 stderr。

传感器实时页为独立 MotionActivity，供 AVD/真机交互检查 Java/NDK 同源运动输入和方向换轴；
约 2 Hz 的 OGMotion JSON 日志是观测通道，不新增探针 ID 或修改报告/基线。页面暂停或手动停用时释放 Java/NDK 订阅。

### 3D 性能测试

独立横屏 `BenchActivity` 不占用探针 ID，不写入兼容性报告与基线。场景代码在单独的 `libogbench.so`
（C++17、静态 libc++），探针库不依赖 GLES。Probe 通过 `samples/probe/third_party/lua` 子模块固定
LuaDist 的 Lua 5.1.5。仅 `libogbench.so` 编入 Lua 虚拟机与标准库，CMake 将原版 `luaconf.h.orig`
复制到构建目录作为 `luaconf.h`。负载分层如下。

- Lua 驱动镜头、交通、人群、招牌与事件。`assets/bench/scripts/director.lua` 按帧序号控制 8 个镜头，
  在切镜前后插值各镜头的 `look`，通过 `bench.post` 传入光照、雾和后处理参数。
- native 游戏线程与 2 个 job worker 负责交通、人群、碎片刚体、粒子模拟、骨骼采样混合与蒙皮、剔除排序和渲染包。
- GL 线程执行阴影、平面反射、主场景、透明、bloom、景深与合成，使用 ETC1 贴图和每帧缓冲上传。
  城市灯带和招牌复用静态材质合批。场景以四分之一强度存储 HDR 颜色，合成时恢复线性强度，
  再做 ACES 近似色调映射、sRGB 编码与 LUT 调色。
- Java 负责 GLSurfaceView 循环、SpriteBatch HUD、无人机群集与 JNI。OpenSL ES 线程合成音频。

正常播放时，GL 线程每帧请求游戏线程模拟并等待同帧渲染包，拿到后才提交绘制，各层耗时计入同一帧。
模拟和镜头按帧序号推进，1800 帧一轮，轮首重置世界与脚本。第 1 轮预热，分数取随后各完整轮 FPS 的算术平均。
每秒和每轮分别输出 `OGBench` JSON（`ogplay.bench/2`，`kind` 为 `second` 或 `pass`）。
负载常量集中在 `bench/config.h`。已发布的负载变化时同步递增 `kWorkloadVersion` 和 Java 的
`BenchNative.WORKLOAD_VERSION`，只比较相同 `workload` 的结果。guest 内分阶段耗时取 CLOCK_MONOTONIC，
在 OGPlay 上随虚拟时钟成段推进，仅作参考。

`BenchActivity` 的 Intent extra `hud` 支持 `compact`（默认）、`full` 和 `off`。指定整数 `frame`（0–1799）
进入定格预览，逐帧推进模拟与相机历史，只绘制目标帧，不参与跑分。首页可从外部存储的
`OGPlayProbe/bench.json` 读取预览参数，可选的 `next` 数组按点击依次推进到严格递增的后续帧。
预览通过 `OGBenchShot` 报告目标帧与镜头编号。

`assets/bench/` 由 Blender 脚本经 `tools/bench_assets.py` 生成并写 manifest，APK 构建按 manifest 校验。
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
