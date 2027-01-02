# 模块：runtime/net

## 职责

guest 进程唯一的 socket 栈。ARM socket syscall 与 `libcore.io.Posix` socket native 共用同一组
socket 对象与描述符号；AF_UNIX 与回环在进程内实现，其他目的地只在联网模式经宿主出口；
提供两个进程内解析入口：netd `dnsproxyd` 端点供原版 Bionic 使用，模拟路由器的 DNS 服务供游戏自带的解析器使用。

## 依赖

`runtime/vfs`（描述符对象、FD 表、就绪计数）与 `hal`（`HostNetwork` 出口、`base::Logger`）。
不依赖 syscall、dexvm、JNI 或 integration；上层经 `GuestNetworkStack` 和 `DownloadHttpGet` 调用。

## 公共 API

- `GuestNetworkStack(vfs, config)`：会话持有，生命周期短于 VFS；`Stop()` 使所有阻塞与后续操作
  失败（EBADF），并取消、等待 DNS 工作线程退出；会话关闭时调用，宿主出口须存活到它返回。
- `Socket/SocketPair/Bind/Connect/Listen/Accept/LocalName/PeerName/Send/Receive/ShutdownSocket/
  SetOption/GetOption`：Linux ARM 语义，返回值为非负结果或负 Linux errno；描述符是 VFS 对象，
  dup/fork/close-on-exec/O_NONBLOCK/poll 与文件同表。
- `Resolve/ReverseLookup`：数字地址、API19 hosts（localhost、ip6-localhost），联网模式再查宿主解析器；
  Resolve 可接取消谓词，macOS 代理使用 HAL 可取消查询，会话 Stop 也参与取消。
- `DecodeSockaddr/EncodeSockaddr/ParseNumericAddress/FormatNumericAddress/IsLoopback`：sockaddr_un/in/in6
  编解码与地址工具。
- `OpenServiceStream(address, wake, error)`：进程内宿主服务（WebView 代理上游与本地下载器）的非阻塞出站流，
  返回 `ServiceStream`（FinishConnect/Send/Receive/ReadinessSocket）。不进入 guest 描述符表；
  与 Connect 同一网络策略和 `runtime.net` 出口日志：回环连到进程内监听者，其他地址须联网模式。
  进程内对端变化或 Stop 时调用 `wake`（任意线程、可能持栈锁，只能发信号）；联网时宿主 socket 只暴露
  给就绪等待。Stop 后全部调用 EBADF。
- `Traffic()`：创建以来与非回环对端收发的载荷字节数，含 guest socket 与服务流；窥视、回环和 AF_UNIX 不计，
  宿主 socket 不提供包数与协议头开销；进程内 DNS 服务的数据报也不计。
- `NetworkMode`：`disabled`（`network_policy=disabled`，CLI 默认；启动器设置默认 allow）、`loopback`、`online`（`allow`）。

## 不变量

- 设备状态唯一：离线时如同 Wi-Fi 开启未连接的手机——AF_UNIX、127/8、::1 可用，其他目的地
  connect/sendto 返回 ENETUNREACH，名字解析失败；联网时 Wi-Fi 已连接，设备地址为
  `device_ipv4`（默认 192.168.1.100），只有 IPv4。连接性服务、接口表与 `AI_ADDRCONFIG` 取同一事实。
- 回环与 AF_UNIX 永不经过宿主：TCP 监听/连接、UDP 投递与 socketpair 在进程内按端口/路径登记表配对，
  IPv4 与 IPv6 共用端口空间（IPv6 socket 经 IPv4 映射地址访问 IPv4 端点）；临时端口 32768–60999。
  进程内队列以 212992 字节为界，满时阻塞或 EAGAIN；不监听宿主端口，局域网不可达本进程。
  唯一窄例外为 macOS 14+、Windows 与 Android guest WebView：runtime/webview 通过 HAL 在 IPv4 回环地址随机端口（Android 每生命周期随机地址，其他平台为 127.0.0.1）
  接受系统引擎请求，随机凭据认证后才处理；不改变 guest 回环的进程内规则，不对局域网开放。
  代理上游仍只经本栈，离线模式额外拒绝代理的所有远程请求（包括 URL 中的回环地址）。
- 外部流与数据报只在联网模式经 `HostNetwork` 的非阻塞宿主 socket；getsockname 报设备地址与宿主
  分配的端口，不暴露宿主网卡地址。宿主 socket 的就绪无通知，poll/阻塞按 10 ms 片复查。
- UDP 发送从不因对端无人监听而失败。socket 已 connect 且目的地就是该对端时，端口不可达以一次性
  ECONNREFUSED 报告：poll 置 POLLERR，由下一次收发或 SO_ERROR 取走；未 connect 的 socket 得不到报告。
  回环在进程内判定；外部对端把 connect 传给宿主 socket，由宿主网络报告。
- 阻塞操作不持栈锁访问宿主；按 SO_RCVTIMEO/SO_SNDTIMEO 超时返回 EAGAIN（connect 为 EINPROGRESS），
  以 VFS 线程绑定的中断谓词返回 EINTR。关闭（最后一个打开状态退役）立即唤醒等待方并使其 EBADF；
  对端读端已关闭时写返回 EPIPE，不产生 SIGPIPE。
- 选项：SO_TYPE/DOMAIN/PROTOCOL/ACCEPTCONN/ERROR/REUSEADDR/KEEPALIVE/BROADCAST/RCVBUF/SNDBUF（读回为
  请求值两倍）/LINGER/RCVTIMEO/SNDTIMEO/PEERCRED（进程 pid/uid/gid）、TCP_NODELAY、IP_TTL/TOS 与
  组播参数、IPV6_V6ONLY 等；宿主相关项转发给宿主 socket，其余只保存。组播成员、SO_BINDTODEVICE
  不支持。
- dnsproxyd：连接 `/dev/socket/dnsproxyd` 得到一次性会话，按 API19 netd `DnsProxyListener` 协议回答
  getaddrinfo/gethostbyname/gethostbyaddr（"222"+记录，失败 "401"）；addrinfo 为 32 位 ARM 布局，
  socktype 为 0 时按 bionic explore 顺序展开 DGRAM/STREAM/RAW。解析失败与 netd 一样由 Bionic 报
  EAI_NODATA。
- DNS 服务：联网时 `gateway_ipv4`（默认 192.168.1.1，同时是 DHCP 与 DNS 地址）的 UDP 53 端口由进程内应答，
  不监听宿主端口；该地址的 TCP 53 拒绝连接，其他端口是普通出口。回环 53 端口没有服务，与真机一致。
  A/AAAA/PTR（仅 IPv4 反查）与 dnsproxyd 共用同一解析路径，TTL 60 秒；其他类型和类返回 NOTIMP，畸形请求 FORMERR，
  域名不存在 NXDOMAIN，无该族地址返回空应答，其余失败 SERVFAIL。不支持 EDNS，应答按整条记录裁到 512 字节，
  不置 TC。发送方不等待解析：最多 4 个工作线程，同名在途查询（含重传）共用一次解析，在途上限 64，超出丢弃。
- 可选 `logger` 记录名字查询与出口 connect（`runtime.net`），不记录载荷。

## 支持边界

不支持：辅助数据（SCM_RIGHTS）、OOB、raw/packet/netlink socket、AF_UNIX 自动绑定与文件系统节点、
DNS over TCP、宿主端口监听与局域网入站、组播成员、对外 IPv6（设备无 IPv6 地址）、宿主代理设置（TUN 模式代理
对宿主出口透明）。

## HTTP 下载服务

`DownloadHttpGet` 是在调用方宿主线程同步运行的 HTTP/1.1 GET 下载器，不依赖 DexVM、Android 或 frontend。
解析及连接统一经 GuestNetworkStack 的服务流/HostNetwork，不创建 guest FD 或监听宿主端口；
仅 online 模式执行，其他模式返回 offline，由上层决定等待状态。下载器不决定 Android 状态或权限。

支持 http/https、绝对/相对重定向（与 API19 DownloadThread 一致，最多 5 次 HTTP 请求，301/302/303/307）、
Content-Length、chunked/有界 trailers、ETag/Range 续传；无长度且非 chunked 按原版无法续传失败。
响应体按最多 16 KiB 块交给写入回调，不整块驻留内存，文件/配额错误保留给上层；行限 8 KiB、
请求/响应头及 trailers 各限 64 KiB。拒绝冲突 framing、不支持的编码、坏 Content-Range 和截断响应。

HTTPS 经 HostTls 内存 BIO，系统根链校验和 `HostTlsCertificateMatchesName` 主机名校验均必须成功，
不接受自签名或主机名例外；证书验证时间由上层统一 Clock 的墙钟回调提供。
所有读写等待都检查取消，IO 超时 30 秒取显式 deadline Clock；HAL 等待只阻塞宿主线程，不推进 guest 时间。
解析、连接沿既有 runtime.net 出口日志，HTTP 请求/状态/完成/失败记 runtime.net.download，不记录正文。
下载线程必须先取消并退役，再销毁网络栈、Clock 和写入接收方。宿主解析器取消能力沿 HostNetwork 契约。
