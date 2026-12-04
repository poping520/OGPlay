# 模块：runtime/webview

为 guest WebView 提供进程内认证 HTTP CONNECT 代理；仅 macOS 14+ 装配，13.x 仍直连。
依赖 HAL 的回环接受、内存 TLS BIO，以及 runtime/net/VFS 的唯一上游出口；不依赖
DexVM、JNI 或 Android。回调只进入值型队列，通知上层排队，不在宿主线程执行 guest。

每会话按需共享一个代理，随机回环端口及随机凭据；407 认证前不打开上游。上游所有 DNS、
connect/send/receive 经 GuestNetworkStack，离线全部拒绝。CONNECT 后探测 TLS，WebKit 侧
只提供 HTTP/1.1；内存自签叶证书只在 WebKit challenge 中按 DER 精确批准。上游客户端 TLS
经 HAL OpenSSL，宿主根与主机名都校验，错误暂停等待 guest 决定，默认 cancel；cancel 拒绝该 View 当前导航内等待及重试的错误证书请求。

按每个解密 HTTP 请求调度 IO 拦截，null 继续上游。固定 16 KiB 转发缓冲、64 KiB 头限制、
最多32条在途连接；Content-Length/chunked/EOF 响应流式转发，保持401/407、Cookie字段。
HTTP/1.1 keep-alive 逐请求处理；101 后 ws/wss 双向透明转发。应用拦截 InputStream 也由 IO 线程按代理需求每次读取至多16 KiB，
用 chunked 响应转发；取消/HEAD/EOF 后关闭流，不整块累积。上游没有 HTTP/2。

归属按注册顺序：主框架完整 URL 精确匹配、Referer 完整匹配、Origin（缺席时 Referer origin）
匹配，最后取最早存活 View；任一匹配多于一个也取最早并发 degraded 事件。
共享 data store 的公开配置不能提供每 View 凭据或端口。

关闭 View 取消所属连接及等待的回调；停止会话取消全部连接并 join 宿主线程。
不记录载荷、Cookie 或凭据。macOS DNS 撤销 run-loop 查询，信任校验禁用 AIA 抓取；
等待信任结果可取消，迟到 OS 完成只保留证书/值型结果，不持有代理、VM 或网络。
