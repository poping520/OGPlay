# 模块：hal/ios

iOS 专属 HAL 适配。文件、内存和系统服务复用 [Darwin](../darwin/MODULE.md)。
SDL 窗口全屏，以游戏方向设置 SDL 提示，触摸使用公共输入映射。P1 经 SDL renderer
呈现 RGBA 帧，不发布 macOS 的原生窗口目标。直接呈现与传感器待 P2 验证。

iOS 16.3 之前 libc++ 不提供浮点 to_chars，使用随 Dynarmic 引入的 fmt 实现清单与偏好设置
所需的 float 短表示以及诊断用的指定精度 general 格式。其他宿主仍使用 std::to_chars。

`web_view.h` 提供 UIKit 类型。共享 WebKit 实现把网页放在 SDL 视图下，触摸仍由 SDL 接收。
会话恢复需要 iOS 15，标识符存储和代理需要 iOS 17。P1 只验证链接，未验网页交互和联网。
