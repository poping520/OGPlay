# 模块：ios

iOS 宿主工程（Xcode 根），只含入口、Info.plist、资源、签名与打包配置。C++/ObjC++ 留在 `src/`，由根
`CMakeLists.txt` 构建；Xcode 不维护第二份原生源码或数据清单。移植进度与阶段验收见
[IOS-PORT 任务单](../docs/tasks/IOS-PORT.md)。

## 支持范围

- 只出一个 `OGPlay-v<versionName>-ios-arm64.ipa`，TrollStore 与越狱设备共用：TrollStore 直接安装；越狱设备经
  TrollStore 或 AppSync Unified 安装。不出 `.deb`。
- 系统 iOS 14.0 起（TrollStore 覆盖 14.0–17.0；越狱可更高），仅真机 arm64，不出模拟器切片。
- JIT 依赖 `dynamic-codesigning`：不支持 App Store/普通侧载，也不支持靠外部调试器开启 JIT 的方案（含 iOS 26 TXM）。
  拿不到可执行代码内存时启动即明确失败，不退回解释器。
- 单进程：iOS 不能起带界面的子进程，启动器与游戏同进程；一个进程只运行一个游戏，游戏结束后进程退出，用户重开 App
  回到启动器，不做进程内重启。
- 功能范围同 Android：竖屏手机启动器（webui），不含 MCP、Dashboard 与按键编辑器。

## 结构

- `OGPlay/main.m`：唯一的工程内源码。P0 起只调用 `src/frontend/ios` 导出的 `OGPlayIosMain(argc, argv)`，
  由它经 `SDL_RunApp` 进入 UIKit；SDL3 自管 app delegate，工程不用 Scene、不设主 storyboard。
- `OGPlay/Info.plist`：完整手写，不用 `GENERATE_INFOPLIST_FILE`。开启 `UIFileSharingEnabled` 与
  `LSSupportsOpeningDocumentsInPlace`，Documents 在“文件”App 可见；登记 `.apk`/`.obb` 及 zip/rar/7z 文档类型供“用 OGPlay 打开”。
  方向声明竖屏与横屏，具体锁定由运行时决定（启动器竖屏，游戏按清单）。
- `OGPlay/Assets.xcassets/AppIcon`：由 `assets/icons/ogplay.png` 缩至 800px 居中、铺 `#FFF6E0` 底色（与 Android
  自适应图标底色一致）的 1024px 不透明图。
- `Config/OGPlay.xcconfig`：目标级设置的唯一来源（工程文件里目标配置为空）。部署目标 14.0、仅 iphoneos/arm64、
  关闭脚本沙盒（P1 起 Run Script 调 CMake）。
- `Entitlements/OGPlay.entitlements`：`dynamic-codesigning`、扩展虚拟地址、提高内存上限、`get-task-allow`。
  只由打包脚本经 ldid 写入，Xcode 自动签名不使用（描述文件无法包含 `dynamic-codesigning`）。
- `scripts/package_ipa.sh`：Release 无签名构建 → ldid 自内向外签名（framework/dylib ad-hoc，主程序带 entitlements、签名标识取 bundle id）
  → `Payload/` 压缩为 IPA，输出 `ios/build/outputs/`。版本号取根 `version.properties`。

## 构建约定

- 依赖：Xcode（含 iOS 平台组件）、`ldid`（`brew install ldid`）。P1 起另需 CMake ≥ 3.28 与 Ninja。
- IDE 调试：Xcode 自动签名装机，可断点、看日志，但没有 `dynamic-codesigning`，JIT 相关验证必须用 IPA 经 TrollStore 安装。
  LLDB 附加时 fastmem/guest 访存异常会反复停下，需执行 `process handle SIGSEGV SIGBUS -n false -p true -s false`。
- 发布：`ios/scripts/package_ipa.sh`。

## 验证

`package_ipa.sh` 成功生成 IPA 且主程序 `ldid -e` 含 `dynamic-codesigning`；运行行为需要 TrollStore 或越狱真机。
