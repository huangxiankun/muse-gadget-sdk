# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""C11 host tests of Link TTS and the real low-memory resource gate.

Only platform/worker operations are fake. The TTS, segmentation, Link backend,
and caption helpers compile unmodified as separate translation units. Worker
callbacks, terminal delivery, and busy=false are deliberately independent, so
an early terminal cannot accidentally stand in for the teardown fence.
"""

import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

HEADERS = {
    "sdkconfig.h": """#pragma once
#ifndef CONFIG_SPIRAM
#define CONFIG_SPIRAM 0
#endif
#ifndef CONFIG_MUSE_QWEN_TTS
#define CONFIG_MUSE_QWEN_TTS 1
#endif
#define CONFIG_IDF_TARGET_ESP32C3 1
#define CONFIG_MUSE_BOARD_AI_PASSPORT 1
#define CONFIG_MUSE_HATCH 0
#define CONFIG_MUSE_DEVICE_CONFIG 1
#define CONFIG_FREERTOS_UNICORE 1
""",
    "esp_err.h": "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n",
    "esp_heap_caps.h": """#pragma once
#include <stddef.h>
#define MALLOC_CAP_INTERNAL 1u
#define MALLOC_CAP_8BIT 2u
#define MALLOC_CAP_SPIRAM 4u
size_t heap_caps_get_free_size(unsigned caps);
size_t heap_caps_get_largest_free_block(unsigned caps);
""",
    "esp_timer.h": "#pragma once\n#include <stdint.h>\nint64_t esp_timer_get_time(void);\n",
    "esp_random.h": "#pragma once\n#include <stdint.h>\nuint32_t esp_random(void);\n",
    "esp_log.h": """#pragma once
void host_log(const char *tag, const char *format, ...) __attribute__((format(printf, 2, 3)));
#define ESP_LOGI(tag, ...) host_log(tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) host_log(tag, __VA_ARGS__)
""",
    "freertos/FreeRTOS.h": """#pragma once
#include <stddef.h>
#include <stdint.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTRUE 1
#define portMAX_DELAY UINT32_MAX
""",
    "freertos/stream_buffer.h": """#pragma once
#include "freertos/FreeRTOS.h"
typedef struct host_stream *StreamBufferHandle_t;
StreamBufferHandle_t xStreamBufferCreate(size_t bytes, size_t trigger);
void vStreamBufferDelete(StreamBufferHandle_t stream);
size_t xStreamBufferSend(StreamBufferHandle_t stream, const void *data, size_t bytes, TickType_t wait);
size_t xStreamBufferReceive(StreamBufferHandle_t stream, void *data, size_t bytes, TickType_t wait);
""",
    "freertos/task.h": """#pragma once
#include "freertos/FreeRTOS.h"
void vTaskDelay(TickType_t ticks);
""",
    "freertos/semphr.h": """#pragma once
#include "freertos/FreeRTOS.h"
typedef int SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t mutex, TickType_t wait);
BaseType_t xSemaphoreGive(SemaphoreHandle_t mutex);
""",
    "freertos/queue.h": """#pragma once
#include "freertos/FreeRTOS.h"
typedef struct host_queue *QueueHandle_t;
QueueHandle_t xQueueCreate(unsigned count, unsigned size);
BaseType_t xQueueReset(QueueHandle_t queue);
BaseType_t xQueueSend(QueueHandle_t queue, const void *data, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t queue, void *data, TickType_t wait);
""",
    "cJSON.h": """#pragma once
#include <string.h>
#include <link_fakes/cJSON.h>
static inline cJSON *cJSON_Parse(const char *text) {
    return cJSON_ParseWithLength(text, strlen(text));
}
static inline const char *cJSON_GetStringValue(const cJSON *item) {
    return cJSON_IsString(item) ? item->valuestring : NULL;
}
""",
}

HARNESS = r'''
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "muse_chat.h"
#include "muse_device_config.h"
#include "muse_link.h"
#include "muse_link_tts.h"
#include "muse_mem.h"
#include "muse_qwen_tts.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"

static const char *test_case;
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d [%s]: %s\n", __FILE__, __LINE__, test_case, #c); exit(3); } } while (0)
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define RATE 16000u
#define PCM_CAP 4096u
#define RESERVE (16u * 1024u)

static int64_t clock_us = 1000000;
static muse_device_config_t config;
static bool speaker_on = true;
static size_t internal_free = 64u * 1024u, internal_largest = 32u * 1024u;
static unsigned heap_queries, create_attempts, created, deleted, live_streams;
static size_t max_buffered;
static bool fail_create, reject_submit, cancel_on_wait;
static unsigned submits, cancels;
static bool worker_busy, worker_cancelled, network_done;
static struct {
    uint32_t job;
    size_t len;
    char text[1024];
    muse_qwen_tts_audio_sink_fn callback;
    void *context;
} jobs[128];
static muse_qwen_tts_event_t events[16];
static unsigned event_head, event_tail;
static TickType_t last_read_wait;
static bool pause_available = true;
static unsigned pause_calls, resume_calls;
bool muse_link_speech_suspend(void) { CHECK(muse_resource_owned(MUSE_RESOURCE_TTS)); pause_calls++; return pause_available; }
void muse_link_speech_resume(void) { resume_calls++; }
static void raw_update(void) { muse_link_tts_update(); }
// Existing engine cases model a complete reply. Dedicated handoff cases below
// use raw_update() to assert collection/pause/yield ordering explicitly.
static void complete_reply_update(void) {
    muse_link_tts_reply_complete();
    raw_update();
    if (muse_link_tts_preparing() && !worker_busy && !live_streams) {
        clock_us += 20000;
        raw_update();
    }
}
#define muse_link_tts_update complete_reply_update

void host_log(const char *tag, const char *format, ...)
{
    va_list args;
    printf("%s: ", tag);
    va_start(args, format);
    vprintf(format, args);
    va_end(args);
    putchar('\n');
}
int64_t esp_timer_get_time(void) { return clock_us; }
uint32_t esp_random(void) { return 42; }
void vTaskDelay(TickType_t ticks) { clock_us += (int64_t)ticks * 1000; }
void muse_device_config_get(muse_device_config_t *out) { *out = config; }
bool muse_settings_speaker_on(void) { return speaker_on; }
size_t heap_caps_get_free_size(unsigned caps)
{
    CHECK(caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ++heap_queries;
    return internal_free;
}
size_t heap_caps_get_largest_free_block(unsigned caps)
{
    CHECK(caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    ++heap_queries;
    return internal_largest;
}

/* A byte ring with exactly the requested usable capacity, like FreeRTOS's
 * dynamic stream buffer (which allocates an additional sentinel byte). There
 * is no unbounded queue or implicit reader. A blocked send advances fake time
 * by its requested wait; cancellation can happen at that scheduling point. */
struct host_stream {
    size_t cap, used, head, tail;
    uint8_t *data;
};
StreamBufferHandle_t xStreamBufferCreate(size_t bytes, size_t trigger)
{
    ++create_attempts;
    CHECK(bytes == PCM_CAP && trigger == sizeof(int16_t));
    if (fail_create) return NULL;
    CHECK(!live_streams && internal_free >= bytes + 1);
    struct host_stream *stream = calloc(1, sizeof(*stream));
    CHECK(stream);
    stream->data = malloc(bytes + 1);
    CHECK(stream->data);
    stream->cap = bytes;
    internal_free -= bytes + 1;
    ++created;
    ++live_streams;
    return stream;
}
void vStreamBufferDelete(StreamBufferHandle_t stream)
{
    CHECK(stream && live_streams == 1);
    CHECK(!worker_busy); /* terminal delivery alone does not permit deletion */
    internal_free += stream->cap + 1;
    free(stream->data);
    free(stream);
    ++deleted;
    --live_streams;
}
size_t xStreamBufferSend(StreamBufferHandle_t stream, const void *data, size_t bytes, TickType_t wait)
{
    CHECK(stream && live_streams == 1 && data);
    size_t n = bytes < stream->cap - stream->used ? bytes : stream->cap - stream->used;
    for (size_t i = 0; i < n; ++i) {
        stream->data[stream->tail] = ((const uint8_t *)data)[i];
        stream->tail = (stream->tail + 1) % stream->cap;
    }
    stream->used += n;
    if (stream->used > max_buffered) max_buffered = stream->used;
    CHECK(stream->used <= PCM_CAP);
    if (!n) {
        CHECK(wait > 0 && wait <= 20);
        clock_us += (int64_t)wait * 1000;
        if (cancel_on_wait) {
            cancel_on_wait = false;
            muse_link_tts_cancel();
        }
    }
    return n;
}
size_t xStreamBufferReceive(StreamBufferHandle_t stream, void *data, size_t bytes, TickType_t wait)
{
    CHECK(stream && live_streams == 1 && data);
    last_read_wait = wait;
    size_t n = bytes < stream->used ? bytes : stream->used;
    for (size_t i = 0; i < n; ++i) {
        ((uint8_t *)data)[i] = stream->data[stream->head];
        stream->head = (stream->head + 1) % stream->cap;
    }
    stream->used -= n;
    if (!n) clock_us += (int64_t)wait * 1000;
    return n;
}

bool muse_qwen_tts_submit_sink(uint32_t job, const char *text, size_t len,
                               muse_qwen_tts_audio_sink_fn callback, void *context)
{
    CHECK(submits < COUNT(jobs) && job && callback && len && len < sizeof(jobs[0].text));
    CHECK(!worker_busy && live_streams == 1 && muse_resource_owned(MUSE_RESOURCE_TTS));
    for (unsigned i = 0; i < submits; ++i) CHECK(jobs[i].job != job);
    jobs[submits].job = job;
    jobs[submits].len = len;
    memcpy(jobs[submits].text, text, len);
    jobs[submits].text[len] = 0;
    jobs[submits].callback = callback;
    jobs[submits].context = context;
    ++submits;
    if (reject_submit) return false;
    worker_busy = true;
    worker_cancelled = network_done = false;
    return true;
}
bool muse_qwen_tts_busy(void) { return worker_busy; }
bool muse_qwen_tts_is_cancelled(uint32_t job)
{
    return submits && job == jobs[submits - 1].job && worker_cancelled;
}
bool muse_qwen_tts_network_done(uint32_t job)
{
    return submits && job == jobs[submits - 1].job && network_done;
}
bool muse_qwen_tts_cancel(uint32_t job)
{
    CHECK(submits && job == jobs[submits - 1].job);
    worker_cancelled = true;
    ++cancels;
    return true;
}
bool muse_qwen_tts_poll_event(muse_qwen_tts_event_t *out)
{
    if (event_head == event_tail) return false;
    *out = events[event_head++ % COUNT(events)];
    return true;
}
static void event(uint32_t job, muse_qwen_tts_event_type_t type)
{
    CHECK(event_tail - event_head < COUNT(events));
    muse_qwen_tts_event_t *ev = &events[event_tail++ % COUNT(events)];
    memset(ev, 0, sizeof(*ev));
    ev->generation = job;
    ev->type = type;
    strcpy(ev->detail, "PRIVATE_PROVIDER_DETAIL");
}
static uint32_t job_id(void) { CHECK(submits); return jobs[submits - 1].job; }
static bool deliver(const uint8_t *data, size_t len, bool ended, int64_t deadline)
{
    CHECK(worker_busy && submits);
    return jobs[submits - 1].callback(data, len, ended, deadline, jobs[submits - 1].context);
}
static void success(void)
{
    CHECK(deliver(NULL, 0, true, clock_us + MUSE_QWEN_TTS_JOB_TIMEOUT_US));
    network_done = true;
    event(job_id(), MUSE_QWEN_TTS_EVENT_TASK_FINISHED);
}
static void begin_text(const char *text)
{
    muse_link_tts_begin();
    CHECK(muse_link_tts_generation());
    CHECK(muse_link_tts_append(text));
    muse_link_tts_update();
}
static void pcm_four(void)
{
    static const uint8_t pcm[] = { 0, 0, 1, 0, 0xff, 0xff, 0, 0x80 };
    CHECK(deliver(pcm, sizeof(pcm), false, clock_us + MUSE_QWEN_TTS_JOB_TIMEOUT_US));
}
static void read_four(void)
{
    int16_t pcm[4] = { 1, 1, 1, 1 };
    CHECK(muse_link_tts_read(pcm, 4, 0) == 4);
    CHECK(pcm[0] == 0 && pcm[1] == 1 && pcm[2] == -1 && pcm[3] == INT16_MIN);
}
static void complete_four(size_t cumulative_frames)
{
    pcm_four();
    success();
    read_four();
    worker_busy = false;
    muse_link_tts_played(muse_link_tts_generation(), cumulative_frames);
    muse_link_tts_update();
}

/* Link's platform fakes. The actual note/row/turn/caption state machines and
 * WAV/base64/text helpers are linked below, rather than extracted or copied. */
struct host_queue { unsigned count, size; uint8_t data[8][80]; };
static struct host_queue queue;
QueueHandle_t xQueueCreate(unsigned count, unsigned size)
{
    CHECK(count == 8 && size <= sizeof(queue.data[0]));
    queue.count = 0;
    queue.size = size;
    return &queue;
}
BaseType_t xQueueReset(QueueHandle_t q) { q->count = 0; return pdTRUE; }
BaseType_t xQueueSend(QueueHandle_t q, const void *data, TickType_t wait)
{
    (void)wait;
    if (q->count == COUNT(q->data)) return 0;
    memcpy(q->data[q->count++], data, q->size);
    return pdTRUE;
}
BaseType_t xQueueReceive(QueueHandle_t q, void *data, TickType_t wait)
{
    (void)wait;
    if (!q->count) return 0;
    memcpy(data, q->data[0], q->size);
    --q->count;
    memmove(q->data[0], q->data[1], q->count * sizeof(q->data[0]));
    return pdTRUE;
}
SemaphoreHandle_t xSemaphoreCreateMutex(void) { return 1; }
BaseType_t xSemaphoreTake(SemaphoreHandle_t mutex, TickType_t wait)
{
    (void)wait; CHECK(mutex == 1); return pdTRUE;
}
BaseType_t xSemaphoreGive(SemaphoreHandle_t mutex) { CHECK(mutex == 1); return pdTRUE; }
bool muse_link_hatch_linked(void) { return true; }
bool muse_wifi_connected(void) { return true; }
bool muse_link_req_ready(void) { return true; }
void muse_state_page(bool cjk, int *cols, int *lines) { (void)cjk; *cols = 16; *lines = 2; }
static struct { muse_link_req_cb callback; void *context; int64_t id; } requests[2];
static int64_t request_id;
int64_t muse_link_req_open(const char *verb, const char *path, const char *const *headers,
                           bool end, muse_link_req_cb callback, void *context)
{
    (void)headers;
    CHECK(!strcmp(verb, "POST") && !end);
    unsigned slot = !strcmp(path, "/chat/subscribe");
    CHECK(slot || !strcmp(path, "/chat/stream"));
    requests[slot].callback = callback;
    requests[slot].context = context;
    return requests[slot].id = ++request_id;
}
bool muse_link_req_send(int64_t id, const void *data, size_t len, bool end, int wait)
{
    (void)data; (void)len; (void)end; (void)wait;
    CHECK(id == requests[0].id || id == requests[1].id);
    return true;
}
void muse_link_req_cancel(int64_t id) { CHECK(id > 0); }
static void link_feed(unsigned slot, const char *data, bool ended)
{
    CHECK(requests[slot].callback);
    requests[slot].callback(requests[slot].context, 200, (const uint8_t *)data, strlen(data), ended);
}
static void link_reply(void)
{
    muse_hatch_start();
    CHECK(muse_hatch_ready());
    muse_hatch_turn_begin();
    muse_hatch_turn_end();
    link_feed(0, "{\"result\":{\"message_id\":\"note\",\"reply_to_message_id\":\"parent\"}}", true);
    link_feed(1, "{\"type\":\"event\",\"seq\":1,\"event\":\"message.assistant\","
                 "\"payload\":{\"message_id\":\"reply\",\"reply_to_message_id\":\"note\","
                 "\"display_text_ready\":true,\"text\":\"A reply still visible after the provider times out.\"}}\n", false);
    char text[80];
    CHECK(muse_hatch_turn_event(text, sizeof(text)) == MUSE_HATCH_EV_SENT);
    CHECK(submits == 0);
    clock_us += 3000001;
    (void)muse_hatch_turn_event(text, sizeof(text));
    clock_us += 20000;
    (void)muse_hatch_turn_event(text, sizeof(text));
    CHECK(submits == 1);
    // A late callback from the intentionally closed subscriber cannot turn
    // accepted text/direct speech into a false LOST CONNECTION error.
    requests[1].callback(requests[1].context, -1, NULL, 0, true);
    CHECK(muse_hatch_turn_event(text, sizeof(text)) != MUSE_HATCH_EV_ERROR);
}

static void initialize(void)
{
    config.tts_enabled = true;
    config.segment_chars = 3;
    strcpy(config.endpoint, "wss://example.invalid/tts");
    strcpy(config.model, "host-model");
    strcpy(config.voice, "host-voice");
    strcpy(config.api_key, "not-a-real-credential");
}
static void finish(void)
{
    worker_busy = false;
    muse_link_tts_cancel();
    muse_link_tts_update();
    CHECK(live_streams == 0 && created == deleted);
    CHECK(!muse_resource_owned(MUSE_RESOURCE_TTS));
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    test_case = argv[1];
    initialize();
    if (!strcmp(test_case, "phase-handoff")) {
        config.segment_chars = 64;
        muse_link_tts_begin(); CHECK(muse_link_tts_append("complete reply"));
        raw_update(); CHECK(!pause_calls && !submits && !create_attempts);
        muse_link_tts_reply_complete(); pause_available = false;
        raw_update(); CHECK(pause_calls == 1 && !submits && !create_attempts);
        CHECK(muse_resource_owned(MUSE_RESOURCE_TTS) && muse_link_tts_preparing());
        pause_available = true; raw_update(); CHECK(pause_calls == 2 && !submits);
        clock_us += 20000; raw_update(); CHECK(submits == 1 && live_streams == 1);
        pcm_four(); success(); read_four(); worker_busy = false;
        muse_link_tts_played(muse_link_tts_generation(), 4); raw_update();
        CHECK(!live_streams && resume_calls == 1 && !muse_resource_owned(MUSE_RESOURCE_TTS));
    } else if (!strcmp(test_case, "phase-cancel")) {
        muse_link_tts_begin(); CHECK(muse_link_tts_append("complete reply"));
        muse_link_tts_reply_complete(); pause_available = false;
        raw_update(); CHECK(pause_calls == 1 && !submits);
        muse_link_tts_cancel(); raw_update();
        CHECK(resume_calls == 1 && !muse_resource_owned(MUSE_RESOURCE_TTS) && !live_streams);
    } else if (!strcmp(test_case, "disabled") || !strcmp(test_case, "muted")) {
        config.tts_enabled = strcmp(test_case, "disabled") != 0;
        speaker_on = strcmp(test_case, "muted") != 0;
        begin_text("abcdef");
        muse_link_tts_update();
        int16_t pcm[2]; char caption[80];
        CHECK(!muse_link_tts_pending() && !muse_link_tts_awaiting_continue());
        CHECK(!muse_link_tts_caption(caption, sizeof(caption)));
        int64_t before_wait = clock_us;
        CHECK(!muse_link_tts_read(pcm, 2, 10));
        CHECK(clock_us - before_wait == 10000);
        CHECK(submits == 0 && create_attempts == 0 && heap_queries == 0);
        CHECK(internal_free == 64u * 1024u);
    } else if (!strcmp(test_case, "autoplay")) {
        config.triggered = true;
        muse_link_tts_begin();
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && create_attempts == 0);
        CHECK(muse_link_tts_append("abcdef"));
        CHECK(muse_link_tts_pending() && submits == 0);
        muse_link_tts_update();
        CHECK(submits == 1 && !strcmp(jobs[0].text, "abc"));
        CHECK(!muse_link_tts_awaiting_continue() && live_streams == 1);
        CHECK(muse_resource_owned(MUSE_RESOURCE_TTS));
        event(job_id(), MUSE_QWEN_TTS_EVENT_TASK_STARTED);
        muse_link_tts_update();
        CHECK(muse_link_tts_pending() && cancels == 0);
    } else if (!strcmp(test_case, "utf8") || !strcmp(test_case, "clamp")) {
        if (!strcmp(test_case, "utf8")) {
            config.segment_chars = 4;
            begin_text("你好。世界欢迎你");
            CHECK(jobs[0].len == strlen("你好。") && !strcmp(jobs[0].text, "你好。"));
        } else {
            char text[131]; memset(text, 'x', 130); text[130] = 0;
            config.segment_chars = 512;
            begin_text(text);
            CHECK(jobs[0].len == 64);
        }
        CHECK(submits == 1);
    } else if (!strcmp(test_case, "odd-chunks")) {
        begin_text("abc");
        static const uint8_t bytes[] = { 0x34, 0x12, 0xff, 0x7f, 0, 0x80, 0xff, 0xff };
        CHECK(deliver(bytes, 1, false, clock_us + 1000000));
        int16_t pcm[4];
        CHECK(muse_link_tts_read(pcm, 4, -1) == 0 && last_read_wait == 0);
        CHECK(deliver(bytes + 1, 2, false, clock_us + 1000000));
        CHECK(muse_link_tts_read(pcm, 4, 7) == 1 && pcm[0] == 0x1234 && last_read_wait == 7);
        CHECK(deliver(bytes + 3, 4, false, clock_us + 1000000));
        CHECK(muse_link_tts_read(pcm, 4, 0) == 2 && pcm[0] == INT16_MAX && pcm[1] == INT16_MIN);
        CHECK(deliver(bytes + 7, 1, false, clock_us + 1000000));
        success();
        CHECK(muse_link_tts_read(pcm, 4, 0) == 1 && pcm[0] == -1);
        worker_busy = false;
        muse_link_tts_played(muse_link_tts_generation(), 4);
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && deleted == 1 && cancels == 0);
        CHECK(muse_link_tts_speech_us() == 250);
    } else if (!strcmp(test_case, "ring-wrap")) {
        begin_text("abc");
        uint8_t bytes[6000];
        for (size_t i = 0; i < sizeof(bytes); ++i) bytes[i] = (uint8_t)(i * 37u);
        int16_t pcm[2000];
        CHECK(deliver(bytes, 3000, false, clock_us + 1000000));
        CHECK(muse_link_tts_read(pcm, 1024, 0) == 1024);
        CHECK(!memcmp(pcm, bytes, 2048));
        CHECK(deliver(bytes + 3000, 3000, false, clock_us + 1000000));
        success();
        CHECK(muse_link_tts_read(pcm, 2000, 0) == 1976);
        CHECK(!memcmp(pcm, bytes + 2048, 3952));
        CHECK(max_buffered == 3952 && created == 1);
        worker_busy = false;
        muse_link_tts_played(muse_link_tts_generation(), 3000);
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && deleted == 1 && cancels == 0);
    } else if (!strcmp(test_case, "empty-flush") || !strcmp(test_case, "odd-flush")) {
        begin_text("abc");
        if (!strcmp(test_case, "odd-flush")) {
            static const uint8_t byte = 0x34;
            CHECK(deliver(&byte, 1, false, clock_us + 1000000));
        }
        CHECK(!deliver(NULL, 0, true, clock_us + 1000000));
        event(job_id(), MUSE_QWEN_TTS_EVENT_TASK_FAILED);
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && live_streams == 1 && cancels == 1);
    } else if (!strcmp(test_case, "played-before-next")) {
        begin_text("abcdef");
        uint32_t first_job = job_id(), gen = muse_link_tts_generation();
        pcm_four(); success();
        muse_link_tts_update();
        CHECK(submits == 1 && deleted == 0 && muse_link_tts_pending());
        read_four();
        worker_busy = false;
        muse_link_tts_update();
        CHECK(submits == 1 && deleted == 0); /* reading is not a DMA-played ACK */
        muse_link_tts_played(gen + 1, 1000);
        muse_link_tts_played(gen, 3);
        muse_link_tts_played(gen, 2); /* cumulative ACKs cannot move backwards */
        muse_link_tts_update();
        CHECK(submits == 1 && deleted == 0);
        muse_link_tts_played(gen, 4);
        muse_link_tts_update();
        CHECK(submits == 2 && deleted == 1 && job_id() != first_job);
        CHECK(!strcmp(jobs[1].text, "def") && muse_link_tts_generation() == gen);
        event(first_job, MUSE_QWEN_TTS_EVENT_TASK_FAILED);
        event(first_job, MUSE_QWEN_TTS_EVENT_TASK_FINISHED);
        muse_link_tts_update();
        CHECK(muse_link_tts_pending() && cancels == 0);
        complete_four(8);
        CHECK(submits == 2 && !muse_link_tts_pending() && cancels == 0);
    } else if (!strcmp(test_case, "early-terminal")) {
        begin_text("abcdef");
        pcm_four(); success(); read_four();
        muse_link_tts_played(muse_link_tts_generation(), 4);
        muse_link_tts_update();
        CHECK(worker_busy && submits == 1 && live_streams == 1 && deleted == 0);
        CHECK(muse_resource_owned(MUSE_RESOURCE_TTS));
        worker_busy = false;
        muse_link_tts_update();
        CHECK(submits == 2 && created == 2 && deleted == 1);
    } else if (!strcmp(test_case, "early-failure")) {
        begin_text("abcdef");
        event(job_id(), MUSE_QWEN_TTS_EVENT_TASK_FAILED);
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && cancels == 1 && live_streams == 1 && deleted == 0);
        CHECK(muse_resource_owned(MUSE_RESOURCE_TTS));
        static const uint8_t pcm[2] = { 1, 0 };
        CHECK(!deliver(pcm, 2, false, clock_us + 1000000));
        muse_link_tts_update();
        CHECK(deleted == 0);
        worker_busy = false;
        muse_link_tts_update();
        CHECK(deleted == 1 && !muse_resource_owned(MUSE_RESOURCE_TTS));
    } else if (!strcmp(test_case, "cancel-begin-active")) {
        begin_text("abcdef");
        uint32_t old_gen = muse_link_tts_generation(), old_job = job_id();
        muse_qwen_tts_audio_sink_fn old_callback = jobs[0].callback;
        void *old_context = jobs[0].context;
        muse_link_tts_cancel();
        CHECK(cancels == 1 && live_streams == 1 && deleted == 0);
        muse_link_tts_begin();
        CHECK(muse_link_tts_generation() != old_gen);
        CHECK(muse_link_tts_append("replacement"));
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && submits == 1 && created == 1 && deleted == 0);
        static const uint8_t pcm[2] = { 1, 0 };
        CHECK(!old_callback(pcm, 2, false, clock_us + 1000000, old_context));
        CHECK(!old_callback(NULL, 0, true, clock_us + 1000000, old_context));
        muse_link_tts_played(old_gen, 16000);
        CHECK(muse_link_tts_speech_us() == 0);
        worker_busy = false;
        event(old_job, MUSE_QWEN_TTS_EVENT_CANCELLED);
        muse_link_tts_update();
        CHECK(deleted == 1 && !muse_resource_owned(MUSE_RESOURCE_TTS));
        begin_text("new");
        CHECK(submits == 2 && created == 2 && job_id() != old_job);
        CHECK(muse_link_tts_pending() && !worker_cancelled);
    } else if (!strcmp(test_case, "portal")) {
        CHECK(muse_resource_acquire(MUSE_RESOURCE_PORTAL));
        begin_text("abcdef");
        CHECK(!muse_link_tts_pending() && submits == 0 && create_attempts == 0);
        CHECK(muse_resource_owned(MUSE_RESOURCE_PORTAL));
        muse_link_tts_cancel();
        CHECK(muse_resource_owned(MUSE_RESOURCE_PORTAL));
        muse_resource_release(MUSE_RESOURCE_PORTAL);
        begin_text("abc");
        CHECK(submits == 1);
    } else if (!strcmp(test_case, "network-timeout")) {
        begin_text("abcdef");
        int64_t start = clock_us;
        clock_us = start + MUSE_QWEN_TTS_JOB_TIMEOUT_US - 1;
        muse_link_tts_update();
        CHECK(muse_link_tts_pending() && cancels == 0);
        ++clock_us;
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && cancels == 1 && deleted == 0);
        event(job_id(), MUSE_QWEN_TTS_EVENT_CANCELLED);
        muse_link_tts_update();
        CHECK(cancels == 1 && submits == 1); /* no retry or repeated fallback */
    } else if (!strcmp(test_case, "fresh-deadline")) {
        begin_text("abcdef");
        clock_us += MUSE_QWEN_TTS_JOB_TIMEOUT_US - 1000000;
        muse_link_tts_update();
        CHECK(muse_link_tts_pending() && cancels == 0);
        complete_four(4); /* update starts the second segment immediately */
        CHECK(submits == 2);
        int64_t second_start = clock_us;
        clock_us = second_start + MUSE_QWEN_TTS_JOB_TIMEOUT_US - 1;
        muse_link_tts_update();
        CHECK(muse_link_tts_pending() && cancels == 0);
        ++clock_us;
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && cancels == 1 && submits == 2);
    } else if (!strcmp(test_case, "network-done-before-event")) {
        begin_text("abc");
        pcm_four();
        network_done = true;
        clock_us += MUSE_QWEN_TTS_JOB_TIMEOUT_US + 1;
        muse_link_tts_update();
        CHECK(muse_link_tts_pending() && cancels == 0 && submits == 1);
        success(); read_four();
        worker_busy = false;
        muse_link_tts_played(muse_link_tts_generation(), 4);
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && cancels == 0);
    } else if (!strcmp(test_case, "backpressure-timeout") || !strcmp(test_case, "backpressure-cancel")) {
        begin_text("abc");
        uint8_t pcm[PCM_CAP + 2]; memset(pcm, 0x12, sizeof(pcm));
        int64_t start = clock_us, deadline = start + 100000;
        cancel_on_wait = !strcmp(test_case, "backpressure-cancel");
        CHECK(!deliver(pcm, sizeof(pcm), false, deadline));
        CHECK(max_buffered == PCM_CAP && created == 1 && deleted == 0 && live_streams == 1);
        CHECK(clock_us > start && clock_us <= deadline + 20000);
        if (!strcmp(test_case, "backpressure-cancel")) {
            CHECK(cancels == 1 && !muse_link_tts_pending() && clock_us < deadline);
        } else {
            CHECK(clock_us >= deadline);
            event(job_id(), MUSE_QWEN_TTS_EVENT_TASK_FAILED);
            muse_link_tts_update();
            CHECK(cancels == 1 && !muse_link_tts_pending());
        }
    } else if (!strcmp(test_case, "confirm-timeout") || !strcmp(test_case, "continue")) {
        config.triggered = true;
        begin_text("abcdef");
        CHECK(submits == 1 && !muse_link_tts_awaiting_continue());
        complete_four(4);
        CHECK(submits == 1 && muse_link_tts_awaiting_continue() && muse_link_tts_pending());
        CHECK(deleted == 1 && live_streams == 0 && muse_resource_owned(MUSE_RESOURCE_TTS));
        clock_us += 9999999;
        muse_link_tts_update();
        CHECK(submits == 1 && muse_link_tts_awaiting_continue());
        if (!strcmp(test_case, "confirm-timeout")) {
            ++clock_us;
            muse_link_tts_update();
            CHECK(!muse_link_tts_pending() && !muse_link_tts_awaiting_continue() && submits == 1);
        } else {
            muse_link_tts_continue();
            CHECK(!muse_link_tts_awaiting_continue());
            muse_link_tts_update();
            CHECK(submits == 2 && !strcmp(jobs[1].text, "def"));
            complete_four(8);
            CHECK(!muse_link_tts_pending() && !muse_link_tts_awaiting_continue());
        }
    } else if (!strncmp(test_case, "settings-", 9)) {
        begin_text("abcdef");
        const char *setting = test_case + 9;
        if (!strcmp(setting, "tts")) config.tts_enabled = false;
        else if (!strcmp(setting, "speaker")) speaker_on = false;
        else if (!strcmp(setting, "trigger")) config.triggered = true;
        else if (!strcmp(setting, "segment")) ++config.segment_chars;
        else if (!strcmp(setting, "endpoint")) strcat(config.endpoint, "x");
        else if (!strcmp(setting, "model")) strcat(config.model, "x");
        else if (!strcmp(setting, "voice")) strcat(config.voice, "x");
        else if (!strcmp(setting, "key")) strcat(config.api_key, "x");
        else CHECK(false);
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && cancels == 1 && deleted == 0 && live_streams == 1);
        CHECK(!deliver(NULL, 0, true, clock_us + 1000000));
    } else if (!strcmp(test_case, "continuous")) {
        char text[151]; memset(text, 'x', 150); text[150] = 0;
        int64_t start = clock_us;
        begin_text(text);
        for (unsigned segment = 0; segment < 50; ++segment) {
            CHECK(submits == segment + 1 && jobs[segment].len == 3);
            int64_t segment_start = clock_us;
            clock_us += 4000000; /* each independent network job is below 60 s */
            muse_link_tts_update(); /* check the active watchdog before terminal disarms it */
            CHECK(muse_link_tts_pending() && cancels == 0);
            complete_four((segment + 1) * 4);
            CHECK(clock_us - segment_start < MUSE_QWEN_TTS_JOB_TIMEOUT_US);
            CHECK(cancels == 0 && deleted == segment + 1);
        }
        CHECK(clock_us - start > 180000000 && submits == 50 && !muse_link_tts_pending());
        CHECK(created == 50 && deleted == 50 && max_buffered <= PCM_CAP);
    } else if (!strcmp(test_case, "drain-stall") || !strcmp(test_case, "drain-progress")) {
        begin_text("abc");
        pcm_four(); success(); read_four(); worker_busy = false;
        clock_us += 9999999;
        muse_link_tts_update();
        CHECK(muse_link_tts_pending() && cancels == 0);
        if (!strcmp(test_case, "drain-progress")) {
            muse_link_tts_played(muse_link_tts_generation(), 1);
            clock_us += 9999999;
            muse_link_tts_update();
            CHECK(muse_link_tts_pending() && cancels == 0);
            muse_link_tts_played(muse_link_tts_generation(), 4);
            muse_link_tts_update();
            CHECK(!muse_link_tts_pending() && deleted == 1 && cancels == 0);
        } else {
            ++clock_us;
            muse_link_tts_update();
            CHECK(!muse_link_tts_pending() && cancels == 1 && deleted == 1);
        }
    } else if (!strcmp(test_case, "budget-free") || !strcmp(test_case, "budget-largest")) {
        if (!strcmp(test_case, "budget-free")) internal_free = PCM_CAP + RESERVE - 1;
        else internal_largest = PCM_CAP;
        size_t before = internal_free;
        begin_text("abc");
        CHECK(!muse_link_tts_pending() && create_attempts == 0 && submits == 0);
        CHECK(internal_free == before && !muse_resource_owned(MUSE_RESOURCE_TTS));
        internal_free = PCM_CAP + RESERVE;
        internal_largest = PCM_CAP + 1;
        begin_text("abc");
        CHECK(submits == 1 && created == 1);
    } else if (!strcmp(test_case, "allocation-failure") || !strcmp(test_case, "submit-failure")) {
        size_t before = internal_free;
        fail_create = !strcmp(test_case, "allocation-failure");
        reject_submit = !strcmp(test_case, "submit-failure");
        begin_text("abc");
        CHECK(!muse_link_tts_pending() && !worker_busy && live_streams == 0 && create_attempts == 1);
        CHECK(internal_free == before && !muse_resource_owned(MUSE_RESOURCE_TTS));
        CHECK(created == deleted && created == (reject_submit ? 1u : 0u));
        unsigned previous_submits = submits;
        fail_create = reject_submit = false;
        begin_text("abc");
        CHECK(submits == previous_submits + 1 && live_streams == 1);
    } else if (!strcmp(test_case, "invalid-text") || !strcmp(test_case, "text-limit")) {
        if (!strcmp(test_case, "invalid-text")) {
            begin_text("\xc0\xaf");
            CHECK(created == 1 && deleted == 1 && submits == 0);
        } else {
            char text[1024]; memset(text, 'x', sizeof(text) - 1); text[sizeof(text) - 1] = 0;
            muse_link_tts_begin();
            CHECK(muse_link_tts_append(text));
            CHECK(!muse_link_tts_append("x"));
            muse_link_tts_update();
            CHECK(create_attempts == 0 && submits == 0);
        }
        CHECK(!muse_link_tts_pending() && !muse_resource_owned(MUSE_RESOURCE_TTS));
    } else if (!strcmp(test_case, "link-caption-fallback")) {
        link_reply();
        char caption[80];
        CHECK(muse_hatch_turn_caption(0, caption, sizeof(caption)) && strstr(caption, "A reply"));
        CHECK(muse_hatch_turn_playback_generation() == muse_link_tts_generation());
        CHECK(!muse_hatch_turn_awaiting_continue());
        muse_hatch_turn_continue();
        int16_t pcm[4];
        CHECK(muse_hatch_turn_read(pcm, 4, 0) == 0);
        muse_hatch_turn_played_generation(muse_hatch_turn_playback_generation() + 1, 16000);
        muse_hatch_turn_played(0);
        clock_us += MUSE_QWEN_TTS_JOB_TIMEOUT_US;
        muse_link_tts_update();
        CHECK(!muse_link_tts_pending() && cancels == 1 && deleted == 0);
        worker_busy = false;
        muse_link_tts_update();
        bool done = false;
        for (unsigned i = 0; i < 8; ++i) {
            muse_hatch_ev_t ev = muse_hatch_turn_event(caption, sizeof(caption));
            CHECK(ev != MUSE_HATCH_EV_ERROR);
            if (ev == MUSE_HATCH_EV_DONE) { done = true; break; }
        }
        CHECK(!done);
        CHECK(muse_hatch_turn_caption(0, caption, sizeof(caption)) && strstr(caption, "A reply"));
        clock_us += 10000000;
        for (unsigned i = 0; i < 8; ++i) {
            if (muse_hatch_turn_event(caption, sizeof(caption)) == MUSE_HATCH_EV_DONE) done = true;
        }
        CHECK(done);
        muse_hatch_turn_cancel();
    } else CHECK(false);
    finish();
    return 0;
}
'''

RESOURCE_HARNESS = r'''
#include <stdio.h>
#include "muse_mem.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); return 3; } } while (0)
/* Resource admission must not depend on heap size or call the allocator. */
size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 0; }
size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return 0; }
int main(void)
{
#if CONFIG_SPIRAM
    CHECK(!MUSE_LOW_MEM && MUSE_BIG_CAPS == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT));
    CHECK(muse_resource_acquire(MUSE_RESOURCE_PORTAL));
    CHECK(muse_resource_acquire(MUSE_RESOURCE_TTS));
    CHECK(muse_resource_acquire(MUSE_RESOURCE_TTS));
    CHECK(!muse_resource_owned(MUSE_RESOURCE_PORTAL) && !muse_resource_owned(MUSE_RESOURCE_TTS));
    muse_resource_release(MUSE_RESOURCE_PORTAL);
    muse_resource_release(MUSE_RESOURCE_TTS);
#else
    CHECK(MUSE_LOW_MEM && MUSE_BIG_CAPS == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    CHECK(!muse_resource_owned(MUSE_RESOURCE_PORTAL) && !muse_resource_owned(MUSE_RESOURCE_TTS));
    CHECK(muse_resource_acquire(MUSE_RESOURCE_PORTAL));
    CHECK(muse_resource_owned(MUSE_RESOURCE_PORTAL));
    CHECK(!muse_resource_acquire(MUSE_RESOURCE_TTS));
    CHECK(!muse_resource_acquire(MUSE_RESOURCE_PORTAL)); /* not recursive */
    muse_resource_release(MUSE_RESOURCE_TTS); /* wrong owner cannot unlock */
    CHECK(muse_resource_owned(MUSE_RESOURCE_PORTAL));
    CHECK(!muse_resource_acquire(MUSE_RESOURCE_TTS));
    muse_resource_release(MUSE_RESOURCE_PORTAL);
    CHECK(muse_resource_acquire(MUSE_RESOURCE_TTS));
    muse_resource_release(MUSE_RESOURCE_PORTAL);
    CHECK(muse_resource_owned(MUSE_RESOURCE_TTS));
    CHECK(!muse_resource_acquire(MUSE_RESOURCE_PORTAL));
    muse_resource_release(MUSE_RESOURCE_TTS);
    muse_resource_release(MUSE_RESOURCE_TTS); /* harmless double release */
    CHECK(!muse_resource_owned(MUSE_RESOURCE_TTS));
    CHECK(muse_resource_acquire(MUSE_RESOURCE_PORTAL));
    muse_resource_release(MUSE_RESOURCE_PORTAL);
#endif
    return 0;
}
'''


def compile_c(output, sources, include_dir, flags=()):
    command = [
        *shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-O1",
        "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined",
        "-fno-omit-frame-pointer", "-include", str(include_dir / "sdkconfig.h"),
        "-include", str(ROOT / "tests/host_compat.h"),
        "-I", str(include_dir), "-I", str(ROOT / "tests"), "-I", str(MUSE),
        *flags, *(str(source) for source in sources), "-o", str(output),
    ]
    result = subprocess.run(command, capture_output=True, text=True, timeout=60)
    if result.returncode:
        raise AssertionError("C11 compilation failed:\n" + result.stdout + result.stderr)


class MuseLinkTtsHostTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="muse-link-tts-")
        cls.addClassCleanup(cls.tmp.cleanup)
        cls.directory = Path(cls.tmp.name)
        for name, contents in HEADERS.items():
            path = cls.directory / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents)
        harness = cls.directory / "link_tts_harness.c"
        harness.write_text(HARNESS)
        cls.binary = cls.directory / "link_tts"
        compile_c(cls.binary, [harness, MUSE / "muse_link_tts.c", MUSE / "muse_mem.c",
                              MUSE / "muse_segment.c", MUSE / "muse_chat_link.c",
                              MUSE / "muse_chat_text.c", MUSE / "muse_text.c",
                              ROOT / "tests/link_fakes/cJSON.c",
                              ROOT / "tests/link_fakes/chat_node_id.c"], cls.directory)

    def test_complete_reply_precedes_link_pause_and_direct_speech_start(self):
        self.run_case("phase-handoff")
        self.run_case("phase-cancel")

    def run_case(self, case):
        result = subprocess.run(
            [str(self.binary), case], capture_output=True, text=True, timeout=10,
            env={**os.environ,
                 "ASAN_OPTIONS": f"detect_leaks={int(sys.platform != 'darwin')}:halt_on_error=1",
                 "UBSAN_OPTIONS": "halt_on_error=1"},
        )
        self.assertEqual(result.returncode, 0, f"scenario={case}\n{result.stdout}{result.stderr}")
        self.assertNotIn("PRIVATE_PROVIDER_DETAIL", result.stdout + result.stderr)
        self.assertNotIn("not-a-real-credential", result.stdout + result.stderr)
        return result.stdout

    def test_speech_disabled_or_muted_does_not_allocate(self):
        for case in ("disabled", "muted"):
            with self.subTest(case=case):
                self.run_case(case)

    def test_first_segment_autoplays_even_in_triggered_mode(self):
        self.run_case("autoplay")

    def test_real_segmenter_preserves_utf8_sentences_and_clamps_to_64_characters(self):
        for case in ("utf8", "clamp"):
            with self.subTest(case=case):
                self.run_case(case)

    def test_pcm_s16le_odd_chunk_boundaries_carry_one_byte(self):
        self.run_case("odd-chunks")

    def test_bounded_stream_wraparound_preserves_pcm_without_growing(self):
        self.run_case("ring-wrap")

    def test_pcm_flush_rejects_empty_or_incomplete_samples(self):
        for case in ("empty-flush", "odd-flush"):
            with self.subTest(case=case):
                self.run_case(case)

    def test_reads_and_played_ack_precede_unique_next_job_and_drop_stale_events(self):
        self.run_case("played-before-next")

    def test_early_success_terminal_keeps_context_until_worker_not_busy(self):
        self.run_case("early-terminal")

    def test_early_failure_terminal_keeps_context_until_worker_not_busy(self):
        self.run_case("early-failure")

    def test_cancel_and_begin_while_worker_active_preserves_old_callback_lifetime(self):
        self.run_case("cancel-begin-active")

    def test_portal_resource_owner_rejects_tts_without_allocation(self):
        self.assertIn("reason=configuration-busy", self.run_case("portal"))

    def test_network_budget_is_60_seconds_and_falls_back_once(self):
        log = self.run_case("network-timeout")
        self.assertEqual(log.count("reason=segment-network-timeout"), 1)

    def test_second_segment_gets_its_own_full_network_budget(self):
        self.assertEqual(self.run_case("fresh-deadline").count("reason=segment-network-timeout"), 1)

    def test_network_done_disarms_timeout_before_terminal_delivery(self):
        self.assertNotIn("fallback", self.run_case("network-done-before-event"))

    def test_bounded_stream_backpressure_exits_at_callback_deadline(self):
        self.run_case("backpressure-timeout")

    def test_cancellation_interrupts_full_stream_without_freeing_worker_context(self):
        self.run_case("backpressure-cancel")

    def test_confirmation_expires_at_ten_seconds_without_resubmitting(self):
        self.assertIn("reason=confirmation-timeout", self.run_case("confirm-timeout"))

    def test_tap_continue_submits_next_segment_but_final_segment_never_waits(self):
        self.run_case("continue")

    def test_settings_changes_cancel_active_speech(self):
        for setting in ("tts", "speaker", "trigger", "segment", "endpoint", "model", "voice", "key"):
            with self.subTest(setting=setting):
                self.assertIn("reason=settings-changed", self.run_case(f"settings-{setting}"))

    def test_fifty_successful_segments_keep_fresh_jobs_beyond_180_seconds(self):
        log = self.run_case("continuous")
        self.assertEqual(log.count("submit gen="), 50)
        self.assertEqual(log.count("drained gen="), 50)
        self.assertNotIn("fallback", log)

    def test_drain_stall_falls_back_at_ten_seconds(self):
        self.assertIn("reason=playback-stalled", self.run_case("drain-stall"))

    def test_played_progress_resets_drain_stall_watchdog(self):
        self.assertNotIn("fallback", self.run_case("drain-progress"))

    def test_internal_heap_budget_and_largest_block_rollback(self):
        for case in ("budget-free", "budget-largest"):
            with self.subTest(case=case):
                self.assertIn("reason=pcm-memory-budget", self.run_case(case))

    def test_stream_allocation_failure_releases_resource_and_allows_retry(self):
        self.assertIn("reason=pcm-allocation", self.run_case("allocation-failure"))

    def test_submit_failure_frees_buffer_and_allows_retry(self):
        self.assertIn("reason=tts-unavailable", self.run_case("submit-failure"))

    def test_invalid_utf8_and_text_limit_release_resources(self):
        for case in ("invalid-text", "text-limit"):
            with self.subTest(case=case):
                self.run_case(case)

    def test_real_c3_link_apis_compile_and_timeout_preserves_caption_fallback(self):
        self.run_case("link-caption-fallback")

    def test_c3_link_still_compiles_with_qwen_disabled(self):
        compile_c(self.directory / "link_without_qwen.o", [MUSE / "muse_chat_link.c"],
                  self.directory, ("-DCONFIG_MUSE_QWEN_TTS=0", "-c"))


class MuseMemoryResourceHostTests(unittest.TestCase):
    def test_actual_resource_gate_without_psram_and_noop_with_psram(self):
        with tempfile.TemporaryDirectory(prefix="muse-mem-") as name:
            directory = Path(name)
            for header in ("sdkconfig.h", "esp_heap_caps.h"):
                (directory / header).write_text(HEADERS[header])
            harness = directory / "resource_harness.c"
            harness.write_text(RESOURCE_HARNESS)
            for psram in (0, 1):
                with self.subTest(psram=psram):
                    binary = directory / f"resource_{psram}"
                    compile_c(binary, [harness, MUSE / "muse_mem.c"], directory,
                              (f"-DCONFIG_SPIRAM={psram}",))
                    result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10,
                                            env={**os.environ, "UBSAN_OPTIONS": "halt_on_error=1"})
                    self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
