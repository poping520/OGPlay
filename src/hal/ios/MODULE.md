# 模块：hal/ios

iOS 专属 HAL 适配。文件、内存和系统服务复用 [Darwin](../darwin/MODULE.md)。
SDL 窗口全屏，以游戏方向设置 SDL 提示，触摸使用公共输入映射。SDL owner 按连接事件打开和释放手柄。
CoreMotion 经 SDL 提供加速度与角速度，原始坐标以竖屏为基准。订阅和后台规则见 [HAL](../MODULE.md)。

满足直接呈现条件时，SDL owner 在 UIKit 视图栈上为 ANGLE 创建独立 Metal view，发布 CAMetalLayer。
主线程准备 EGL 窗口，guest GL 线程呈现。失活时立即使发布代际失效，不等待 GL 线程。
前台重新发布须等旧 attachment 退役。回到 CPU 时先弹出 Metal view，再重建 SDL renderer。

iOS 16.3 之前 libc++ 不提供浮点 to_chars，使用随 Dynarmic 引入的 fmt 实现清单与偏好设置
所需的 float 短表示以及诊断用的指定精度 general 格式。其他宿主仍使用 std::to_chars。

`web_view.h` 提供 UIKit 类型。共享 WebKit 实现把网页放在 SDL 视图下，触摸仍由 SDL 接收。
离屏视口禁用 UIKit 安全区自动内缩。点击按实际可见 CSS 视口换算，脚本执行结束后再处理后续命令。
会话恢复需要 iOS 15，标识符存储和代理需要 iOS 17。iOS 14–16 使用内存存储，在线时由 WebKit 直连。
