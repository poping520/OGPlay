# 模块：ios

iOS 宿主工程（Xcode 根），只含入口、Info.plist、资源、签名与打包配置。C++/ObjC++ 留在 `src/`，由根
`CMakeLists.txt` 构建；Xcode 不维护第二份原生源码或数据清单。未覆盖的设备与系统见
[已知问题](../docs/state/KNOWN-ISSUES.md#ios-host)。

## 支持范围

- 普通版 IPA 需用户自行重签安装，开发时可用 Xcode 自动签名，默认 `OGPLAY_CPU=fastarm`。静态解释 ARMv7，
  不检查 JIT，不需要调试器、额外权限或预签名客体文件。暂不发布 App Store 版本。
- 普通版为 `OGPlay-v<构建版本>-ios-arm64.ipa`。TrollStore 与越狱设备共用
  `OGPlay-v<构建版本>-ios-arm64-trollstore.tipa`（格式同 IPA，后缀关联 TrollStore）：TrollStore 直接安装；越狱设备经
  TrollStore 或 AppSync Unified 安装，安装工具不认 `.tipa` 时把后缀改为 `.ipa`。不出 `.deb`。
- 系统 iOS 14.0 起（TrollStore 版另需设备支持 TrollStore 或越狱环境提供 JIT），仅真机 arm64，不出模拟器切片。
- TrollStore 版默认 `OGPLAY_CPU=dynarmic`，`jit` 改用 [FastArm JIT](../src/fastarm/src/jit/MODULE.md)。两者都通过
  TrollStore 的 Open with JIT 请求当前进程的 JIT 能力，不支持靠外部调试器开启 JIT。
  未检测到 JIT 时保留诊断界面，禁止进入游戏，不退回解释器。
- 单进程：iOS 不能起带界面的子进程，启动器与游戏同进程；一次只运行一个游戏。游戏会话结束后
  在原进程重建启动器，可再启动同一游戏或其他游戏。
- 功能范围同 Android：触屏启动器（webui，iPhone 锁竖屏，iPad 可旋转，横屏为分栏布局），不含 MCP、Dashboard 与按键编辑器。

## 结构

- `OGPlay/main.m`：唯一的工程内源码。P0 起只调用 `src/frontend/ios` 导出的 `OGPlayIosMain(argc, argv)`，
  由它经 `SDL_RunApp` 进入 UIKit；复用 SDL3 的场景生命周期，由 iOS 前端接收文档 URL，不设主 storyboard。
- `OGPlay/Info.plist`：完整手写，不用 `GENERATE_INFOPLIST_FILE`。开启 `UIFileSharingEnabled` 与
  `LSSupportsOpeningDocumentsInPlace`，Documents 在“文件”App 可见；登记 `.apk`/`.obb` 及 zip/rar/7z 文档类型供“用 OGPlay 打开”。
  方向声明竖屏与横屏，具体锁定由运行时决定（启动器在 iPhone 上竖屏、iPad 上不锁，游戏按清单）。
- `OGPlay/Assets.xcassets/AppIcon`：由 `assets/icons/ogplay.png` 缩至 800px 居中、铺 `#FFF6E0` 底色（与 Android
  自适应图标底色一致）的 1024px 不透明图。
- `Config/OGPlay.xcconfig`：目标级设置的唯一来源（工程文件里目标配置为空）。部署目标 14.0、仅 iphoneos/arm64、
  关闭脚本沙盒（P0 起 Run Script 调 CMake）。
- `Entitlements/OGPlay.entitlements`：扩展虚拟地址、提高内存上限、`get-task-allow`。
  仅打包 TrollStore 版时写入，普通版不使用该权限文件。TrollStore 包不得包含 `dynamic-codesigning`。
- `scripts/build_host.sh`：Xcode Run Script 按后端选择 `ios-fastarm`、`ios-fastarm-jit` 或 `ios-arm64`，在
  `build/native/<后端>/<配置>` 下分别构建
  [OGPlayHost](../src/frontend/ios/MODULE.md)。CMake 将启动器 RPC、核心、SDL3、选定的 CPU 后端、7-Zip、Skia、ICU51、
  OpenSSL 静态链接进 OGPlayHost.framework，只向 Xcode 导出入口。Xcode 链接该 framework，
  一并嵌入 FFmpeg、ANGLE EGL/GLESv2 三个动态 framework。IDE 构建按 Xcode 身份签名。
  `ogplay_stage_data` 沿用根工程数据清单，脚本检查 API 19 framework 文件并同步到 `.app/data`。
- `scripts/package_ipa.sh`：按后端隔离 Xcode 构建和暂存目录。Release 无签名构建 → codesign 自内向外 ad-hoc 签名
  → `codesign --verify --deep --strict` → `Payload/` 压缩为 `.ipa` 或 `.tipa`，输出 `ios/build/outputs/`。文件名用
  `cmake/BuildVersion.cmake` 的构建版本，Info.plist 只写根 `version.properties` 的纯数字版本。

## 构建约定

- 依赖：Xcode（含 iOS 平台组件）。另需 CMake ≥ 3.28、Ninja、Python 3 和已初始化的子模块。
  选择支持 iOS 14 部署目标的 Xcode（已验证 26.6，27.2 拒绝 14.0），可用 `DEVELOPER_DIR` 单次指定。
- IDE 调试：Xcode 自动签名装机，可断点、看日志，JIT 相关验证必须用 `.tipa` 经 TrollStore 安装。
  LLDB 附加时 fastmem/guest 访存异常会反复停下，需执行 `process handle SIGSEGV SIGBUS -n false -p true -s false`。
- 按 [工具说明](../tools/README.md) 准备 API 19 的 bootdex.jar 和 framework-res.apk。
  运行 `python3 tools/validate_android_payload.py --root data/android/19` 校验。
- 在 `webui/` 用 Node 24 运行 `npm ci` 和 `npm run build:ios`。宿主构建校验平台和资源哈希，打包到 `.app/data/webui/gui`。
- 普通版核心用 `cmake --preset ios-fastarm`、`cmake --build ios/build/native/fastarm/Release --target OGPlayHost`。
  Dynarmic 核心沿用 `cmake --preset ios-arm64`、`cmake --build ios/build/native/Release --target OGPlayHost`。
  FastArm JIT 核心用 `ios-fastarm-jit` 和 `ios/build/native/jit/Release`。
  P0 独立探针用另一构建目录和 `-DOGPLAY_IOS_PROBE=ON`，目标 `OGPlayProbe`。
- 发布：`ios/scripts/package_ipa.sh` 默认依次生成普通版和 TrollStore 版。传入 `standard` 或 `trollstore` 可只生成对应版本。
  `OGPLAY_IOS_TROLLSTORE_CPU=jit` 让 TrollStore 版改用 FastArm JIT，文件名以 `-trollstore-jit.tipa` 结尾。

## 验证

普通版检查打包签名不含 TrollStore 权限，重签安装后从主屏幕或 devicectl 无调试器启动，验证游戏交互、退出回到启动器、同进程再次启动。
TrollStore 版用 `package_ipa.sh` 成功生成 `.tipa` 并核对签名中的三项权限及禁用项；运行行为需要 TrollStore 或越狱真机。
用 `OGPLAY_IOS_HOST_SELFTEST=ON ios/scripts/package_ipa.sh trollstore` 打包时额外编入
[宿主自检](../tests/hal/ios_host_selftest.cpp)。Open with JIT 后先在内存中完成 TLS 握手和不受信任链拒绝，
读取加速度计与陀螺仪并检查暂停后的重新采样，再检查离线 WKWebView 加载、快照像素、脚本与点击。
结果写入 Documents/ios-selftest.txt，弹窗确认后进入启动器。默认包不编入自检。
