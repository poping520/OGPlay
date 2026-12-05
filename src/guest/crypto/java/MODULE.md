# 模块：KeyStore/JSSE guest Java

本目录拥有 OGPlay 软件 KeyStore 与 JSSE 的 Provider、SPI、条目状态、BKS codec、
只读 AndroidCAStore、路径验证适配及软件 crypto SPI。
代码固定以 API 19 `android.jar` 编译并进入 BootDex，由 DexVM 执行；不得依赖宿主 JDK、
BouncyCastle 运行时或 C++ 条目/会话影子状态。

普通状态只保存在 guest Java 对象图；流由调用方拥有，文件只经既有 Java IO/VFS；时间经
`System.currentTimeMillis()` 的统一 VM Clock，随机数经现有 Provider/CSPRNG。密码原语、
路径验证调用宿主 native，TLS 执行原版 ROM Conscrypt。解析先进入临时表，
校验成功后整体发布。

`AES/CBC/ZeroBytePadding` 由本目录的 CipherSpi 完成分段缓冲、零填充和解密去尾零，
实际分组运算复用 API 19 Conscrypt 的 `AES/CBC/NoPadding`，进入宿主 NativeCrypto。

`OGPlayCrypto` 发布 `KeyGenerator.AES` 和 `AlgorithmParameters.AES`。密钥生成遵循 API 19 BC，
默认 192 位，显式位数按字节向上取整，拒绝 `AlgorithmParameterSpec` 初始化。AES IV 参数支持
`IvParameterSpec` 与 DER OCTET STRING 往返，`ASN.1`（含 null）和 `RAW` 格式名区分大小写，
未知编码格式返回 null。Conscrypt 的 CBC 参数查询使用该服务。

`OGPlayCrypto` 的 `Cipher.RSA` 接受 ECB/NONE，裸 RSA 默认 NoPadding。精确命中的
NoPadding/PKCS1Padding 由 AndroidOpenSSL 提供，通用 SPI 也复用这两个原版 transformation。
OAEP 在原始 RSA 上执行 Java EME-OAEP 与 MGF1，接受 MD5、SHA-1/224/256/384/512、独立摘要和
`OAEPParameterSpec` 的 PSpecified label。解码以固定次数扫描摘要与分隔符，格式错误统一抛
BadPaddingException；去掉前导零的短密文按右对齐解密。`AlgorithmParameters.OAEP` 提供规格及 PKCS#1 DER 往返。SHA-224 摘要
复用已有 Conscrypt native ABI，为固定 API 19 Provider 缺少的 SHA-224 OAEP 提供支撑。

BKS RSA PKCS#8 在本目录解析为 RSAPrivateCrtKeySpec，经原版 KeyFactory 构造 CRT 私钥，EC 仍使用 BksPrivateKey。
同一 native key 继续提供 PKCS#8 编码用于 BKS 写出和 TLS 客户端认证。

`OGPlayCrypto` 独立发布 `PBEWITHSHAAND256BITAES-CBC-BC` SecretKeyFactory 及 SHA1/SHA-1
名称别名。公开 API/规格来自原版 BootDex，SPI 与 PBEKey 状态归 guest Java；复用 PKCS12
SHA-1 KDF，固定派生 32-byte key，不使用 PBKDF2。无盐规格返回延迟密码编码；有盐密钥
保留 PBE 元数据，getKeySpec/translateKey 对齐 API19 的原始字节转换。密码最多 65536
UTF-16 单元、盐最多 65536 bytes、迭代 1..1000000，超限明确失败。此服务不提供 PBE Cipher，
不冒充 BC Provider；DES/RC/GCM 等公开规格可用不代表对应算法已注册。

OGPlayJSSE 只发布 PKIX TrustManagerFactory、PKIX KeyManagerFactory（及 X509 别名）和只读
AndroidCAStore。默认 TrustManager 直接调用宿主 native 判定宿主信任根；显式 KeyStore
用宿主 X509_verify_cert 验证路径，校验时间取统一 Clock。客户端证书仍由原版
SSLParametersImpl 经 KeyManagerFactory.PKIX 取得。

AndroidCAStore 的 CaBundle/OGPLAYCA 只用于只读证书视图和显式调用方，不作为默认信任根；
缺包/损坏时该 store 的 load 失败，写/删/store 抛 UnsupportedOperationException。
因此仍保留 CaBundle 及其测试根，正式 payload 不发布测试信任包。

SSLContext、SSLSocket、Session 与会话缓存全部执行 ROM OpenSSLContextImpl/OpenSSLSocketImpl；
自有 TLS Java 栈与 guest 引擎已移除。HTTPS 使用 ROM okhttp/Apache 与相同宿主 native。
本目录之所以保留 Java，是 Provider/SPI 必须作为 guest 对象交给 JCA，BKS 状态及格式仍须
与原版 Java API 互操作；密码原语与网络等待均不在此目录实现。
不包含 AndroidKeyStore、通用 CertPathValidator.PKIX、SSLEngine 或 server TLS。
