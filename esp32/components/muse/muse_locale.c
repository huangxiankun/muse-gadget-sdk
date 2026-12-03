/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_locale.h"

#if CONFIG_MUSE_DEVICE_CONFIG
#include <string.h>

#include "muse_device_config.h"

static const struct {
    const char *english;
    const char *chinese;
} TEXT[] = {
    { "SETTINGS", "设置" },
    { "WI-FI", "无线网络" },
    { "Wi-Fi", "无线网络" },
    { "BLUETOOTH", "蓝牙" },
    { "Bluetooth", "蓝牙" },
    { "SOUND", "声音" },
    { "Sound", "声音" },
    { "AUTO-SLEEP", "自动休眠" },
    { "Sleep", "休眠" },
    { "BATTERY", "电池" },
    { "Battery", "电池" },
    { "POWER", "电源" },
    { "Power off", "关机" },
    { "Cancel", "取消" },
    { "Show", "显示" },
    { "Hide", "隐藏" },
    { "Off", "关闭" },
    { "On", "开启" },
    { "Not set", "未设置" },
    { "Joining", "连接中" },
    { "Failed", "失败" },
    { "Not nearby", "不在附近" },
    { "Connected", "已连接" },
    { "Hidden", "隐藏网络" },
    { "Password", "密码" },
    { "Empty if it's open", "开放网络请留空" },
    { "Other network", "其他网络" },
    { "Other network...", "其他网络..." },
    { "Network name", "网络名称" },
    { "Saved networks", "已保存的网络" },
    { "Tap to forget", "再点一次删除" },
    { "saved  ", "已保存  " },
    { "open  ", "开放  " },
    { "No networks found", "未发现网络" },
    { LV_SYMBOL_REFRESH "  Scan for networks", LV_SYMBOL_REFRESH "  扫描网络" },
    { "Scanning...", "正在扫描..." },
    { "MAC address", "MAC 地址" },
    { "Muse remembers up to 8 networks and joins the strongest one in range. Tap a saved one twice to forget it.",
      "Muse 最多保存 8 个网络，并连接附近信号最强的网络。连点两次已保存的网络可将其删除。" },
    { "Wi-Fi is off", "无线网络已关闭" },
    { "No saved networks. Scan and pick one.", "尚未保存网络，请扫描并选择。" },
    { "Joining %s\n%s", "正在连接 %s\n%s" },
    { "Connected to %s\n%s  -  %d dBm", "已连接 %s\n%s  -  %d dBm" },
    { "No saved network nearby\nLooking again within a minute", "附近没有已保存的网络\n一分钟内重新查找" },
    { "Couldn't join %s\n%s", "无法连接 %s\n%s" },
    { "Muse server", "Muse 服务器" },
    { "Server", "服务器" },
    { "Empty for the default", "留空使用默认值" },
    { "VM ID", "虚拟机 ID" },
    { "Optional", "可选" },
    { "Required", "必填" },
    { "HTTPS URL", "HTTPS 地址" },
    { "Device token", "设备令牌" },
    { "Empty keeps the current one", "留空保留当前值" },
    { "Empty clears the current one", "留空清除当前值" },
    { "Resetting...", "正在重置..." },
    { "Tap again to reset", "再点一次重置" },
    { "Reset pairing", "重置配对" },
    { "Test connection", "测试连接" },
    { "Pair with the Muse app to use your account; a device token here overrides it, and a long one is easier to send over Bluetooth. The VM ID picks one of your VMs. Reset pairing forgets Wi-Fi and the app pairing, then restarts.",
      "与 Muse 应用配对以使用账户；此处的设备令牌优先，较长的令牌可通过蓝牙发送。虚拟机 ID 用于选择虚拟机。重置配对会清除无线网络和应用配对，然后重启。" },
    { "Muse app: %s\n%s", "Muse 应用：%s\n%s" },
    { "paired", "已配对" },
    { "not paired", "未配对" },
    { "Set (%u chars)", "已设置（%u 字符）" },
    { "Muse setup", "Muse 配置" },
    { "Forget paired phones", "删除已配对手机" },
    { "When on, Muse is visible to phones nearby. Open tools/ble_setup.html in Chrome, connect, and enter the code Muse shows to pair.",
      "开启后，附近手机可以发现 Muse。在 Chrome 中打开 tools/ble_setup.html，连接并输入 Muse 显示的配对码。" },
    { "Visible as %s", "设备名称：%s" },
    { "Phone connected\n%s", "手机已连接\n%s" },
    { "Paired", "已配对" },
    { "Waiting for pairing", "等待配对" },
    { "Speaker", "扬声器" },
    { "Volume", "音量" },
    { "Mic gain", "麦克风增益" },
    { "Mic level", "麦克风电平" },
    { "Talk at arm's length: the bar should reach green (-30 to -15 dBFS) without going orange.",
      "在一臂距离说话：电平应达到绿色（-30 至 -15 dBFS），但不要变成橙色。" },
    { "Brightness", "亮度" },
    { "Never", "从不" },
    { "30 seconds", "30 秒" },
    { "1 minute", "1 分钟" },
    { "2 minutes", "2 分钟" },
    { "5 minutes", "5 分钟" },
    { "10 minutes", "10 分钟" },
    { "Custom", "自定义" },
    { "Turn the screen off after Muse has been idle for:", "Muse 空闲多久后关闭屏幕：" },
    { LV_SYMBOL_EYE_CLOSE "  Sleep now", LV_SYMBOL_EYE_CLOSE "  立即休眠" },
    { "Tap the screen or press either button to wake.", "点击屏幕或按任一按键唤醒。" },
    { "Used", "已用电量" },
    { "A full charge", "满电续航" },
    { "Screen off", "屏幕关闭" },
    { "Chip asleep", "芯片休眠" },
    { "Wakes", "唤醒频率" },
    { "CPU busy", "CPU 忙碌" },
    { LV_SYMBOL_REFRESH "  Start over", LV_SYMBOL_REFRESH "  重新测量" },
    { "Measures from unplugging USB until it's plugged back in. The gauge moves in 1% steps, so give it a few hours. Chip asleep is time in light sleep; CPU busy is time a core was running a task.",
      "从拔下 USB 开始测量，插回时结束。电量计以 1% 为步长，请测量数小时。芯片休眠指浅睡眠时间；CPU 忙碌指核心运行任务的时间。" },
    { "%d h %d min", "%d 小时 %d 分钟" },
    { "%d min", "%d 分钟" },
    { "No battery", "无电池" },
    { "Unplug USB to start measuring.", "拔下 USB 开始测量。" },
    { "On battery for %s", "电池已供电 %s" },
    { "Last run: %s on battery", "上次电池供电：%s" },
    { "None", "无" },
    { "lasts ~%d h", "约 %d 小时" },
    { "%d%% so far", "已用 %d%%" },
    { "measuring", "测量中" },
    { "Also kept awake by: %s", "其他唤醒原因：%s" },
    { "Power Muse off completely?", "完全关闭 Muse？" },
    { LV_SYMBOL_POWER "  Power off", LV_SYMBOL_POWER "  关机" },
    { "Press the %s button to turn it back on. To just turn the screen off, press the %s button.",
      "按 %s 键重新开机。仅关闭屏幕请按 %s 键。" },
    { "Vol %d%%", "音量 %d%%" },
    { "Muted", "已静音" },
    { "offline", "离线" },
    { "Starting", "启动中" },
    { "Ready to pair", "等待配对" },
    { "App connected", "应用已连接" },
    { "Confirm pairing", "请确认配对" },
    { "Connecting", "连接中" },
    { "Online", "在线" },
    { "Offline", "离线" },
    { "Error", "错误" },
    { "Not set up", "未配置" },
    { "Saved", "已保存" },
    { "Can't connect", "无法连接" },
    { "Pair in the Muse app", "请在 Muse 应用中配对" },
    { "Waiting for Wi-Fi", "等待无线网络" },
    { "Connects when you talk", "说话时连接" },
    { "Through Home Link, text replies", "通过 Home Link 接收文字回复" },
    { "Connecting...", "正在连接..." },
    { "Starting...", "正在启动..." },
    { "Device configuration", "设备配置" },
    { "Language", "语言" },
    { "Text to speech", "语音合成" },
    { "Continuous", "持续" },
    { "Triggered", "触发" },
    { "Model", "模型" },
    { "Voice", "音色" },
    { "Endpoint", "接口地址" },
    { "API key", "API 密钥" },
    { "Segment characters", "分段字符数" },
    { "DIY", "DIY 自定义" },
    { "Action images", "动作图像" },
    { "Native images", "原生图像" },
    { "Xiaoling images", "小聆图像" },
    { "Boot", "开机" },
    { "Default", "默认" },
    { "Listening", "收音" },
    { "Waiting", "等待" },
    { "Speaking", "播报" },
    { "Happy", "开心" },
    { "Configuration portal", "配置平台" },
    { "HTTPS: https://%s/\nPort: 443\nPIN: %s\nRemaining: %u s\nAccept the local TLS certificate on first use.",
      "HTTPS：https://%s/\n端口：443\n临时 PIN：%s\n剩余：%u 秒\n首次访问需接受设备本地证书。" },
    { "Save failed", "保存失败" },
    { "CONFIGURATION OPEN - CLOSE TO TALK", "请先关闭配置平台再说话" },
    { "BLE ready; HTTPS needs more memory.", "蓝牙配置已就绪；HTTPS 内存不足。" },
    { "Portal unavailable", "无法开启配置平台" },
    { "Invalid number", "数字无效" },
    { "Value too long", "内容过长" },
    { "SOCKS5 proxy", "SOCKS5 代理" },
    { "SOCKS5: %s\nHost: %s\nPort: %u\nAuthentication: %s\nCredentials: %s\n\n%s",
      "SOCKS5：%s\n地址：%s\n端口：%u\n认证：%s\n凭据：%s\n\n%s" },
    { "Configured", "已配置" },
    { "Turn on", "开启" },
    { "Turn off", "关闭" },
    { "Saved settings; used by new connections.", "已保存；新连接使用此配置。" },
    { "Set proxy address and credentials in Portal first.", "请先在网页配置代理地址和凭据。" },
    { "Proxy", "代理" },
    { "Host", "主机" },
    { "Port", "端口" },
    { "Authentication", "身份认证" },
    { "Username", "用户名" },
    { "Apply", "应用" },
    { "Applied", "已应用" },
    { "Configure host, port and credentials before enabling.", "启用前请填写主机、端口和认证信息。" },
    { "GOODBYE!", "再见！" },
    { "Goodbye!", "再见！" },
    { "COULDN'T POWER OFF", "无法关机" },
    { "HOLD TO POWER OFF", "长按关机" },
    { "LISTENING...", "正在聆听..." },
    { "RECORDING...", "正在录音..." },
    { "SENDING VOICE NOTE", "正在发送语音" },
    { "NOTE SENT - WAITING FOR MUSE", "已发送，等待 Muse 回复" },
    { "SENDING SAVED NOTE", "正在发送已保存的语音" },
    { "SAVED NOTE SENT", "已发送保存的语音" },
    { "AUDIO INIT FAILED", "音频初始化失败" },
    { "RESETTING...", "正在重置..." },
    { "SPEAKER OFF", "扬声器已关闭" },
    { "SPEAKER ON", "扬声器已开启" },
    { "HOLD TO MUTE", "长按静音" },
    { "HOLD TO UNMUTE", "长按取消静音" },
    { "WAKING UP...", "正在唤醒..." },
    { "CAMERA FRAME TOO LARGE", "相机图像过大" },
    { "LIVE VIEW • TAP IMAGE TO TAKE PHOTO", "实时预览，点击图像拍照" },
    { "NO CAMERA FRAME • TRY AGAIN", "无相机图像，请重试" },
    { "HIMAX CAMERA NOT READY", "相机尚未就绪" },
    { "CAMERA PREVIEW FAILED", "相机预览失败" },
    { "PHOTO CAPTURED", "照片已拍摄" },
    { "CAMERA MEMORY ERROR", "相机内存不足" },
    { "LISTENING", "正在聆听" },
    { "RECORDING", "正在录音" },
    { "INTERRUPTED", "已中断" },
    { "CANCELLED", "已取消" },
    { "NO MEMORY FOR TTS TEXT", "语音文本内存不足" },
    { "SPEECH SELF TEST", "语音自检" },
    { "SPEECH TEST FINISHED", "语音自检完成" },
    { "SPEECH TEST FAILED", "语音自检失败，请查看日志" },
    { "PREPARING VOICE", "准备语音" },
    { "FINISHING SPEECH - PLEASE WAIT", "正在结束播报，请稍候" },
    { "CONNECTING TO MUSE - PLEASE WAIT", "正在连接 Muse，请稍候再录音" },
    { "CAN'T REACH MUSE", "无法连接 Muse" },
    { "DIDN'T CATCH THAT", "没有听清，请重试" },
    { "OUT OF MEMORY", "内存不足" },
    { "REPLY TOO LONG (64 KB LIMIT)", "回复过长，超过 64 KB 上限" },
    { "TTS SETTINGS CHANGED - START NEW TURN", "语音设置已更改，请开始新对话" },
    { "TTS FAILED - CHECK SETTINGS", "语音合成失败，请检查设置" },
    { "TTS NOT CONFIGURED", "语音合成未配置完整" },
    { "INVALID REPLY TEXT", "回复文本无效" },
    { "TTS UNAVAILABLE - TRY AGAIN", "语音合成暂不可用，请重试" },
    { "TTS AUDIO INVALID", "语音合成音频无效" },
    { "NO REPLY FROM MUSE", "未收到 Muse 回复" },
    { "MUSE DIDN'T TAKE IT", "Muse 未接受本次请求" },
    { "LOST CONNECTION TO MUSE", "与 Muse 的连接已断开" },
    { "SETTINGS CHANGED", "设置已更改" },
    { "AUDIO PLAYBACK FAILED", "音频播放失败" },
    { "COULDN'T SAVE THE NOTE", "无法保存语音" },
    { "HOLD LONGER TO TALK", "请长按进行录音" },
    { "SAVED, WILL TRY AGAIN", "已保存，将重试发送" },
    { "SAVED, SENDS WHEN ONLINE", "已保存，联网后发送" },
    { "COULDN'T SEND A SAVED NOTE", "无法发送已保存的语音" },
    { "SAVED NOTE: WILL TRY AGAIN", "已保存语音，将重试发送" },
    { "SET UP MUSE FIRST", "请先配置 Muse" },
    { "MENU", "菜单" },
    { "MENU  ^v Move  <> Change", "菜单  上下移动 左右更改" },
    { "Auto-sleep", "自动休眠" },
    { "Read aloud", "朗读回复" },
    { "Speech", "播报模式" },
    { "Speech limit", "播报字数" },
    { "At most 64 characters per speech segment.\nSaved setting: %u.\nUse Portal for full speech settings.",
      "每段播报最多 64 字。\n当前保存：%u。\n完整语音设置请使用配置平台。" },
    { "Config portal", "配置平台" },
    { "Status", "状态" },
    { "STATUS", "状态" },
    { "POWER OFF", "关机" },
    { "RESET PAIRING", "重置配对" },
    { "Close menu", "关闭菜单" },
    { "Change", "更改" },
    { "Toggle", "切换" },
    { "Open", "开启" },
    { "Close", "关闭" },
    { "Select", "选择" },
    { "Back", "返回" },
    { "Reset", "重置" },
    { "Esc Back", "Esc 返回" },
    { "Esc Cancel", "Esc 取消" },
    { LV_SYMBOL_DOWN " Down", LV_SYMBOL_DOWN " 向下" },
    { "Down " LV_SYMBOL_RIGHT, "向下 " LV_SYMBOL_RIGHT },
    { "Not found", "未找到" },
    { "30 s", "30 秒" },
    { "1 min", "1 分钟" },
    { "2 min", "2 分钟" },
    { "5 min", "5 分钟" },
    { "10 min", "10 分钟" },
    { "Turn Muse off?\n\nPress the %s button to turn it back on.", "关闭 Muse？\n\n按 %s 键重新开机。" },
    { "Forget Wi-Fi and the Muse app pairing, then restart?", "清除无线网络和 Muse 应用配对，然后重启？" },
    { "Portal closed", "配置平台已关闭" },
    { "Ready", "就绪" },
    { "Waiting for Wi-Fi / HTTPS startup", "等待网络或 HTTPS 启动" },
    { "Preparing HTTPS. Waiting for cloud operations to finish.", "正在准备 HTTPS，等待云端操作结束。" },
    { "HTTPS needs more memory. Waiting.", "正在等待 HTTPS 所需内存。" },
    { "The 60-second login window starts when ready.", "就绪后开始 60 秒登录倒计时。" },
    { "Portal timed out. Open again to retry.", "配置平台等待超时，请重新开启。" },
    { "HTTPS startup failed. Open again to retry.", "HTTPS 启动失败，请重新开启。" },
    { "https://%s/\nPIN: %s\nRemaining: %u s\n%s\nAccept local TLS certificate.",
      "https://%s/\n临时 PIN：%s\n剩余：%u 秒\n%s\n首次访问需接受本地证书。" },
    { "HTTPS: https://%s/\nPort: 443\nPIN: %s\nRemaining: %u s\n%s\nAccept the local TLS certificate on first use.",
      "HTTPS：https://%s/\n端口：443\n临时 PIN：%s\n剩余：%u 秒\n%s\n首次访问需接受设备本地证书。" },
    { "Not enough memory. Try again later.", "内存不足，请稍后重试。" },
    { "Portal busy. Finish speech and try again.", "请结束语音后重试配置平台。" },
    { "Use HTTPS, not HTTP. The browser will show a certificate warning because the device uses a local self-signed certificate; continue to open the portal.",
      "请使用 HTTPS 而非 HTTP。设备使用本地自签证书，浏览器会提示证书警告，接受后可继续访问。" },
    { "NOTES STILL WAITING TO SEND", "仍有语音等待发送" },
};

const char *muse_locale_text(const char *english)
{
    if (!english || !english[0]) {
        return english;
    }
    muse_device_config_t config;
    muse_device_config_get(&config);
    if (config.chinese) {
        for (size_t i = 0; i < sizeof(TEXT) / sizeof(TEXT[0]); i++) {
            if (!strcmp(english, TEXT[i].english)) {
                return TEXT[i].chinese;
            }
        }
    }
    return english;
}

const lv_font_t *muse_locale_font(const lv_font_t *base)
{
#if CONFIG_MUSE_CJK_FONT
    LV_FONT_DECLARE(muse_font_cjk_16)
    /* Copies keep flash-resident fonts immutable and preserve symbol glyphs.
     * Cache independently of language so names and the Chinese choice render
     * in English too. Settings currently use three distinct base fonts. */
    static struct { const lv_font_t *base; lv_font_t font; } fonts[8];
    if (!base || base == &muse_font_cjk_16) {
        return base;
    }
    for (size_t i = 0; i < sizeof(fonts) / sizeof(fonts[0]); i++) {
        if (fonts[i].base == base) {
            return &fonts[i].font;
        }
        if (!fonts[i].base) {
            fonts[i].font = *base;
            fonts[i].font.fallback = &muse_font_cjk_16;
            fonts[i].base = base;
            return &fonts[i].font;
        }
    }
#endif
    return base;
}
#endif
