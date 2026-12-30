<div align="center">

<img src="assets/pic/logo.webp" width="640" alt="OGPlay: Run classic Android games on any device">

[![License: AGPL-3.0-only](https://img.shields.io/badge/license-AGPL--3.0--only-1f6feb)](LICENSE)
![Platforms](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Linux%20%7C%20Android%20%7C%20iOS-6e7781)
![Status](https://img.shields.io/badge/status-alpha-f0883e)

[![Download the latest release](https://img.shields.io/badge/Download-Latest%20Release-2ea44f?style=for-the-badge)](https://github.com/poping520/OGPlay/releases/latest)

[简体中文](README.zh-CN.md) | English

[Getting Started](#getting-started) · [Screenshots](#screenshots) · [Compatibility](#compatibility) · [Future Plans](#future-plans) · [How It Works](#how-it-works) · [Acknowledgements](#acknowledgements)

</div>

---

OGPlay is a compatibility layer for older Android games that lets classic titles run on modern devices again. It works much like Wine, with no need to install a full Android system.

> [!IMPORTANT]
> - Currently based on the **Android 4.4** framework; only older games are supported.
> - The project is in **alpha**. Not every game is guaranteed to work.

## Getting Started

Download OGPlay from the [latest release](https://github.com/poping520/OGPlay/releases/latest). Supported platforms:

- **Windows:** x64
- **macOS:** 13.3 or later, Apple silicon and Intel
- **Linux:** Ubuntu 24.04 x64 (DEB package)
- **Android:** 10 or later, ARM64
- **iOS:** 14.0 or later, ARM64. Choose one package for your device:
  - **Standard** (`*-ios-arm64.ipa`) requires you to sign the IPA before installing it. No jailbreak or JIT is required. OGPlay’s own [FastArm](src/fastarm/README.md) interpreter runs the game’s ARMv7 code, with enough performance for most games.
  - **TrollStore** (`*-ios-arm64-trollstore.tipa`) requires a device with TrollStore or a jailbroken device with JIT access. In TrollStore, launch OGPlay with **Open with JIT**.

Click “Import game” and choose an APK or a ZIP, RAR, or 7z game archive, select its data package too if it has one, then click “Play”. Saves are stored locally. On desktop, you can also drag an APK into the window and customize key mappings.

When importing a data package, check where it will be mounted: common directories such as `Android/data` and `Android/obb` can be adjusted automatically, but unusual paths still need to be set manually.

## Screenshots

**Game library**:

![OGPlay game library on desktop and mobile](assets/pic/library-store.webp)

**Games running**:

![Android games running in OGPlay on macOS](assets/pic/gameplay-showcase.webp)

## Compatibility

Over **120 games** have been tested and found compatible so far. See the [compatibility list](https://poping520.github.io/ogplay-site/compat/) for individual games and test results.

Results apply to the device, platform, and game version tested. Other combinations may behave differently. Unlisted games may also work.

OGPlay focuses on older Android games from 2010–2016, with the following compatibility targets:

- **Target system:** Android 4.4.4 (API 19)
- **Processor architectures:** `armeabi`, `armeabi-v7a`

## Built-in Game

So you can see OGPlay in action right away, it comes with a cute match-3 game, OGPlay Sweet Shop. You can also remove built-in games in settings.

Source code and assets: [samples/sweetshop](samples/sweetshop).

Prebuilt APK: [ogplay-sweetshop.apk](samples/sweetshop/out/ogplay-sweetshop.apk).

## Future Plans

Thank you to everyone following OGPlay! This is a spare-time project, so updates may be slow. Thanks for your understanding. Feel free to report how your games run in [Issues](https://github.com/poping520/OGPlay/issues).

- Controller support.
- Runtime panel.
- Play statistics, such as playtime.
- Support for more older Android games. (long term)

### Long-Term Plans

- Support for iOS games from the same era.
- Support for more game platforms.

OGPlay currently runs only Android games on all supported platforms.

## How It Works

OGPlay does not emulate a whole phone. It runs only the game's own process and connects the system features it needs to your computer or phone.

- **Java code:** Interpreted by OGPlay's own DexVM, reusing the original Android 4.4 framework code wherever possible.
- **ARM native libraries:** OGPlay uses Dynarmic for dynamic translation by default. The standard iOS build uses OGPlay’s own [FastArm](src/fastarm/README.md) interpreter. Both use JNI for calls between native and Java code.
  In tests on an M1 Pro, OGPlay’s overall performance (game frame rate) with FastArm as its CPU backend was about 70–85% of that with the Dynarmic JIT. Frame rates include shared work such as graphics and system services, so this is not a ratio of raw CPU performance. See the [test results](src/fastarm/README.md#performance).
- **Graphics and video:** ANGLE renders the game's OpenGL ES graphics, Skia draws native Android interfaces, and FFmpeg decodes video.
- **Windowing, input, and sound:** Handled by SDL3.
- **Files and saves:** Managed by a virtual file system that keeps each game separate.

```mermaid
flowchart TD
    A[APK and data package] --> B[Java bytecode]
    A --> C[ARM native libraries]
    B --> D[DexVM interpretation]
    C --> E[Dynarmic translation<br>or FastArm interpretation]
    D <-->|JNI| E
    D --> F[Original Android 4.4 framework]
    F --> G[Compatibility layer]
    E --> G
    G --> H[Graphics and video<br>ANGLE / Skia / FFmpeg]
    G --> I[Windowing, input, and sound<br>SDL3]
    G --> J[Files and saves<br>Virtual file system]
```

## Acknowledgements

Thanks to the following main open-source projects and their developers for making OGPlay possible:

| Area | Open-source projects |
| --- | --- |
| Android runtime and ARM translation | [Android Open Source Project](https://source.android.com), [Dynarmic](https://web.archive.org/web/20240304204000/https://github.com/merryhime/dynarmic) |
| Graphics and windowing | [ANGLE](https://chromium.googlesource.com/angle/angle), [Skia](https://skia.googlesource.com/skia), [SDL](https://github.com/libsdl-org/SDL) |
| Audio and video | [FFmpeg](https://ffmpeg.org), [stb](https://github.com/nothings/stb) |
| Texture decoding | [Compressonator](https://github.com/GPUOpen-Tools/compressonator), [PowerVR SDK](https://github.com/powervr-graphics/Native_SDK) |
| Networking and encryption | [OpenSSL](https://www.openssl.org) |
| Text and language support | [ICU](https://icu.unicode.org) |
| Game archive import | [7-Zip](https://github.com/ip7z/7zip) |
| Data processing | [SQLite](https://sqlite.org), [yyjson](https://github.com/ibireme/yyjson), [Boost](https://www.boost.org) |
| Web content display | [webview](https://github.com/webview/webview), [WebKitGTK](https://webkitgtk.org), [AndroidX WebKit](https://developer.android.com/jetpack/androidx/releases/webkit) |
| Launcher interface and fonts | [Preact](https://preactjs.com), [three.js](https://threejs.org), [uPlot](https://github.com/leeoniya/uPlot), [SN Pro](https://github.com/supernotes/sn-pro) |

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for more third-party components and license information. Full license texts for the components shipped in the app are available on the launcher's “About” page.

## Disclaimer

OGPlay is an independent open-source project. It is not affiliated with or endorsed by Google, the Android Open Source Project, or the games and companies mentioned here. All names and trademarks belong to their respective owners, and screenshots are used only to show compatibility progress. OGPlay does not provide APKs or data packages for commercial games. Use only copies of games you legally own.

## License

Copyright (C) 2026 OGPlay contributors.

Unless explicitly stated otherwise, original OGPlay code is released under the **GNU Affero General Public License v3.0 (version 3 only, SPDX: `AGPL-3.0-only`)**. You may use, modify, and redistribute this program under that license; see [LICENSE](LICENSE) for the full text. This program comes with no warranty; see the license terms for details.

Under section 7 of the AGPL-3.0, the OGPlay copyright holders grant additional permission to combine OGPlay with the portions of 7-Zip subject to the unRAR restriction and to convey the resulting combination. The 7-Zip code remains subject to its own license terms.

Third-party dependencies, incorporated upstream code, and assets retain their respective copyrights and licenses. This project's license declaration does not relicense them under the AGPL; their respective license terms still apply to use and distribution. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the list.
