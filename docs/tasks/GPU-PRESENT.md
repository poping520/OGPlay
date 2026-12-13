# 任务：GPU 直接呈现的后续阶段

第一阶段（Android/macOS 单 EGL 图层、GPU 浮层与按需源帧读回）已完成：自动验收通过，macOS 窗口交互经用户手测通过（2026-12-13）。

当前职责与支持边界按归属维护在 [frontend/game](../../src/frontend/game/MODULE.md)、
[boundary services](../../src/runtime/boundary/services/MODULE.md)、[EGL](../../src/runtime/boundary/modules/egl/MODULE.md)、
[gles](../../src/gles/MODULE.md)、[HAL](../../src/hal/MODULE.md)、[macOS HAL](../../src/hal/macos/MODULE.md)
及 [agent](../../src/agent/MODULE.md)。性能现状见 [CURRENT](../state/CURRENT.md)。

## 后续阶段

- 当前 Windows 阶段：ANGLE D3D11 + 固定尺寸宿主子 HWND 已接入；功能与定向测试已验，性能配对见本阶段记录。
  固定 SDK 缺 EGL_KHR_fence_sync，D3D11 CPU 回退及按需捕获保留同步读回。
- 独立呈现线程与 vsync 驱动主循环：从 guest GL 线程移出呈现工作，保留 Clock 与 guest swap 返回边界。
- GPU 多图层合成：通过 WindowSystem 契约覆盖对话框、软件 Canvas、视频等混合图层。
- Linux：按 [BUILD-LINUX](../playbook/BUILD-LINUX.md) 的宿主基线接入真实窗口与物理 GPU 验证。

## 后续仍适用的决定

- 使用 ANGLE window surface 与 SDL 发布的原生目标，不重新实现 GLES 到桌面 GL 转译；SDL 管窗口、输入与原生对话框。
- display 模式由可见窗口上层显式注入，collector 继承同一模式；headless、手动步进与确定性会话保持原路径。
- 认证来自合成器与窗口/holder 代际，不按游戏名、尺寸常量或 CPU 帧存储形式启用。
  不满足条件或宿主资源出错时保留 CPU 路径；新路径首帧成功后才停止旧路径，回 CPU 先备好首帧。
- 宿主 GL 对象与 guest 名字空间隔离；上下文、surface 与原生目标的 owner/代际退役顺序继续遵守现有 MODULE。
- 读回只取 swap 接缝的 guest 源 backing；浮层不进入消费者像素，元数据与像素分别携带正确序号。
- Android AHardwareBuffer + ASurfaceControl 可作为后续后端备选：headless AHB 导入、FBO 与 native fence 已做原型验证，SurfaceFlinger 呈现尚未验证。
- 上述架构决定已经用户确认，按实际接口更新 MODULE，不补 ADR；不修改第三方实现或引入未经确认的依赖。

## 后续验收边界

- 使用同一会话重新构建的当前 HEAD Release 作基线，同一游戏到达点、限 60 帧；测量方法和第一阶段判据见 frontend/game MODULE。
  功能步骤只要求开销不回退，超过 5% 先调查；不重复 Android 第一阶段的完整性能矩阵。
- 画面除浮层外与 CPU 源帧一致；呈现帧号、源像素、Clock 与 swap 节拍语义不变。
- 原生窗口失效、前后台、方向、缩放后能恢复；关闭确认可用，不合格合成正确回 CPU。
- 涉及的平台分别验证，不把 Android/macOS 的证据外推到 Windows/Linux 或其他 GPU；Linux 与 GPU 多图层尚未接入；Windows 的真实窗口交互仍待用户手测。

## 遗留

- guest GL 线程仍承担源绑定、绘制/窗口 swap 等开销；独立呈现线程阶段继续处理，当前不扩展优化范围。

## Windows 阶段基线阻塞（2026-12-13）

此前默认选到 Intel UHD 630 时的固定 SDK 阻塞仍属 SDK 遗留；显式选择 RTX 2060 后基线已正常退出，
不再以该阻塞暂停本次 HWND 阶段。未修改 SDK，也不宣称已修复其缓存缺陷。

- `main` 的 `8664f579` 与必要的统一选卡改动已重新构建 Windows Release `ogplay-cli`、`ogplay_tests`，
  无构建修复。RTX 2060 CPU 呈现基线到 MC3 标题、约 73 秒退出 0；保存在 `.local/gpu-present-win/baseline/`。
- 原 Intel 路径的独立 C++/ctypes 程序与 MC3 已确认：`PackedAttributeLayout` 的未初始化填充参与哈希，
  相等比较及成员复制却不包含填充，造成 MRU 索引失配与原生崩溃。ANGLE commit
  `c24d9971269a878a221238a5923abdcc933fa2e9`；Intel 驱动 `31.0.101.2140`。
  证据 `.local/gpu-windows/MC3-CRASH-ANALYSIS.md`、`sw-layout-cache.jsonl`、`mc3-layout-summary.json`。
  原 shutdown 堆损坏是否逐条同源及其他设备范围未验证。
- RTX 2060 实测驱动 `25.21.14.1749`；真实设备日志独立于模拟 Android GPU 文案。
  基线及本阶段证据在 `.local/gpu-present-win/`，不把标题运行外推为完整游戏兼容验收。

## Windows 统一选卡（2026-12-13）

- GUI 游戏进程与 CLI 已共用 HAL 高性能选卡；DXGI 选择非软件适配器后，以会话内 LUID 指定
  ANGLE D3D11 display，初始化后查询实际 D3D11 device 并核验身份。shared context 和 collector
  继承相同 backend。真实宿主 GPU/驱动与 guest 模拟型号分开记录，SDL 实际设备独立记日志。
- 本机 MC3 的 managed 与 guest EGL context 均确认使用 RTX 2060；CLI、桌面 `--run-game`
  各实时运行 60 秒，无 guest fault，MCP shutdown 正常退出 0。桌面标题截图正常。
  证据 `.local/gpu-selection/`；不把这两轮功能检查当作正式性能配对或完整游戏兼容验收。
- SDL D3D11 的 CPU 路径仍选 UHD 630，日志明确标记跨适配器；直接呈现使用选定 ANGLE display，
  不再经过 SDL 上传。SDL 显式设备绑定与 D3D11 异步读回仍未接入，固定 SDK 缓存缺陷仍待 SDK 修复。

## Windows ANGLE D3D11 + HWND 阶段（2026-12-13）

- 原生平台类型从前端显式注入；Windows D3D11 可窗口化，Windows Vulkan 保持 headless CPU，
  Android Vulkan 的 Android 平台选择不变。
- SDL owner 销毁帧纹理和 renderer，检查最后一个交换链引用释放为零后，发布固定像素尺寸子 HWND。
  采用子窗口是因为同一父 HWND 从已呈现的 SDL flip 交换链切换到 ANGLE bitblt 时可能保留旧 SDL 画面。
  子窗口每代重建，命中测试透传给 SDL；ANGLE surface 退役、Detach 后才销毁子窗口及恢复 SDL。
- UI 线程不调用 EGL、不等待 GL；父窗口尺寸、DPI、可见性变化通过非阻塞代际失效处理，
  窗口 timer 覆盖模态消息循环。关闭有在途 attachment 时保活 HWND/SDL，等待 GL 安全点退役后最终销毁。
- RGBA8888/RGB888/RGB565 均实测原生 pbuffer 直接采样，不翻转；RGB565 在宿主 shader 内按 UNORM
  舍入到 8 位，以匹配 CPU ReadPixels；无整帧 CPU 复制。最近邻、letterbox、浮层与第一阶段共用。
- 固定 SDK 的 ES2/ES3 在 RTX 2060 有 PBO/map，未发布 EGL_KHR_fence_sync；不启用 D3D11 异步读回，
  不宣称完成其逐字节等价或独立性能收益。CPU 回退和按需捕获保留同步实现。
- Release/threaded 的 `*GPU present*` 19 项通过；包含中间色实际屏幕比对、三轮真实 GPU→SDL→GPU、
  最小化恢复、固定尺寸代际和延迟销毁。MC3 最终运行约 68 秒、10 次捕获序号递增、捕获期间不回 CPU，退出 0。
  实际 HWND 与 CPU 基线逐像素对照，差异仅为闪烁提示文字的时间相位和 FPS 数值；静态区域相等。
- Azkend 到 START、Blockheads 到 CREATE WORLD，分别约 68 秒，无 guest fault、退出 0；
  前者单图层认证后 GPU，后者因合成不满足单一不透明 EGL 条件保留 CPU。
- 窗口拖动、全屏、真实跨 DPI、关闭确认、F1/F2 等用户手测仍待完成；不以单元测试替代实机交互。
  详细证据、性能表及手测操作见 `.local/gpu-present-win/REPORT.md`。

- 最终制品四对交替启动、每次 3×20 秒：CPU 秒/20 秒 23.16±0.35→10.20±0.49，
  配对降幅 55.9%，95% CI 51.7%–60.1%；实际 Present 46.58±1.80→59.99±0.01 fps，
  间隔 p95 26.19→18.42 ms；私有内存 944.5→836.6 MiB、工作集 640.1→534.2 MiB。
  GPU swap p50/p95 0.533/0.779 ms、测量段最大 6.592 ms；平衡计划、全轮接电源，自动性能判据通过。
  仅采用 `verified-*` 数据；先前候选与编译重叠采集未混入统计。
