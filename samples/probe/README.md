# OGPlay 兼容性测试

普通 API 19 ARMv7 APK，首页固定竖屏。手动打开后等待点击“开始测试”，已有完整结果时显示上次汇总与完成时间，可重新测试；中断时可选择继续或重新开始。有 `OGPlayProbe/autorun.json` 时仍自动执行并支持 runner 续跑。首页展示进度和分类（分类名称与通过计数固定英文），点分类查看单项结果，详情页可重跑单项。设备信息独立后台采集，无需先跑测试；分区卡片可滚动，长按行复制值，底部可刷新或展开原始 JSON。所有运行均可导出结构化 JSON。

准备 Python 3.11+、JDK 17、Android SDK 的 API 19 平台、Build Tools、SDK CMake 和支持 API 19 的 NDK（如 r21、r23）。设置 `ANDROID_SDK_ROOT`、`ANDROID_NDK_ROOT` 后在仓库根目录执行以下命令。

首次构建前需要初始化 `samples/probe/third_party` 子模块，其中包含 3D 性能测试依赖和 xHook 源码。3D 场景包、纹理和 manifest 随仓库保存，构建不需要 Blender。
旧克隆若残留独立的 Lua 子模块，初始化报目录非空时先删除 `samples/probe/third_party` 再执行。

```sh
git submodule update --init -- samples/probe/third_party
python3 tools/conformance/probe_tests.py build
python3 tools/conformance/probe_tests.py run --config a
python3 tools/conformance/probe_tests.py selftest
```

签名 APK 在 `samples/probe/out/ogplay-probe.apk`。runner 会打印汇总 `report.json` 路径。同目录的 `summary.md` 有通过率、首个异常或观测差异、关联 ledger 和启动结局。参数、差分、基线和续跑判读见 [Probe 操作手册](../../docs/playbook/PROBE.md)。

“传感器实时”页显示 Java/NDK 加速度、重力、旋转矢量和方向值，以及两种换轴写法的小球；可切换 Activity 请求方向、停用订阅并通过 OGMotion 日志核对运动输入。旧游戏写死的横屏换轴在 reverseLandscape（270°）会与规范写法反向，页面忠实展示并注明这一差异。

## 网络测试

首页点“网络测试”，输入网址后选“直接请求”或“WebView 打开”，也可点“全部检测”。它在各平台的 OGPlay 和 Android 真机上用法相同，
需要先为游戏开启联网。直接请求成功而 WebView 失败，说明网页引擎或其代理有问题；两者都失败则先检查设备网络。
网络关闭时，“全部检测”改为检查离线行为。Probe 看不到宿主系统自己的弹窗，需要人工观察屏幕。

命令行使用 `--network`，不加该参数时不会运行这组探针。

```sh
python3 tools/conformance/probe_tests.py run --network allow --filter network.
python3 tools/conformance/probe_tests.py run --network disabled --filter network.
```

## 崩溃测试

在首页点“崩溃测试”，选择 **Java：未捕获异常** 或 **Native：空指针写入 (SIGSEGV)**，Probe 会立即因自身错误崩溃，
每次位置相同，可用来检查异常退出提示、运行日志和诊断信息。不影响已保存的测试结果。

## xHook 测试

在首页点 **xHook**，页面并排显示测试阶段和 `strlen("Hello")` 的实测返回值。
字符串始终是 5 个字节。Hook 只拦截中间一次调用，把原函数的返回值乘以 2。
预期依次显示 **5 → 10 → 5**。点“展开技术详情”查看回调次数和返回码，点“重新测试”在同一进程再次运行。

默认模式注册成功但同步刷新失败时，页面保留失败码和三次读数，另列关闭 SIGSEGV 保护后的对照结果。
对照成功仍记默认测试失败。命令行可用以下过滤条件单独验证。

```sh
python3 tools/conformance/probe_tests.py run --config a --filter native.xhook.strlen
```

## 3D 性能测试

从首页打开“3D 性能测试”，横屏循环播放“天穹之城”的八个镜头：破云、穿城、天空广场、母舰降临、升空、空战、天桥崩塌和护盾。
每轮固定 2400 帧（每镜头 300 帧），按 1/60 秒步长推进，实际播放耗时取决于帧率。画面固定以 1280×720 渲染后铺满屏幕，不同设备的负载相同。
在仓库根目录用 release CLI 运行已构建的 APK，保持默认窗口和 supersample，不加 `--max-fps`。

```sh
build/release/ogplay-cli run-apk samples/probe/out/ogplay-probe.apk
```

默认 `hud=compact` 在一行显示当前 FPS（0.5 秒窗口）和分数，计分前显示预热或轮次。
应用内启动 `BenchActivity` 时可用 Intent extra `hud=full` 显示帧时间、阶段耗时、计数、各镜头 FPS、
小地图与字幕，目标框只在空战镜头出现。`hud=off` 隐藏 HUD 和片尾标题。

查看 `OGBench` 日志时，`kind=second` 是运行采样，`kind=pass` 是完整一轮的汇总。
单轮核对看 `frames=2400`、`fps` 和 `shot_fps`。第 1 轮标记为 `warmup=true`，不计入分数。
正式比较同一 `workload` 时建议至少跑满 3 轮，分数取第 2 轮起各完整轮 FPS 的平均值。
`tools/perf_bench.py desktop` 会把每轮汇总写入结果 JSON。

整轮 FPS 是总成绩。要判断一项优化作用在哪类代码，用分项测试：在 guest 外部存储写入 `OGPlayProbe/bench.json`，
内容为 `{"suite":3}`，从首页启动后依次单独运行脚本、物理、人群、动画、粒子和动态代码六项，每项重复 3 次取中位数，
完成后输出一行 `kind=suite`（各项 `*_ms`，越小越好）。分项测试不绘制场景，不计入分数。

### 定格预览与资产

在仓库根目录执行以下任一命令。第一条用 release CLI 和 MCP 截取八个关键帧并拼图，第二条只截一帧。

```sh
python3 samples/probe/tools/bench_shots.py
python3 samples/probe/tools/bench_shots.py --frame 1130 --hud off
```

输出位于 `.local/bench/shots-*/`，八帧拼图为 `shots.png`。帧号从 0 到 2399，`--hud` 可选
`compact`、`full` 或 `off`。预览仅渲染指定帧，默认显示帧号和镜头名，不能用于测量 FPS。

修改 `samples/probe/tools/bench_assets/` 下的生成脚本后，运行 `python3 samples/probe/tools/bench_assets.py`
重新生成资产并一起提交（需要 Blender 5.2 与 SDK Platform-Tools 的 `etc1tool`，可通过 `BLENDER` 指定 Blender 可执行文件）。只改 `samples/probe/assets/bench/scripts/*.lua` 时，
给该命令加 `--manifest-only` 刷新 manifest。随后重新构建 APK。
