# 1.75C：Muse 回复后重启的串口证据

复现日期：2026-10-19。

## 已确认的故障

```text
I (218933) muse_chat_session: message <assistant-message> done (4 chars)
I (218935) muse_tts: worker stack path=spiram caps=0x404
I (218938) muse_tts: heap stage=start gen=1 spiram_free=1229944 spiram_largest=1146880
I (218945) muse_tts: heap stage=connect-before gen=1 spiram_free=1197168 spiram_largest=1146880

***ERROR*** A stack overflow in task qwen_tts has been detected.

Backtrace: 0x4038b83d:0x3c4c7f40 0x4038b809:0x3c4c7f60
0x4218edb2:0x3c4c7f80 0x4038c9ca:0x3c4c8000
0x4038c084:0x3c4c8020 0x4038c07a:0x00000000 |<-CORRUPTED

Rebooting...
rst:0xc (RTC_SW_CPU_RST),boot:0xb (SPI_FAST_FLASH_BOOT)
```

捕获通过只读串口进行，没有主动复位设备。本次软件复位与之前监控工具产生的 `USB_UART_CHIP_RESET` 不同。

### 能确定的结论

- FreeRTOS 检测到 `qwen_tts` 任务栈溢出，并经 panic 路径触发软件复位。
- 故障发生在 Muse 文字回复完成、Qwen worker 启动并进入连接阶段之后。
- 当时 Qwen worker 的栈在 PSRAM 中，容量为 8192 字节。将栈放在 PSRAM 不会自动扩大栈容量。
- 崩溃前 PSRAM 仍有约 1.14 MiB 空闲，最大连续块约 1.09 MiB。现有证据不是 PSRAM 分配失败，也不支持将本次重启归因于 DIY 文件校验。
- 回溯已标记 `CORRUPTED`，只能确认 `panic_abort -> esp_system_abort -> vApplicationStackOverflowHook -> vTaskSwitchContext`；不能据此锁定某个 TLS/代理内部函数。

## 针对性修复

`components/muse/muse_qwen_tts.c` 将 Qwen worker 的栈从 8192 调整为 16384 字节，继续使用 175C 的 PSRAM-cap 栈。增量占用为 8 KiB PSRAM，不增加同等大小的内部 SRAM 栈。

## 验证状态

- Qwen host 回归 12 项通过；host pthread fake 不等价于 ESP32 的栈深度验收。
- ESP-IDF v6.0.1 构建通过；最后一次烧录前构建仍须确认完成。
- 用户已授权普通烧录本次栈修复版，不执行 `erase-flash`。
- 16 KiB 是否保有充足余量需要真机重复回复、TLS/SOCKS5 成功与失败、连续多段 TTS 的栈水位实测，不能仅由编译或 host 测试宣称彻底修复。

原始串口内容保留在本地临时诊断日志中；本文已去除对话正文、网络名称、地址、设备标识及凭据。
