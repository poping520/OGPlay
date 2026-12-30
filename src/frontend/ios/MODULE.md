# 模块：frontend/ios

## 游戏入口

`main.mm` 导出 `OGPlayIosMain`，通过 SDL_RunApp 进入 UIKit。主线程在选择游戏后调用 `app::RunGameInSdl`。
普通签名的 FastArm 解释器构建不编入 JIT 授权检查。Dynarmic 和 FastArm JIT 构建每次选择游戏时检查 CS_DEBUGGED，
未授权时保留提示页，等待从 TrollStore 执行 Open with JIT 并回到前台。

启动器在 SDL 的窗口场景中使用 WKWebView，iPhone 只支持竖屏，iPad 支持所有方向；页面不可缩放。`ogplay://launcher/` 只提供包内页面、脚本和样式，
仅接受该页面主框架的 RPC。游戏库和 RPC 在串行队列上运行，使用公共库根目录与实例存储。
系统文档选择器和“用 OGPlay 打开”提供导入来源（后者只作为游戏，不作为游戏数据），导出文件经系统导出选择器另存，安全作用域保留到启动器关闭。
导入向导结束后，无论结果都删除已使用的 Documents/Inbox 共享副本，保留排队中的文件和外部原件。
冷启动清理 Inbox 直属的 APK、RAR、ZIP、7z、OBB 残留，跳过本次打开的文件、目录和符号链接。
选定游戏后释放启动器，使用公共启动计划和运行入口。游戏会话和运行锁释放后，在原 SDL 回调中重建启动器，
跳过启动动画，从实例的 `run/last-run.json` 读取结果。游戏返回退出码时，宿主为新启动器暂存实例 ID、退出码和非零退出时的日志尾部，
只交付一次供页面派发 `ogplay-exit`。启动异常沿用原生错误提示。进程被系统或用户强制结束时，下次启动显示中断。
Dynarmic 使用 DualCodeBlock，FastArm JIT 使用自有的双映射，写入和执行地址分离，按执行地址失效指令缓存；
两者都使用页表与回调访存，不注册依赖宿主异常的 fastmem。

## 音频与前后台

在打开音频设备前指定 SDL 的 playback 类别，AVAudioSession 激活及中断后的 AudioQueue 恢复由
SDL CoreAudio 管理。未声明后台播放。UIKit 失活后 HAL 停止向 SDL renderer 提交画面；
公共游戏循环在下一次事件轮询时挂起 Activity、帧时钟和混音，恢复后强制重新合成一次静止画面。
窗口重建时最多等 500 ms 再为空图层补黑，游戏提交的实际像素立即呈现。
事件监听不等待 guest，因此不保证 UIKit 回调返回前已完成 Activity 挂起。

## 独立探针

`OGPLAY_IOS_PROBE=ON` 构建 P0 探针 `probe.mm`，
仅链接 SDL3、Dynarmic A32、ANGLE 和系统框架，无游戏会话。

- `OGPlayIosMain` 通过 SDL_RunApp 进入 UIKit，主线程回调管理 SDL 窗口和 Metal 视图。
  前台首次显示、恢复与尺寸变化时用 ANGLE 清屏、读回并交换缓冲。
- 启动、回到前台及执行前均通过 csops 读取本进程 CS_DEBUGGED 状态。查询失败或未就绪时禁用三种模式。
  用户点请求按钮后通过 [TrollStore 2.0.12 起提供的 URL 接口](https://github.com/opa334/TrollStore/releases/tag/2.0.12)
  请求本应用的 JIT，需在 TrollStore 启用 URL Scheme。也可从 TrollStore 选择 Open with JIT。
  请求发出不代表 JIT 可用，进程状态也不保证具体映射方式可用，最终以 A32 执行结果为准。
- 每次点选 JIT 模式都在主线程创建独立 Jit，顺序单步执行不同 PC 的 A32 ADD，逐步核对退出原因、
  PC 和 r0。只走回调，不注册 fastmem。编译计时从未命中缓存后生成 IR 开始，到 Emit 完成为止。
- `probe_memory.h` 仅供 iOS 验证目标使用。mprotect 模式整段切换 RW/RX，双映射模式用 oaknut
  DualCodeBlock 分开写入和执行，MAP_JIT 模式申请 RWX。生成、链接和重链接都使用同一对地址，
  以执行地址失效指令缓存。申请或改权失败记录错误，不自动换模式。
- 虚拟地址预留不触页。内存加压须单独确认，每次写入随机数据后同步记录进程物理占用，
  手动停止或进入后台时释放加压分配。日志追加到 Documents/ios-P0.log，进程被终止后可取回。
