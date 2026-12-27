# 子模块：宿主 Conscrypt native

API 19 的 OpenSSLProvider（含构造与 Platform.setup）和 NativeCrypto 均来自 ROM BootDex。
本目录只实现 native 接缝；`java_crypto.cpp` 中唯一 Declare 显式汇聚 rand、EVP、RSA、
EC、DSA、X509、SSL 各族。API 19 原版 BC 通过 NativeCrypto 使用摘要及分组长度查询，
OpenSSLDigest.ctx 与 Conscrypt 摘要共用 token 回收机制。私有信任验证入口由 trust.cpp 实现。
不准入 NativeCrypto 到 guest JNI，不增加 ROM 类替换或非 native 方法覆盖。

算法来自必需的 `OpenSSL::Host` 静态 SDK，缺失在配置期失败；Linux x64 SDK 已随 prebuilt 提供。
游戏自己加载的原版 libcrypto/libssl 不属于此目录。

## 资源与执行

`ConscryptRuntime` 由 Interpreter 独占，按资源类型检查逻辑 token；token 在进程内不复用，
数值不超过有符号 31 位，满足 ROM SSL_do_handshake 的 int 返回 ABI。guest 不持宿主指针。
资源字段注册到 `TrackGuestNativeResourceField`。宿主 token 释放时记录 cleanup/token 回收标记，
下一次 GC 跳过并清零残留 owner 字段，再移除标记；free 不扫描堆，避免 ROM final long 字段二次回收。
仍使用可复用地址的 guest JNI 通过登记的 owner 候选索引即时清零、保活与失败恢复，也不扫描全堆。
GC 与 teardown 经同一 native 释放入口；VM 析构回收尚未附到 owner 的资源。
OpenSSLECGroupContext.groupCtx 和 OpenSSLECPointContext.pointCtx 分别持有独立的曲线和点。
EC_KEY_get0_group 只借用所属 EVP_PKEY 的 token，读曲线和复制曲线时可用，不能修改或单独释放。
密钥释放后借用失效。EC_GROUP_dup、获取生成元和获取公钥点均返回独立副本。
ASN1_TIME 是证书的受检借用，随证书释放失效。阻塞调用持共享租约，释放 token 不销毁正在使用的 peer。

纯密码操作持 VM 执行锁；SSL 密文搬运与等待释放 VM 锁。每个 SSL 的锁串行保护引擎和
未发完的 TLS record，等待不持该锁，读写可由独立 guest 线程推进。关闭、interrupt 与
网络 Stop 唤醒等待，关闭后抛 SocketException；超时抛 SocketTimeoutException。
等待期限只取统一 Clock，证书校验与 Java session 时间取 System.currentTimeMillis。
每个宿主 native 调用前后清空 OpenSSL ERR 队列，不把 TLS、NativeBN 和 crypto 的错误串用。

## 支持范围

- 对称算法支持 AES ECB/CBC/CFB/CTR/OFB、双密钥和三密钥 DESede ECB/CBC/CFB/OFB、ARC4。
  空密钥和空 IV 重置时，CBC/CFB/OFB 恢复原 IV，CTR 延续计数器，ARC4 延续密钥流。
  RC4 仅在独立 OSSL_LIB_CTX 内加载内置 legacy provider，不改变 TLS 的默认上下文。
- 摘要与 HMAC 支持 MD5、SHA-1/256/384/512。增量摘要按 64 KiB 搬运，累计消息长度不限。
  HMAC 每次初始化先清空 EVP_MD_CTX，避免换密钥时沿用旧状态。摘要和密钥由 ROM 在 reset 时传回。
- RSA、EC、DSA 支持 SPKI/PKCS#8、公私钥参数及签名验签。编码最多 1 MiB，RSA 模数最多 16384 位。
  RSA PKCS#1 解密关闭 OpenSSL 3 隐式拒绝，填充失败抛 BadPaddingException。无公开指数的
  私钥关闭盲化，签名使用低层 RSA 接口。EC 支持命名和显式参数曲线（GFp、GF2m）、ECDH 和 ECDSA。
  SHA1withDSA 的 DSA-SHA1 映射为 SHA-1。算法名与 OID 查询由宿主 OpenSSL 对象表提供。
- X509：DER、名称/序列号/时间/扩展/SAN/签名/公钥及比较。RSA、EC 和 DSA 返回 Conscrypt 公钥。
  其他公钥记账并抛 NoSuchAlgorithmException，由 ROM 经 KeyFactory/OID 解析，无匹配时保留编码公钥。
  AndroidOpenSSL 登记原版 X509 证书工厂（别名 X.509）。格式识别、集合选择和 CertPath 顺序归 ROM；
  宿主 OpenSSL 负责 DER/PEM 证书与 PKCS7 容器解析、PkiPath 和 PKCS7 编解码。
  原版工厂的 PEM-PKCS7 单证书分支取首项后漏返回，集合接口可读取该格式。
  输入 BIO 在解码器请求时读取 guest InputStream，异常穿过 native 边界时保留原 guest 异常。
  输入和输出 BIO token 在 BIO_free 前强引用各自的流。X509_print_ex 经内存 BIO 一次写回。
  CRL 范围限于工厂解析（含证书袋内的 CRL）、DER 编码和资源释放。
- TLS：ROM SSL_CTX/SSL/SSL_SESSION 生命周期、内存 BIO 客户端握手、guest FD 收发、SNI、
  单向 shutdown 只生成并刷出本端 close_notify，不等对端，忽略关闭中的 IO 错误。
  套件筛选和 DER session 缓存。缓存行为由 ROM 决定：API19 setSessionCacheSize(0) 会清空缓存，
  不沿用已删除自有 SessionContext 的“0 无限”策略。options/mode 保存 API19 位值，握手换算协议与 ticket 配置；
  启用集合恰为 ROM 默认 {SSLv3,TLSv1} 时，握手上界升至 TLS 1.3，下界仍为 TLSv1，
  宿主忽略不可用的 SSLv3；Java getEnabledProtocols 不变，每 guest 进程仅首次记录警告日志和账本。
  其他任何集合严格执行 NO_*（含只开 TLSv1 或 SSLv3/TLSv1/TLSv1.1）；
  最高为 TLSv1.2 时按既有规则同时提供 TLS 1.3。session cipher 返回 OpenSSL 名称供 ROM 映射。
  ROM 仅复用协议仍在 Java enabled 集合内的缓存项；默认升级握手得到的 TLS 1.2/1.3
  会被这项检查排除。显式启用 TLSv1.2 可复用 TLS 1.2 会话，不覆盖 ROM 的缓存策略。
  NPN/ALPN 设置接受，结果为 null，HTTP 回落 1.1。channel ID、renegotiate、server TLS
  和 client CA list 明确拒绝并记账。
- 宿主引擎不在握手内判定信任；握手后把 leaf-first DER 链和 authMethod 交给 ROM Java 回调，
  成功后通知 handshakeCompleted。客户端证书请求在 OpenSSL lookup 处暂停，由 Java
  KeyManager 选择证书后安装 PKCS#8/DER 再继续。默认信任使用宿主根；显式 KeyStore
  路径验证使用宿主 X509_verify_cert，不联网获取 AIA/OCSP/CRL。

验证归 crypto RSA/BKS/证书、tls_trust、bootdex_security、network_sqlite 与资源回收主题。

模拟授权的显式例外：`CoreIntrinsicServices.local_license` 按签名字节查询本会话已签发的
本地授权响应，返回 `{digest, accepted}`；只在签名为 256 字节、RSA/SHA-1 或 RSA/SHA-256 的 `EVP_VerifyFinal` 查询。
未知签名继续正常验签；命中后复制已累计的摘要上下文并收尾，与登记摘要的长度和内容一致才记账：
允许接受时返回成功并记 `google_play.license.local_verified`，不要求令牌长度等于公钥模数长度；
不接受时记 `google_play.license.local_rejected` 并继续原有真实验签，游戏可见结果不变。
Conscrypt 不读取辅助开关；`Signature.update` 不增加数据缓冲、额外摘要或登记查询；重复验签
不消费记录，ROM 的重置/异常流程不变。该接口不覆盖其他 Provider、游戏自带密码库或一般证书/TLS
验证；记录、配置前置条件与生命周期归 Android integration。
