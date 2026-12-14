# OGPlay 兼容性测试

普通 API 19 ARMv7 APK，首页固定竖屏。手动打开后等待点击“开始测试”，已有完整结果时显示上次汇总与完成时间，可重新测试；中断时可选择继续或重新开始。有 `OGPlayProbe/autorun.json` 时仍自动执行并支持 runner 续跑。首页展示进度和分类（分类名称与通过计数固定英文），点分类查看单项结果，详情页可重跑单项。设备信息独立后台采集，无需先跑测试；分区卡片可滚动，长按行复制值，底部可刷新或展开原始 JSON。所有运行均可导出结构化 JSON。

准备 Python 3.11+、JDK 17、Android SDK 的 API 19 平台、Build Tools、SDK CMake 和支持 API 19 的 NDK（如 r23）。设置 `ANDROID_SDK_ROOT`、`ANDROID_NDK_ROOT` 后在仓库根目录执行以下命令。

首次构建前需要初始化 Lua 子模块，并用 Blender 5.2 和 SDK Platform-Tools 的 `etc1tool` 生成本地 3D 资源。
可通过 `BLENDER` 指定 Blender 可执行文件。场景包、纹理和 manifest 由 Git 忽略，资源未变时可跳过生成步骤。

```sh
git submodule update --init -- samples/probe/third_party/lua
python3 samples/probe/tools/bench_assets.py
python3 tools/conformance/probe_tests.py build
python3 tools/conformance/probe_tests.py run --config a
python3 tools/conformance/probe_tests.py selftest
```

签名 APK 在 `samples/probe/out/ogplay-probe.apk`。runner 会打印汇总 `report.json` 路径。同目录的 `summary.md` 有通过率、首个异常或观测差异、关联 ledger 和启动结局。参数、差分、基线和续跑判读见 [Probe 操作手册](../../docs/playbook/PROBE.md)。

“传感器实时”页显示 Java/NDK 加速度、重力、旋转矢量和方向值，以及两种换轴写法的小球；可切换 Activity 请求方向、停用订阅并通过 OGMotion 日志核对运动输入。旧游戏写死的横屏换轴在 reverseLandscape（270°）会与规范写法反向，页面忠实展示并注明这一差异。

## 3D 性能测试

从首页打开“3D 性能测试”，横屏循环播放雨夜霓虹城的八个镜头。每轮固定 1800 帧，按 1/60 秒步长推进，
实际播放耗时取决于帧率。在仓库根目录用 release CLI 运行已构建的 APK，保持默认窗口和 supersample，不加 `--max-fps`。

```sh
build/release/ogplay-cli run-apk samples/probe/out/ogplay-probe.apk
```

默认 `hud=compact` 在一行显示当前 FPS（0.5 秒窗口）和分数，计分前显示预热或轮次。
应用内启动 `BenchActivity` 时可用 Intent extra `hud=full` 显示帧时间、阶段耗时、计数、各镜头 FPS、
小地图与字幕，目标框只在追车镜头出现。`hud=off` 隐藏 HUD 和片尾标题。

查看 `OGBench` 日志时，`kind=second` 是运行采样，`kind=pass` 是完整一轮的汇总。
单轮核对看 `frames=1800`、`fps` 和 `shot_fps`。第 1 轮标记为 `warmup=true`，不计入分数。
正式比较同一 `workload` 时建议至少跑满 3 轮，分数取第 2 轮起各完整轮 FPS 的平均值。
`tools/perf_bench.py desktop` 会把每轮汇总写入结果 JSON。

### 定格预览与资产

在仓库根目录执行以下任一命令。第一条用 release CLI 和 MCP 截取八个关键帧并拼图，第二条只截一帧。

```sh
python3 samples/probe/tools/bench_shots.py
python3 samples/probe/tools/bench_shots.py --frame 870 --hud off
```

输出位于 `.local/bench/shots-*/`，八帧拼图为 `shots.png`。帧号从 0 到 1799，`--hud` 可选
`compact`、`full` 或 `off`。预览仅渲染指定帧，默认显示帧号和镜头名，不能用于测量 FPS。

修改 `samples/probe/tools/bench_assets/` 下的生成脚本后，运行 `python3 samples/probe/tools/bench_assets.py`
重新生成资产（Blender 5.2 与 SDK `etc1tool`）。只改 `samples/probe/assets/bench/scripts/*.lua` 时，
给该命令加 `--manifest-only` 刷新 manifest。随后重新构建 APK。
