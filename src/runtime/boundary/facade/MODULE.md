# 子模块：boundary facade

组合 AndroidBoundaryHle 的 concrete module、服务和 sealed thunk，不实现第二份 GL/EGL
状态机。所有跨层调用经显式服务接口。GLES1/2/3 与 EGL image thunk 在 catalog/绑定处一致
发布；guest Context 状态切换、share group 退役由 EGL registry 驱动。

GLES1/2 核心目录在编译期按函数名精确匹配并校验参数个数。两库同名核心入口与缓存 proc 共用 EGL registry
的线程版本，ES1 调用 GLES1 实现，ES2/3 调用 GLES2 实现。无 current 时直接导入沿用所属库行为，
缓存 proc 和 glGetString 返回零。GLES1/2 glGetError 无 current 同样返回零，不消费锁存错误或隐式绑定。
托管 frame 仅 owner 可见；普通操作在无主时沿 RequireFrame 隐式绑定，有其他 owner 或实际 current 失配则明确失败。
未启用 guest EGL 的托管入口保留原 API。

managed surface 关闭仅退役自身资源；清空活动 shadow 不能清空其他 Context 的映射。
遵守父级 boundary MODULE 的依赖方向、日志和 guest 指针约束。验证：boundary integration
图形/线程回归。

托管 window geometry 与纯像素发布由 AndroidModule 的显式接口注入 EglModule；facade 只接线，
不读取 Java holder 状态。独立 buffer 的 resolve 归 EGL，View frame 合成归 integration/session。
