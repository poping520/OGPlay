<div align="center">

<img src="assets/icons/ogplay-256.png" width="128" height="128" alt="OGPlay icon">

# OGPlay

**Bring classic Android games back to modern devices**

[![License: AGPL-3.0-only](https://img.shields.io/badge/license-AGPL--3.0--only-1f6feb)](LICENSE)
![Platforms](https://img.shields.io/badge/platform-Windows%20%7C%20macOS%20%7C%20Android-6e7781)
![Status](https://img.shields.io/badge/status-alpha-f0883e)

[![Download the latest release](https://img.shields.io/badge/Download-Latest%20Release-2ea44f?style=for-the-badge)](https://github.com/poping520/OGPlay/releases/latest)

[简体中文](README.zh-CN.md) | English

[Screenshots](#screenshots) · [Getting Started](#getting-started) · [Compatibility](#compatibility) · [How It Works](#how-it-works) · [Future Plans](#future-plans) · [Acknowledgements](#acknowledgements)

</div>

---

OGPlay is a compatibility layer for older Android games that lets classic titles run on modern devices again. It works much like Wine, with no need to install a full Android system.

> [!NOTE]
> The project is in **alpha**. Not every game is guaranteed to work.

## Screenshots

**Game library**:

![OGPlay game library](assets/pic/library-store.webp)

**Games running**:

![Android games running in OGPlay on macOS](assets/pic/gameplay-showcase.webp)

## Getting Started

OGPlay supports macOS (13.3 or later) and Windows. A Linux version will be released later. Download it from the [latest release](https://github.com/poping520/OGPlay/releases/latest).

Drag an APK into the window or click “Import game” to add a game, select its data package too if it has one, then click “Play”. Key mappings can be customized, and saves are stored locally.

When importing a data package, check where it will be mounted: common directories such as `Android/data` and `Android/obb` can be adjusted automatically, but unusual paths still need to be set manually.

## Compatibility

Over **70 games** have been tested and found compatible so far. See the [compatibility list](https://poping520.github.io/ogplay-site/compat/) for individual games and test results.

Other games may work too, but have not yet been tested. Different versions of the same game may also behave differently.

OGPlay focuses on older Android games from 2010–2016, with the following compatibility targets:

- **Target system:** Android 4.4.4 (API 19)
- **Processor architectures:** `armeabi`, `armeabi-v7a`

## Built-in Game

So you can see OGPlay in action right away, it comes with a cute match-3 game, OGPlay Sweet Shop. You can also remove built-in games in settings.

Source code and assets: [samples/sweetshop](samples/sweetshop).

Prebuilt APK: [ogplay-sweetshop.apk](samples/sweetshop/out/ogplay-sweetshop.apk).

## How It Works

Java bytecode in the APK is interpreted by OGPlay's own DexVM, ARM native libraries are dynamically translated by Dynarmic, and the two call each other through JNI.

The Android framework reuses the original API 19 Java code wherever possible, and a compatibility layer connects the parts that need system support to the host system. Graphics are rendered through ANGLE, SDL3 handles windowing, input, and audio output, and game files and saves are managed by a virtual file system.

```mermaid
flowchart TD
    A[APK and game data] --> B[Parse manifest, bytecode, and native libraries]
    B --> C[DexVM interprets Java bytecode]
    B --> D[Dynarmic translates ARM instructions]
    C <-->|Two-way JNI calls| D
    C --> E[Original API 19 framework and compatibility layer]
    D --> F[Bionic, syscall, and native interface adaptation]
    E --> G[Host graphics, audio, files, and input]
    F --> G
```

## Future Plans

- Android and iOS platform support.
- Controller support.
- Runtime panel.
- Play statistics, such as playtime.
- Support for more older Android games. (long term)

### Long-Term Plans

- Support for iOS games from the same era.
- Support for more game platforms.

Mobile devices, iOS games, and other game platforms are future plans. Work on them has not started, and they are not currently available features.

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
| Web content display | [webview](https://github.com/webview/webview), [AndroidX WebKit](https://developer.android.com/jetpack/androidx/releases/webkit) |
| Launcher interface and fonts | [Preact](https://preactjs.com), [three.js](https://threejs.org), [uPlot](https://github.com/leeoniya/uPlot), [SN Pro](https://github.com/supernotes/sn-pro) |

See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for more third-party components and license information. Full license texts for the components shipped in the app are available on the launcher's “About” page.

## Disclaimer

OGPlay is an independent open-source project. It is not affiliated with or endorsed by Google, the Android Open Source Project, or the games and companies mentioned here. All names and trademarks belong to their respective owners, and screenshots are used only to show compatibility progress. OGPlay does not provide APKs or data packages for commercial games. Use only copies of games you legally own.

## License

Copyright (C) 2026 OGPlay contributors.

Unless explicitly stated otherwise, original OGPlay code is released under the **GNU Affero General Public License v3.0 (version 3 only, SPDX: `AGPL-3.0-only`)**. You may use, modify, and redistribute this program under that license; see [LICENSE](LICENSE) for the full text. This program comes with no warranty; see the license terms for details.

Under section 7 of the AGPL-3.0, the OGPlay copyright holders grant additional permission to combine OGPlay with the portions of 7-Zip subject to the unRAR restriction and to convey the resulting combination. The 7-Zip code remains subject to its own license terms.

Third-party dependencies, incorporated upstream code, and assets retain their respective copyrights and licenses. This project's license declaration does not relicense them under the AGPL; their respective license terms still apply to use and distribution. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for the list.
