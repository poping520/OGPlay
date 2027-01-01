# 任务：FastArm JIT 后端

目标：在 FastArm 内开发 ARMv7 → arm64、x64 的自研 JIT，稳定后逐平台取代 Dynarmic。
依赖：[fastarm](../../src/fastarm/MODULE.md)、[解释器](../../src/fastarm/src/interpreter/MODULE.md)、[cpu](../../src/cpu/MODULE.md)、
[memory](../../src/memory/MODULE.md)。
范围：A32/T16/T32、VFPv3-D32、NEON，指令覆盖与现有 FastArm 相同；宿主为 macOS、Android、iOS（TrollStore/越狱）arm64 与
Windows、Linux x64。
不含：普通签名 iOS（继续用解释器）、A64 guest、SWP/VFPv4、解释器与 JIT 之间的运行时切换。

## 当前状态与下一步

J1 完成（2026-12-30）：trace 收集、标志与 LR 分析在 `fastarm_core` 的 `trace.*`，解释器已改用；`fastarm_bench` 可与 Dynarmic 对比。
J2 与 J4 完成（2026-12-30）：`fastarm_jit` 直接生成绝大部分整数、标量 VFP、NEON 指令和字宽独占访问，其余走参考解释器。
多线程共享缓存，支持并发和按范围失效，写满时分区回收。10 份录制逐段一致，并发加压零差异。
相对 Dynarmic 的耗时：game 0.52，game-wide 0.30，mixed 0.63，vfp 0.62，neon-int 0.85（T32 0.97），neon-pairs 0.42，
neon 0.12，neon-f32 0.05，exclusive 0.56，call 0.28，svc 0.34，invalidate 0.23。4 线程共享吞吐为单线程的 3.9 倍，
每 1 ms 失效一个热函数时下降约 6%～7%。
录制热态：《Wild Blood》游戏 0.57、加载 0.65，MC3 0.56，Xenowerk 0.54，Temple Run 0.16，probe-play 0.70，sky-s1.5 0.55，
除 Temple Run 外 9 份的几何平均为 0.60。冷启动为 0.15～0.36。
生成代码约每条客体指令 11～19 字节。Dynarmic 仍是默认后端。
J5-A 完成（2026-12-30）：macOS 用 `OGPLAY_FASTARM_JIT=ON` 构建选用 JIT，进程共享一份 32 MiB 缓存。
Probe 3D 分项（ms，Dynarmic / JIT）：脚本 317 / 176，物理 1175 / 723，人群 175 / 108，动画 172 / 56，粒子 3.4 / 3.4，
动态代码 88 / 60。整轮 113 / 154 FPS。CPU、runtime 定向测试和线程、内存映射相关的 Probe 用例与 Dynarmic 结果一致。
J5-B 完成（2026-12-30）：Android 用 `-PogplayCpu=jit` 选用 JIT，memfd 双映射已在 Android 15 应用进程内验证。
PJZ110 上 Probe 3D 整轮 40.7 / 46.9 FPS，每帧 CPU 时间 28.0 / 23.0 ms，提升小于 macOS，原因未剖析，留到 J6。
J5-C 已接入（2026-12-30）：iOS TrollStore 版用 `OGPLAY_IOS_TROLLSTORE_CPU=jit` 打包选用 JIT，`vm_remap` 双映射。
iPad Pro（A12Z，iPadOS 16.2）上 Probe 3D 第一个场景的实时读数为 Dynarmic 80～95、JIT 110～120 FPS。
整轮与分项成绩、前后台恢复、退出后同进程再次进入游戏未验。
J7-A1 完成（2026-12-31）：`fastarm_core`、解释器、测试和 bench 支持 MSVC，JIT 共用层改为按字节处理，架构相关部分集中在 `arm64/architecture.h`。
arm64 上 10 份录制的译文与改动前逐字节相同，性能不变。Windows 上 `fastarm_tests` 与 Dynarmic 对照零差异，x64 Dynarmic 的 FPSCR 标志偏差单列。
Windows（i7-14650HX，MSVC）上解释器相对 Dynarmic 的耗时：game 5.15，game-wide 1.90，mixed 3.28，vfp 84，neon-int 122，neon-f32 61，
exclusive 1.26，call 2.51，svc 1.17，invalidate 0.12。x64 没有汇编执行核，浮点与 NEON 由整数实现逐条模拟，因此未直接生成的浮点指令代价很高。
J7-A2 完成（2026-12-31）：x64 整数后端在 Windows（MSVC）上通过全部 JIT 测试，10 份录制逐段一致。Mac 上用 Rosetta 复核了 System V 约定，
录制、随机加压和 6 线程并发失效均零差异，arm64 译文逐字节不变。Linux 尚未构建或运行。VFP、NEON 和独占访问走参考解释器。
Windows 上相对 Dynarmic 的耗时：game 0.66，game-wide 0.58，mixed 0.75，call 0.34，svc 2.10，invalidate 0.55。录制译文平均 27.4 字节/条。
J7-A3 完成（2026-12-31）：x64 直接生成字宽 LDREX/STREX，译文压缩为录制平均 22.7 字节/条。Windows 上三个并发程序累计 12 分钟、41 亿条指令零差异，
独占访问加压计数精确。Linux x64（Ubuntu 24.04，Clang 18，VMware）两项测试与并发加压通过。
Windows 上相对 Dynarmic 的耗时：game 0.51，game-wide 0.51，mixed 0.73，call 0.25，exclusive 0.21，svc 1.72，invalidate 0.41。
svc 绝对耗时 11.8 ns，Dynarmic 为 6.9 ns，按 Xenowerk 每帧 1.4 万次计约多 0.07 ms。invalidate 为 16.8 µs，Dynarmic 为 41.3 µs。
4 线程共享吞吐为单线程的 4.0 倍，每 1 ms 失效一个热函数时下降约 10%。
J7-B1 完成（2026-12-31）：x64 直接生成标量 VFP，浮点差分含累计异常标志零差异。Windows 上相对 Dynarmic 的耗时：vfp 0.69，f64_chain 0.86，
f32_arrays 1.00（T32 1.02），f32_matrix 0.88，f32_vector 0.72，f32_compare 0.55，particles 0.76。录制的慢路径次数减少 94%，译文平均 25.3 字节/条。
整数项比 A3 偏慢：game 0.54，mixed 0.79，call 0.27。J7-B2 交替复测后确认，game、call 的差异在波动范围内，
matmul（慢约 14%）和 mixed 受译文起始位置影响。16、32 字节对齐的收益不稳定，体积增加 1.8%～4.7%，保持 4 字节对齐。
J7-B2 完成（2026-12-31）：x64 直接生成 NEON，范围与 arm64 相同。差分、加压和 10 份录制零差异，Mac 上用 Rosetta 复核通过，arm64 译文逐字节不变。
Windows 上相对 Dynarmic 的耗时：neon-int 0.42（T32 0.80），neon-f32 0.34，neon-pairs 0.24，neon 0.31。译文平均 25.5 字节/条。
录制除 Temple Run 外 9 份的几何平均，冷启动 0.27，热态 0.646，其中 probe-gl 0.83、sky-s1.2 0.81，主要受 SVC 往返限制，其余 0.55～0.79。
Temple Run 热态 0.22。热态距 0.65 的门槛很近，属于测量波动可以改变结论的范围。
x64 Dynarmic 的 FastDispatch 和 ReturnStackBuffer 不检查预算，会越过录制的段边界，重放用的副本补了检查，耗时约多 2%。
J7-C 完成（2026-12-31）：Windows 和 Linux x64 同时开启两个构建选项即选用 JIT，默认仍为 Dynarmic。缺少 CPU 特性时启动报错退出。
Windows（i7-14650HX，RTX 4060 Ti）上 Probe 3D 分项（ms，Dynarmic / JIT，三次中位数）：脚本 404 / 220，物理 1479 / 918，人群 215 / 151，
动画 148 / 53，粒子 8.4 / 3.2，动态代码 80 / 41。整轮 104.7 / 144.1 FPS，每帧 CPU 时间 11.25 / 7.96 ms。
进程工作集比 Dynarmic 多约 62～75 MiB，来源未剖析。Linux 只验功能，在 VMware 中跑完 Probe 3D 六项。
x64 遇到已被其他译文内联的直接分支目标时，改为建立共享入口，动态代码项由 121.7 ms 降到 41.1 ms，缓存不再回收。
Mac 上用 Rosetta 复核，差分、加压、并发失效和 10 份录制零差异，录制耗时的几何平均再降 2%（冷）和 3%（热），arm64 译文逐字节不变。
x64 Dynarmic 有 4 个浮点状态用例失败，默认构建同样失败，与 JIT 无关。
arm64 优化（2026-12-31）：间接调用和返回改为就地查表，跳转表仍共用一个跳转点，翻译时复用临时缓冲并去掉前向标签的堆分配。M1 Pro 上录制（除 Temple Run 外 9 份）的
几何平均热态耗时降 2.4%，冷启动降 13%，Temple Run 降 30%。game-wide 快约 20%，翻译和失效快约 22%。
跳转表若也就地查表，目标随机的 switch 会慢约 10%，录制平均快不到 1%，因此不采用。x64 译文逐字节不变。
同次剖析：访存检查和查页表约占热态耗时的 19%（去掉后的上限），是剩余空间最大的一项。
arm64 合并同基址访存检查（2026-12-31，5acf09827）：9 份录制的热态几何平均降约 6%，译文降到 10.67 字节/条。拆分复测，其中约 3% 来自同一提交中
无条件 SVC 的提前处理（集中在 probe-gl、sky-s1.2 和 wildblood-load，x64 共用），合并访存本身约 3%：《Wild Blood》游戏 6%，MC3 5%，sky 与 Xenowerk 约 4%，
其余接近零，冷启动因此多约 3%。整组检查失败一次，来源译文即改为逐条检查，直到失效或回收。录制中这类译文占执行指令的 0.3%～17%，大多在开头出现，
全部退回时也不慢于合并前。长时间游戏中的占比未测，留到 J6 核对。
J6 本机部分完成（2026-12-31，5acf09827），默认后端未改。macOS（M1 Pro，720p，不限帧，同一场景，Dynarmic / JIT）：《Wild Blood》国王村
80.8 / 100.3 FPS，MC3 第一关屋顶 160.6 / 180.4，Dead Trigger（Unity 4.2）第一关 179 / 222，每帧 CPU 分别降 21%、17%、33%。
Temple Run（Unity 4.6）与 Xenowerk 封顶 60 FPS，两端持平，Temple Run 跑酷最低 40 / 46 FPS，首帧到标题的加载 3.8 / 1.5 s。画面一致，JIT 无崩溃。
Android（PJZ110，不限帧）：MC3 第一关室内约 92 / 105～115 FPS，每帧 CPU 约降 17%。《狂野飙车 7》夏威夷赛两个时段平均 49 / 57 和 47 / 53 FPS，
每帧 CPU 约降 20%。均以退出码 0 关闭，JIT 切后台再返回正常。手机频率波动大，Android 数值只作方向参考。
合并访存的退回比例（统计版，持续移动约 4 分钟）：《Wild Blood》2200 亿条指令内稳定在 11%，MC3 战斗中约 30%，都在进场后不再增长，无需改动。
测试中 Dynarmic 下 Temple Run 启动偶发崩溃，是 Unity 初始化的时序竞争，见[已知问题](../state/KNOWN-ISSUES.md)。
J6 剩余：Windows 游戏对比、Linux 功能验证、iOS TrollStore 的完整 Probe 3D 与前后台，之后由用户确认是否切换默认后端。
arm64 降低 SVC 往返开销（2026-12-31）：原来用 BL 进入退出桩，宿主的返回预测每次都失败。改为就地 ADR 加 B 后，往返由 15.3 ns 降到 9.7 ns，
解释器为 8.8 ns。同一原因使宿主调用短函数快 1.76 倍。9 份录制的几何平均热态降 4.2%，冷启动降 2.7%，probe-gl 与 sky-s1.2 热态降 12%，
《Wild Blood》加载降 5%，MC3 降 3%。x64 本来就用 JMP 进入退出桩，没有这个问题，译文逐字节不变。
同时修复 5acf09827 使 Thumb fib 变慢的 11%：PUSH 写回恢复复用已算好的地址，间接跳转表按 128 字节对齐，不再随其他成员改变位置。
复测其余方向（热态几何平均）：去掉全部访存检查和查页表的上限为 19%，只去掉对齐、跨页和空页检查为 6.6%，浮点结果延迟写回约 2.5%。
减少重复译文、译文对齐和放宽查表内存序均无收益。
译文复用已有后缀已复核，保留：sky 两份录制热态快 7%～9%，其余持平，代价是 sha1、fib 慢约 10% 和 5%。
x64 翻译优化（2026-12-31）：复用生成器、自行回填跳转和文字池，MSVC 的 `fastarm_jit` 开启 /Ob3。Windows 上 8 份录制逐段一致，译文与 `318f60acf` 逐字节相同。
每次翻译平均分配由 22.4～70.7 次降到 4.7～8.4 次。除 Temple Run 外 7 份录制的首遍、热态耗时几何平均分别为基线的 0.848、0.994。
translate 从 378.5 降至 317.6 ns/条，translate、invalidate、svc 耗时比分别为 0.839、0.852、0.921。

arm64 权限字节表与固定基址访存（2027-01-01，M1 Pro）：与 `40397851c` 交替计时，除 Temple Run 外 9 份录制的热态耗时几何平均
为基线的 0.933（JIT）和 0.957（解释器），冷启动为 0.960 和 0.966。按相同顺序，`crc32` 耗时比为 0.677 / 0.649，
`svc` 为 1.010 / 1.011，JIT 的 `exclusive` 为 1.002。解释器 LDREX 取数重新依赖权限字节后，
按三轮交替计时的 MIPS 中位数折算，`exclusive` 耗时比为 1.014，`t-exclusive` 为 1.026，`game` 为 0.989。
两个引擎的 10 份录制均逐段一致，x64 译文与基线逐字节相同。
OGPlay 解释器通过含快照恢复的 9 个 FastArm 用例。JIT 的 Probe 3D 分项（三次中位数，ms）为
脚本 152.06、物理 643.68、人群 91.35、动画 52.29、粒子 3.41、动态代码 47.77，退出码 0。

x64 合并同基址访存检查（2027-01-01，Windows）：两组单测通过，8 份录制逐段一致。相对 `346c1b698`，除 Temple Run 外 7 份录制的热态、冷启动耗时几何平均分别为 0.968、1.011。
translate、invalidate、svc 耗时比分别为 1.033、1.020、1.016。7 项 bench 的译文中位数由 20.45 降至 18.10 字节/条。
sort 稳定慢约 7%：内层循环每圈只执行组首，其余成员在侧出口之后。要求第二个成员位于侧出口之前可消除退化，
但 sha1 和 particles 分别少得约 9% 和 6%，录制热态无改善，因此不采用。其余各项均未退化超过 5%。

## 开发期验证

开发期不启动真实游戏，游戏只在 J6 验收时测试。日常按由快到慢的顺序，前一级通过才跑下一级：

| 级别 | 用途 | 命令 | 耗时 |
| --- | --- | --- | --- |
| 差分测试 | 正确性 | `build/fastarm/fastarm_tests`，可加 `fastarm_dynarmic_oracle` | 1 分钟内 |
| bench | 单类代码的速度 | `build/fastarm/fastarm_bench --quick <名称>` | 每项数秒 |
| 录制重放 | 真实游戏代码的正确性和冷、热速度 | `.local/fastarm-jit/replay/run.sh` | 全部 10 份、两种后端约 20 秒 |
| JIT 核对与对比 | 单指令模糊测试加全部录制核对；冷、热耗时对比 Dynarmic | `.local/fastarm-jit/jit.sh check`、`jit.sh speed` | 各约 20 秒 |
| JIT 加压 | 共享缓存的并发失效与回收、密集标量 VFP，与参考解释器比对 | `.local/fastarm-jit/stress.sh` | 约 20 秒 |
| Probe 3D 分项 | 接入 OGPlay 后的各类负载 | `python3 .local/fastarm-jit/probe.py <dyn\|fa> suite 3` | 每个后端 10～15 秒 |
| Probe 3D 整轮 | 接入后的整体帧率 | `python3 .local/fastarm-jit/probe.py <dyn\|fa> pass 2` | 每个后端约 1 分钟 |

- 构建时加 `-DFASTARM_DYNARMIC_BUILD=$PWD/build/release`，bench 会多出与 Dynarmic 的耗时比。game-wide 每次计时不要短于 0.1 秒，
  否则初始化占比过大。
- 每次改动只跑能反映它的项目，不逐级跑满。计时期间不并行编译。
- 现有 bench 不够用时直接增加新项，不用跑游戏代替。已知缺口：比 game-wide 更接近真实游戏的大代码量。
- 录制含游戏内存，只在本机 `.local/`，不入库。没有录制的机器用 bench 和 Probe 3D。重放器对录制的边界段可能多执行一个块，
  因此 probe-play 有 18 段与录制不符，其余录制的核心寄存器全部一致。

## 依据

宿主 M1 Pro。基准为 `src/fastarm/bench` 的 A32 程序，Dynarmic 使用 OGPlay 的页表、预算和缓存配置（2026-12-30）。
耗时以 Dynarmic 为 1，越低越快：

| 负载 | FastArm | 原生 arm64 | Dynarmic 每条客体指令周期 |
| --- | ---: | ---: | ---: |
| game | 1.85 | 0.20 | 0.92 |
| game-wide（16 份 game） | 0.69 | — | 5.81 |
| mixed | 1.19 | 0.35 | 1.82 |
| vfp | 2.19 | 0.34 | 0.94 |
| neon | 0.25 | 0.03 | 7.95 |
| entry（宿主调用短函数） | 0.23 | — | 23.3 |

- 翻译一条客体指令，Dynarmic 约 2.2～2.8 µs，FastArm 约 0.15 µs。一次 SVC 往返分别约 42 ns 和 9 ns。
  失效 8 字节并重新翻译分别约 37～41 µs 和 6 µs。
- Dynarmic 的 NEON 弱项集中在单精度：neon-f32 耗时约为 FastArm 的 10 倍，整数与交错访存相近或更快。
- Dynarmic 生成代码约为每条已执行客体指令 70 字节。game 中约 23% 是页表查找，33% 是访存慢路径，14% 是寄存器在内存中存取。
  game-wide 生成 1.3 MB，L1 指令缓存为 192 KB，这很可能是它变慢的主因，没有用性能计数器证实。
- 10 份录制的动态统计：访存占 25%～44%，写标志占 7%～29%，条件执行占 4%～19%，VFP 占 0～29%。
  读写最多的客体寄存器是 r0～r3、r4、r13，其次是 r5、r6，r7～r11 和 r14 多数低于 4%，个别录制的热循环例外。
- 10 份录制中标量 VFP 数据运算的 FPSCR 控制位全部为 0。NaN 和非规格化操作数、下溢结果合计低于 0.2%。
  占比最大的是 VMLA、VMUL、VADD、VSUB、VCMP 和 VMOV，单精度为主。只有 probe-play 频繁读写 FPSCR（约每 100 条指令一次）。
- 《Wild Blood》主线程 99% 的执行分布在约 8 万条不同指令上，Temple Run 约 6.7 万条，Xenowerk 约 2.8 万条。
- Xenowerk 每帧约 1.4 万次 SVC，FastArm 空回调往返约 13 ns。
- Temple Run 录制中 93 次 cacheflush 有 79 次只有 4 或 12 字节，整体失效代价很高。
- Dynarmic 每个线程各有代码缓存，首次执行的停顿会触发 [Unity 4 启动竞态](../state/KNOWN-ISSUES.md)。
- 帧时间占比：P8 抽样中，解释器占客体主线程的 62%（《Wild Blood》菜单）和 47%（MC3 菜单）。假设两种后端的宿主开销相同，
  反推 Dynarmic 的客体代码约占帧时间的 58% 和 38%。客体代码加速到 2 倍时，帧率上限约提高 40% 和 24%。
- 手写访存循环中，平坦映射比页表快约 40%（顺序拷贝）或没有差别（随机访问）。Dynarmic 的平坦映射路径每次访存都读写 FPSR，
  不能用来评估这项收益。

录制重放，Dynarmic 与 FastArm 交替运行，每份 6 遍，首遍为冷启动，其余取中位数。单位 ms，越低越快：

| 录制 | Dynarmic 冷 | 热 | FastArm 冷 | 热 | 热态 FastArm / Dynarmic |
| --- | ---: | ---: | ---: | ---: | ---: |
| 《Wild Blood》游戏 | 592 | 50.4 | 114 | 70.0 | 1.39 |
| 《Wild Blood》加载 | 122 | 27.1 | 52 | 44.4 | 1.64 |
| MC3 菜单 | 191 | 33.2 | 76 | 61.6 | 1.86 |
| Xenowerk 游戏 | 310 | 35.7 | 83 | 62.4 | 1.75 |
| Temple Run 游戏 | 1681 | 1464 | 306 | 290 | 0.20 |
| Probe 旧版，主线程 / GL 线程 | 109 / 67 | 11.7 / 24.7 | 34 / 30 | 20.8 / 26.0 | 1.78 / 1.05 |
| Probe 现版，三个线程 | 204 / 77 / 237 | 33.9 / 34.5 / 40.0 | 84 / 45 / 83 | 61.0 / 36.6 / 62.0 | 1.80 / 1.06 / 1.55 |

- 热态下 Dynarmic 通常更快，除 Temple Run 外 FastArm 耗时的几何平均是它的 1.5 倍。冷启动相反，FastArm 只要它的 36%。
- 《Wild Blood》游戏的热态仍约为每条客体指令 4 个周期，Probe 主线程约 1.2 个，差距来自代码量。
- Temple Run 每遍有约 100 次代码失效。Dynarmic 每次失效的代价远高于解释器，具体原因未剖析。

Probe 3D 分项（ms，Dynarmic / FastArm）：脚本 301 / 675，物理 1136 / 2189，人群 166 / 342，动画 172 / 118，
粒子 6.8 / 10.2，动态代码 91 / 71。整轮为 114.5 / 81.3 FPS（2026-12-29）。

P3～P8 的采集与录制说明见提交 `ae6228ec6` 中的 `docs/tasks/FASTARM.md`。录制在 `.local/fastarm-p9/work/`，
查看 Dynarmic 生成代码和访存方式对比的工具在 `.local/fastarm-jit/dynarmic-bench/`。

## 已定决定

1. **位置**：`src/fastarm/src/jit/`，其下分 `arm64/`、`x64/`，构建目标为 `fastarm_jit`，只依赖 `fastarm_core`。
   解释器目标和普通 iOS 包不链接它。
2. **输入**：从 `Decoded` 加活跃性分析结果生成代码，不使用解释器的微操作。IR 保持线性、贴近客体指令，不引入 SSA。
3. **代码体积是首要指标**，与单循环速度同等对待。慢路径放在公共桩，不在每处访存展开。
4. **arm64 寄存器**：r0～r14 与 NZCV 固定在宿主寄存器，块间直接跳转不写回。预算检查和访存检查不得破坏 NZCV。
5. **x64 寄存器**：固定最热的几个，其余在 trace 内分配，在每个可能故障处记录恢复信息。
6. **代码缓存**：同一地址空间的全部线程共享。生成代码只经上下文寄存器访问线程数据，不嵌入线程地址。
   翻译加锁，执行与已链接的跳转不加锁。范围失效先摘除入口和链接，确认没有线程仍在其中后才回收内存。
7. **宿主回调**：SVC 返回后按客体 PC 重新取得入口，宿主栈不保留可能失效的代码地址。
8. **数据故障始终精确**，不设非精确模式。预算、停止原因和退休数沿用 `Cpu::Run` 的语义，预算尾部由参考解释器补足。
9. **未实现的指令由参考解释器执行**，不停止运行。JIT 覆盖率用计数器观察。
10. **访存按 4 KiB 客体页检查权限**。arm64 JIT 和汇编解释器查权限字节表，通过后用固定宿主基址加客体地址访存。
    未通过时由参考解释器按读写偏移表处理。x64 JIT 和 C++ 执行核继续使用读写偏移表。
11. **汇编器**：arm64 用 oaknut，x64 用 xbyak，不自写。目前两者随 Dynarmic 子模块提供，移除 Dynarmic 前改为独立依赖。
12. **后端选择**沿用 `guest_backend.h` 的编译期选定，不做运行时切换。
13. **x64 最低指令集**为 AVX2、BMI1、BMI2 和 LZCNT，只写一条代码路径，不支持更老的 CPU。创建 JIT 缓存时检测，缺少则明确失败。
    默认后端切换到 JIT 时须在用户文档写明，并在启动时给出提示。
14. **x64 浮点**：快速路径只处理 FPSCR.FZ 为 0 的情况，用 SSE 计算后检查结果。结果为 NaN，或乘、除、收窄的结果绝对值等于最小规格化数时，
    整条交给参考解释器。这样 NaN 选择、默认 NaN 符号和舍入前下溢判定都精确。FZ 为 1 时标量 VFP 走参考解释器。
    NEON 同样不启用 SSE 的清零功能，遇到非规格化输入、可疑结果或下溢为零的乘积时整条交给参考解释器，不受 FZ 影响。

## 步骤

顺序为 J5、J7、J6，J2～J5 可跨多次会话。性能门槛是初始目标，可依据实测调整一次，并在此记录理由。
重放耗时均指热态相对同机 Dynarmic 的几何平均，Temple Run 因失效代价悬殊单列。

### J2 arm64 整数
J2-A（最小闭环）与 J2-B（其余整数指令、调用与返回）已完成。标量 VFP（J4-A）已先行完成。
J2-C（多线程共享、并发失效、按范围失效）已完成。字宽独占访问已随 J4-B 直接生成，二分定位工具留到需要时再做。

整个 J2 的范围：
- 可执行内存管理（macOS `MAP_JIT`、Android 与 iOS 双映射经接口注入）、共享缓存、链接、间接跳转与返回预测、按范围失效。
- 整数、访存、分支、独占访问；VFP/NEON 经参考解释器执行。
- 定位工具：可限定只对某段客体地址使用 JIT，其余由参考解释器执行，配合脚本二分定位译错的块。
- 判据：
  - `fastarm_tests` 的随机差分、故障、预算切分、失效和多 CPU 用例加入 JIT 并通过。
  - bench 增加多线程共享缓存的并发执行与失效项目。
  - game 耗时不超过 Dynarmic 的 60%，game-wide 不超过 50%；entry 与 svc 不超过 55%；
    invalidate 不超过 Dynarmic 的 30%。
  - 生成代码平均不超过每条客体指令 24 字节，翻译不超过 0.4 µs/条。
  - entry 与 svc 原定不慢于解释器，实测约为其 1.5 倍和 2.3 倍（各多约 12 ns）。Xenowerk 每帧 1.4 万次 SVC 合计约 0.2 ms，
    不值得为此增加进出路径的复杂度，因此改为以 Dynarmic 为准。

### J3 x64 可行性原型
已并入 J7-A，不再单列。

### J4 arm64 VFP 与 NEON（已完成）
- S/D/Q 视图在 trace 内分配，每次写都立即存入上下文。FPSR 异常标志留在宿主寄存器，FPSCR 模式与 NEON 固定模式之间按需切换。
- 判据：浮点与 NEON 差分零差异（沿用已记录的 Dynarmic 偏差）；vfp、neon 不慢于 Dynarmic；
  录制重放逐段一致；热态耗时不超过 Dynarmic 的 65%，冷启动不超过其 40%，Temple Run 不慢于解释器。

### J5 接入 OGPlay（arm64）
- 新增 `src/cpu` 适配器和构建选项，依次接 macOS（J5-A）、Android（J5-B）、iOS TrollStore（J5-C），均已接入。
- 覆盖映射屏障、跨线程失效、嵌套调用、信号现场、执行配额和线程退役。
- 判据：现有 `tests/cpu` 与受影响的 runtime 定向测试通过；Probe 兼容性测试结果与 Dynarmic 相同；
  Probe 3D 各分项不慢于 Dynarmic，整轮帧率高于它，画面正确；Android 真机跑通 Probe 3D。

### J6 游戏验收与 arm64 默认启用
- 游戏测试集中在这一步：《Wild Blood》、MC3、Temple Run、Xenowerk 与一款 Unity 4 游戏，同一场景与 Dynarmic 对比；
  Android 真机至少两款。发现的问题先补成 bench 或差分用例再修复。
- 默认后端切换为 JIT，Dynarmic 保留为构建选项和测试对照。
- 判据：上述游戏帧率不低、画面正确、退出 0；由用户确认切换；问题均可用构建选项回退对照。稳定后再移除 arm64 的 Dynarmic 补丁。

### J7 x64 后端与后续优化
- J7-A1（已完成）：MSVC 移植，共用层去除 4 字节定长假设，Windows 基线。
- J7-A2（已完成）：x64 整数后端，含访存、分支、链接、返回预测、公共桩和 Windows 可执行内存。Linux 验证移到 J7-A3。
- J7-A3（已完成）：字宽独占访问、真实 x64 上的长时间并发加压、Linux 验证与优化。
  判据（Windows，相对 Dynarmic 的耗时）：game 0.60，game-wide 0.50，mixed 0.70，call 0.35，svc 1.20，invalidate 0.40，exclusive 0.70。
  录制译文平均不超过 24 字节/条。svc 若剖析后确实达不到，记录原因，不为此增加进出路径的复杂度。
  game-wide、mixed、invalidate 各差 0.01～0.03，svc 受现场切换和活动序号的全屏障限制，均未达到。
- J7-B1（已完成）：x64 标量 VFP。判据：浮点差分零差异，以参考解释器为准，含累计异常标志。各 VFP bench 不慢于 Dynarmic，整数项不退化。
- J7-B2（已完成）：x64 NEON 与录制性能验收。判据：NEON 各项不慢于 Dynarmic；录制耗时相对 Dynarmic 的几何平均，热态不超过 65%，
  冷启动不超过 40%，Temple Run 单列，不慢于 Dynarmic。
  NEON 固定使用清零模式，实现方式见“已定决定”第 14 条。10 份录制中 NEON 浮点占 0～0.4%，非规格化输入极少，乘数为零很常见。
- J7-C（已完成）：接入 OGPlay 的 Windows 和 Linux 构建，跑 Probe 3D。x64 与 Android 一样只允许选 JIT，不开放单选解释器，默认仍为 Dynarmic。
  判据：`tests/cpu` 与受影响的 runtime 定向测试通过，线程、内存映射相关的 Probe 用例与 Dynarmic 一致；
  Windows 上 Probe 3D 各分项不慢于 Dynarmic，整轮帧率高于它，画面正确，正常退出。Linux 只验功能，不设性能门槛。
- x64 补齐 VFP/NEON 并接入 Windows、Linux，判据与 J4～J6 相同。重点核对 NaN 传播与默认 NaN 符号、浮点转整数饱和、
  清零模式和 MXCSR 异常标志。Linux 只在 VMware 内验证，不作为物理机性能数据。
- 平坦映射、热点二次优化仅在剖析数据表明有收益时进行，各自单独评估。

## 风险与未决

- **工程周期**：两个后端加浮点语义，工作量远大于解释器。每一步都能独立停止，Dynarmic 在 J6 之前不受影响。
- **共享缓存的并发失效**是正确性风险最高的部分，J2 须有专门的多线程压力用例，不能只靠单线程差分。
- **弱内存序**：arm64 宿主沿用客体顺序；x64 宿主更强，但编译期重排访存仍须避免。
- **Android 可执行内存**：不同系统版本的 SELinux 限制未核实，J5 接入 Android 前在目标真机上确认双映射可用。

## 验收边界

- 完成条件：J6 满足，且 x64 达到 J7 的判据，或用户决定 x64 继续使用 Dynarmic。
- 未列出的游戏、长时运行、降频与功耗不在验收内，实际未测的如实记录。
- 完成后把契约移入 `src/fastarm/src/jit/MODULE.md`，缺口移入 KNOWN-ISSUES，更新能力账本与
  [guest 执行环境](../design/guest-execution.md)，删除本文件。
