# 任务：iOS 宿主（TrollStore/越狱）

目标：一个 `OGPlay-v<versionName>-ios-arm64.ipa`，在 TrollStore 或越狱真机上从 webui 启动器导入并运行原 APK，
Dynarmic JIT 正常工作。
依赖：[ios 工程](../../ios/MODULE.md)、[hal](../../src/hal/MODULE.md)、[cpu](../../src/cpu/MODULE.md)、
[memory](../../src/memory/MODULE.md)、[frontend/android](../../src/frontend/android/MODULE.md)（启动器与游戏入口的对照实现）、
`third_party/angle-prebuilt/ios-arm64`。
范围：支持范围与单进程模型见 `ios/MODULE.md`。不含模拟器、App Store/普通侧载、外部调试器 JIT（含 iOS 26 TXM）、
`.deb`、MCP/Dashboard/按键编辑器、平板布局。

实现边界见 [iOS 前端](../../src/frontend/ios/MODULE.md) 和 [iOS HAL](../../src/hal/ios/MODULE.md)。

## 剩余阶段

| 阶段 | 内容 | 验收 |
| --- | --- | --- |
| P4 交付 | IPA 加入发布流程；`capabilities.toml`、CURRENT、KNOWN-ISSUES 加 iOS 条目 | IPA 在 TrollStore 和越狱各一台真机上安装运行，至少一款 3D 游戏到达标题 |

## 验收边界

- 单台设备的结果不能覆盖 iOS 14 真机、越狱 rootful/rootless 差异及长期运行。
- 完成后，支持范围和结构写入 `ios/MODULE.md`、`src/frontend/ios/MODULE.md`、`src/hal/ios/MODULE.md`，缺口写入 KNOWN-ISSUES，然后删除本文件。
