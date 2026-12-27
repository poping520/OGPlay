# 模块：JSSE、信任与 AndroidCAStore 的 guest Java 适配

Provider、SPI 和管理器必须以 guest 对象交给 JCA 和 ROM Conscrypt，按 API 19
`android.jar` 编译进入 BootDex。状态保存在 guest 对象图，宿主不维护副本。

OGPlayJSSE 只发布 PKIX TrustManagerFactory、PKIX KeyManagerFactory（及 X509 别名）和只读
AndroidCAStore。默认 TrustManager 直接调用宿主 native 判定宿主信任根；显式 KeyStore
用宿主 X509_verify_cert 验证路径，校验时间取统一 Clock。客户端证书仍由原版
SSLParametersImpl 经 KeyManagerFactory.PKIX 取得。

AndroidCAStore 的 CaBundle/OGPLAYCA 只用于只读证书视图和显式调用方，不作为默认信任根；
缺包/损坏时该 store 的 load 失败，写/删/store 抛 UnsupportedOperationException。
因此仍保留 CaBundle 及其测试根，正式 payload 不发布测试信任包。

SSLContext、SSLSocket、Session 与会话缓存全部执行 ROM OpenSSLContextImpl/OpenSSLSocketImpl；
自有 TLS Java 栈与 guest 引擎已移除。HTTPS 使用 ROM okhttp/Apache 与相同宿主 native。
不包含 AndroidKeyStore、通用 CertPathValidator.PKIX、SSLEngine 或 server TLS。
