/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#include "muse_link_tts.h"
#include "muse_chat_priv.h"
#include "muse_device_config.h"
#include "muse_mem.h"
#include "muse_link.h"
#include "muse_qwen_tts.h"
#include "muse_segment.h"
#include "muse_settings.h"
#include <stdatomic.h>
#include <string.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

#define TEXT_BYTES 1024u
#define PCM_BYTES 4096u
#define RATE 16000u
#define CONFIRM_US 10000000LL
#define DRAIN_STALL_US 10000000LL
#define SEGMENT_CHARS 64u
#define INTERNAL_RESERVE (16u * 1024u)

static const char *TAG = "muse_link_tts";
static uint32_t s_next_generation, s_next_job;
static struct {
    StreamBufferHandle_t pcm;
    atomic_bool cancelled;
    atomic_uint produced;
    uint32_t job;
    bool carry;
    uint8_t byte;
} s_sink;
static struct {
    uint32_t generation, job, sequence;
    bool enabled, active, terminal, draining, waiting, confirm_due, retiring, fallback_pending;
    bool reply_complete, lease, pause_requested, paused;
    int64_t prepare_us;
    size_t fallback_offset;
    char text[TEXT_BYTES];
    size_t len, cursor, segment_start, segment_bytes, output_base, played;
    size_t message_ends[8];
    unsigned message, active_message;
    int64_t start_us, segment_us, deadline_us, confirm_us, progress_us;
    muse_device_config_t config;
} s;

static uint32_t next_id(uint32_t *counter)
{
    if (!++*counter) ++*counter;
    return *counter;
}

static bool sink_write(const uint8_t *bytes, size_t n, int64_t deadline)
{
    while (n) {
        if (atomic_load_explicit(&s_sink.cancelled, memory_order_acquire) ||
            muse_qwen_tts_is_cancelled(s_sink.job) || esp_timer_get_time() >= deadline) return false;
        size_t sent = xStreamBufferSend(s_sink.pcm, bytes, n, pdMS_TO_TICKS(20));
        bytes += sent;
        n -= sent;
        atomic_fetch_add_explicit(&s_sink.produced, sent / 2, memory_order_release);
    }
    return true;
}

static bool audio_sink(const uint8_t *bytes, size_t n, bool ended, int64_t deadline, void *context)
{
    (void)context;
    if (atomic_load_explicit(&s_sink.cancelled, memory_order_acquire)) return false;
    if (s_sink.carry && n) {
        uint8_t sample[2] = { s_sink.byte, *bytes++ };
        --n;
        s_sink.carry = false;
        if (!sink_write(sample, sizeof(sample), deadline)) return false;
    }
    size_t even = n & ~(size_t)1;
    if (even && !sink_write(bytes, even, deadline)) return false;
    if (n != even) {
        s_sink.carry = true;
        s_sink.byte = bytes[even];
    }
    return !ended || (!s_sink.carry && atomic_load_explicit(&s_sink.produced, memory_order_acquire));
}

static void retire(void)
{
    if (!s.retiring || muse_qwen_tts_busy()) return;
    if (s_sink.pcm) vStreamBufferDelete(s_sink.pcm);
    s_sink.pcm = NULL;
    s.retiring = false;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    // Keep the lease/pause across segments. Restore Link only once all speech
    // is played or an error/cancel has fully retired the network worker.
    if (s.enabled && s.cursor < s.len) return;
    if (s.pause_requested) muse_link_speech_resume();
    s.pause_requested = s.paused = false;
    if (s.lease) muse_resource_release(MUSE_RESOURCE_TTS);
    s.lease = false;
#else
    muse_resource_release(MUSE_RESOURCE_TTS);
#endif
}

static void fallback(const char *reason)
{
    int64_t now = esp_timer_get_time();
    ESP_LOGW(TAG, "fallback gen=%u msg=%u seg=%u turn_ms=%lld segment_ms=%lld text_bytes=%u pcm_frames=%u played=%u reason=%s",
             (unsigned)s.generation, s.active_message + 1, (unsigned)s.sequence,
             (long long)((now - s.start_us) / 1000), (long long)((now - s.segment_us) / 1000),
             (unsigned)s.segment_bytes, atomic_load_explicit(&s_sink.produced, memory_order_acquire),
             (unsigned)s.played, reason);
    size_t played = s.played > s.output_base ? s.played - s.output_base : 0;
    size_t spoken = played * 14 / RATE;
    if (spoken > s.segment_bytes) spoken = s.segment_bytes;
    s.fallback_offset = s.active ? s.segment_start + spoken : s.cursor;
    s.fallback_pending = true;
    atomic_store_explicit(&s_sink.cancelled, true, memory_order_release);
    if (s.active) muse_qwen_tts_cancel(s.job);
    s.enabled = s.active = s.draining = s.waiting = s.confirm_due = false;
    s.retiring = s_sink.pcm != NULL || s.lease || s.pause_requested;
    retire();
}

void muse_link_tts_cancel(void)
{
    if (s.active || s_sink.pcm || s.lease || s.pause_requested) fallback("turn-cancelled");
    s.enabled = s.waiting = s.confirm_due = s.fallback_pending = false;
    memset(&s.config, 0, sizeof(s.config));
    retire();
}

void muse_link_tts_begin(void)
{
    muse_link_tts_cancel();
    bool retiring = s.retiring, lease = s.lease, pause_requested = s.pause_requested, paused = s.paused;
    memset(&s, 0, sizeof(s));
    s.retiring = retiring;
    s.lease = lease;
    s.pause_requested = pause_requested;
    s.paused = paused;
    s.generation = next_id(&s_next_generation);
    s.start_us = s.progress_us = esp_timer_get_time();
    muse_device_config_get(&s.config);
    s.enabled = s.config.tts_enabled && muse_settings_speaker_on() && !retiring;
}

bool muse_link_tts_append(const char *text)
{
    if (!s.enabled) return true;
    if (s.message == sizeof(s.message_ends) / sizeof(s.message_ends[0])) {
        fallback("reply-message-limit");
        return false;
    }
    size_t bytes = strlen(text), separator = s.len ? 1 : 0;
    if (bytes >= sizeof(s.text) - s.len || separator >= sizeof(s.text) - s.len - bytes) {
        fallback("reply-text-limit");
        return false;
    }
    if (separator) s.text[s.len++] = ' ';
    memcpy(s.text + s.len, text, bytes + 1);
    s.len += bytes;
    s.message_ends[s.message++] = s.len;
    return true;
}

void muse_link_tts_reply_complete(void)
{
    s.reply_complete = true;
}

bool muse_link_tts_preparing(void)
{
    return s.enabled && s.reply_complete && !s.waiting &&
        (!s.active || !atomic_load_explicit(&s_sink.produced, memory_order_acquire));
}

static bool config_unchanged(void)
{
    muse_device_config_t live;
    muse_device_config_get(&live);
    bool same = live.tts_enabled == s.config.tts_enabled && live.triggered == s.config.triggered &&
        live.segment_chars == s.config.segment_chars && !strcmp(live.endpoint, s.config.endpoint) &&
        !strcmp(live.model, s.config.model) && !strcmp(live.voice, s.config.voice) &&
        !strcmp(live.api_key, s.config.api_key) && muse_settings_speaker_on();
    memset(&live, 0, sizeof(live));
    return same;
}

void muse_link_tts_update(void)
{
    retire();
    if (!s.enabled) return;
    if (!config_unchanged()) {
        fallback("settings-changed");
        return;
    }
    int64_t now = esp_timer_get_time();
    muse_qwen_tts_event_t event;
    while (muse_qwen_tts_poll_event(&event)) {
        if (!s.active || event.generation != s.job) continue;
        if (event.type == MUSE_QWEN_TTS_EVENT_TASK_FAILED || event.type == MUSE_QWEN_TTS_EVENT_CANCELLED) {
            fallback(event.type == MUSE_QWEN_TTS_EVENT_TASK_FAILED ? "provider-failed" : "worker-cancelled");
            return;
        }
        if (event.type == MUSE_QWEN_TTS_EVENT_TASK_FINISHED) {
            s.terminal = s.draining = true;
            s.deadline_us = 0;
            s.progress_us = now;
            ESP_LOGI(TAG, "network-done gen=%u seg=%u elapsed_ms=%lld pcm_frames=%u",
                     (unsigned)s.generation, (unsigned)s.sequence, (long long)((now - s.segment_us) / 1000),
                     atomic_load_explicit(&s_sink.produced, memory_order_acquire));
        }
    }
    if (s.active) {
        if (s.deadline_us && now >= s.deadline_us && !muse_qwen_tts_network_done(s.job)) {
            fallback("segment-network-timeout");
            return;
        }
        if (!s.draining) return;
        size_t produced = atomic_load_explicit(&s_sink.produced, memory_order_acquire);
        if (s.played < s.output_base + produced) {
            if (now - s.progress_us >= DRAIN_STALL_US) fallback("playback-stalled");
            return;
        }
        if (muse_qwen_tts_busy()) return;
        ESP_LOGI(TAG, "drained gen=%u msg=%u seg=%u turn_ms=%lld segment_ms=%lld pcm_frames=%u played=%u",
                 (unsigned)s.generation, s.active_message + 1, (unsigned)s.sequence,
                 (long long)((now - s.start_us) / 1000), (long long)((now - s.segment_us) / 1000),
                 (unsigned)produced, (unsigned)s.played);
        s.output_base += produced;
        s.active = s.draining = s.terminal = false;
        s.retiring = true;
        retire();
        s.confirm_due = s.config.triggered;
    }
    if (s.cursor >= s.len) return;
    if (s.confirm_due) {
        if (!s.waiting) {
            s.waiting = true;
            s.confirm_us = now;
        }
        if (now - s.confirm_us >= CONFIRM_US) fallback("confirmation-timeout");
        return;
    }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (!s.reply_complete) return;
    if (!s.lease) {
        if (muse_qwen_tts_busy() || !muse_resource_acquire(MUSE_RESOURCE_TTS)) {
            fallback("configuration-busy");
            return;
        }
        s.lease = true;
    }
    if (!s.paused) {
        if (!s.pause_requested) {
            s.pause_requested = true;
            s.prepare_us = now;
        }
        if (now - s.prepare_us >= 15000000LL) {
            fallback("speech-pause-timeout");
            return;
        }
        if (!muse_link_speech_suspend()) return;
        s.paused = true;
        s.prepare_us = now;
        ESP_LOGI(TAG, "Link released for direct TTS gen=%u", (unsigned)s.generation);
        return; /* Yield so the idle task can reclaim the retired Noise stack. */
    }
    if (now - s.prepare_us < 20000) return;
#else
    if (muse_qwen_tts_busy() || !muse_resource_acquire(MUSE_RESOURCE_TTS)) {
        fallback("configuration-busy");
        return;
    }
#endif
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < PCM_BYTES + INTERNAL_RESERVE ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < PCM_BYTES + 1) {
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
        muse_resource_release(MUSE_RESOURCE_TTS);
#endif
        fallback("pcm-memory-budget");
        return;
    }
    s_sink.pcm = xStreamBufferCreate(PCM_BYTES, sizeof(int16_t));
    if (!s_sink.pcm) {
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
        muse_resource_release(MUSE_RESOURCE_TTS);
#endif
        fallback("pcm-allocation");
        return;
    }
    s_sink.carry = false;
    atomic_store_explicit(&s_sink.cancelled, false, memory_order_release);
    atomic_store_explicit(&s_sink.produced, 0, memory_order_release);
    s.job = s_sink.job = next_id(&s_next_job);
    s.segment_start = s.cursor;
    while (s.active_message + 1 < s.message && s.cursor >= s.message_ends[s.active_message])
        ++s.active_message;
    size_t end = s.message_ends[s.active_message];
    char next = s.text[end];
    s.text[end] = '\0';
    unsigned chars = s.config.segment_chars < SEGMENT_CHARS ? s.config.segment_chars : SEGMENT_CHARS;
    s.segment_bytes = muse_segment_bytes(s.text + s.cursor, chars);
    s.text[end] = next;
    if (!s.segment_bytes) {
        fallback("invalid-reply-text");
        return;
    }
    s.cursor += s.segment_bytes;
    ++s.sequence;
    s.segment_us = now;
    s.deadline_us = now + MUSE_QWEN_TTS_JOB_TIMEOUT_US;
    s.active = true;
    ESP_LOGI(TAG, "submit gen=%u job=%u msg=%u seg=%u text_bytes=%u char_limit=%u turn_ms=%lld deadline_ms=%lld",
             (unsigned)s.generation, (unsigned)s.job, s.active_message + 1, (unsigned)s.sequence,
             (unsigned)s.segment_bytes, chars, (long long)((now - s.start_us) / 1000),
             (long long)(s.deadline_us / 1000));
    if (!muse_qwen_tts_submit_sink(s.job, s.text + s.segment_start, s.segment_bytes, audio_sink, NULL)) {
        fallback("tts-unavailable");
    }
}

bool muse_link_tts_pending(void)
{
    return s.enabled && (s.active || s.waiting || s.cursor < s.len);
}

bool muse_link_tts_take_fallback(size_t *offset)
{
    if (!s.fallback_pending) return false;
    *offset = s.fallback_offset;
    s.fallback_pending = false;
    return true;
}

bool muse_link_tts_caption(char *out, size_t cap)
{
    if (!s.enabled || !s.len) return false;
    size_t at = s.segment_start;
    if (s.active) {
        size_t total = atomic_load_explicit(&s_sink.produced, memory_order_acquire);
        size_t played = s.played > s.output_base ? s.played - s.output_base : 0;
        size_t offset = s.terminal && total ? played * s.segment_bytes / total : played * 14 / RATE;
        if (offset >= s.segment_bytes) offset = s.segment_bytes ? s.segment_bytes - 1 : 0;
        at += offset;
    }
    return muse_hatch_caption_at(s.text, at, out, cap);
}

size_t muse_link_tts_read(int16_t *pcm, size_t frames, int wait_ms)
{
    muse_link_tts_update();
    TickType_t wait = wait_ms > 0 ? pdMS_TO_TICKS(wait_ms) : 0;
    if (wait_ms > 0 && !wait) wait = 1;
    if (!s.active || !s_sink.pcm) {
        if (wait) vTaskDelay(wait);
        return 0;
    }
    size_t bytes = xStreamBufferReceive(s_sink.pcm, pcm, frames * sizeof(*pcm), wait);
    return bytes / sizeof(*pcm);
}

uint32_t muse_link_tts_generation(void)
{
    return s.generation;
}

void muse_link_tts_played(uint32_t generation, size_t frames)
{
    if (generation == s.generation && frames > s.played) {
        s.played = frames;
        s.progress_us = esp_timer_get_time();
    }
}

int64_t muse_link_tts_speech_us(void)
{
    return (int64_t)s.played * 1000000LL / RATE;
}

bool muse_link_tts_awaiting_continue(void)
{
    return s.waiting;
}

void muse_link_tts_continue(void)
{
    if (s.waiting) s.waiting = s.confirm_due = false;
}
