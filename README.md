# 这里仅针对ESP32的两块开发板内容进行修改，其他内容均未改动。
----------------------------------------------------
# Muse Gadget SDK · Waveshare 1.75C / AI Passport 增强版

这是一个基于 [facebookincubator/muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk) 的个人 fork，目标是让 Muse Home Link 固件在 **Waveshare ESP32-S3-Touch-AMOLED-1.75C** 和 **AI Passport（ESP32-C3）** 两块板子上更好用，并补齐中文界面、Qwen 语音播报、HTTPS 配置平台、DIY 图像和 SOCKS5 代理等能力。

上游的 Muse 配对、Noise 加密会话、BLE、Wi-Fi、OTA、Gadget API 等基础能力全部保留；本仓库只在此基础上增加下列功能。
<img width="947" height="804" alt="image" src="https://github.com/user-attachments/assets/dcb4f37c-aa20-4b2c-b6b3-48227c73d544" />



> 免责声明：刷写自定义固件可能损坏设备或失去保修，请自行评估风险。默认自签证书的配置平台只适合可信局域网，不要把设备端口转发到公网。

## 一、相对上游新增的能力

### 1. 中文界面与本地化

- 设置页可切换 **中文 / English**，语言保存在 NVS，重启后保持。
- 中文字体回退（CJK），界面、设置项、状态页和提示均使用同一套本地化词典。
- 向 Muse 提交语音时附带期望的回复语言提示；实际回复语言仍取决于服务端。
- **数据值不做翻译**：设备型号、SSID、IP、固件版本、用户自定义名称等按存储原值显示，避免“SSID 叫 Sound 被显示成‘声音’”这类问题。
- 菜单、设置、配网、DIY、TTS 相关页面均有中英文文案；上游引入的 vi / PT-BR 菜单语言继续保留。

### 2. 双板适配

| 板子 | 适配内容 |
| --- | --- |
| Waveshare ESP32-S3-Touch-AMOLED-1.75C | 466 px 圆形 AMOLED、CST9217 触摸、ES8311 扬声器 + ES7210 双麦、AXP2101 PMU、8 MiB PSRAM、32 MiB Flash；BOOT（GPIO0）按住说话，PWR（GPIO3）短按熄/亮屏、长按约 3 秒软件关机，PMU 另保留约 10 秒硬件断电兜底。 |
| AI Passport（ESP32-C3） | 低内存适配：缩小 WebSocket 与服务帧缓冲、按可用内部 RAM 收紧控制会话和任务栈，保证 Wi-Fi + TLS + BLE 共存时可稳定启动；内存审计见 [文档](esp32/docs/AI_PASSPORT_MEMORY_AUDIT.zh-CN.md)。 |
<img width="1080" height="879" alt="387461f49c5b90ad8bb20e7ca268b73d" src="https://github.com/user-attachments/assets/b632a73e-79f7-4fc5-b23f-4680ab4fe8b9" />


### 3. Qwen 语音播报（TTS）

- 接入 Qwen Token Plan 的 **WSS WebSocket** 流式合成：`run-task → task-started → continue-task → binary MP3 → finish-task`。
- 设备端增量解码 MP3（minimp3），重采样到 16 kHz 播放；单段音频缓存有上限（512 KiB），带背压和取消。
- 长回复按 Unicode 分段，优先在中文/英文标点处切分；支持**连续播报**和**触发播报**两种模式。
- 触发模式：第一段自动播放，后续每段等待确认；BOOT 按下并在 1 秒内松开才继续，10 秒未确认结束播报。
- 用 generation ID 隔离取消后的旧请求，网络/协议/解码失败自动回退到字幕节奏，不影响文字回复本身。
- **Qwen TTS 使用设备直连 TLS，不经过设备 SOCKS5 代理**；Muse 主链路仍按设备的代理配置运行。
- API Key 优先读取本地编译配置 `CONFIG_MUSE_QWEN_TTS_API_KEY`，也可由配置平台写入运行时配置；密钥不回显、不写日志。

### 4. 录音与按键

- 1.75C 本地录音上限 **30 秒**（16 kHz / 16-bit / 单声道，分块上传）；其他板默认 20 秒（上游为 15 秒）。
- 录音有字节预算和截止时间双重约束，避免一次性构造超长 Base64 请求。
- BOOT 松开提交录音；长按进入新一轮录音，不会被误判为 TTS 确认。
- 板级电源、屏幕和 PMU 行为通过 host 测试覆盖按键时序。

### 5. HTTPS / BLE 配置平台

- 设备端 **默认关闭**，必须在“设置 → 设备配置 → 配置平台”主动开启。
- 开启后同时提供：
  - 局域网 **HTTPS** 页面（使用构建目录内生成的自签证书，首次访问需手动信任）；
  - 加密 **BLE GATT** 配置通道（不支持 Web Bluetooth 的手机可用同一局域网的 HTTPS 页面）。
- 随机六位 PIN 登录；连续 5 次错误关闭窗口；登录后使用随机 Bearer 会话，只保存在内存。
- 60 秒无已认证操作自动关闭 HTTPS 并撤销会话；未认证请求不能续时。
- 可配置：界面语言、TTS 开关/模式/模型/音色/endpoint/API Key/分段字数、Wi-Fi、SOCKS5、图像来源与八个动作映射、彩蛋池。
- API 只返回密码/Key 是否已设置，不回显明文；页面不使用第三方脚本，不持久化浏览器令牌。
<img width="1080" height="1092" alt="2fb9bf0c42d29b210655138363fd8617" src="https://github.com/user-attachments/assets/3a79ab0d-1d6a-40b9-b4c0-3895694bc105" />


### 6. DIY 图像与动作映射

- 八个动作（boot、idle、listening、thinking、speaking、error、off、happy）可分别选择 **原生渲染 / 内置素材 / DIY 图片**。
- DIY 提供 16 个槽位，支持 PNG/GIF；单张最大 320×320、512 KiB，GIF 最多 128 帧，使用独立的 8 MiB SPIFFS 分区。
- 上传先写临时文件，校验格式和 SHA-256 后原子发布；正在显示的文件不会被删除或覆盖。
- 损坏或缺失时回退到内置素材；内置八个动作和八个彩蛋，无需上传即可使用。
- 可配置“额外彩蛋池”，在默认、收音、等待、播报状态随机取图，避免连续重复。
<img width="1080" height="953" alt="8b20cb08d7c66447da80eaee4376c3ae" src="https://github.com/user-attachments/assets/9944d62d-784f-4197-884b-6d963405373a" />
<img width="1080" height="953" alt="70ff96e79a36baaf8964209e4513efbf" src="https://github.com/user-attachments/assets/893b1b0a-f961-426e-99c8-70300ee0633a" />



### 7. SOCKS5 代理

- Wi-Fi 网络可单独配置 SOCKS5：主机/IP、端口、认证开关、用户名/密码。
- 支持 RFC1929 用户名密码认证；认证失败不会降级为无认证或直连（fail-closed）。
- 与上游的按网络 `network_proxy` 共存：启用本地 SOCKS5 时优先走它，未启用时使用上游代理路径。
- TLS/HTTP 传输均通过代理建立；代理密码只写不读。
<img width="1080" height="953" alt="5dcaa87fa3babbd102f0fea18e9c1df3" src="https://github.com/user-attachments/assets/c078beb8-0e91-4656-9bf4-5c25f477cf24" />


### 8. 稳定性、内存与测试

- 配网、Wi-Fi 扫描、配对定时器等任务栈按板子条件迁移到 PSRAM（有 PSRAM 的板子），降低主任务栈溢出风险。
- WebSocket 传输使用有界缓冲、分片接收和超时/取消，避免长回复或大帧撑爆内存。
- AI Passport 采用更小的会话缓冲，WPAS/蓝牙/TLS 共存时保留可用内部 RAM。
- 本仓库新增的主机测试覆盖：中文词典与状态机、Qwen TTS 协议/分段、SOCKS5 认证、Portal 鉴权与上传、PMU/按键、DIY 校验、双板内存预算等。
- 当前完整主机套件 **2482 / 2485 通过**；3 个 e-ink 模块因本机未安装 pinned 的 FreeInk managed component 无法运行，与固件代码无关。

## 二、支持板子与构建入口

| 板子 | target | overlay | 构建目录 | 构建/烧录 profile |
| --- | --- | --- | --- | --- |
| Waveshare ESP32-S3-Touch-AMOLED-1.75C | esp32s3 | `devices/sdkconfig.muse-waveshare-s3-175c` | `build-muse-waveshare-s3-175c` | `s3` |
| AI Passport | esp32c3 | `devices/sdkconfig.muse-ai-passport` | `build-muse-ai-passport` | `ai-passport` |

## 三、快速开始

### 1. 准备 ESP-IDF

本项目在 **ESP-IDF v6.0.1** 上完成双板构建与实机验证。上游最新代码中的 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY` 要求 IDF ≥ 6.0.3；在 v6.0.1 下只应在本地构建目录的 `sdkconfig` 中关闭该项，不要修改仓库里的 `devices/sdkconfig.*`。

```sh
source ~/esp/esp-idf-v6/export.sh
```

### 2. 构建

```sh
cd esp32
tools/muse/board.sh build s3          # Waveshare 1.75C
tools/muse/board.sh build ai-passport # AI Passport
```

或直接使用 `idf.py`：

```sh
idf.py -B build-muse-waveshare-s3-175c build
idf.py -B build-muse-ai-passport build
```

### 3. 烧录

```sh
tools/muse/board.sh flash s3 /dev/cu.usbmodemXXXX
tools/muse/board.sh flash ai-passport /dev/cu.usbmodemXXXX
```

不要使用 `idf.py erase-flash`，除非明确要清空 NVS、配对信息和 DIY 图片。

### 4. 写入 Muse SDK Token

每个设备配对都需要 `mgst_` 开头的 SDK Token（来自 [gadgets.muse.ai](https://gadgets.muse.ai/settings/sdk-tokens)）。两种方式：

1. **编译时写入**（token 只存在本地被 git 忽略的 `sdkconfig`，不会提交）：

```sh
idf.py -B build-muse-waveshare-s3-175c menuconfig
# Muse Gadgets SDK token -> mgst_...
```

2. **设备开机后通过串口写入 NVS**（无需重新编译，48 字符，末位字符有校验）：

```text
>sdk_token=mgst_xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx
```

成功后打印 `@sdk_token ok` 并自动重启；NVS 中的 token 优先于编译期默认值。

### 5. Qwen API Key

Qwen TTS 需要单独的 Token Plan API Key（与 Muse SDK Token 不同）。推荐写入本地、被 git 忽略的 `sdkconfig`：

```text
CONFIG_MUSE_QWEN_TTS_API_KEY="..."
```

也可以之后通过配置平台写入运行时配置；编译期 Key 优先。固件可被物理提取，请为 Key 设置消费限额并准备轮换。

## 四、能力边界与验证状态

- 构建与启动：两块板均已通过 `s3` / `ai-passport` 构建，实机启动确认板型、PSRAM、显示、音频和心跳正常。
- 主机测试：2482 / 2485 通过（3 个 e-ink 模块缺 FreeInk 组件）。
- 仍需实机验收的项目：真实 Qwen 合成与播报、真实 SOCKS5 出口、完整 30 秒录音、实体按键时序、DIY 上传与断电恢复。
- 当前固件**未启用** Secure Boot、Flash 加密或配对 eFuse 认证，NVS 为明文；请勿把设备丢失风险等同于生产安全等级。
- 配置平台使用自签证书，仅适合可信局域网；请勿通过路由器端口映射暴露到公网。
- 上游的部分板级能力和 Linux/Zephyr/Android/iOS 代码仍在本仓库中，详见各目录 README。

## 五、目录与文档

| 路径 | 内容 |
| --- | --- |
| `esp32/` | ESP-IDF 固件、板级 overlay、构建工具和主机测试 |
| `esp32/components/muse/` | Muse UI、状态机、设置、语言、Portal、DIY、Qwen TTS、SOCKS5 接入 |
| `esp32/components/muse_proxy/` | 设备 SOCKS5 客户端与 TLS 传输 |
| `esp32/components/network_proxy/` | 上游按网络代理（与本 fork 的 SOCKS5 共存） |
| `esp32/components/noise_core/` | Noise 加密会话与 WebSocket 服务帧 |
| `esp32/docs/waveshare_175c_features.md` | 1.75C 能力、边界与验收记录 |
| `esp32/docs/waveshare_175c_implementation_and_operations.zh-CN.md` | 实现、故障分析与构建/烧录/诊断手册 |
| `esp32/docs/AI_PASSPORT_MEMORY_AUDIT.zh-CN.md` | AI Passport 内存审计 |
| `esp32/devices/README.md` | 所有板子的 overlay、硬件与烧录说明 |

## 六、与上游的关系与许可

- 本仓库是 [facebookincubator/muse-gadget-sdk](https://github.com/facebookincubator/muse-gadget-sdk) 的 fork；上游 README、`esp32/README.md`、`protocols/`、`linux/`、`zephyr/` 等文档与代码均保留。
- 已合入上游 2026-11-30 的 `origin/main`（`d47b574`），保留上游的 network_proxy、passcode、照片便签/重发、review store、vi/PT-BR 菜单语言、主题/头像同步、Gadget API、TLS session ticket、task slot、请求 replay/header 契约等能力。
- 代码遵循上游的 **Apache License 2.0**，见 [`LICENSE`](LICENSE)；上游版权与第三方文件许可保持不变。
- 上游代码版权归 Meta Platforms, Inc. and affiliates 所有；本 fork 新增部分由仓库维护者贡献。
- 本 fork 新增代码与中文文档由仓库维护者贡献，欢迎 issue / PR。
