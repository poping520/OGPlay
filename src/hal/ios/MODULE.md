# 模块：hal/ios

iOS 专属 HAL 适配。文件、内存和系统服务复用 [Darwin](../darwin/MODULE.md)。
SDL 窗口全屏，以游戏方向设置 SDL 提示，触摸使用公共输入映射。窗口尺寸和触摸以点为单位，两种呈现路径的
Metal 图层都按屏幕实际像素分配。SDL owner 按连接事件打开和释放手柄。
CoreMotion 经 SDL 提供加速度与角速度，原始坐标以竖屏为基准。运动输入按游戏窗口所在 UIWindowScene 的实际界面方向换算，
失焦或方向暂不可用时沿用上次方向。订阅和后台规则见 [HAL](../MODULE.md)。

游戏窗口显示和运行中切换方向时，iOS 16 起通知根控制器重新读取 SDL 支持方向，并向当前窗口场景
请求对应方向。iOS 14–15 调用 UIKit 的设备方向重评估。旋转异步生效，触摸仍按当前窗口尺寸映射。

游戏窗口从左侧 32 点内单指向右滑动至少 60 点、以水平移动为主时发出 SDL 窗口关闭请求，由公共运行循环确认。在 SDL 窗口坐标映射到游戏画面之前识别手势，黑边内也可起滑。
多指、触摸取消和窗口输入重置会取消识别。系统强制结束进程时无法补写运行结果。
确认框（`close_dialog.mm`）是加在游戏 UIWindow 最上层的视图，随窗口旋转并避开安全区，拦下全部触摸，只有两个按钮能关闭它；
等待期间运行主 run loop。显示前收起软键盘，取消后恢复。

满足直接呈现条件时，SDL owner 在 UIKit 视图栈上为 ANGLE 创建独立 Metal view，发布 CAMetalLayer。
主线程准备 EGL 窗口，guest GL 线程呈现。失活时立即使发布代际失效，不等待 GL 线程。
SDL renderer 的旧视图保留最后画面，盖在新 view 上且不接收触摸，GPU 首帧上屏后才移除，交接期间不出现空画面。
前台重新发布须等旧 attachment 退役。回到 CPU 时先取下旧视图并弹出 Metal view，再重建 SDL renderer。

iOS 16.3 之前 libc++ 不提供浮点 to_chars，使用随 Dynarmic 引入的 fmt 实现清单与偏好设置
所需的 float 短表示以及诊断用的指定精度 general 格式。其他宿主仍使用 std::to_chars。

`web_view.h` 提供 UIKit 类型。共享 WebKit 实现把网页放在 SDL 视图下，触摸仍由 SDL 接收。
离屏视口禁用 UIKit 安全区自动内缩。点击按实际可见 CSS 视口换算，脚本执行结束后再处理后续命令。
对使用内联 zoom 缩小 body 且禁用文字调整的页面，加载及可见视口变化后允许 WebKit 自动调整文字，
并在视口尺寸稳定后通知页面重新排版。
会话恢复需要 iOS 15，标识符存储和代理需要 iOS 17。iOS 14–16 使用内存存储，在线时由 WebKit 直连。
