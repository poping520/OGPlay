# 任务：GPU 直接呈现的后续阶段

第一阶段（Android/macOS 单 EGL 图层、GPU 浮层与按需源帧读回）已完成：自动验收通过，macOS 窗口交互经用户手测通过（2026-12-13）。

当前职责与支持边界按归属维护在 [frontend/game](../../src/frontend/game/MODULE.md)、
[boundary services](../../src/runtime/boundary/services/MODULE.md)、[EGL](../../src/runtime/boundary/modules/egl/MODULE.md)、
[gles](../../src/gles/MODULE.md)、[HAL](../../src/hal/MODULE.md)、[macOS HAL](../../src/hal/macos/MODULE.md)
及 [agent](../../src/agent/MODULE.md)。性能现状见 [CURRENT](../state/CURRENT.md)。

## 后续阶段

- Windows：ANGLE D3D11 + HWND；同时处理 D3D11 当前逐 swap 同步读回的问题。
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
- 涉及的平台分别验证，不把 Android/macOS 的证据外推到 Windows/Linux 或其他 GPU；后两者与 GPU 多图层尚未接入。

## 遗留

- guest GL 线程仍承担源绑定、绘制/窗口 swap 等开销；独立呈现线程阶段继续处理，当前不扩展优化范围。
