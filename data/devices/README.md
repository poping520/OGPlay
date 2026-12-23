# 设备预设 · schema 1

本目录是随运行时打包的机型模板。每个文件模拟一台 Android 4.4.4（API 19）手机，
游戏通过 `android.os.Build`、`SystemProperties` 和 native `__system_property_get` 读到同一份身份。
GUI 的 `device_preset` 设置与 CLI `run-apk --device-preset <id>` 选择模板，默认 `gt-i9300`。

运行时消费 `[product]`、`[build]`、`[board]`、`[cpu]` 的 cpuinfo 身份、`[kernel]` 和 `[gpu]`：游戏经 Build/getprop/
`__system_property_get` 读到机型，经 `/proc/cpuinfo` 读到 Hardware 与 MIDR，经 `glGetString` 读到
GL_VENDOR/GL_RENDERER，经 `/proc/config.gz` 读到内核选项；`gpu.compressed_textures` 决定未声明纹理格式的应用看到哪一族厂商扩展。`cpu.name`、`cpu.cores`、`[display]`、`[memory]` 只做校验，不改变核数、屏幕或内存
（核数与主频仍由各自设置控制）。cpuinfo 的 `Features` 固定为 Dynarmic 实际执行能力，不随模板变化。

## 校验

在仓库根运行（Python 3.11+，只用标准库）：

```powershell
python tools/validate_devices.py
python tools/validate_devices.py --devices data/devices
```

可执行 schema 的唯一入口为 [validate_devices.py](../../tools/validate_devices.py) 的 `SCHEMA`；
运行时加载器（`session::LoadDevicePreset`）执行相同规则。未知键、缺字段、错误类型和重复 TOML 键全部拒绝，
没有隐式默认或类型转换。

## 文件与身份

- UTF-8 TOML，每文件不超过 16 KiB；目录包含 1..128 个预设，只枚举直属 `.toml` 文件，符号链接拒绝。
- 文件名严格为 `<id>.toml`，内置模板以机型型号的小写作 ID（如 `gt-i9505`），同代不同版本各占一个文件；ID 以小写字母开头，由小写字母/数字及单个连字符组成，最多 64 bytes。
- 所有字段必填。普通文本非空、无首尾空白与控制字符，长度以 UTF-8 bytes 计。
- “属性文本”会成为系统属性值：1..91 bytes 可打印 ASCII（`PROP_VALUE_MAX` 减终止符），无首尾空格。

| 表 | 字段 | 系统属性 / 约束 |
| --- | --- | --- |
| 根 | `schema` | 固定整数 1 |
| 根 | `id`, `label`, `description` | ID 64、显示名 128、说明 512 bytes；`label` 即启动器显示的机型名，不翻译，各模板须能区分 |
| `product` | `manufacturer`, `brand`, `name`, `model`, `device`, `board` | `ro.product.<字段>`；属性文本 |
| `product` | `cpu_abi` | `ro.product.cpu.abi`；固定 `"armeabi-v7a"` |
| `build` | `product` | `ro.build.product`；属性文本 |
| `build` | `id`, `version_incremental` | `ro.build.id`（`Build.ID`）、`ro.build.version.incremental`（`Build.VERSION.INCREMENTAL`）；`[A-Za-z0-9._-]+` |
| `build` | `display_id` | `ro.build.display.id`（`Build.DISPLAY`）；属性文本，内置模板按三星格式写 `<id>.<incremental>` |
| `build` | `fingerprint` | `ro.build.fingerprint`；必须恰为 `<brand>/<name>/<device>:4.4.4/<build.id>/<build.version_incremental>:user/release-keys` |
| `build` | `version_release`, `version_sdk` | `ro.build.version.release/sdk`；固定 `"4.4.4"`、`19` |
| `cpu` | `name`, `cores` | 显示名最多 128 bytes；核数 1..32（不使用） |
| `cpu` | `cpuinfo_hardware` | `/proc/cpuinfo` 的 `Hardware` 行；1..64 bytes 可打印 ASCII |
| `cpu` | `midr` | cpuinfo 的 implementer/variant/part/revision；`0x` + 8 位小写十六进制，architecture 位（19:16）须为 `f` |
| `board` | `hardware`, `platform` | `ro.hardware`（`Build.HARDWARE`）、`ro.board.platform`；属性文本 |
| `kernel` | `config` | `/proc/config.gz` 的内容，每项一行 `CONFIG_<名称>=<值>`（无空格，至多 128 bytes，不重复，最多 64 项）；空数组表示内核未开放该文件 |
| `gpu` | `vendor`, `renderer` | `GL_VENDOR`、`GL_RENDERER`；1..128 bytes 可打印 ASCII |
| `gpu` | `compressed_textures` | `all`、`atc`、`pvrtc`、`s3tc`；APK 清单明确声明的单一格式族优先，见[压缩纹理格式族](../../src/gles/MODULE.md#压缩纹理格式族) |
| `display` | `width`, `height`, `density_dpi` | 竖屏逻辑像素 240..4096；密度 72..960（尚未消费） |
| `memory` | `ram_mb` | 128..8192 MiB（尚未消费） |

`ro.build.type`（`user`）与 `ro.build.tags`（`release-keys`）是固定值，与 fingerprint 末段一致。
预设不包含 ANDROID_ID、序列号（`ro.serialno`）、路径或游戏包名；这两个身份由每实例沙盒生成并保存在 `meta.toml`。

## 内置模板

| ID | 机型 | SoC / GPU | cpuinfo Hardware / MIDR | 屏幕 / 密度 | RAM / 核数 |
| --- | --- | --- | --- | --- | --- |
| `gt-i9100` | Galaxy S2 | Exynos 4210 / Mali-400 MP | SMDK4210 / A9 r2p1 | 480×800 / 240 | 1024 MiB / 2 |
| `gt-i9300` | Galaxy S3（默认） | Exynos 4412 / Mali-400 MP | SMDK4x12 / A9 r3p0 | 720×1280 / 320 | 1024 MiB / 4 |
| `gt-i9500` | Galaxy S4 | Exynos 5410 / PowerVR SGX 544MP | UNIVERSAL5410 / A15 r2p3 | 1080×1920 / 480 | 2048 MiB / 4 |
| `gt-i9505` | Galaxy S4 | Snapdragon 600 / Adreno 320 | SAMSUNG JF / Krait r1p0 | 1080×1920 / 480 | 2048 MiB / 4 |
| `sm-g900f` | Galaxy S5 | Snapdragon 801 / Adreno 330 | Qualcomm MSM8974PRO-AC / Krait r2p1 | 1080×1920 / 480 | 2048 MiB / 4 |
| `nexus-7-2012` | Nexus 7 (2012) | Tegra 3 / ULP GeForce | grouper / A9 r2p9 | 800×1280 / 213 | 1024 MiB / 4 |
| `tegranote-p1640` | Tegra Note 7 | Tegra 4 / ULP GeForce | tegratab / A15 r2p2 | 800×1280 / 213 | 1024 MiB / 4 |

两款 Tegra 模板用于只认 NVIDIA 设备的 THD 游戏，默认模板不变；清单表明面向 Tegra 的 APK 在导入和游戏设置页推荐 `tegranote-p1640`。cpuinfo、GL 字符串及 ETC1/DXT1/S3TC
（无 PVRTC、ATC）取自[公开的真机记录](https://dench.flatlib.jp/opengl/cpugpu)；Tegra 4 真机的 GL_RENDERER 就是
`NVIDIA Tegra`，不带代号。与真机的差异：

- Nexus 7 的 4.1/4.2 内核开放 `/proc/config.gz`，4.4 内核关闭了它（`CONFIG_IKCONFIG_PROC=n`）；部分 THD 游戏靠该文件
  识别 Tegra，模板按开放的版本提供，且只列出代表性选项。
- `GL_NV_*` 扩展未实现，不公布；EGL 侧只提供 `EGL_NV_system_time`，由 `gpu.vendor`/`gpu.renderer` 判断，不设单独字段。
- Tegra Note 7 的 `ro.board.platform` 未找到原厂固件记录，按平台名填写。

`ro.product.*` 与 `ro.build.product` 取自各机型国际版的真实值。运行时固定为 4.4.4，而这些机型都没有
官方 4.4.4 固件，因此 fingerprint 按真实格式合成：版本段统一为 4.4.4/KTU84Q（本仓库 ROM 的
build id），incremental 采用该机型的固件命名风格，不对应真实发布的固件。cpuinfo 的 Hardware/MIDR 取自
公开的真机 cpuinfo 记录（SM-G900F 的 Hardware 取自同芯片 SM-G900A）；GT-I9505 的 Krait MIDR 版本号
未找到该机型的实测记录。高通模板的 Krait MIDR 会让 NDK cpufeatures 认定支持硬件除法，Dynarmic
在 ARM/Thumb2 下都执行 SDIV/UDIV，因此一致。

新增模板：复制现有文件，改 ID/文件名并填写完整数据后运行校验；GUI 选项列表
（`src/frontend/library/settings.cpp`）需同步加入新 ID，显示名取自 `label`，前端不写死。
