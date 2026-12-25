# Third-party notices

本文件记录 OGPlay 构建或发行所包含的第三方组件。启动器“关于”页的开源致谢及许可证全文由
`tools/credits.py` 生成到 `data/credits.json`，新增、移除或升级发行依赖时同步更新其 `PROJECTS` 列表。
外部源码依赖以 Git submodule 固定到明确提交，上游自带的许可证文件随 submodule 保留；参考算法派生
实现另行列明来源。

发行物包含：

| 组件 | 版本 | 来源 | 许可证 | 用途 |
| --- | --- | --- | --- | --- |
| SDL | 3.4.10（`8e37db5e797b6167f3a00d697d816a684bd259c7`） | https://github.com/libsdl-org/SDL | zlib | 窗口、输入与宿主多媒体 HAL |
| ANGLE（预编译 libEGL/libGLESv2） | `c24d9971269a878a221238a5923abdcc933fa2e9` | https://github.com/poping520/OGPlay-angle-prebuilt（上游 https://chromium.googlesource.com/angle/angle） | BSD-3-Clause，附带组件见包内 `licenses/third-party/` | GLES 到 Metal/Vulkan 的图形后端 |
| Skia CPU SDK | chrome/m157（`682482c8`） | https://skia.googlesource.com/skia | BSD-3-Clause，附带组件见 SDK `licenses/` | CPU 图形几何、图像解码与缩放 |
| Dynarmic | 6.7.0（`05b7ba50588d1004e23ef91f1bda8be234be68f4`） | https://git.eden-emu.dev/eden-emu/dynarmic | 0BSD | ARM 动态翻译后端 |
| {fmt} | 11.1.4（Dynarmic externals） | https://github.com/fmtlib/fmt | MIT | Dynarmic 依赖 |
| mcl | 0.1.13（Dynarmic externals） | https://github.com/azahar-emu/mcl | MIT | Dynarmic 依赖 |
| unordered_dense | 4.5.0（Dynarmic externals） | https://github.com/martinus/unordered_dense | MIT | Dynarmic 依赖 |
| oaknut | 2.0.2（Dynarmic externals） | https://github.com/merryhime/oaknut | MIT | Dynarmic arm64 代码生成 |
| Xbyak | 7.22（Dynarmic externals） | https://github.com/herumi/xbyak | BSD-3-Clause | Dynarmic x86-64 代码生成 |
| Zydis / Zycore | 4.0.0 / 1.5.2（Dynarmic externals） | https://github.com/zyantific/zydis | MIT | Dynarmic x86-64 反汇编 |
| ext-boost | 1.90（`6a85c3100499e886e11c87a5c2109eedacea0a61`） | https://github.com/azahar-emu/ext-boost | Boost Software License 1.0 | Dynarmic 所需的裁剪 Boost 头文件 |
| Boost.Pool | 1.90（`740c8076f9d02f0216e8f3dbb15d2fd80f67d7f4`） | https://github.com/boostorg/pool | Boost Software License 1.0 | 补充 Dynarmic 使用的 pool allocator 头文件 |
| FFmpeg（`ogplay_ffmpeg` 预编译共享库） | n8.1.3（`1041abdc962f4cc4f394aa8de9dc5236c0c3b9e7`） | https://github.com/poping520/OGPlay-ffmpeg-prebuilt（上游 https://git.ffmpeg.org/ffmpeg.git） | LGPL-2.1-or-later | 游戏 CG 视频与 MP3、MP4/M4A 音频解码 |
| 7-Zip（`lib7z.dylib` / `lib7z.so` / `7z.dll` 动态库） | 26.06（`d3296e39e1f1f92c7b41c0c3848e65640428d42d`） | https://github.com/ip7z/7zip | LGPL-2.1-or-later，RAR 解码部分附 unRAR 限制，部分文件 BSD-3-Clause | ZIP、RAR、7z 游戏压缩包解码。含 OGPlay 补丁（[src/archive7z/patches/](src/archive7z/patches/)），仅增加文件名原始字节出口。 |
| 宿主 zlib | 1.2.8（`a5c7131da47c991585a6c6ac0c063b6d7d56e3fc`） | https://android.googlesource.com/platform/external/zlib | zlib（`third_party/zlib/NOTICE`） | API19 Java ZIP native 与 libz Virtual SO；符号前缀、VFS 回调与安全回移见 `third_party/zlib/README.md` |
| SQLite amalgamation | 3.53.4（`ed6f533374f8340dee587f714115e75d6d8d6aa6`） | https://github.com/poping520/sqlite-amalgamation | Public Domain | guest SQLite 数据库运行时 |
| yyjson | 0.12.0（`8b4a38dc994a110abaec8a400615567bd996105f`） | https://github.com/ibireme/yyjson | MIT | JSON 解析与生成 |
| stb | stb_image_write 1.16、stb_truetype 1.26、stb_vorbis 1.22 | https://github.com/nothings/stb | MIT 或 Public Domain（Unlicense） | 图片编码、字体栅格化、Ogg Vorbis 解码 |
| Compressonator（ATC 解码文件） | `f4b53d79ec5abbb50924f58aebb7bf2793200b94` | https://github.com/GPUOpen-Tools/compressonator | MIT | ATC 纹理软件解码 |
| PowerVR Native SDK | `2b1bf2f14d3365d0bb801e2a6a131a319d3a2e48` | https://github.com/powervr-graphics/Native_SDK | MIT | 原样引入 `PVRTDecompress.cpp/.h` 实现 PVRTC1 软件解码 |
| webview | `3ab4b5d722438fc8a13e6ca830c5e2372d19a01d` | https://github.com/webview/webview | MIT | 启动器 WebView 宿主 |
| Microsoft WebView2 SDK（仅 Windows） | [third_party/webview2-windows](third_party/webview2-windows/) | [NuGet](https://www.nuget.org/packages/Microsoft.Web.WebView2/1.0.1661.34) | [许可](third_party/webview2-windows/LICENSE.txt)与[声明](third_party/webview2-windows/NOTICE.txt) | Windows 启动器与游戏内 WebView，许可和声明安装至 `data/webview2/` |
| Preact | 10.29.8 | https://preactjs.com | MIT | 启动器、Dashboard 与按键设置 Web UI |
| three.js | 0.169.0 | https://threejs.org | MIT | 启动器 3D 卡带（cart3d.js） |
| Draco decoder | 随 three.js 0.169.0 | https://github.com/google/draco | Apache-2.0 | cart3d.js 模型解码 |
| uPlot | 1.6.32 | https://github.com/leeoniya/uPlot | MIT | Dashboard 图表 |
| SN Pro（仅 Windows） | `e025ac4755352167a4b160bfb77c72068b04b55c` | https://github.com/supernotes/sn-pro | OFL-1.1 | 启动器内嵌的圆体后备字体；许可证见 `webui/apps/gui/assets/fonts/OFL.txt` |
| AOSP API 19 guest 运行时 | Android 4.4.4 r2.0.1 | https://android.googlesource.com（固定清单见 `data/android/19/source-manifest.xml`） | 见随包逐库 NOTICE（Apache-2.0、BSD、OpenSSL、zlib、ICU 等） | boot DEX、Bionic libc/libm/libdl/libstdc++、libcrypto、ICU 数据、字体与 tzdata |

仅构建与测试使用、不进入发行物：

| 组件 | 版本 | 来源 | 许可证 | 用途 |
| --- | --- | --- | --- | --- |
| doctest | 2.4.11 | https://github.com/doctest/doctest | MIT | 单元与契约测试 |
| TypeScript、Vite、Vitest 等 npm 开发依赖 | 见 `webui/package-lock.json` | npm | 各自许可证 | Web UI 构建与测试 |

Dynarmic 的递归 submodule 版本由其固定提交的 `.gitmodules` 与 gitlink 决定，各组件
许可证位于对应源码目录；按目标架构只编入 oaknut（arm64）或 Xbyak/Zydis（x86-64）。
API 19 Android guest 运行时的逐库 NOTICE 随 `data/android/19/notices/` 发布。ANGLE 与
FFmpeg 预编译包随各平台目录携带许可证，清单记录上游 commit 与构建参数。规划中但尚未引入
发行物：zstd 及其它 API 版本的 AOSP Bionic。任何游戏 APK、OBB、解包资源或设备提取的
系统库均不得提交或再分发。

## AOSP OpenGL 派生实现

- ETC1 codec（`src/gles/etc1_codec.cpp` 和对应头文件）移植自 AOSP API 19
  `frameworks/native/opengl/libs/ETC1/etc1.cpp` 与 `include/ETC1/etc1.h`，Apache-2.0。
- `android_opengl_util.cpp` 和 `poly_clip.cpp`、`poly_clip.h` 移植自 AOSP API 19
  `frameworks/base/core/jni/android/opengl/`，Apache-2.0。多边形裁剪基于 Paul Heckbert
  的公有领域代码 Generic Convex Polygon Scan Conversion and Clipping（Graphics Gems，1990）。

## PowerVR Native SDK PVRTC decompression algorithm

OGPlay vendors the unmodified `PVRTDecompress.cpp` and `PVRTDecompress.h`
from PowerVR Native SDK commit `2b1bf2f14d3365d0bb801e2a6a131a319d3a2e48`.

- `PVRTDecompress.cpp` SHA-256: `74559c5a4b8161aafce1ebe984bf8060896feaa81276b614491dbee755d6e4c7`
- `PVRTDecompress.h` SHA-256: `67123a36b99df380af76a65f3dfa3a7f368a153f5401b36a9ff1ed233cee6f5f`
- `LICENSE.md` SHA-256: `b1aea79afab593649ede742eccbb7feb74d216d52d120b99c4d349133871ba9f`

Copyright (c) Imagination Technologies Ltd.

Licensed under the MIT License:
https://github.com/powervr-graphics/Native_SDK/blob/master/LICENSE.md
