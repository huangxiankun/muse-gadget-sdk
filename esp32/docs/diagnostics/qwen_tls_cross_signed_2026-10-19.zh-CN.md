# Qwen 直连 TLS 交叉签名证书链故障（2026-10-19）

## 真机证据

1.75C 上的一次 4 字短回复触发 Qwen，完整串口时间线为：

```text
I (4749464) muse_tts: heap stage=start gen=5 spiram_free=1228600 spiram_largest=1146880
I (4749465) muse_tts: heap stage=connect-before gen=5 spiram_free=1196240 spiram_largest=1146880
I (4749749) esp-x509-crt-bundle: No matching trusted root certificate found
E (4749749) esp-x509-crt-bundle: Failed to verify certificate
E (4749751) esp-tls-mbedtls: mbedtls_ssl_handshake returned -0x3000
E (4749756) esp-tls: Failed to open new connection
W (4749770) muse_chat_session: Qwen TTS fallback to captions: TTS DIRECT TLS CONNECT FAILED
I (4749879) muse_tts: heap stage=worker-cleanup gen=5 spiram_free=1301996 spiram_largest=1146880
```

这次失败发生在 WebSocket upgrade / `run-task` / MP3 下载之前；不能归因于扬声器或解码器。180 秒只读采集覆盖失败后回收和心跳，未见 panic、栈溢出或重启，但不能据此保证所有并发路径都稳定。`reply audio` 在字幕 fallback 后也会出现，不能仅凭该日志宣称实际收到音频。

## 根因

主机获取到的公开证书链：

1. `*.maas.qianwenaiapi.com`
2. `GlobalSign GCC R46 OV TLS CA 2025`
3. `GlobalSign Root R46`（由旧 `GlobalSign Root CA` 交叉签名）

固件使用 ESP-IDF v6.0.1 的完整根证书 bundle，已经包含自签名 `GlobalSign Root R46`，但没有开启 `CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY`。默认 bundle 验证回调只尝试给链末尾未信任证书找 issuer，因而沿交叉签名链查找旧根失败，而不是从已经受信任的 R46 公钥建立替代信任路径。

使用 ESP-IDF 同一份 `cacrt_all.pem` 在主机 OpenSSL 验证同一 endpoint，结果为 `Verify return code: 0 (ok)`。这证明根证书库具备有效信任锚，但不是板端修复验收。

## 修复及资源边界

仅对 `devices/sdkconfig.muse-waveshare-s3-175c` 开启：

```text
CONFIG_MBEDTLS_CERTIFICATE_BUNDLE_CROSS_SIGNED_VERIFY=y
```

- 使用 ESP-IDF 自带 trusted CA callback，为链中证书查找受信任 issuer，使用已有 R46 根验证；不把服务端临时提供的证书当作新的信任根。
- 不启用弱证书验证、不跳过 hostname 检查、不启用 insecure TLS，也不重新信任已移除的旧根。
- ESP-IDF Kconfig 标注额外 heap 使用约 700 字节，不增加 Qwen 16 KiB PSRAM worker 栈，不扩大音频缓存。实际峰值和剩余栈仍须真机验证。
- 只修改 1.75C 的默认配置，不影响其他型号；Qwen 继续直连，Muse/VM 继续遵循设备代理设置。
- 已存在的 build-local `sdkconfig` 也需单独设置此选项，否则覆盖 overlay 的值。修改时不得打印其中凭据。

## 验证进展

- Qwen / TTS flow 定向主机测试：22 项通过；增加交叉签名开关和不启用弱验证的配置回归。
- ESP-IDF v6.0.1 1.75C 构建通过：应用 `0x311000`，最小 OTA 槽 `0x400000`，余量 `0xef000`（23%）。
- 全量主机测试首次运行时，构建 helper 清理了 `managed_components`，造成 cJSON 缺失（1 failure、5 errors），不是上述 TLS 修改引起的协议断言失败；补齐本地缓存依赖后重新运行。
- 修复后烧录、启动与真实短回复结果另行补充，不能把构建成功当作语音播放成功。

本地原始采集 `/tmp/muse-direct-qwen-live.raw` 可能含聊天内容，不提交。本文仅保留不含凭据和聊天正文的故障证据。
