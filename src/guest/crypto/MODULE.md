# 模块：guest 密码 SPI 胶水

本目录只保留 [java](java/MODULE.md) 的 Provider/SPI、BKS 条目与编码格式适配。
Conscrypt 和 OGPlay 私有密码 native 均由 [宿主 Conscrypt](../../runtime/dexvm/intrinsics/conscrypt/MODULE.md)
实现，不再含 guest C 源码或 JNI_OnLoad，不编入 libogplay_jni.so。

固定 payload 的原版 ARM libcrypto.so/libssl.so 仍供游戏自带 native 库加载；来源、哈希与许可证
由 payload manifest 和 validator 校验，它们不参与 ROM Java 的密码与 TLS 路径。
