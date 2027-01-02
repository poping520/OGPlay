# OGPlay 兼容性测试

用 [Probe 样例](../../samples/probe/README.md) 验证一个原创 APK 在 API 19 的行为。探针按实际观测判定状态，依赖和环境未满足时会留下相应证据。

## 构建与运行

在仓库根目录使用 Python 3.11+ 和 JDK 17。Android SDK 需含 `platforms/android-19/android.jar`、Build Tools、SDK CMake 和 NDK。通过参数或环境变量定位 SDK 和 NDK。3D 资源随仓库保存，修改生成脚本后才需重新生成，见 [Probe README](../../samples/probe/README.md#3d-性能测试)。

```sh
git submodule update --init -- samples/probe/third_party
cmake --build build/release --target ogplay-cli
python3 tools/conformance/probe_tests.py build
python3 tools/conformance/probe_tests.py run --config a --filter crypto. --out .local/probe/a-threaded
python3 tools/conformance/probe_tests.py selftest
```

`run` 和 `selftest` 默认用 `build/release/ogplay-cli`，解释器默认 threaded。debug 构建只用于排查，不用于常规运行。配置 b 和 `--interpreter switch` 仅在用户要求时运行，switch 的对比用 `--compare-to` 指向 threaded 报告。Windows 可指定 `--cli build/windows-msvc/Release/ogplay-cli.exe`。`--filter device.cpu graphics.gles` 选择 ID 前缀。每次运行需要独立的空 `--out`，省略时自动生成。默认总时限 300 秒，最多重启 8 次。正常运行有能力失败时仍可生成完整报告。

`run --network allow|disabled` 以对应联网设置启动并加入 `network.*`，`device --network` 则要求真机自身已处于该状态。
联网组访问公网，结果受网络环境影响，不进入基线。手机和平板上从首页“网络测试”手动执行，说明见 [Probe README](../../samples/probe/README.md#网络测试)。

| 配置 | 宽高 px | dpi | CPU 核 | MHz |
| --- | --- | ---: | ---: | ---: |
| a | 720 × 1280 | 320 | 2 | 1000 |
| b | 480 × 800 | 240 | 4 | 1500 |

表中宽高为宿主传入尺寸；Probe 首页声明竖屏，显示探针按短边 × 长边校验旋转后的尺寸。

交互模式直接用 `ogplay-cli run-apk samples/probe/out/ogplay-probe.apk` 启动（Windows 使用上文的 CLI 路径）。guest 外部存储 `OGPlayProbe/` 不存在 `autorun.json` 时，首页显示“尚未运行”，点击“开始测试”才执行；完整结果会在下次打开时显示上次汇总、分类与完成时间，可点“重新测试”。中断的手动运行不会自动续跑，首页显示中断探针 ID，点击“继续”将活动项记为 crash 后沿用检查点续跑，或点“重新开始”清空本批进度从头执行。失败项和单项重跑需已有结果，运行中禁用启动类按钮。有 `autorun.json` 时保持 runner 的 session、filter、exit、selftest 与自动续跑行为。文件报告仍位于该目录。

“设备信息”无需跑过测试，进入或点击底部“刷新”时在后台独立只读采集；加载后以可滚动分区卡片展示，单个分区失败只显示该区的异常。长按行可复制值，GL 扩展和底部“查看原始数据”默认收起。截图与输入验证使用 [MCP 操作手册](MCP-TESTING.md)，指定新的 `--sandbox-dir`，不传 autorun；需要 `session_state` / `shutdown` 时加 `--diag`。

## 真机校准

连接可通过 `adb shell su -c` 取得 root 的 API 19 ARM 真机，在构建 APK 后执行

```sh
adb devices -l
python3 tools/conformance/probe_tests.py device --serial <serial> --filter crypto. \
  --out .local/probe/crypto-device
python3 tools/conformance/probe_tests.py diff .local/probe/crypto-device/report.json \
  .local/probe/crypto-threaded/report.json
```

runner 将 APK 推到 `/data/local/tmp/`，经 root 的 `pm install -r` 安装，在外部存储下发 autorun，启动首页并等待同 session 的完成检查点。在空的 `--out` 中写入 `report.json`、`summary.md` 和原始 APK 报告。真机使用实际配置，`expect` 为空，无 OGPlay ledger。默认总时限为 3600 秒，可用 `--timeout` 调整。旧版 BC 首次生成默认 DH 密钥对时需搜索 1024 位安全素数，可能耗时数分钟。

较新的系统可用于对照网络和 WebView 行为，但不能当作 API 19 基准。runner 会自动授予权限，并在 API 34 以上允许安装 targetSdk 19。
只支持 64 位的手机装不上默认 APK，需用 `--apk` 指定含 `arm64-v8a` 库的构建；构建脚本目前只产出 `armeabi-v7a`。

Crypto 的清单记录各 provider 发布的服务，实际变换和语义看对应判据。差分同时包含 provider 名、生成的随机 IV 和其他观测值，能力回归按状态和首个失败判据判断。AndroidKeyStore 依赖进程外守护服务，记在清单的范围说明中。SSLContext 探针只调用查找和初始化。

## 取证与续跑

- `report.json` 合并 APK 结果、恢复的日志结果、启动报告和 ledger。每项保留结构化实测和预期值、状态、调用表及异常原因和栈。
- `summary.md` 按分类列出缺口及其证据、ledger 候选、未关联的 ledger 和基线变化，并单列信息项及跳过原因。
- 外部挂载用于传入 `external/OGPlayProbe/autorun.json`。OGPlay 将写入持久沙盒的 `sdcard/ogplayprobe/` 覆盖层。runner 复用该安装和挂载，从覆盖层收集 `progress.json`、逐项结果和完整 APK 报告。自动运行子目录的 `guest-report.json` 是原始 APK 视角。
- `run-report-NN.json`、`stdout-NN.log` 和 `stderr-NN.log` 按启动保留。ledger 使用 Dashboard 的结构化账本采样，UI 降级来自 CLI 停止阶段的日志。账本覆盖率取决于进程存活时间和采样上限。
- 自检先触发原生 `abort()`，续跑判为 `crash`。随后故意挂起 worker 并检查 `timeout`，继续验证构建探针、ANDROID_ID 和偏好 token。宿主兜底超时时保留未完成证据。

## 单调基线与报告差分

```sh
python3 tools/conformance/probe_tests.py check --report .local/probe/a-threaded/report.json
python3 tools/conformance/probe_tests.py diff .local/probe/a-threaded/report.json .local/probe/b-threaded/report.json
```

`check` 检查以往通过项，只有所有指定报告均通过的新增项可以经 `--update-baseline` 纳入下一版基线。生成基线须使用完整、未过滤的正式运行，只在用户要求更新基线时执行；需要多配置或双解释器时用 `--also-report` 追加报告。省略 `--report` 时选择默认输出树内最新的完整正式报告。`diff` 对比每项的状态和实测值，包括配置、计时与每个沙盒生成的身份差异。

退出码 0 表示命令成功，1 表示运行未完成、自检失败、基线回归或差分存在，2 表示参数、输入或构建工具失败。
