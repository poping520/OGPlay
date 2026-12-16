# 模块：runtime/webview

为 guest WebView 提供进程内认证 HTTP 代理：支持 CONNECT 和 HTTP absolute-form 两种入口，
macOS 14+、Windows WebView2、Linux WebKitGTK 与 Android 宿主 WebView 装配，macOS 13.x 仍直连。
依赖 HAL 的回环接受、可取消就绪等待（HostWaiter）、内存 TLS BIO，以及 runtime/net 的服务流出口；不依赖
DexVM、JNI 或 Android。回调只进入值型队列，通知上层排队，不在宿主线程执行 guest。

每会话按需共享一个代理，随机回环端口、随机 realm 及随机凭据；407 认证前不打开上游。上游所有 DNS、
connect/send/receive 经 GuestNetworkStack 的 `OpenServiceStream`，离线全部拒绝；上游不占 guest 描述符，
guest 看不到、关不掉也继承不到。CONNECT 后探测 TLS，WebKit 侧
只提供 HTTP/1.1；内存自签叶证书由宿主按证书精确批准，Linux 在隧道建立前按主机登记。上游客户端 TLS
经 HAL OpenSSL，宿主根与主机名都校验，错误暂停等待 guest 决定，默认 cancel；cancel 拒绝该 View 当前导航内等待及重试的错误证书请求。

按每个解密 HTTP 请求调度 IO 拦截，null 继续上游。固定 16 KiB 转发缓冲、64 KiB 头限制、
最多 32 条在途连接（构造参数）：槽满时不 accept，超出的连接留在监听 backlog（SOMAXCONN），不丢弃；
槽满且有新连接等待时，回收空闲超过 60 秒的 keep-alive 连接，空闲连接在请求边界才可回收。
Content-Length/chunked/EOF 响应流式转发，保持401/407、Cookie字段。
HTTP/1.1 keep-alive 逐请求处理；101 后 ws/wss 双向透明转发。应用拦截 InputStream 也由 IO 线程按代理需求每次读取至多16 KiB，
用 chunked 响应转发；取消/HEAD/EOF 后关闭流，不整块累积。上游没有 HTTP/2。

absolute-form 每个请求独立验证代理凭据、network_policy、URI authority 与 Host，再重新选择 View；
拒绝 userinfo、非法/空端口、Host 缺失/重复/冲突和非法 URI。接受 http://，仅 Upgrade 为 websocket 时也接受 ws://。HTTPS、WSS 必须 CONNECT。
写上游前转为 origin-form，剥除 Proxy-*、连接指定的逐跳字段及 keep-alive/TE；保留 Upgrade 所需字段。
跨源 keep-alive 不共享上游连接，每个请求重新连接，不能继承前一个请求的认证或来源。
认证之后、路由/guest 回调/出口之前，拒绝代理自身监听目的地并返回 403：macOS/Windows/Linux
按 127.0.0.1 与监听端口匹配，Android 按随机监听地址匹配全部端口；包含 CONNECT、
absolute-form 的每次请求及 ws Upgrade，IPv4-mapped IPv6 的相同地址也拒绝。
Android 每个代理生命周期在 127/8 中随机选择地址（避开 127.0.0.0/24），macOS/Windows/Linux 保持原地址。
未认证仍在解析目标和出口前返回 407；拦截/流式响应和 ws Upgrade 复用 CONNECT 的处理路径。
认证后的 GET http://ogplay-webview.invalid/ 在代理内返回空页，不查 View、不通知 guest、不访问上游。
Linux 安装两个可选回调。CONNECT 通过认证、目的地和网络策略检查后，等待隧道准备完成再返回 200。
失败、超时（3 秒）、客户端断开或代理停止均取消等待。未安装回调的宿主沿用原路径。
预认证成功后，缺少有效凭据的 CONNECT 或 WebSocket Upgrade 仍返回 407，同时触发恢复通知。
同一代理仅允许一次恢复在途，两次通知至少间隔 250 ms。普通 HTTP 认证由引擎处理。

归属按注册顺序：主框架完整 URL 精确匹配、Referer 完整匹配、Origin（缺席时 Referer origin）
匹配，最后取最早存活 View；任一匹配多于一个也取最早并发 degraded 事件。
共享 data store 的公开配置不能提供每 View 凭据或端口。

每条连接与 accept 线程各有一个 HostWaiter，同时等待客户端、上游 socket 与唤醒通道；进程内回环上游、
View 回复/取消、回收与 Stop 都只经唤醒通道通知，无定时轮询，空闲时不产生周期唤醒（`WakeupCount` 可测）。
关闭 View 取消所属连接及等待的回调；停止会话唤醒并 join 全部宿主线程，取消延迟有界（定向测试 <500 ms）。
不记录载荷、Cookie 或凭据。macOS DNS 撤销 run-loop 查询，信任校验禁用 AIA 抓取；
等待信任结果可取消，迟到 OS 完成只保留证书/值型结果，不持有代理、VM 或网络。
