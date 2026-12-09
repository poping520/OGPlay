# 子模块：boundary concrete modules

module_catalog 是声明式导出与参数数量的组合目录，具体行为归各 concrete module。
导出名称、thunk 绑定与 proc forwarder 必须一致；不能因存在宿主函数就发布 guest 能力。
API19 GLES 的公开 ELF 入口集合与扩展能力分开：未支持的驱动入口按 AOSP
Loader.cpp/gl_unimplemented 记账、结构化 error 日志、返回确定性零，不读取 guest
输出或修改 GL 状态。入口存在不增加 GL_EXTENSIONS，也不代表扩展已实现。
GLES2 与 GLES3 delta 共用 libGLESv2.so，GLES1 使用独立目录；EGL image target 的 guest
identity 转换复用 EGL 对象表。依赖方向和公共契约见父级 boundary MODULE。

系统库文件别名唯一声明在 module_catalog，按 API 范围由 BoundaryCatalog 筛选并校验：
别名不得重复、占用真实模块名或指向不存在的目标；目标必须为真实模块，不允许别名链。
API19–23 的 libGLESv3.so 指向 libGLESv2.so，查询共用目标的全部导出、thunk 和 GL 状态，
Modules/SlotCount 不包含别名、不重复绑定 handler。别名文件按其他虚拟库的规则在 VFS
发布只读身份映像，装载时保留请求的文件名和独立 soinfo handle。
已知偏差：别名与其他虚拟库一样视为已装载；API19 真机未预载 libGLESv3，若 Java 先显式
加载 APK 同名文件，真机会使用 APK 那份。共用 thunk 的 dladdr/符号化仍报 libGLESv2.so，
真机的两份映像地址不同，来自别名的地址会报 libGLESv3.so。

[zlib](zlib/MODULE.md) 只在 API19 发布原版公开压缩/校验与 gz ABI，算法归固定宿主 zlib；
文件与自定义分配器经显式 hooks，不发布内部或 unwind 导出。

验证：catalog generator gates 和 boundary integration。
