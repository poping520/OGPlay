<div align="center">

<img src="assets/pic/logo.webp" width="640" alt="OGPlay: Run classic Android games on any device">

**让经典 Android 游戏在现代设备上重新运行**

[![License: AGPL-3.0-only](https://img.shields.io/badge/license-AGPL--3.0--only-1f6feb)](LICENSE)
![Platforms](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux%20%7C%20Android%20%7C%20iOS-6e7781)
![Status](https://img.shields.io/badge/status-alpha-f0883e)

[![下载最新版本](https://img.shields.io/badge/%E4%B8%8B%E8%BD%BD-%E6%9C%80%E6%96%B0%E7%89%88%E6%9C%AC-2ea44f?style=for-the-badge)](https://github.com/poping520/OGPlay/releases/latest)

简体中文 | [English](README.md)

[开始使用](#开始使用) · [效果截图](#效果截图) · [兼容情况](#兼容情况) · [后续计划](#后续计划) · [工作原理](#工作原理) · [致谢](#致谢)

</div>

---

OGPlay 是一个 Android 老游戏兼容层，让经典安卓游戏在现代设备上重新运行。原理类似 Wine，无需安装完整的 Android 系统。

> [!IMPORTANT]
> - 目前基于 **Android 4.4** 框架，只支持老游戏。
> - 项目处于 **Alpha 阶段**，无法保证支持所有游戏。

## 开始使用

前往[最新版本](https://github.com/poping520/OGPlay/releases/latest)下载，支持以下平台：

- **Windows：** x64
- **macOS：** 13.3 及以上，Apple 芯片和 Intel
- **Linux：** Ubuntu 24.04 x64（DEB 安装包）
- **Android：** 10 及以上，ARM64
- **iOS：** 14.0 及以上，ARM64。根据设备选择一个安装包：
  - **普通版**（`*-ios-arm64.ipa`）需自行签名安装，无需越狱，无需 JIT。使用自研的 [FastArm](src/fastarm/README.zh-CN.md) 解释器运行游戏的 ARMv7 代码，性能可满足大多数游戏的需要。
  - **TrollStore 版**（`*-ios-arm64-trollstore.tipa`）适用于支持 TrollStore 的设备或具备 JIT 权限的越狱设备。使用 TrollStore 时，请选择 **Open with JIT** 启动。

点击“导入游戏”，选择 APK 或 ZIP、RAR、7z 游戏压缩包，有数据包就一起选上，然后点击“开始游戏”。存档保存在本地。桌面版还可以把 APK 直接拖进窗口，并支持自定义键位。

导入数据包时请留意挂载位置：`Android/data`、`Android/obb` 等常见目录可自动调整，特殊路径仍需手动设置。

## 效果截图

**游戏库界面**：

![OGPlay 桌面版与手机版游戏库界面](assets/pic/library-store.webp)

**游戏运行效果**：

![OGPlay 在 macOS 上运行 Android 游戏的效果截图](assets/pic/gameplay-showcase.webp)

## 兼容情况

目前已测试兼容 **120 多款游戏**，具体游戏及测试结果见[兼容列表](https://poping520.github.io/ogplay-site/compat/)。

测试结果仅适用于相应的设备、平台和游戏版本，其他组合的表现可能不同。未列出的游戏也可能兼容。

OGPlay 主要面向 2010–2016 年的安卓老游戏，当前适配范围如下：

- **目标系统：** Android 4.4.4（API 19）
- **处理器架构：** `armeabi`、`armeabi-v7a`

## 内置小游戏

为了开箱就能体验效果，OGPlay 自带一款可爱风格三消小游戏「OGPlay 糖果铺」，也可以在设置中移除内置游戏。

源码及素材：[samples/sweetshop](samples/sweetshop)。

编译好的 APK：[ogplay-sweetshop.apk](samples/sweetshop/out/ogplay-sweetshop.apk)。

## 后续计划

感谢每一位关注 OGPlay 的朋友！这是一个业余时间开发的项目，更新可能会比较慢，还请大家理解。欢迎在 [Issues](https://github.com/poping520/OGPlay/issues) 反馈游戏的运行情况。

- 支持手柄操作。
- 运行时面板。
- 游玩时长等数据统计。
- 支持更多 Android 老游戏。（长期）

### 远期计划

- 支持同时期的 iOS 游戏。
- 支持更多游戏平台。

目前 OGPlay 在所有平台上都只运行 Android 游戏。

## 工作原理

OGPlay 不模拟整台手机，只运行游戏自身的进程，再把它需要的系统功能接到你的电脑或手机上。

- **Java 代码：** 由自有的 DexVM 解释执行，并尽量复用 Android 4.4 的原版框架代码。
- **ARM 原生库：** 默认由 Dynarmic 动态翻译执行，iOS 普通版使用自研的 [FastArm](src/fastarm/README.zh-CN.md) 解释器。两种方式均通过 JNI 与 Java 代码互相调用。
  在 M1 Pro 的测试中，OGPlay 以 FastArm 为 CPU 后端时，综合性能（游戏帧率）约为使用 Dynarmic JIT 时的 70%–85%。帧率包含图形、系统服务等共同开销，因此这不是两者的纯 CPU 性能之比，[测试数据](src/fastarm/README.zh-CN.md#性能)见 FastArm 文档。
- **图形与视频：** 游戏的 OpenGL ES 画面由 ANGLE 渲染，安卓原生界面由 Skia 绘制，视频由 FFmpeg 解码。
- **窗口、输入与声音：** 由 SDL3 负责。
- **文件与存档：** 由虚拟文件系统管理，每个游戏相互独立。

```mermaid
flowchart TD
    A[APK 与数据包] --> B[Java 字节码]
    A --> C[ARM 原生库]
    B --> D[DexVM 解释执行]
    C --> E[Dynarmic 动态翻译<br>或 FastArm 解释执行]
    D <-->|JNI| E
    D --> F[Android 4.4 原版框架]
    F --> G[兼容层]
    E --> G
    G --> H[图形与视频<br>ANGLE / Skia / FFmpeg]
    G --> I[窗口、输入与声音<br>SDL3]
    G --> J[文件与存档<br>虚拟文件系统]
```

## 致谢

感谢以下主要开源项目及其开发者，为 OGPlay 的开发提供了支持：

| 用途 | 开源项目 |
| --- | --- |
| 安卓运行与 ARM 翻译 | [Android Open Source Project](https://source.android.com)、[Dynarmic](https://web.archive.org/web/20240304204000/https://github.com/merryhime/dynarmic) |
| 图形与窗口 | [ANGLE](https://chromium.googlesource.com/angle/angle)、[Skia](https://skia.googlesource.com/skia)、[SDL](https://github.com/libsdl-org/SDL) |
| 音视频 | [FFmpeg](https://ffmpeg.org)、[stb](https://github.com/nothings/stb) |
| 纹理解码 | [Compressonator](https://github.com/GPUOpen-Tools/compressonator)、[PowerVR SDK](https://github.com/powervr-graphics/Native_SDK) |
| 网络与加密 | [OpenSSL](https://www.openssl.org) |
| 文字与多语言处理 | [ICU](https://icu.unicode.org) |
| 游戏压缩包导入 | [7-Zip](https://github.com/ip7z/7zip) |
| 数据处理 | [SQLite](https://sqlite.org)、[yyjson](https://github.com/ibireme/yyjson)、[Boost](https://www.boost.org) |
| 网页显示 | [webview](https://github.com/webview/webview)、[WebKitGTK](https://webkitgtk.org)、[AndroidX WebKit](https://developer.android.com/jetpack/androidx/releases/webkit) |
| 启动器界面与字体 | [Preact](https://preactjs.com)、[three.js](https://threejs.org)、[uPlot](https://github.com/leeoniya/uPlot)、[SN Pro](https://github.com/supernotes/sn-pro) |

更多第三方组件及许可证说明见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)，随包发布组件的许可证全文可在启动器的“关于”页查看。

## 免责声明

OGPlay 是独立的开源项目，与 Google、Android 开源项目及本文提到的游戏和厂商均无关联，也未获其认可。相关名称和商标归各自所有者所有，截图仅用于展示兼容进度。OGPlay 不提供商业游戏的 APK 或数据包，请只使用你合法拥有的游戏副本。

## 许可证

Copyright (C) 2026 OGPlay contributors.

除另有明确声明外，OGPlay 原创代码采用 **GNU Affero General Public License v3.0（仅第 3 版，SPDX: `AGPL-3.0-only`）** 发布。你可以依照该许可证使用、修改和再分发本程序；许可证全文见 [LICENSE](LICENSE)。本程序不提供任何担保，详见许可证条款。

根据 AGPL-3.0 第 7 条，OGPlay 版权所有者授予附加许可，允许将 OGPlay 与 7-Zip 中受 unRAR 限制的代码组合并分发该组合。7-Zip 代码仍遵循其自身许可证条款。

第三方依赖、引入的上游代码及资源保留各自的版权和许可证，不因本项目的许可声明而改用 AGPL；使用及分发时仍须遵守它们各自的许可条件，清单见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
