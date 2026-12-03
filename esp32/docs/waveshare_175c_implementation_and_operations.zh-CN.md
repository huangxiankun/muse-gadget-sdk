# Waveshare ESP32-S3-Touch-AMOLED-1.75C 实现、问题与运维说明

整理日期：2026-10-17

目标固件：`muse-gadget` / Muse UI 1.75C 配置

目标芯片：ESP32-S3

ESP-IDF：`~/esp/esp-idf-v6.0.1`

目标串口：`/dev/cu.usbmodem1101`

本文是本项目针对 Waveshare ESP32-S3-Touch-AMOLED-1.75C 的实现和操作总说明，覆盖需求、代码变更、故障分析、测试状态、构建、烧录和串口诊断。本文不记录任何 Muse SDK token、Qwen API Key、Wi-Fi 密码、代理密码、PIN、Bearer token 或 NVS 备份内容。

> 当前实现补充（2026-10-19）：Qwen 已使用手写 SOCKS5/TLS WebSocket transport，支持有界 binary 流、取消、generation 隔离和字幕 fallback；Portal `upload.finish` 已移出全局锁并加入 owner/cancel/commit 仲裁；Portal/BLE/Wi-Fi scan 任务栈已按 1.75C PSRAM 条件迁移。ESP-IDF v6.0.1 的 1.75C 构建已通过，应用 `0x311000`，4 MiB OTA 槽剩余 23%。这些结果仍不替代真实 Qwen 服务、联网、扬声器和开发板验收。

## 1. 当前状态口径

文档中的状态必须按下面的口径理解：

| 状态 | 含义 |
| --- | --- |
| 已实现 | 代码路径、配置或主机测试已经存在，但不一定完成真实服务和实体硬件验收 |
| 已设计 | 已确定接口、状态机或安全策略，但代码还没有形成可交付闭环 |
| 主机测试通过 | C/C++ harness、Python unittest 或浏览器自动化测试通过，不能替代无线、音频和按键真机测试 |
| 真机已验证 | 已在目标板上执行并有串口或操作证据 |
| 待真机验证 | 设计和代码存在，但还没有足够的实体设备或外部服务证据 |
| 已知限制 | 当前明确存在的协议、硬件、内存、外部服务或安全边界 |

截至本文日期，基础构建、主机回归和未联网稳定性已经验证；Qwen Token Plan 真实合成、完整 Muse 联网路径、实体按键时序、30 秒录音、真实 SOCKS5 和 DIY 实际上传仍不能写成已完成验收。

本轮用户明确不再处理 `logs + sqlite`，因此本文不包含日志数据库功能，也不把它列为交付范围。

## 2. 需求总览

目标设备需要形成以下能力闭环：

1. 屏幕和 Muse 回复支持中文、英文，并能在设备设置中切换。
2. Wi-Fi 配置支持可选 SOCKS5 代理、IP 或域名、端口、认证开关、用户名和密码。
3. 1.75C 电源键负责熄屏、亮屏和关机；BOOT 键负责语音收音及触发式播报确认。
4. Muse 文字回复可通过 Qwen Token Plan TTS 播报，超长回复按段合成，并支持持续播报和触发播报。
5. 支持通过网络或 BLE 传输 PNG/GIF，最多 16 张，映射到 8 个动作并支持彩蛋池。
6. 配置平台默认关闭，设备侧开启后提供 HTTPS 和 BLE 配置入口，60 秒无操作自动关闭。
7. 图片图源明确分为：原生图像、小聆图像、DIY 图像。默认使用小聆内置图像。
8. 配置平台可配置 Wi-Fi、SOCKS5、Qwen TTS、API Key、图片图源、动作映射和彩蛋。

## 3. 目标硬件与构建配置

1.75C 使用以下项目配置：

```text
target: esp32s3
profile: waveshare-s3-175c
defaults:
  sdkconfig.defaults
  devices/sdkconfig.muse
  devices/sdkconfig.muse-waveshare-s3-175c
build directory:
  build-muse-waveshare-s3-175c
flash port:
  /dev/cu.usbmodem1101
```

板级关键定义：

| 硬件 | 约定 |
| --- | --- |
| BOOT 键 | GPIO0，低电平按下，作为语音收音和触发播报确认键 |
| PWR 键 | GPIO3，高电平按下，短按熄屏/亮屏，长按约 3 秒软件关机 |
| 电源管理 | AXP2101 保留独立的约 10 秒强制断电能力 |
| 显示 | AMOLED，使用 Muse UI、原生角色和图片资源 |
| Flash | 目标构建配置为 32 MiB；1.75C 使用 Muse 分区表 |
| PSRAM | 目标板启用 8 MiB PSRAM，用于 UI、网络和任务栈压力缓冲 |

## 4. 代码变更总览

### 4.1 配置、语言和 TTS

| 文件 | 作用 |
| --- | --- |
| `components/muse/muse_device_config.c/.h` | 版本化设备配置、NVS 持久化、默认值和合法性校验 |
| `components/muse/muse_locale.c/.h` | 中文/英文选择及界面文案语言状态 |
| `components/muse/muse_segment.c/.h` | UTF-8 校验、按 Unicode code point 分段、优先按中英文标点切分 |
| `components/muse/muse_qwen_tts.c/.h` | Qwen TTS worker、队列、会话结果、超时和音频缓冲接口 |
| `components/muse/muse_settings_ui.c` | 设置页面中的语言、TTS、播报和 DIY 配置入口 |
| `components/muse/muse_chat_session.cpp` | Muse 回复与目标语言提示、回复状态和播报流程衔接 |
| `components/muse/muse_voice.c` | 录音、按键触发、录音上限和语音上传路径 |

### 4.2 SOCKS5 和网络

| 文件 | 作用 |
| --- | --- |
| `components/muse_proxy/muse_socks5.c/.h` | SOCKS5 握手、可选 RFC1929 用户名密码认证、清理敏感数据 |
| `components/muse_proxy/muse_proxy.c/.h` | 代理配置、NVS 保存、CONNECT、连接诊断和 Muse 链路代理路由 |
| `main/wifi_mgr.c/.h` | Wi-Fi 扫描、连接状态、热点可发现性和错误状态维护 |
| `main/vm_api.c` | Muse API 请求、认证头堆分配、代理链路调用 |
| `main/noise_control.cpp` | Muse link 命令注册和控制通道处理 |
| `main/muse_glue.c` | Muse UI、设备状态和底层固件的连接胶水层 |

### 4.3 DIY 图片和配置平台

| 文件 | 作用 |
| --- | --- |
| `components/muse/muse_diy.c/.h` | DIY 图片槽位、动作映射、彩蛋池、资源回退和文件生命周期 |
| `components/muse/muse_diy_validate.c/.h` | PNG/GIF 格式、尺寸、大小和文件内容校验 |
| `components/muse/muse_portal.c/.h` | HTTPS 配置平台、路由、上传和 BLE 配置工作线程 |
| `components/muse/muse_portal_auth.c/.h` | PIN、失败次数、Bearer token、60 秒窗口和会话撤销 |
| `components/muse/portal.html` | 配置平台页面结构 |
| `components/muse/portal.js` | 配置读取、保存、上传、BLE 请求串行化和认证流程 |
| `components/muse/portal.css` | 桌面和手机布局、三种图源及上传页面样式 |
| `components/muse/muse_ui.c` | 状态到原生、小聆和 DIY 图片的显示选择 |
| `components/muse/muse_emoji.c/.h` | 小聆内置动作和表情资源选择 |

### 4.4 板级、分区和测试

| 文件 | 作用 |
| --- | --- |
| `components/muse/boards/board_waveshare_s3_175c.c` | 1.75C GPIO、显示、音频、电源和板名定义 |
| `devices/sdkconfig.muse-waveshare-s3-175c` | 1.75C 编译覆盖配置 |
| `partitions_muse_175c.csv` | 1.75C 应用、资源和 DIY 分区布局 |
| `components/muse/CMakeLists.txt` | 新增组件源文件和资源编译接入 |
| `components/muse_proxy/CMakeLists.txt` | SOCKS5 源文件接入 |
| `tests/test_muse_*.py` | 配置、语言、按键、TTS 流程、代理、DIY、Portal 和 VM 路由测试 |
| `tests/muse_*_harness.c` | 主机侧 C/C++ fake 和状态机测试桩 |
| `tests/test_muse_portal_ui.cjs` | 浏览器配置页面桌面/移动端回归 |

## 5. 中文和英文显示

### 已实现设计

- 语言配置持久化到设备 NVS。
- 设置页面提供中文/英文选择。
- Muse 回复会携带目标语言约束，尽量让生成内容使用当前选择的语言。
- 屏幕 UI、错误提示和状态文本走 locale 层。
- 默认语言为中文。
- 中文显示依赖目标固件中的 CJK 字体或 fallback 字体资源。

### 重要边界

语言切换不等于完整 Unicode 覆盖。当前字体资源若缺少某个汉字、特殊符号或 emoji，可能出现 fallback、替代字符或无法绘制。验收应覆盖常用中文、英文、数字、标点、长文本和混合文本；不能只验证设置页面的几个短词。

## 6. Wi-Fi 和 SOCKS5

### 配置字段

SOCKS5 配置包括：

- 开关。
- IP 或域名。
- 端口。
- 是否启用认证。
- 用户名。
- 密码。

配置写入 NVS。配置 API 只返回密码是否已经设置，不返回密码明文。日志不能输出代理密码、Wi-Fi 密码或 API Key。

### 连接行为

1. 设备先连接 Wi-Fi 并取得 IP。
2. 如 SOCKS5 关闭，直接建立目标连接。
3. 如 SOCKS5 开启，先连接代理服务器，再发起 SOCKS5 CONNECT。
4. CONNECT 使用目标域名和端口，允许代理侧完成 DNS。
5. 认证失败不能降级为未认证连接。
6. 代理连接、认证、CONNECT、TLS 和 Muse API 错误需要分开诊断。

### 当前限制

Muse 主链路已经有 SOCKS5 路由；Qwen WebSocket TTS 当前没有接入现有 SOCKS5 custom transport。设备开启 SOCKS5 时，当前 Qwen TTS 应明确返回 `ESP_ERR_NOT_SUPPORTED` 或等价的可解释错误，不能假装已经通过代理。测试 Qwen TTS 时应先关闭 SOCKS5，直到 WebSocket transport 完成代理接入。

## 7. 按键、电源和录音

### PWR 键

- GPIO3，高电平按下。
- 短按：熄屏/开屏。
- 长按约 3 秒：软件关机。
- AXP2101 的约 10 秒硬件强制关机能力独立于软件长按逻辑，作为设备失控时的最后手段。

输入逻辑在 `components/muse/muse_input.c`，1.75C 的长按阈值为约 `3000000` 微秒。电源键不应被复用为语音收音键。

### BOOT 键

- GPIO0，低电平按下。
- 普通语音流程：按下开始收音，释放后提交语音。
- 录音设计最大时长为 30 秒。
- 触发式播报等待继续时，BOOT 在 1 秒内短按表示继续下一段。
- 超过 1 秒的长按不能误判为继续确认，应进入正常收音或被状态机忽略。

### 30 秒录音限制

固件中已定义 30 秒录音上限和相应的 PCM/缓冲预算，主机测试可验证常量、时序和边界。但完整 30 秒真实录音仍取决于板级麦克风驱动、PSRAM、音频采样、网络上传和 Muse 服务接收链路。若目标板在完整 30 秒下出现内存、音频 DMA 或上传限制，应保留“设计上限 30 秒、实际以硬件验收结果为准”的说明，不能仅凭代码常量宣称验收完成。

## 8. Qwen Token Plan TTS

### 配置

当前默认配置位于 `components/muse/muse_device_config.c`：

```text
model: qwen-audio-3.0-tts-plus
voice: longanhuan_v3.6
endpoint: wss://token-plan.maas.qianwenaiapi.com/api-ws/v1/inference
```

API Key 只能通过配置平台或设备配置接口写入，文档、日志和源码中不应出现真实 Key。模型、音色和 endpoint 必须属于同一 Token Plan 区域，实际以 Qwen 官方文档和账号可用区域为准。

### 正确的 Token Plan WebSocket 协议

本项目最终应按以下流程实现，而不是把 WebSocket 当作旧的 HTTP/Base64 JSON 接口使用。

1. 建立 `wss://` WebSocket。
2. 发送 `run-task`，其中 `task_id` 必须是非空 UUID。
3. 等待服务端返回 `header.event == task-started`。
4. 发送 `continue-task`，沿用同一个 `task_id`，把待合成文字放在 `payload.input.text`。
5. 接收 WebSocket binary 音频帧并合并，不能只等待 Base64 音频 JSON。
6. 发送 `finish-task`，沿用同一个 `task_id`。
7. 等待 `task-finished`，遇到 `task-failed` 要带上可解释错误。
8. 关闭 WebSocket，返回 MP3 缓冲区给解码和播放层。

`run-task` 的核心结构应类似：

```json
{
  "header": {
    "action": "run-task",
    "task_id": "非空 UUID",
    "streaming": "duplex"
  },
  "payload": {
    "task_group": "audio",
    "task": "tts",
    "function": "SpeechSynthesizer",
    "model": "qwen-audio-3.0-tts-plus",
    "input": {},
    "parameters": {
      "text_type": "PlainText",
      "voice": "longanhuan_v3.6",
      "format": "mp3",
      "sample_rate": 22050
    }
  }
}
```

`continue-task` 和 `finish-task` 应使用同一个任务 ID：

```json
{
  "header": {
    "action": "continue-task",
    "task_id": "同一个 UUID",
    "streaming": "duplex"
  },
  "payload": {
    "input": {
      "text": "待合成文本"
    }
  }
}
```

```json
{
  "header": {
    "action": "finish-task",
    "task_id": "同一个 UUID",
    "streaming": "duplex"
  },
  "payload": {
    "input": {}
  }
}
```

### 当前实现状态和官方接口一致性

已修正 `components/muse/muse_qwen_tts.c` 的 provider，使其按官方 DashScope `SpeechSynthesizer` 的 Token Plan WebSocket 交互执行：

- 连接 `wss://token-plan.maas.qianwenaiapi.com/api-ws/v1/inference`，使用 `Authorization: Bearer <Token Plan API Key>`。
- `run-task` 使用非空 32 位十六进制 `task_id`，并在 `header` 中发送 `streaming: "duplex"`。
- `payload` 使用 `task_group: "audio"`、`task: "tts"`、`function: "SpeechSynthesizer"`，默认模型为 `qwen-audio-3.0-tts-plus`。
- 参数使用 `text_type: "PlainText"`、配置的 `voice`、`format: "mp3"`、`sample_rate: 22050`，并开启 SDK `call()` 默认使用的 `enable_ssml: true`；发送文本前等待 `header.event == "task-started"`。
- 文本通过同一 `task_id` 的 `continue-task` JSON（`payload.input.text`）发送，而不是 binary frame。
- `finish-task` 使用同一 `task_id`；音频按 WebSocket binary frame 累积，文本事件按分片重组后再解析。
- `task-failed` 从 `header.error_code` 和 `header.error_message` 返回可诊断错误；连接断开、超时、空 client 和音频/事件大小限制也会收敛为失败结果。

这与官方文档中 `dashscope.audio.tts_v2.SpeechSynthesizer` 的调用方式一致；主机 fake 已覆盖请求字段、同一任务 ID、分片 JSON、binary 音频和 `task-failed`。但没有真实 Qwen Token Plan API Key 和联网设备日志时，仍不能把真实服务合成写成“真机已验收”。

## 9. 长文本分段和播报模式

### 分段规则

- 默认每段最多 200 个 Unicode code point。
- 优先在中文句号、问号、感叹号、分号、换行及英文句号、问号、感叹号处分段。
- 200 是固件侧保守值，不代表 Qwen 服务端公开的最大输入长度。
- 必须按 UTF-8 code point 计数，不能简单按字节截断。
- 单段合成、下载、解码、播放完成后，才允许进入下一段。
- 采用 generation ID 丢弃上一轮已经过期的 TTS 结果，防止串话。
- 网络请求必须在独立 worker 中执行，不能阻塞 Noise session 任务。

### 持续播报

设备自动执行：

```text
Muse 回复完成
-> 分段
-> 合成第 N 段
-> 解码并播放第 N 段
-> 播放完成
-> 自动合成第 N+1 段
-> 全部结束
```

### 触发播报

设备在每段实际播放完成后等待确认：

- 屏幕提示继续播放。
- BOOT 在 1 秒内短按确认下一段。
- 没有确认时等待 10 秒。
- 10 秒后停止剩余语音输出，但保留文字回复。
- 长按不能误判为短按确认。
- 用户确认后才提交下一段 TTS，不应提前合成全部剩余内容。

失败时应保留可读文字并显示明确错误，例如配置缺失、网络失败、协议失败、音频过大或解码失败，而不是静默丢弃回复。

## 10. 图片、内置小聆图像和 DIY

### 三种图源

配置平台必须显示以下三种图源：

1. 原生图像：固件自带的原生角色渲染。
2. 小聆图像：固件内置的小聆动作和彩蛋资源。
3. DIY 图像：用户上传并校验后的 PNG/GIF。

默认八个动作使用小聆图像。小聆在配置平台中是内置选项，不需要上传文件。DIY 关闭时，不能上传、选择或使用 DIY 图像；DIY 文件缺失或损坏时回退到小聆或原生图像。

### 八个动作

动作槽位包括：

```text
boot
idle/default
listening
thinking/waiting
speaking
error
off
happy
```

每个动作可以选择原生、小聆或 DIY 来源。额外图片可以组成彩蛋池，在 idle、listening、thinking、speaking 等状态按配置随机展示。开机图像可以通过 `boot` 动作单独定义。

### 文件约束和发布流程

- 最多 16 个 DIY 图片槽位。
- 支持 PNG 和 GIF。
- 建议最大尺寸约 320x320。
- 单文件最大约 512 KiB。
- DIY 分区约 8 MiB。
- 上传前校验格式、尺寸、大小和可解析性。
- 临时文件顺序写入并计算 SHA-256。
- 完整校验通过后原子发布，上传中断不能替换旧文件。
- 删除或替换时要避免破坏当前 LVGL 正在读取的文件。
- 重启后重新扫描元数据，损坏项回退，不静默破坏其他图片。

### 存储和烧录边界

普通 `flash` 流程不能使用 `erase-flash`，以保留 NVS、Wi-Fi、Muse 配对和 DIY 数据。分区表和资源分区有固定偏移，不能为了临时放大应用而移动生产数据区。开发固件当前未启用 Flash Encryption、Secure Boot 或配对 eFuse 认证，物理 flash 提取仍是风险。

## 11. 配置平台

### 默认关闭和开启方式

- 设备上电后默认关闭。
- 在设备设置页面开启后，设备创建一个配置窗口。
- 屏幕显示 HTTPS 地址和一次性六位 PIN。
- BLE 和 HTTPS 共用配置窗口、PIN 和会话生命周期。
- BLE 配对本身不会自动开启配置平台。

### HTTPS 访问

当前设计使用 HTTPS 443，因此局域网访问通常是：

```text
https://<设备实际IP>/
```

通常不需要额外端口。不能使用：

```text
http://<设备实际IP>/
```

因为设备配置平台使用 HTTPS。证书是构建目录中的自签名证书，浏览器第一次访问需要接受证书警告。手机或电脑必须与设备处于同一局域网，设备必须已经获得该 IP。不要把配置平台通过路由器端口转发到公网。

如果页面打不开，依次检查：

1. 设备是否仍处于配置窗口，未超过 60 秒无操作时间。
2. 串口状态是否显示 Wi-Fi 已连接且 IP 为设备当前实际地址。
3. 浏览器是否访问 `https://` 而不是 `http://`。
4. 是否接受了自签名证书警告。
5. 电脑/手机是否连接到同一个 iPhone 热点或局域网。
6. 是否被客户端 VPN、代理、蜂窝网络隔离或浏览器安全策略拦截。

### 认证策略

- 配置平台开启后生成六位 PIN。
- 连续五次 PIN 错误关闭当前配置窗口。
- PIN 验证通过后生成随机 32 字节 Bearer token。
- 后续 API 请求必须携带该 token。
- 认证会话 60 秒无操作自动失效，关闭 HTTPS 配置窗口并撤销会话。
- 未认证请求、错误 PIN 和失败请求不能延长窗口时间。
- API 不返回 API Key、Wi-Fi 密码、代理密码、PIN 或 Bearer token 的明文持久副本，只返回必要的 `*_set` 状态。
- 页面不使用第三方脚本，不将 token 持久化到浏览器长期存储。

## 12. 历史问题、原因和解决方案

### 12.1 配对后死机重启

#### 日志证据

历史串口日志出现：

```text
***ERROR*** A stack overflow in task main has been detected.
Rebooting...
RTC_SW_CPU_RST
```

#### 原因

未配对开机不会执行完整的 Muse API、VM 查询、token 刷新和 TLS 路径，因此单独测试未配对启动无法暴露问题。配对并联网后，旧版本在 `main` 任务中同步执行认证和 VM 查询；`vm_api.c` 的栈上认证头缓冲、HTTP/SOCKS5/TLS 调用和调用者局部变量叠加，超过了原有 8192 字节主任务栈。

该故障的直接证据是 FreeRTOS 主任务栈溢出和软件复位，不应误判成 HTTP 401 或欠压复位。

#### 解决方案

- Muse API 认证头改为堆分配；有 PSRAM 时优先使用 PSRAM。
- 分配失败时不发请求，退出时清零并释放敏感缓冲。
- 1.75C 主任务栈从 8192 增加到 12288 字节，其他板型不跟随扩大。
- Portal BLE 和窗口管理任务使用现有 `MUSE_BIG_CAPS` 外部内存策略，减少内部 SRAM 压力。
- 增加 `vm_api.c` 栈帧回归检查，避免重新引入大栈上局部变量。
- 增加认证头分配失败、查询失败、token 刷新失败和成功恢复测试。

#### 验证结果

修复后设备连续离线运行约 279 秒，没有再次出现 panic、栈溢出或重启循环，实体电源键唤屏和状态查询正常。此结果证明离线稳定性改善，但当时设备仍扫描不到保存的 iPhone 热点，所以不构成联网、TLS、VM 和 Noise 全路径验收。

### 12.2 iPhone 热点连接不稳定

#### 诊断原则

“Muse 无法连接”不能直接等同于 token 错误。必须按层拆分：

```text
Wi-Fi 扫描不到热点
-> Wi-Fi 已连接但没有 IP
-> SOCKS5 连接或认证失败
-> TLS/HTTP 认证失败
-> Muse token 或 VM 查询失败
-> Noise session 未建立
```

`not_nearby` 和空 IP 通常表示当前扫描不到已保存的热点，而不是 Muse API 认证失败。iPhone 个人热点的“允许其他人加入”必须打开；排障时建议保持 iPhone 的个人热点设置页可见，以提高热点可发现性。

#### 建议排障顺序

1. 在 iPhone 上打开“允许其他人加入”，保持热点设置页可发现。
2. 核对设备保存的 SSID 与当前热点名称完全一致。
3. 暂时关闭 SOCKS5，先验证裸 Wi-Fi 和 HTTPS。
4. 确认设备取得 IP 后，再单独验证 SOCKS5。
5. 最后验证 Muse pairing、VM 查询和 Noise session。
6. 同时记录 Wi-Fi state、IP、RSSI、错误码、复位原因和时间线。

热点扫描还会受 2.4 GHz/5 GHz、信道、热点是否正在广播、设备重启时机和 iPhone 系统状态影响。重启后保留 SSID 并不代表当时一定能扫描到当前 BSSID。

### 12.3 配置平台打不开或开关不稳定

主要原因可能包括：

- 配置平台默认关闭，BLE 配对不会自动开启。
- 设备尚未完成 Wi-Fi 配网，没有可访问 IP。
- 访问时使用了 HTTP，而不是 HTTPS。
- 自签名证书尚未被浏览器接受。
- 60 秒无操作窗口已经自动关闭。
- PIN 连续错误五次导致当前窗口失效。
- 页面所在设备与 ESP32 不在同一网络，或被 VPN/客户端隔离。
- 旧版本在 Portal worker、主任务和外部内存分配上存在栈压力。

解决方向是先看串口状态和配置窗口剩余时间，再确认 HTTPS、证书和同网段访问；不要仅通过反复点击 UI 开关来判断服务是否正常。Portal 的配置写入应在独立 worker 执行，不能阻塞 Noise session。

### 12.4 语音合成失败

当前实现已补齐 Token Plan WebSocket 的关键时序，但真机排障仍要优先排除两个容易被误判的问题：

- `muse_chat_session.cpp` 通过共享的手写 TLS/WebSocket transport 建立 Qwen 连接；Qwen TTS 使用设备直连 TLS，不经过设备 SOCKS5；连接成功后才发送 `run-task`。

- 首次验证建议使用官方 Token Plan 示例音色 `longanhuan_v3.6`；保存的旧音色或账号不可用音色会返回 `task-failed`。

排障时应按以下顺序：

1. 确认设备 TTS 开关独立开启。
2. 确认 endpoint 是 `wss://`，模型是 `qwen-audio-3.0-tts-plus`，音色先使用官方示例 `longanhuan_v3.6`（如账号已配置其他可用音色，再替换为该音色）。
3. 确认 API Key 已配置，但不要把 Key 打印到日志。
4. SOCKS5 只影响 Muse/VM 等其他业务；Qwen TTS 走设备直连 TLS，不使用设备代理。应分别验证代理开启/关闭时的 Muse 主链路和 Qwen 直连链路。
5. 检查 WebSocket 握手、任务开始、任务失败、binary 音频、完成事件的每一步。
6. 检查 MP3 缓冲上限、minimp3 解码和音频输出链路。

## 13. 测试和验证状态

### 已完成

- ESP-IDF v6.0.1 目标构建通过。
- 1.75C 应用大小约 `0x301000` 字节，OTA 应用槽容量检查通过，剩余约 25%。
- 主机全量测试最新记录为 326 项，其中 324 项通过、2 项跳过、无失败。
- 配置平台浏览器测试覆盖 1280x900 和 390x844，认证、三种图源、上传、BLE 请求串行化、关闭和响应式布局通过。
- 主机测试覆盖设备配置、语言、DIY 校验、Portal 认证、SOCKS5、按键、电源、TTS 状态机和 VM 代理路由等模块。
- 目标板烧录过 bootloader、分区表、OTA 初值、应用和小聆资源，写入哈希校验成功。
- 修复后的固件在未联网状态连续运行约 279 秒，无新的 panic、watchdog 或重启循环。
- 小聆资源挂载成功，显示状态切换未捕获 GIF 加载或 LVGL 文件驱动错误。

### 跳过或不能替代真机验收的项目

- 可选 Pillow GIF 编码样本缺失导致的测试跳过。
- 主机 PSA Crypto 头文件/库环境缺失导致的测试跳过。
- 真实 Qwen Token Plan API Key 和服务端协议联调。
- 真实 SOCKS5 代理、TLS、VM、Noise session 联网链路。
- 真实 iPhone 热点恢复和 Muse app 重新配对。
- 实体 BOOT/PWR 时序、30 秒完整录音和扬声器播放听感。
- DIY 从手机实际上传、重启恢复、断电恢复和 GIF 长时间播放。

特别注意：当前 `tests/test_muse_qwen_tts.py` 和 fake 已覆盖 Token Plan WebSocket 的 `action`、一致 task ID、`streaming`、`task-started`、文字 JSON、binary/分片音频、失败、取消和代理 transport；这些仍是主机协议证据，不能替代真实服务、网络和扬声器验收。

## 14. 构建流程

### 14.1 激活 ESP-IDF

```sh
cd /path/to/muse-gadget-sdk/esp32
source ~/esp/esp-idf-v6.0.1/export.sh
```

确认 `idf.py` 来自 ESP-IDF 6.0.1，不要混用其他 IDF 版本。若切换过板型或默认配置，删除对应生成的 `sdkconfig` 或整个构建目录后再构建，避免旧配置覆盖新的 defaults。

### 14.2 构建 1.75C

```sh
tools/muse/board.sh build s3
```

构建产物位于：

```text
build-muse-waveshare-s3-175c/
```

构建时需要在本地忽略的构建配置中设置 Muse SDK token。不要把 token 写入源码、文档、shell 历史、串口日志或 Git 提交。Qwen API Key 推荐通过 `CONFIG_MUSE_QWEN_TTS_API_KEY` 写入本地生成的、被 Git 忽略的 `sdkconfig`；编译期 key 优先于旧 NVS/runtime key。固件可被物理提取，平台上应设置消费限额并准备轮换。

构建后检查：

1. 目标是 `esp32s3`。
2. 读取的是 `sdkconfig.muse-waveshare-s3-175c`。
3. 组件依赖解析成功。
4. 应用大小通过 OTA slot size check。
5. 没有 undefined reference、分区溢出或证书生成错误。

### 14.3 主机测试

```sh
python3 -m unittest discover -s tests -p 'test_*.py'
```

单独运行 TTS 流程测试：

```sh
python3 -m unittest tests.test_muse_qwen_tts
python3 -m unittest tests.test_muse_tts_flow
```

测试结果中的 `skipped` 必须查看具体原因，不能把跳过当成通过。主机测试不需要实体板，但部分测试需要已经完成一次固件构建，从而生成 `managed_components/`。

## 15. 烧录流程

### 15.1 识别和准备

确认当前串口确实对应 1.75C：

```sh
python3 tools/muse/chat.py --status
```

或从启动日志确认：

```text
muse: board: Waveshare ESP32-S3-Touch-AMOLED-1.75C
```

如果设备无法正常启动，可用串口芯片信息和 `esptool chip-id` 辅助判断。不要仅凭端口名字在多个板子同时连接时盲目烧录。

### 15.2 烧录

```sh
source ~/esp/esp-idf-v6.0.1/export.sh
tools/muse/board.sh flash s3 /dev/cu.usbmodem1101
```

该流程会写入 bootloader、分区表、OTA 元数据和应用，正常情况下不擦除 NVS，因此应保留 Wi-Fi、Muse 配对和 DIY 数据。不要执行：

```sh
idf.py erase-flash
```

除非明确要清除所有配置并重新配网。不要移动生产数据区偏移，不要在本轮开发中启用 Secure Boot、Flash Encryption 或配对 eFuse 认证。

### 15.3 烧录后的启动检查

```sh
python3 tools/muse/monitor.py /dev/cu.usbmodem1101 20
```

至少确认：

```text
link.main: Muse Gadget starting
muse: board: Waveshare ESP32-S3-Touch-AMOLED-1.75C
```

同时确认：

- 没有 `panic`、`Guru Meditation`、`watchdog`、`stack overflow`。
- 没有连续软件复位或 reboot loop。
- 显示、音频和 UI 进入 ready 状态。
- Wi-Fi 状态、IP 和 Muse 状态与实际操作一致。
- 若开启 Portal，能看到配置窗口和剩余时间。

## 16. 串口和联网排障流程

推荐按时间顺序记录以下信息：

```text
设备启动时间
板型
复位原因
Wi-Fi state
IP address
RSSI
SOCKS5 开关和阶段性错误码
TLS/HTTP 状态码
Muse token/VM 状态
Noise session 状态
TTS WebSocket 状态
Portal 剩余时间
内部 RAM/PSRAM 余量
```

联网问题的固定顺序：

1. 先确认 iPhone 热点可发现且 SSID 一致。
2. 关闭 SOCKS5，验证 Wi-Fi、IP 和裸 HTTPS。
3. 确认 Muse app pairing 和 token 状态。
4. 验证 VM 查询和 Noise session。
5. 再打开 SOCKS5 单独验证代理。
6. 最后验证 Qwen TTS；在 WebSocket 代理未完成前保持 SOCKS5 关闭。

若再次出现重启，优先看复位原因和栈溢出，而不是先清除配对。若需要导出 NVS 或日志，必须将其作为敏感文件处理，禁止提交或上传。

## 17. 发布前待办

### P0：必须完成

- 修正 Qwen Token Plan WebSocket provider，按正确 action 和 binary 音频协议联调。
- 重新编写 TTS fake 和回归测试。
- 用真实 API Key 完成至少一段中文和英文 TTS 合成、播放、失败和超时验证。
- 恢复 iPhone 热点后验证 Wi-Fi、代理关闭、Muse pairing、VM 和 Noise 全链路。
- 验证联网后主任务最小剩余栈和长期稳定性。

### P1：重要体验

- 完成实体 BOOT/PWR 短按、长按、熄屏、软件关机和 AXP2101 强制断电验收。
- 完成 30 秒录音真实采集、上传和释放验证。
- 完成持续播报和触发播报的真实听感与中断验证。
- 完成手机 Muse app 到 ESP32 的 BLE 图片传输快速路径，并验证大文件、断点/失败、重启恢复。
- 完成 DIY 图片实际上传、PNG/GIF 解码、动作切换、彩蛋随机和回退验证。

### P2：安全和产品化

- 评估 NVS 加密、证书信任和生产密钥管理。
- 明确配置平台是否允许 BLE 之外的局域网访问，以及是否需要设备发现协议。
- 为图片资源增加更明确的颜色、帧率、时长和功耗限制。
- 对 Wi-Fi、TLS、TTS、GIF 同时运行做峰值内存压力测试。

## 18. 最终验收清单

- [ ] 1.75C 板型和 GPIO 映射正确。
- [ ] 中文/英文设置持久化，重启后保持，常用 CJK 字符正常显示。
- [ ] Wi-Fi 裸连接、IP 获取和 iPhone 热点恢复通过。
- [ ] SOCKS5 无认证和 RFC1929 认证分别通过，错误时不降级。
- [ ] PWR 短按、3 秒长按和约 10 秒硬件强制断电分别通过。
- [ ] BOOT 录音、30 秒上限和 1 秒继续确认通过。
- [ ] Qwen `qwen-audio-3.0-tts-plus` 中文/英文真实合成和播放通过。
- [ ] TTS 持续播报、触发播报、10 秒超时和失败降级通过。
- [ ] 原生、小聆、DIY 三种图源显示正确，默认小聆。
- [ ] 16 张图片限制、8 个动作、彩蛋池、回退、重启和断电恢复通过。
- [ ] Portal 默认关闭、HTTPS 访问、PIN、五次失败、Bearer token 和 60 秒超时通过。
- [ ] BLE 配置和图片传输通过。
- [ ] 主机测试无失败，跳过项有明确原因。
- [ ] 构建通过、应用不超 OTA 分区、烧录后无 panic 和 reboot loop。

## 19. 相关文档和本地证据

- `AGENTS.md`：本仓库构建、板型识别、烧录和监控规则。
- `docs/waveshare_175c_features.md`：较早的功能和验收记录；其中 TTS 部分应以本文的 Token Plan WebSocket 说明为准。
- `PRODUCT_REQUIREMENTS.zh-CN.md`：项目整体产品能力和边界。
- `build-muse-waveshare-s3-175c/`：本地构建、启动和历史诊断日志目录，不应提交其中的 token、NVS 备份、证书或密钥。
- `/tmp/muse-host-reboot-fix-final.log`：历史主机回归测试日志。
- `/tmp/muse-portal-ui/`：历史配置页面截图和浏览器测试产物。

本说明只记录工程状态和可复现操作，不替代 Qwen、Muse 或 Waveshare 官方协议文档。外部服务的 endpoint、认证字段和模型能力发生变化时，应以对应官方文档为准，并同步更新 provider、fake、测试和配置页面校验。
