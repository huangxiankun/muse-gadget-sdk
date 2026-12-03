# ESP32-S3-Touch-AMOLED-1.75C implementation and acceptance

## Requirements and boundaries

| Area | Design | Verification |
| --- | --- | --- |
| Language | Persistent zh/en locale; CJK fallback for UI and replies; explicit reply-language instruction | Restart, switch both locales, Chinese glyphs |
| Network | SOCKS5 opt-in, host/port, optional RFC1929 credentials; never downgrade authenticated connections | Fake SOCKS server, real proxy |
| Buttons | GPIO0 BOOT is push-to-talk; GPIO3 PWR toggles screen and shuts down after 3 s; AXP2101 retains independent 10 s cutoff | Host mapping checks and physical timing |
| Capture | Both PCM budget and capture deadline are 30 s | Host contracts and microphone capture |
| Speech | Qwen Token Plan WSS endpoint/model/voice; build-local Kconfig API key; bounded UTF-8 chunks; binary MP3 streaming/minimp3 decoding | Host protocol tests, real provider and speaker with credentials supplied locally |
| Playback | Continuous or on-demand next segment; BOOT release within 1 s confirms; 10 s idle cancels | State-machine and on-device audio |
| DIY | Opt-in; 16 slots, PNG/GIF, 320x320 maximum, 512 KiB/file, 8 MiB total partition; validate before atomic publish | Invalid files, interrupted upload, reboot, action changes |
| Actions | boot, idle, listening, thinking, speaking, error, off, happy; optional extra pool in idle/listening/thinking/speaking | All mappings, random extras, fallback avatar |
| Configuration | Off at boot; physical UI enable, fresh six-digit PIN, five failures lock the window; random bearer session; 60 s authenticated inactivity closes HTTPS and revokes sessions | Unauthorized access, timeout, lockout, reboot |
| Transport | HTTPS using build-local self-signed certificate; BLE uses authenticated/encrypted GATT plus the same PIN/session/window | Browser, BLE client, credentials never returned |

## Persistence and storage

Existing **Muse** NVS and application offsets stay unchanged. New `diy` SPIFFS partition
follows the existing 8 MiB `assets` partition. Reflashing must not erase NVS or
DIY images. Built-in assets are optional and are not reformatted on mount error.
DIY uses temporary uploads, sequential offsets, SHA-256 checksums and image
validation; only a validated complete file becomes visible. Image removal and
metadata updates do not modify files currently referenced by LVGL. Corrupt or
missing custom assets fall back to the built-in renderer.

User configuration is stored in a versioned NVS namespace. Secrets are write-only
through configuration APIs; responses expose only `*_set` flags. No API keys,
Wi-Fi passwords, session tokens or PINs are written to logs. NVS is not encrypted
in this development firmware: physical flash extraction remains a documented
risk. Do not enable flash encryption or burn eFuses as part of this change.

## TTS state machine

`message complete -> split -> synthesize -> download/decode -> drain speaker`
then either synthesize the next segment, or `await confirmation -> confirmed /
10 s timeout`. Confirmation is armed only after the actual queued audio is
consumed. A long BOOT press is not a confirmation. Cancellation uses generation
IDs so an obsolete HTTP request cannot inject audio into a later turn. Network
work runs outside the Noise session task. No next-segment request is sent before
confirmation in triggered mode. Provider failure leaves readable text and an
explicit error rather than silently dropping the rest of a reply.

Qwen Token Plan 使用 `wss://` WebSocket 的 `run-task -> task-started -> continue-task -> binary MP3 -> finish-task -> task-finished/task-failed` 顺序。Qwen TTS 使用设备直连 TLS，不经过设备 SOCKS5；Muse 主链路仍按设备代理配置运行。streaming API 使用有界音频块、背压、generation cancel 和 watchdog。MP3 下载/缓存上限为 512 KiB，minimp3 验证帧并将解码音频重采样到设备的 16 kHz 输出。

## Configuration security

HTTPS certificates and their private keys are generated in the ignored build
directory, never committed. The browser will require explicit acceptance of the
self-signed certificate; trust should be established on the local network with
the device in hand. Do not expose the service through router port forwarding.
PINs and bearer tokens are valid for one physical enable window only; wrong PINs
and unauthorized requests do not extend its lifetime. No CORS, no third-party
scripts, no persistent browser token storage. BLE pairing alone does not enable
the configuration service. USB console remains a physical maintenance interface.

## Rollout and acceptance

1. Build with ESP-IDF 6.0.1, exact 1.75C overlay, 32 MiB flash, CJK and PNG/GIF.
2. Run host unittest suite and added parser/security regression tests.
3. Verify firmware size fits both OTA slots. Do not move manufacturing offsets.
4. Identify attached board before writing. Flash without `erase-flash`.
5. Capture boot log and verify board name, PSRAM, no panic/reboot loop.
6. Physically verify buttons, microphone, speaker, both languages, network/BLE
   uploads, timeout and Qwen using credentials supplied locally by the owner.

Build or boot success is not equivalent to end-to-end acceptance. Results and
unavailable credential/physical tests must be reported separately.

## 中文需求分析与方案

### 现有系统与修改边界

本项目已有 LVGL 界面、Muse Noise 会话、麦克风采集、扬声器播放、BLE 配网、
SOCKS5 基础传输及小聆素材。原回复流程用静音计时显示字幕，不会自动调用外部 TTS；
原录音及字数预算不能直接满足长回复分段和 30 秒录音需求。本次在现有任务、状态机
和板级抽象内扩展，不替换 Muse 配对协议，不更改其他型号的录音上限。

### 功能方案

1. **中文、英文**：NVS 保存语言，设置界面使用词典和 CJK 字体回退；语音提交给
   Muse 时加入期望回复语言。该指令不是服务端硬约束，Muse 最终回复仍须联网验收。
2. **SOCKS5**：支持主机/IP、端口、认证开关、账号密码；RFC1929 认证失败不回退为
   无认证或直连。修改配置后新连接生效，已建立会话不会强制断开。
3. **按键**：1.75C 的 GPIO0/BOOT 为按住录音、松开提交；GPIO3/PWR 短按切换屏幕，
   持续 3 秒调用板级关机；AXP2101 配置独立 10 秒硬件断电，作为软件卡死时的后备。
   USB 供电下外部电源状态可能影响断电表现，必须与电池供电分别实测。
4. **TTS**：默认模型 `qwen-audio-3.0-tts-plus`，使用 Token Plan WSS、`run-task/continue-task/finish-task` 和 binary MP3 流；API Key 通过本地编译配置注入，编译期 key 优先于旧 runtime key。音频经有界缓冲和 minimp3 增量解码播报，网络/协议/解码失败回退到字幕节奏。
5. **持续播报**：每段合成、播放、等待 DMA 尾音排空后再合成下一段，直到完成。
   **触发播报**：第一段自动播放，后续每段先提示继续；BOOT 按下并在 1 秒内松开
   才确认，确认前不会提前调用下一段 TTS；10 秒未确认结束当前播报。长按转入新录音。
   使用 generation 隔离取消后的旧音频；API、代理、协议、队列或解码失败回退到字幕节奏，
   不结束整个文字回复，也不无限重试。播报耗时不占 Muse 等待回复的 180 秒预算。
6. **图像**：八个动作分别选择原生渲染、小聆内置或 DIY 图片；默认均为小聆。
   小聆有八个动作和八个彩蛋，配置平台直接列为内置项，无需上传。DIY 开关关闭时
   禁止上传；开启后提供 16 个位置，PNG/GIF 最大 320×320、512 KiB/文件，GIF 最多
   128 帧。默认、收音、等待、播报状态可以从所选彩蛋池随机选择，避免连续重复。
   上传按偏移、SHA-256 和格式校验完成后原子发布；正在显示的文件有引用保护。
7. **配置平台**：开机默认关闭，必须在设备设置中主动开启。通过设备局域网 HTTPS
   或 BLE 访问，同一窗口显示随机六位配对码；登录后使用随机会话令牌。五次错误
   配对码关闭窗口；60 秒无已认证活动自动关闭网络服务并撤销会话。未经认证请求
   不能续时。浏览器令牌只放内存，不持久化；API 不回显 Wi-Fi/代理密码或 TTS Key。

HTTPS 使用本地生成的自签证书，首次访问需要确认信任；只适合可信局域网，不应
转发到公网。BLE 使用加密链路并继续检查上述窗口和配对码，不能仅凭 BLE 配对访问。
iOS 浏览器通常不提供 Web Bluetooth，iPhone 可通过同一局域网的 HTTPS 页面配置；
BLE 使用支持 Web Bluetooth 的浏览器或按协议实现的客户端。

### 录音上限与资源预算

本地 30 秒预算为 16 kHz、16-bit、单声道，即 960,000 字节 PCM；对应 Base64
载荷约 1,280,000 字节，另有请求头和 JSON 开销。固件按分块上传而非一次性构建
整个 Base64 字符串，并保留录音截止时间与字节上限双重约束。网络阻塞仍可能让
麦克风队列积压，Muse 语音接口也可能有单次大小/时长/服务端超时限制，因此不能
仅凭编译宣称端到端 30 秒可用。若实测受到服务端限制，应保留本地 30 秒设计，
明确反馈失败，并另行评估分片转写/服务端拼接，而不是悄悄截断为旧的 20 秒。

### 代码修改清单

| 模块 | 修改内容 |
| --- | --- |
| `muse_device_config.*` | v2 NVS 配置、默认小聆、v1 迁移、写入失败不改变运行配置 |
| `muse_locale.*`, `muse_settings_ui.c`, `muse_state.c` | 中英文、CJK、设备设置入口与提示 |
| `muse_chat_session.cpp`, `muse_voice.*`, `muse_input.c` | 30 秒预算、分段状态机、确认按键、播放排空与关机 |
| `muse_qwen_tts.*`, `muse_ws_transport.*`, `muse_segment.*` | Qwen Token Plan WSS transport、bounded streaming MP3、UTF-8 分段和 fallback |
| `muse_proxy/*`, `muse_socks5.*` | SOCKS5 认证与 TLS 传输，失败时不降级 |
| `muse_portal*`, `portal.html/css/js`, `muse_ble.c` | HTTPS/BLE 配置协议、窗口认证、上传页面 |
| `muse_diy*`, `muse_emoji.*`, `muse_ui.c` | 三种来源、校验、上传、LVGL 显示、彩蛋 |
| 板级文件、Kconfig、CMake、分区表 | 1.75C 按键及电源、资源打包、8 MiB DIY 分区 |
| `tests/test_muse_*.py`, `tests/test_muse_portal_ui.cjs` | 主机 C/C++ harness 与浏览器回归 |

图像来源保存在 v2 配置中：`image_sources[8]` 的 0/1/2 对应原生/小聆/DIY；
`extras_source` 选择小聆或 DIY，`extras` 是彩蛋位图。旧 v1 已分配动作迁移为 DIY，
未分配动作迁移为小聆，并保留旧凭证与彩蛋含义。

LVGL 的 `A:` 使用 POSIX 驱动映射到 `/spiffs/`，`D:` 使用 STDIO 驱动映射到
`/diy/`。两个驱动均须启用，前缀末尾的 `/` 不可省略，因为 LVGL 直接拼接相对
文件名。主机测试检查此配置，避免分区已挂载而图片仍无法打开。

### 首次使用

1. 原厂固件的账号和 Wi-Fi 与 Muse 不兼容。重新通过 Muse App/BLE 配网和配对；
   当前设备的广播名为 `MuseGadget-XXXXXX`（以实际设备扫描结果为准）。
2. 在设备上进入 **设置 → 设备配置 → 配置平台**，主动开启。屏幕显示 IP、六位
   配对码及剩余时间。有 Wi-Fi 时使用 `https://设备IP/`，先确认本地自签证书，
   再输入本次配对码。设备未联网时，不会凭空生成可用的局域网地址。
3. BLE 入口为本项目 `components/muse/portal.html` 的“通过蓝牙连接”，需要支持
   Web Bluetooth 的浏览器以及开启中的设备配置窗口；页面本身和关联的 JS/CSS
   需先从本机或 HTTPS 取得，BLE 不承担网页文件分发。也可先用已有的
   `tools/muse/ble_setup.html` 完成 Wi-Fi 配置，然后访问设备的 HTTPS 平台。
4. 在“语音”填写对应工作空间/区域的 Qwen 接口地址和 API Key，核对模型与音色，
   再启用语音播报。SDK Token 与 Qwen API Key 是不同凭证，不能互相替代。
5. 八个动作默认使用小聆内置素材。需要上传时先开启 DIY；文件上限是单文件限制，
   8 MiB 分区还包含 SPIFFS 元数据及临时上传空间，不保证 16 张都能达到 512 KiB。
6. 操作配置页面会续期；60 秒无已认证操作即关闭，再次访问需要回设备重新开启。

### 烧录前备份与回滚

2026-10-16 实机识别为正确的 1.75C、32 MiB Flash、8 MiB PSRAM，但原固件是
**hap_firmware**，不是本项目。其 NVS 在 `0x9000`、factory app 在 `0x70000`，
与 Muse 分区不兼容。本次切换项目会覆盖原项目部分数据，原 Wi-Fi/账号配置不能
视作可继承。完整 Flash 已备份到被 Git 忽略的本地文件，权限限制为当前用户：

`build-muse-waveshare-s3-175c/device-backup-before-muse-20261016.bin`

长度 33,554,432 字节，SHA-256：
`4bc59015f4d2dc2f866df5efe5fce2fe438fb8cd0ec4917772f66c5003885252`

该备份包含设备原凭证，应当作为敏感文件保管，不能上传或提交。需要回滚时，
在 ESP-IDF 环境中确认端口后执行以下命令；这会覆盖当前 Muse 数据：

```sh
python -m esptool --chip esp32s3 -p /dev/cu.usbmodem1101 -b 460800 \
  write-flash 0 build-muse-waveshare-s3-175c/device-backup-before-muse-20261016.bin
```

首次挂载时发现新增 DIY 区域中有原厂固件残留，固件按数据保护策略拒绝自动格式化。
完整备份后，已单独初始化 `0x1030000` 起的 `0x800000` 字节 DIY 区域，没有执行
整机 `erase-flash`。后续正常更新不得重复清空该区域；空白分区会在首次启动格式化，
非空但损坏的分区不会被固件静默擦除。

SDK Token 只写入被 Git 忽略的本地构建配置，不写入文档或源码。当前未提供 Qwen
API Key，真实服务调用、手机 BLE 连接及实体按键/录音/扬声器仍须单独验收。

## 验证记录（2026-10-16）

| 项目 | 实际结果 |
| --- | --- |
| 全量主机测试 | 324 项，322 通过、2 跳过，无失败；使用 ESP-IDF Python 并设置 `IDF_PATH` |
| 跳过原因 | Pillow 可选 GIF 编码样本依赖缺失；主机 PSA Crypto 头文件/库缺失 |
| 真实密码学配对 | 全量测试已包含真实 ECDH/ECDSA/AES-GCM 向量和 Mbed TLS 握手测试，不属于上述跳过项 |
| 配置页面浏览器测试 | 1280×900、390×844 通过；覆盖认证、三种图源、上传、BLE 请求串行化、关闭及布局 |
| 固件构建 | ESP-IDF v6.0.1、1.75C 配置通过；应用 `0x301000` 字节，4 MiB OTA 分区剩余约 25% |
| 烧录 | `/dev/cu.usbmodem1101` 完成 bootloader、分区表、OTA 初值、应用、小聆 assets 五项写入，全部哈希校验通过 |
| 启动复核 | 连续采集 35 秒；正确板型、32 MiB Flash、8 MiB PSRAM，UI 和音频进入 ready，无 panic、看门狗或重启循环 |
| 存储与显示 | 小聆 assets 挂载成功，未再出现 DIY 挂载错误或 LVGL 文件驱动错误；串口切换八种显示状态后仍正常响应，未捕获 GIF 加载/解码错误 |
| 当前连接状态 | `MuseGadget-XXXXXX`（已脱敏），Wi-Fi 为 `no_network`，IP 为空，Muse 为未配对；因此没有可提供的设备局域网 URL |
| 安全配置 | 未启用 Secure Boot、Flash 加密或配对 eFuse 认证，未执行整机擦除 |

最终全量主机测试日志位于 `/tmp/muse-host-verified.log`；页面截图位于
`/tmp/muse-portal-ui/pet-1280.png` 和 `/tmp/muse-portal-ui/pet-390.png`。
浏览器测试使用模拟 API，不能替代手机真实 BLE 和设备 HTTPS 联调。
启动日志保存在被 Git 忽略的 `build-muse-waveshare-s3-175c/boot-final.log`。BSP 仍有
重复安装 GPIO ISR 服务及触摸手势未启用的非致命提示；日志随后正常完成触摸、
显示和音频初始化，不能将本次结果描述为“启动日志零告警”。

仍待实机验收：重新配网及 Muse 配对、真实 SOCKS5 连接、Qwen 合成并播报、实体
按键时序、30 秒完整录音提交、两种播报模式的听感、DIY 实际上传与断电恢复。
已有音频初始化/自检日志和主机状态机测试不能替代这些验收项。

## 配对后重启故障（2026-10-16）

### 证据与原因

上述首次验收只覆盖未联网、未配对启动，未覆盖保存凭证后的完整启动链路。
配对后串口持续采集发现，设备在取得 Wi-Fi 地址、通过 SOCKS5 进行 Muse API
请求后反复触发以下错误，随后以软件复位原因 `RTC_SW_CPU_RST` 重启：

```text
***ERROR*** A stack overflow in task main has been detected.
Rebooting...
```

旧固件主任务栈为 8192 字节。配对后 `app_run()` 会同步执行 token 刷新和 VM
查询；`vm_api.c` 的查询、签发和刷新路径各有一个 2048 字节栈上认证头缓冲，
请求期间还叠加 HTTP、SOCKS5、TLS 调用及调用者的局部变量。未配对时不经过
这条链路，因此只检查未配对开机不能发现问题。回溯已落入 FreeRTOS 栈溢出
处理函数且部分损坏，不能据此声称定位到了某条 TLS 指令。直接复位原因是
主任务栈溢出，不是本次日志中的 HTTP 401，也没有欠压复位的证据。

故障原始日志：`build-muse-waveshare-s3-175c/reboot-diagnostic.log`。
烧录修复前另行备份了当前 Muse NVS（`0x11000` 起、`0xc000` 字节）：
`build-muse-waveshare-s3-175c/nvs-before-reboot-fix.bin`。该文件包含凭证，
权限为当前用户可读写，不得提交或上传。

### 修复范围

- Muse API 共用堆上认证头封装：有 PSRAM 时使用 PSRAM，无 PSRAM 时使用普通堆；
  分配失败返回请求失败，退出时清零并释放缓冲，保留原有认证和重试语义。
- 1.75C 主任务栈从 8192 增加到 12288 字节，其他板型不改。
- 配置平台 BLE 工作任务和窗口管理任务的 8192/4096 字节栈改用现有
  `MUSE_BIG_CAPS` 分配策略。该板启用了 PSRAM XiP 与外部任务栈支持，避免
  主任务扩栈继续挤占内部 SRAM；按栈空间计算，内部 RAM 净释放约 8 KiB。
- 增加生产 `vm_api.c` 的栈帧编译回归检查，拒绝超过 1536 字节的主机栈帧；
  配置平台测试同时验证任务栈大小及内存能力参数。主机栈帧检查不能替代
  Xtensa 实机累计栈占用验证。
- PSRAM 版本重跑认证功能测试，并注入 2048 字节认证头分配失败，覆盖查询、
  签发、access-token 刷新和 refresh-token 刷新；验证不发送 HTTP、不返回
  部分凭证，并在之后的成功请求中继续正常工作。

本次只烧录 `ota_0` 应用（`0x20000`），不重写 NVS、OTA 元数据、分区表、
内置素材或 DIY 数据。固件构建通过，应用仍为 `0x301000` 字节，4 MiB
OTA 槽剩余约 25%。最终全量主机测试 326 项，324 通过、2 跳过，无失败；
跳过原因与首次验收相同。测试日志：`/tmp/muse-host-reboot-fix-final.log`。

### 实机结果与验收限制

修复后的 ELF SHA-256 前缀为 `c0716313f`，应用写入和哈希校验成功。启动日志
位于 `build-muse-waveshare-s3-175c/boot-reboot-fix.log`，随后不重置设备继续
读取三分钟，日志位于 `build-muse-waveshare-s3-175c/stability-reboot-fix.log`。
日志记录运行至约 279 秒，未再次出现栈溢出、panic 或重启；约 247 秒时
正确处理了实体电源键唤屏。之后 USB 状态查询正常，`link.paired=true`。
内部空闲内存约 30 KiB，最大连续块约 20 KiB；未联网启动测得主任务最小
剩余栈 9780 字节。历史 `@power.saved` 中的 `boot=panic` 是旧固件保存的
上次崩溃记录，不是新固件再次崩溃的证据。

**重要限制：修复后扫描不到已保存的 iPhone 热点**，设备状态为
`wifi.state=not_nearby`、IP 为空，保留配对但 Muse 离线。因此上述观察只证明
离线稳定、休眠/唤醒及状态响应正常，不构成原联网故障路径已修复的完整实机
验收。需要恢复此前热点（打开允许其他人加入，并保持热点设置页可发现），
再检查 SOCKS5/TLS、VM 查询、Noise 会话，以及联网后主任务的最小剩余栈。
旧日志中刷新端点返回的 HTTP 401 仍需在联网恢复后独立确认；本次没有为了
消除报错而跳过认证、修改凭证或清空配对。
未联网稳定状态的内部空闲堆约 23 KiB、最大块约 11 KiB，PSRAM 约 3.1 MiB；
必须继续验证 Wi-Fi、HTTPS/TLS、TTS 与 GIF 同时使用时的峰值内存，不能只凭
启动成功认定长期运行和并发压力已通过。
