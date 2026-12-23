# 模块：audio

## 职责

实现 guest OpenSL ES、AudioTrack、MediaPlayer/SoundPool 语义并对接 HAL 音频/视频时钟。

## 公共 API

- `JavaSoundPoolState`：保存 Java SoundPool 的可用/已销毁生命周期；initialize/destroy
  只在真实状态迁移时递增计数，重复调用幂等；voice 按普通 pool / big 分类并以
  resource + instance 标识，stop-all 可按类别清理且可保留一个 resource；已加载资源按
  类别 + resource 独立建账，pending load request 与 loaded 状态分离，供加载、查询、播放
  与卸载共享。
- `DecodeOggVorbis`：从有界内存输入解码 Ogg Vorbis，事务发布拥有型 mono/stereo PCM16、
  采样率与帧数；使用仓库固定的 stb_vorbis 1.22（MIT 或 public-domain 双许可）。
- `EncodedAudioSource`：统一 resid、APK entry、VFS path 与纯字节区间；`revision` 区分同路径
  替换，`lease` 标识已捕获的 FD 窗口。来源读取仍由上层注入，audio 模块不解析 APK/VFS。
- `EncodedAudioDataSource`：窄拥有型接口只发布 `Size` 与带 `stop_token` 的 `ReadAt`；
  decoder 按块消费，来源寿命覆盖 prepare/playback，取消只终止当前任务。
- `EncodedMusicMixer` / `EncodedAudioStream`：音乐按 OGG/MP3/WAV/MP4（M4A）bitstream 分块读取，
  不缓存整首 PCM；SoundPool 仍用短音效全量缓存。创建音乐实例不占声部，首次 start
  申请声部，MediaPlayer 与 OpenSL FD 播放器共用 32 声部上限。pause、stop 和自然结束保留声部，reset、release、finalize 或成功重设源时释放。
  EncodedMusicMixer 默认 1 倍速，OpenSL FD 支持 0.5～2 倍速，不校正音调。速率只改变每个输出帧
  消耗的源帧数，位置、时长、循环和结束均按源时间计算。
  声部耗尽时 runtime 记账并异步投递 MediaPlayer error（NO_INIT, 0）。
  所持编码窗口总量 128 MiB、单窗口 64 MiB；每 decoder PCM 块 16 KiB，Vorbis codec arena 上限 2 MiB。
  元数据准备在实例拥有的 jthread 中进行；每实例最多一个任务，不 detach，reset/release/
  重设源先取消并 join；提交验证任务身份。MP3 准备扫描 demux 后的压缩帧时长并扣除 gapless
  裁剪量，所得总帧数用于时长和播放边界。后退 seek 重置解码器并
  从头丢弃至目标帧，保持精确 PCM；不承诺常数时间 seek 或无欠载的实时性能。
  后续块解码失败停止对应音乐，保存可选编码失败原因供 runtime 记账/投递 MediaPlayer error，不停止其他音源。
- `JavaSoundPoolMixer`：用注入的编码资源 loader 按 source 去重解码；独立 PoolId 隔离
  sample/voice，`PlaySample` 使用 AOSP left/right/priority/loop/rate，maxStreams 按
  priority 然后最旧抢占；loader 不存在时保持显式 disabled，缺失/损坏资源保留可查询失败原因。
  unload/release 在最后一个池引用消失时回收 decoded cache；autoPause/autoResume 只作用于
  receiver 所属池，且不会恢复此前手动暂停的 voice。
- `OpenSlesPcmMixer`：为 Virtual `libOpenSLES.so` 保存线程安全 PCM player/queue，支持
  mono/stereo、unsigned PCM8/signed little-endian PCM16、跨 buffer 线性重采样、
  millibel volume、mute、pan、独立左右声道 gain、无符号 32 位回绕的 playback head，
  以及多 player 64-bit 累加后一次饱和。AudioTrack STREAM/STATIC 与 OpenSL buffer
  queue 使用不同 stop/clear 语义；STATIC 数据不被播放消费。
  OpenSL buffer_queue 以已复制的宿主 Buffer 构成预取环，不再复制 PCM；游戏可见 count/capacity
  只计尚未交还块。OpenSL 接口在入队、进入 PLAYING 及每轮混音前后都补满预取环，
  对应 API19 AudioTrack 的连续拉取循环：整块拷入 track 即交还、回调并推进 play_index，
  不等待下一轮混音；回调内再次入队沿同一路径继续预取，直到环满。
  加速播放在单轮混音中预取不足且仍有未拉取块时续拉，1 倍速的回调时机和预取深度不变。
  实际 position 仍按播出推进，保留跨块插值与分数相位。播放推进不得越过已拉取帧，
  尚未交还的块永不在混音中退役（源采样率高于输出时步长大于 1 仍成立）。深度必须显式设置为正数，
  由上层按模拟设备 primary output 的帧数、采样率与源采样率换算 API19 minBufCount=2。
  Clear 丢弃预取及未交还队列并复位；STOPPED 丢弃已交还未播帧、清除部分拉取进度，
  保留未交还块从头播放；PAUSED 冻结播放与预取。Clear→flush / STOPPED→stop 的丢弃区别
  依据 Wilhelm 调用关系推断，参考目录未含 API19 libmedia 实现。
  buffer_queue 与 API19 IBufferQueue::Enqueue 一样接受任意非空、正字节长度（仍受容量与字节上限约束）；
  AudioTrack STREAM/STATIC 的入队仍要求整帧对齐。每块只播放 `size / BytesPerFrame` 个整帧，
  尾部不足一帧的字节丢弃，不跨缓冲拼接；这与 AOSP 消费侧按字节复制的行为存在差异。
  零帧块入队仍占一个游戏可见队列槽，PLAYING 下随入队即时 TopUp（否则等恢复 PLAYING）
  按入队顺序立即交还并移除，
  即使预取环已满也推进 play_index、产生完成回调并更新 GetState，不推进播放位置。
  Clear 丢弃它且不回调，STOPPED 保留未交还块，PAUSED 不拉取。诊断队列字节包含尚保留的
  尾部字节，随整块退役一起移除；零帧块在交还时移除全部字节，消费帧统计只计实际播放的整帧。
- `ToneGeneratorMixer`：按 API19 `ToneGenerator.cpp` 的音调表、分段时长和定点振荡器合成单声道音调，
  混入输出累加器；每个实例独立音量，`Start` 替换当前音调，`Stop` 按原版在一个块内淡出，两者都不等待音频回调。
  设备无运营商国家码，区域音调只用 CEPT 变体。
- `DecodeWav`：解码有界 RIFF/WAVE PCM8/16 mono/stereo，拒绝压缩 WAVE。
- `ExternalAudioDecoder`：生产由集成层注入 FFmpeg，用于 MP3 和 MP4/M4A AAC。读取有界的交错 S16
  PCM 块并支持回到流首，audio 模块无需链接 video。MP3 支持 ID3v1/ID3v2，允许 ID3v1 前的无帧尾部填充，
  并按 API 19 `GetMPEGAudioFrameSize` 的行为拒绝 free-format。
  API 19 `MP3Extractor` / `XINGSeeker` 提供 encoder delay/padding，`AwesomePlayer` 的软件解码由
  `OMXCodec` 的 `SkipCutBuffer` 裁剪，SoundPool 通过 `MediaPlayerService::decode` 共用播放解码链。
  FFmpeg 的 MP3 解码显式启用自动 skip-samples 裁剪。
- `DecodeEncodedAudio`：按魔数分派 Ogg Vorbis 和 WAV，SoundPool 的 MP3、MP4/M4A AAC 整段解码
  复用注入接口。解码失败携带封装及可识别的编码名，由 Android 集成层记录
  `android.media.audio_codec.<编码>`，无法识别编码时记录 `android.media.audio_container.unknown`。
- M3/M6 定义对象表、PCM 队列、回调与媒体状态机。

## 不变量

- 音乐与音效来源由标准 MediaPlayer/SoundPool 等 guest 音频 API 提供；不支持 Profile
  封面音乐或 resource 编号到路径的替代映射（ADR-0141）。

- guest buffer 所有权和回调线程明确。
- 音频时钟接入统一 Clock；对象状态可快照。
- PCM 诊断快照按 player 报告实际消费帧、当前队列字节、欠载次数与欠载输出帧，
  AudioTrack 另报告累计写入帧与 periodic callback 的生成、投递和延期数量；统计不得改变混音或回调时序。
  OpenSL buffer_queue 只在 PLAYING 且曾入队后计真实输出空洞，按 episode 累计次数与输出帧；
  新缓冲、Clear/STOPPED/PAUSED 复位 episode，Clear 后未重新供数的空闲不计。
  混音器单独报告首次欠载事件供 HEADATEND 使用；交还块或仅恰好播到尾端不代表欠载。
- 编码资源的来源与路径解析发生在上层；音乐播放器只接收拥有型
  `EncodedAudioDataSource`，不得在接入后再复制完整编码源。OGG/MP3 输入请求块不超过
  64 KiB，Vorbis header arena 不超过 2 MiB；WAV 用定位读取。短 SoundPool 音效才允许
  上层显式、有总量上限的 ReadAll。
- 编码音频输入最大 64 MiB、整段解码 PCM 最大 128 MiB，输出为 1/2 声道和正采样率；空、损坏、
  超限或不支持流必须在发布 PCM 前明确失败。WAV 容器不得当作裸 PCM。
- SoundPool resource 只有在上游完成真实加载后才能 `MarkLoaded`；未接入加载、解码和
  输出前，load/play 只能留下可查询 pending request，查询必须返回目录事实，不得发布
  loaded/playing 成功；play 只有在 loaded 后才能以 resource + instance 创建 voice。
- SoundPool 音量必须是有限的 `[0, 1]` 值；同一 voice 的重复 play 更新状态而不复制身份。
- SoundPool voice control 以类别 + resource + instance 精确寻址；pause/resume 只迁移已有
  voice，stop 删除 voice，pitch 只接受 `[0.5, 2]`，reset 记录可查询的重置事实。
- 批量 pause/resume 只迁移指定类别的现有 voice，已处于目标状态的 voice 保持幂等；
  state 与 mixer 必须在同一受检 handler 下同步提交。
- looping 是每次 play 的显式 voice 状态；mixer 到 PCM 尾部只回绕 looping voice，普通
  voice 仍自然结束，pause/resume/reset 不得丢失 loop 事实。
- SoundPool 状态必须可由不同 guest JNI 线程安全访问；destroy 同时清空所有 voice，
  与 loaded resource；initialize 不得恢复已销毁的状态。stop 只影响 voice，不得隐式卸载。
- mixer 控制和 render 共用内部锁；mono 复制到双声道，mono/stereo 通过有界线性重采样
  消费 position，跨 buffer 保留分数相位；多个 voice 以 64-bit accumulator 累加，
  仅在最终设备格式上饱和。
- PCM 与 FD 共用 OpenSlesVolume 增益计算。音量和直达电平先按毫贝相加，声道静音优先于独奏。
  声像关闭时仍保存位置并恢复居中。开启时单声道用等功率 cos/sin 分配，立体声或未知声道按左右平衡衰减。
- OpenSL mute 只把当前 player 的输出 gain 置零，不暂停 source position、queue 消费或
  consumed-buffer callback；pause/stopped 才停止 mixer 时间推进。
- AudioTrack/MediaPlayer 保存 stream type，SoundPool 按池保存；stream gain 与实例 gain
  相乘，静音仍消费 PCM。默认 OpenSL/legacy 音源归 STREAM_MUSIC；不映射系统设备路由。
- AudioTrack stereo gain 与 OpenSL millibel/mute/pan 在同一 player 上相乘；播放头按已消费
  source frame 计数并无符号 32 位回绕。STREAM stop 复位 head 但保留队列；STATIC stop
  回到缓冲起点且保留样本；pause 冻结播放并打断当前阻塞的 STREAM write。flush 仅在非 playing 时丢弃 STREAM 队列且不改 head。
- AudioTrack MODE_STREAM 使用 mixer 的可中断 blocking enqueue：空位不足时按帧对齐部分入队，
  阻塞到全部写完；未消费字节（首 buffer 已播放 frame 除外）不超过构造 buffer budget；
  pause/stop/teardown 打断时返回已写入字节。播放、clear、destroy 唤醒
  writer，process teardown 粘性中断。position callback 若同步回填 PCM，同一次 lifecycle pump
  不继续补发过期 periodic callback，但剩余跨越周期必须保留到后续安全点，避免丢回填事件；
  queue item capacity 只作内存护栏，不定义正常延迟。

## 禁止

- 不直接调用 CoreAudio 等平台 API。
- 不为某个资源编号硬编码封面音乐。

## 测试

`tests/audio/` 的 ABI、状态机和无设备离线混音测试。

`OpenSlesPcmMixer::TrySnapshot(player)` 使用 try-lock，仅复制已有 player 标量统计；竞争或 player 不存在返回 nullopt，不触发混音、消费或回调。

`TrySnapshotBufferQueues()` 以单次 try-lock 复制有界 OpenSL 队列诊断，忙时返回 nullopt。
