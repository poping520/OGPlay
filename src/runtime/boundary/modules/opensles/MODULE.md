# 子模块：runtime/boundary/modules/opensles

## 职责

- 按 Android 4.4.4 AOSP Wilhelm 定义 `libOpenSLES.so` 的 public ELF surface 与 guest ABI。
- 拥有 OpenSL ES concrete final module、guest object/vtable arena 与对象生命周期；通过构造
  注入 audio/callback service，不反向访问 `AndroidBoundaryHle::Impl`。
- 发布 API19 public function、`SL_IID_*` pointer global/只读 UUID record 与
  AOSP 顺序的 private vtable callable；public data 不进入 callable hot table，private
  method 不进入 dynsym。Engine/OutputMix 与 PCM queue、ANDROIDFD 编码 AudioPlayer concrete handler 直接拥有对象语义。

## 依赖与边界

可依赖 boundary core、memory 及窄化 audio service。不得依赖 facade、JNI、Android media
server、Binder 或 host filesystem；guest address 必须使用强类型并完整预检。
PCM BufferQueue 和 ANDROIDFD + MIME → OutputMix 播放器提供 PLAY，可显式请求 VOLUME、
PLAYBACKRATE、MUTESOLO、EFFECTSEND、PREFETCHSTATUS、SEEK 和 AndroidConfiguration。
播放器查询列表与句柄槽共用接口声明。Engine 仅报告 ANDROID_SDK_LEVEL_19，长度包含终止符，
短缓冲返回 BUFFER_INSUFFICIENT，有空间时写入以 NUL 结尾的前缀。
URI、FD → BufferQueue、ANDROIDBUFFERQUEUE 的 TS/ADTS、录音、元数据、动态增删接口、
混响、均衡器、3D、MIDI、LED、振动、Pitch 和可视化仍不支持。
`OpenSlesMediaHooks` 由 integration 注入同步 FD 窗口捕获与 session 的共享 `EncodedMusicMixer`；
捕获不取 VM 锁，不注入时创建 FD 播放器明确失败。mixer 必须比 module 长寿，session 只混音一次。

## 不变量

- AOSP IID 名称、pointer symbol、16-byte value 及 `const vtable **` 布局保持 API 19 ABI。
- 两种 AudioPlayer 的 AndroidConfiguration 必须显式请求，可在 Realize 前取得；仅支持
  `androidPlaybackStreamType`，默认 MEDIA(3)，接受 API19 的 0..5，配置接入同一 mixer 的
  stream gain。Realize 后禁止更改；Get 支持四字节尺寸查询/不足缓冲报告，未知 key、
  非法参数及其他 Android 配置仍明确失败，不提供系统路由、录音或性能模式。
- FD locator/MIME 在 Create 深拷贝；Realize 不捕获 lease。对照 API19 GenericPlayer 与
  LocAVPlayer，首次 PAUSED/PLAYING 才捕获拥有型 VFS lease 并异步 prepare，等待期间保存请求状态。
  混音泵轮询 prepare、解码失败与完成；自然结束转 PAUSED 并投递 HEADATEND，loop 不投递。
  STOPPED 暂停并回到 0；结束后再次 PLAYING 从 0 开始。未知 duration/position 为 UNKNOWN/0。
  SEEK 按 API19 保留 UNKNOWN 位置归一及 SetLoop 的 `&&` 范围判定；PCM 可选请求暴露 SEEK，
  required 请求失败，取得后的定位/循环返回 FEATURE_UNSUPPORTED。
- PLAYBACKRATE 默认 1000‰，范围 500～2000‰、步长 0，仅支持 NOPITCHCORAUDIO，变速同时变调。
  FD 在 prepare 前保存速率和音量参数，就绪时按解码声道数重算增益。EFFECTSEND 仅支持非正直达电平，
  OutputMix 无辅助效果，指定辅助效果的操作返回 PARAMETER_INVALID。
- 单声道 PCM 必需 MUTESOLO 时创建失败，可选时允许创建。已知单声道不能取得该接口；
  FD 未就绪时可取得，GetNumChannels 返回 0。单声道或未知声道的 mute/solo 操作返回 FEATURE_UNSUPPORTED。
- PREFETCHSTATUS 初始 UNDERFLOW/0，更新周期 100‰。FD 准备成功切到 SUFFICIENTDATA/1000‰，
  按掩码分别通知状态和填充量。准备失败保持 UNDERFLOW/0，仅同时订阅两位时合并通知一次。
  PCM 播放中空队列入队和真实欠载分别更新充足和欠载状态，不按预取环余量推算事件。
- 锁顺序固定为 module → EncodedMusicMixer；mixer 不回调 module。prepare worker 在 Destroy/
  module 析构时取消并 join。FD callback 同样在 module/mixer 解锁后经 callback sink 投递；
  marker/periodic 支持掩码与 PCM 相同。捕获、解码、声部失败保持静音，结构化警告并按媒体编码记账。
- OpenSL 返回失败时按 method/result/guest thread/LR 写结构化警告；必需接口缺失及 GetInterface 失败记录 IID 名称，未知为 unknown。
- EGL/GLES hot path、SVC transport、JNI 与 libc override 语义不因本模块改变。
- PCM playback 只经 facade 的窄化 additive mix 接入会话唯一 audio output。Object/Play/
  BufferQueue callback 在释放 module/mixer lock 后发布到注入的 `OpenSlesCallbackSink`；
  process 使用专用 guest thread/CPU/TLS/stack 执行，callback 内 Enqueue 仍走普通 SVC #2，
  C++ exception 不跨 CPU callback并在 process 边界恢复。
- PCM buffer queue 源采样率按 API19 `android_audioPlayer_checkSourceSink` 只接受
  `SL_SAMPLINGRATE_8`～`SL_SAMPLINGRATE_48` 九档，其余返回 CONTENT_UNSUPPORTED。
- PCM 创建必须经模块构造选项注入 `OpenSlesPcmDevice`，帧数与采样率来自同一模拟设备
  primary output 参数；未注入明确返回 PRECONDITIONS_VIOLATED。预取源帧数为
  `output_buffer_frames * 2 * source_rate / output_sample_rate`（API19 minBufCount=2），
  boundary 不依赖 dexvm_android。缓冲完成回调在整块拉入预取环、交还游戏时产生，
  不等待实际播完。PLAYING 下成功 Enqueue 及切到 PLAYING 都立即补满该播放器的预取环；
  完成回调携带当前 generation，经同一有界 callback sink 在 module/mixer 解锁后投递，
  回调内再次 Enqueue 可继续补满，不等待下一轮混音。marker、update period 与 HEADATEND
  仍只在混音时依据播出位置或真实输出空洞判定，提前预取不触发 play 回调。
  HEADATEND 和 HEADSTALLED 按掩码每次欠载各通知一次，HEADMOVING 只接受掩码，不发回调。
  补入缓冲后允许下一 episode；队列交还完但预取环仍有声音时不触发，不改 PLAYING 状态。

## 测试

IID ELF/data ABI 覆盖于 `tests/runtime/bionic_profile_tests.cpp` 与
`tests/runtime/boundary/integration/android_boundary_opensles_tests.cpp`；模块函数和音频状态测试
位于 `tests/audio/open_sles_pcm_mixer_tests.cpp`，process callback thread、TPIDRURO 与 callback
内 SVC #2 re-enqueue 端到端覆盖于 `tests/runtime/android_guest_call_session_tests.cpp`。
