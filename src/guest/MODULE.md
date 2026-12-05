# 模块：guest 生产代码

本目录存放交叉编译后在 guest 进程中执行的 OGPlay 自有生产代码。
不加入宿主 runtime 的编译目标，不依赖宿主 C++ API；通过 guest ABI 调用 bionic/JNI。
构建编排留在 tools，发行产物留在 data/android/<api>/lib。

- [crypto](crypto/MODULE.md)：API19 Provider/SPI 与软件 KeyStore 胶水，密码 native 在宿主。
- [icu](icu/MODULE.md)：API 19 ICU/NativeDecimalFormat 的纯 C ABI JNI 桥及统一 `JNI_OnLoad`。
- [zip](zip/MODULE.md)：API 19 CRC32 与字节流压缩/解压到 guest zlib 的 JNI 桥。

- [framework](framework/MODULE.md)：有界 Android 客户端 Java，普通算法编入 BootDex，
  平台租约经 runtime intrinsic，不进入 guest JNI 共享库。
- [webview](webview/MODULE.md)：API 19 ROM WebView 的进程内 Java provider 与无渲染引擎。
- [xml](xml/MODULE.md)：BootDex 的 KXml 到 SAX 回调适配。

上述 C 源码模块统一链接为 `data/android/19/lib/libogplay_jni.so`，不产生模块私有共享库。
