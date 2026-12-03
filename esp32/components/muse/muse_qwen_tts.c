#include "muse_qwen_tts.h"
#include "muse_device_config.h"
#include "muse_ws_transport.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <pthread.h>
#include <fcntl.h>

#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_tls.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "mbedtls/base64.h"
#include "psa/crypto.h"

#if CONFIG_MUSE_BOARD_AI_PASSPORT
#define RESPONSE_MAX 2048u
#define WS_FRAME_MAX 2048u
#define TEXT_MAX 768u
/* C3 negotiates PCM, so there is no minimp3 scratch on this stack. Preserve
 * the network worker's conservative 16 KiB TLS stack (measure on hardware). */
#define QWEN_TASK_STACK 16384
#define QWEN_TASK_CAPS (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT)
#define QWEN_PSRAM_CAPS QWEN_TASK_CAPS
#define QWEN_QUEUE_CAPS QWEN_TASK_CAPS
#define UPGRADE_MAX 2048u
/* Fixed app buffers/queues + stack, then 48 KiB for TLS (16 KiB inbound is NOT
 * reduced), certificates, allocator metadata and other transient allocations.
 * This is admission headroom, not permission to allocate an unbounded buffer.
 * TLS uses the board's INTERNAL mbedTLS allocator; no PSRAM fallback is used. */
#define QWEN_INTERNAL_RESERVE (48u * 1024u)
#define QWEN_INTERNAL_LARGEST (24u * 1024u)
#else
#define RESPONSE_MAX (16u * 1024u)
#define WS_FRAME_MAX (16u * 1024u)
#define TEXT_MAX 2000u
#define QWEN_TASK_STACK 16384
#define QWEN_TASK_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define QWEN_PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#define QWEN_QUEUE_CAPS MALLOC_CAP_SPIRAM
#define UPGRADE_MAX 8192u
#endif
#define IO_TIMEOUT_MS 20000
#define TASK_ID_LEN 33 /* 32 hex characters plus NUL, matching DashScope SDK */
#define EVENT_QUEUE_COUNT 8u
#define RESULT_QUEUE_COUNT 1u
#define JOB_QUEUE_COUNT 1u
#define RESULT_SEND_TIMEOUT_MS 100u
#define AUDIO_PUSH_TIMEOUT_MS 100u
#define CONNECT_PORT 443
/* The S3 retains its measured 16 KiB PSRAM stack and queue/buffer sizes. */
#define QWEN_STREAM_QUEUE_BYTES ((size_t)MUSE_QWEN_TTS_AUDIO_CHUNK_BYTES * MUSE_QWEN_TTS_AUDIO_CHUNKS)
/* This is deliberately larger than the sum of the bounded buffers. It leaves
 * room for allocator metadata and the TLS/JSON transient allocations without
 * ever falling back to internal RAM. */
#define QWEN_STREAM_PSRAM_BUDGET (QWEN_STREAM_QUEUE_BYTES + (2u * WS_FRAME_MAX) + (64u * 1024u))
#define QWEN_STREAM_LARGEST_BLOCK (32u * 1024u)

#define STATE_CONNECT 1
#define STATE_WAIT_STARTED 2
#define STATE_STREAMING 3
#define STATE_FINISH_SENT 4
#define STATE_FINISHED 5

typedef enum {
    JOB_LEGACY = 0,
    JOB_STREAM = 1,
} job_mode_t;

typedef struct {
    uint32_t generation;
    job_mode_t mode;
    int64_t submitted_us;
    size_t text_bytes;
    muse_qwen_tts_audio_sink_fn sink;
    void *sink_context;
    char text[TEXT_MAX + 1];
    muse_device_config_t config;
} job_t;

typedef struct {
    uint8_t *data;
    size_t bytes;
} audio_chunk_t;

typedef struct {
    uint32_t generation;
    muse_qwen_tts_event_type_t type;
    esp_err_t error;
    char detail[96];
} event_item_t;

typedef struct synthesis synthesis_t;
struct synthesis {
    uint32_t generation;
    job_mode_t mode;
    muse_device_config_t config;
    esp_tls_t *tls;
    int fd;
    _Atomic bool cancel;
    int64_t deadline;
    int64_t submitted_us;
    size_t text_bytes;
    size_t chunks_pushed;
    size_t backpressure_waits;
    muse_qwen_tts_audio_sink_fn sink;
    void *sink_context;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    muse_ws_rx_t rx;
#endif
    int state;
    bool started;
    bool finish_sent;
    bool finished;
    bool failed;
    bool no_mem;
    size_t audio_total;
    bool first_audio_logged;
    uint8_t *legacy_audio;
    size_t legacy_len;
    char error_detail[96];
    char model[96];
    char voice[96];
    char task_id[TASK_ID_LEN];
    uint8_t *frame;
    char *response;
    size_t response_len;
    uint8_t response_opcode;
};

typedef struct {
    char host[256];
    int port;
    char path[512];
} endpoint_t;

static bool header_value_is(const char *headers, size_t bytes, const char *name,
                            const char *expected)
{
    size_t name_len = strlen(name);
    size_t expected_len = strlen(expected);
    for (size_t line = 0; line < bytes;) {
        size_t end = line;
        while (end + 1 < bytes && (headers[end] != '\r' || headers[end + 1] != '\n')) ++end;
        size_t colon = line;
        while (colon < end && headers[colon] != ':') ++colon;
        if (colon < end && colon - line == name_len &&
            strncasecmp(headers + line, name, name_len) == 0) {
            size_t value = colon + 1;
            while (value < end && (headers[value] == ' ' || headers[value] == '\t')) ++value;
            while (end > value && (headers[end - 1] == ' ' || headers[end - 1] == '\t')) --end;
            return end - value == expected_len && !memcmp(headers + value, expected, expected_len);
        }
        if (end + 1 >= bytes) break;
        line = end + 2;
    }
    return false;
}

static QueueHandle_t s_jobs;
static QueueHandle_t s_results;
static QueueHandle_t s_audio;
static QueueHandle_t s_events;
static bool s_worker_started;
static bool s_busy;
static uint32_t s_queued_generation;
static uint32_t s_running_generation;
static synthesis_t *s_active;
static uint32_t s_pending_cancel;
static uint32_t s_last_cancelled_generation;
static uint32_t s_audio_generation;
static bool s_audio_mode;
static bool s_audio_done;
static bool s_producer_done;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
/* Pool ownership is serialized by s_lock, including a consumer's partial chunk.
 * Slots are recycled, never malloc'd per MP3 slice. Sink jobs need no pool. */
static uint8_t *s_audio_pool;
static bool s_pool_used[MUSE_QWEN_TTS_AUDIO_CHUNKS];
static bool s_worker_retiring;
static TaskHandle_t s_retired_worker;
#endif
static bool s_audio_cancelled;
static bool s_terminal_pending;
static event_item_t s_terminal;
static bool s_terminal_once;
static audio_chunk_t s_read_chunk;
static size_t s_read_offset;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static const char *TAG = "muse_tts";

static void worker(void *unused);

static void clear_memory(void *data, size_t bytes)
{
    volatile uint8_t *p = (volatile uint8_t *)data;
    while (data && bytes--) {
        *p++ = 0;
    }
}

static void copy_text(char *dst, size_t cap, const char *src)
{
    if (!dst || !cap) return;
    if (!src) {
        dst[0] = '\0';
        return;
    }
    size_t n = strlen(src);
    if (n >= cap) n = cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
}

static void log_heap_summary(const char *stage, uint32_t generation)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    const unsigned caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#else
    const unsigned caps = MALLOC_CAP_SPIRAM;
#endif
    ESP_LOGI(TAG, "heap stage=%s gen=%u caps=0x%x free=%u largest=%u",
             stage ? stage : "unknown", (unsigned)generation, caps,
             (unsigned)heap_caps_get_free_size(caps),
             (unsigned)heap_caps_get_largest_free_block(caps));
}

static bool stream_psram_budget_ok(uint32_t generation, const char *stage)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    unsigned caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    size_t budget = QWEN_INTERNAL_RESERVE + 2u * WS_FRAME_MAX + QWEN_STREAM_QUEUE_BYTES +
                    sizeof(synthesis_t) + 8192u;
    if (!s_worker_started) budget += QWEN_TASK_STACK + sizeof(job_t) + 2048u;
    size_t largest_need = QWEN_INTERNAL_LARGEST;
#else
    unsigned caps = MALLOC_CAP_SPIRAM;
    size_t budget = QWEN_STREAM_PSRAM_BUDGET;
    size_t largest_need = QWEN_STREAM_LARGEST_BLOCK;
#endif
    size_t free_bytes = heap_caps_get_free_size(caps);
    size_t largest = heap_caps_get_largest_free_block(caps);
    bool ok = free_bytes >= budget && largest >= largest_need;
    if (!ok) {
        ESP_LOGW(TAG, "heap gate stage=%s gen=%u caps=0x%x free=%u largest=%u need=%u largest_need=%u",
                 stage ? stage : "unknown", (unsigned)generation, caps,
                 (unsigned)free_bytes, (unsigned)largest, (unsigned)budget, (unsigned)largest_need);
    }
    return ok;
}

static void set_detail(synthesis_t *s, const char *text)
{
    if (s && text) copy_text(s->error_detail, sizeof(s->error_detail), text);
}

static bool cancelled(const synthesis_t *s)
{
    return s && atomic_load_explicit(&s->cancel, memory_order_acquire);
}

static bool time_left(const synthesis_t *s)
{
    return s && !cancelled(s) && esp_timer_get_time() < s->deadline;
}

static int64_t io_deadline(const synthesis_t *s)
{
    int64_t end = esp_timer_get_time() + (int64_t)IO_TIMEOUT_MS * 1000;
    return s->deadline < end ? s->deadline : end;
}

static void log_job(const synthesis_t *s, const char *stage)
{
    int64_t now = esp_timer_get_time();
    ESP_LOGI(TAG, "job stage=%s gen=%u elapsed_ms=%lld remaining_ms=%lld budget_ms=%lld text_bytes=%u audio=%u chunks=%u waits=%u cancelled=%d state=%d",
             stage, (unsigned)s->generation, (long long)((now - s->submitted_us) / 1000),
             (long long)((s->deadline - now) / 1000),
             (long long)(MUSE_QWEN_TTS_JOB_TIMEOUT_US / 1000), (unsigned)s->text_bytes,
             (unsigned)s->audio_total, (unsigned)s->chunks_pushed,
             (unsigned)s->backpressure_waits, cancelled(s), s->state);
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
static bool rx_cancel(void *context) { return cancelled(context); }
#endif

static void task_id(synthesis_t *s)
{
    uint8_t random[16];
    esp_fill_random(random, sizeof(random));
    for (size_t i = 0; i < sizeof(random); ++i) {
        snprintf(s->task_id + i * 2, 3, "%02x", random[i]);
    }
    s->task_id[sizeof(random) * 2] = '\0';
    clear_memory(random, sizeof(random));
}

static bool endpoint_parse(const char *url, endpoint_t *out)
{
    if (!url || !out || strncmp(url, "wss://", 6)) return false;
    const char *authority = url + 6;
    const char *authority_end = authority + strcspn(authority, "/?");
    size_t authority_len = (size_t)(authority_end - authority);
    if (!authority_len || authority_len >= sizeof(out->host)) return false;
    for (const unsigned char *p = (const unsigned char *)url; *p; ++p) {
        if (*p <= ' ' || *p == 127 || *p == '@' || *p == '#' || *p == '\\') return false;
    }

    size_t host_len = authority_len;
    int port = CONNECT_PORT;
    if (authority[0] == '[') {
        const char *close = memchr(authority, ']', authority_len);
        if (!close || close == authority + 1) return false;
        host_len = (size_t)(close - authority - 1);
        if (host_len >= sizeof(out->host)) return false;
        if ((size_t)(close - authority + 1) < authority_len) {
            if (close[1] != ':') return false;
            char *end = NULL;
            long value = strtol(close + 2, &end, 10);
            if (end != authority + authority_len || value < 1 || value > 65535) return false;
            port = (int)value;
        }
        /* Bracketed IPv6 endpoint literals are not supported by this parser. */
        return false;
    }
    const char *colon = memchr(authority, ':', authority_len);
    if (colon) {
        host_len = (size_t)(colon - authority);
        if (!host_len) return false;
        char *end = NULL;
        long value = strtol(colon + 1, &end, 10);
        if (end != authority + authority_len || value < 1 || value > 65535) return false;
        port = (int)value;
    }
    if (!host_len || host_len >= sizeof(out->host)) return false;
    memcpy(out->host, authority, host_len);
    out->host[host_len] = '\0';
    out->port = port;

    const char *path = authority_end;
    if (!*path) {
        copy_text(out->path, sizeof(out->path), "/");
    } else if (*path == '?') {
        if (snprintf(out->path, sizeof(out->path), "/%s", path) >= (int)sizeof(out->path)) return false;
    } else {
        if (strlen(path) >= sizeof(out->path)) return false;
        copy_text(out->path, sizeof(out->path), path);
    }
    return true;
}

static bool websocket_nonce(char key[25], char accept[29])
{
    uint8_t nonce[16], digest[20];
    char challenge[61];
    size_t written = 0;
    esp_fill_random(nonce, sizeof(nonce));
    bool ok = mbedtls_base64_encode((uint8_t *)key, 25, &written, nonce, sizeof(nonce)) == 0 &&
              written == 24;
    clear_memory(nonce, sizeof(nonce));
    if (!ok) return false;
    key[24] = 0;
    snprintf(challenge, sizeof(challenge), "%s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", key);
    ok = psa_hash_compute(PSA_ALG_SHA_1, (const uint8_t *)challenge, 60, digest,
                          sizeof(digest), &written) == PSA_SUCCESS && written == sizeof(digest) &&
         mbedtls_base64_encode((uint8_t *)accept, 29, &written, digest, sizeof(digest)) == 0 &&
         written == 28;
    accept[28] = 0;
    clear_memory(digest, sizeof(digest));
    clear_memory(challenge, sizeof(challenge));
    return ok;
}

static void release_upgrade_buffer(void *buffer)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    (void)buffer; /* borrowed frame/response buffers */
#else
    heap_caps_free(buffer);
#endif
}

static bool ws_upgrade(synthesis_t *s, const endpoint_t *endpoint, int64_t deadline)
{
    size_t cap = strlen(endpoint->path) + strlen(endpoint->host) +
                 strlen(s->config.api_key) + 768;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    char *request = cap <= WS_FRAME_MAX ? (char *)s->frame : NULL;
#else
    char *request = heap_caps_malloc(cap, QWEN_PSRAM_CAPS);
#endif
    if (!request) {
        s->no_mem = true;
        set_detail(s, "TTS UPGRADE REQUEST ALLOCATION FAILED");
        return false;
    }
    char host_header[320];
    if (endpoint->port == CONNECT_PORT) {
        snprintf(host_header, sizeof(host_header), "%s", endpoint->host);
    } else if (snprintf(host_header, sizeof(host_header), "%s:%d", endpoint->host,
                        endpoint->port) >= (int)sizeof(host_header)) {
        set_detail(s, "TTS HOST HEADER TOO LONG");
        release_upgrade_buffer(request);
        return false;
    }
    char nonce_key[25], expected_accept[29];
    if (!websocket_nonce(nonce_key, expected_accept)) {
        set_detail(s, "TTS WEBSOCKET NONCE FAILED");
        release_upgrade_buffer(request);
        return false;
    }
    int n = snprintf(request, cap,
                     "GET %s HTTP/1.1\r\n"
                     "Host: %s\r\n"
                     "Authorization: Bearer %s\r\n"
                     "Upgrade: websocket\r\n"
                     "Connection: Upgrade\r\n"
                     "Sec-WebSocket-Version: 13\r\n"
                     "Sec-WebSocket-Key: %s\r\n"
                     "\r\n",
                     endpoint->path, host_header, s->config.api_key, nonce_key);
    if (n < 0 || (size_t)n >= cap || !time_left(s) ||
        !muse_ws_write_all(s->tls, request, (size_t)n, deadline)) {
        clear_memory(request, cap);
        release_upgrade_buffer(request);
        set_detail(s, "TTS WEBSOCKET UPGRADE SEND FAILED");
        return false;
    }
    clear_memory(request, cap);
    release_upgrade_buffer(request);

#if CONFIG_MUSE_BOARD_AI_PASSPORT
    char *headers = s->response;
#else
    char *headers = heap_caps_malloc(UPGRADE_MAX, QWEN_PSRAM_CAPS);
#endif
    if (!headers) {
        s->no_mem = true;
        set_detail(s, "TTS UPGRADE RESPONSE ALLOCATION FAILED");
        return false;
    }
    size_t have = 0;
    bool complete = false;
    /* Read a byte at a time so a server frame coalesced with the HTTP response
     * remains in the TLS receive buffer for the frame parser. */
    while (have + 1 < UPGRADE_MAX && time_left(s) && esp_timer_get_time() < deadline) {
        ssize_t got = esp_tls_conn_read(s->tls, headers + have, 1);
        if (got == 1) {
            ++have;
            if (have >= 4 && !memcmp(headers + have - 4, "\r\n\r\n", 4)) {
                complete = true;
                break;
            }
        } else if (got == ESP_TLS_ERR_SSL_WANT_READ || got == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            break;
        }
    }
    headers[have] = 0;
    int status = 0;
    if (complete && have >= 13 && !memcmp(headers, "HTTP/1.1 ", 9) && headers[12] == ' ') {
        status = atoi(headers + 9);
    }
    bool accepted = status == 101 &&
                    header_value_is(headers, have, "Sec-WebSocket-Accept", expected_accept);
    clear_memory(headers, UPGRADE_MAX);
    release_upgrade_buffer(headers);
    if (status != 101) {
        if (status == 401 || status == 403) {
            set_detail(s, "TTS WEBSOCKET AUTHENTICATION FAILED");
        } else {
            snprintf(s->error_detail, sizeof(s->error_detail), "TTS WEBSOCKET HTTP %d", status);
        }
        return false;
    }
    if (!accepted) {
        set_detail(s, "TTS WEBSOCKET ACCEPT INVALID");
        return false;
    }
    return true;
}

static bool connect_socket(synthesis_t *s)
{
    endpoint_t endpoint;
    if (!endpoint_parse(s->config.endpoint, &endpoint)) {
        set_detail(s, "TTS ENDPOINT MUST BE WSS");
        return false;
    }
    ESP_LOGI(TAG, "TTS route=direct gen=%u", (unsigned)s->generation);
    log_heap_summary("connect-before", s->generation);
    s->tls = esp_tls_init();
    if (!s->tls) {
        set_detail(s, "TTS TLS INIT FAILED");
        return false;
    }
    int64_t deadline = io_deadline(s);
    if (!time_left(s)) return false;
    esp_tls_cfg_t cfg = { 0 };
    cfg.crt_bundle_attach = esp_crt_bundle_attach;
    /* common_name=NULL means verify endpoint.host (SNI and certificate). Never
     * set skip_common_name or insecure flags. Cross-signed roots are a bundle
     * configuration concern; no weaker verifier is substituted here. */
    cfg.timeout_ms = (int)((deadline - esp_timer_get_time() + 999) / 1000);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    cfg.non_block = true;
    int connected = 0;
    while (time_left(s) && esp_timer_get_time() < deadline) {
        cfg.timeout_ms = (int)((deadline - esp_timer_get_time() + 999) / 1000);
        connected = esp_tls_conn_new_async(endpoint.host, (int)strlen(endpoint.host),
                                            endpoint.port, &cfg, s->tls);
        if (connected != 0 || !time_left(s) || esp_timer_get_time() >= deadline) break;
        vTaskDelay(1);
    }
#else
    int connected = esp_tls_conn_new_sync(endpoint.host, (int)strlen(endpoint.host),
                                          endpoint.port, &cfg, s->tls);
#endif
    if (connected != 1 || !time_left(s) || esp_timer_get_time() >= deadline) {
        set_detail(s, "TTS DIRECT TLS CONNECT FAILED");
        return false;
    }
    int fd = -1;
    if (esp_tls_get_conn_sockfd(s->tls, &fd) != ESP_OK || fd < 0) {
        set_detail(s, "TTS SOCKET UNAVAILABLE");
        return false;
    }
    pthread_mutex_lock(&s_lock);
    s->fd = fd;
    bool stopped = cancelled(s);
    pthread_mutex_unlock(&s_lock);
    if (stopped) return false;
    int flags = lwip_fcntl(fd, F_GETFL, 0);
    if (flags < 0 || lwip_fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        set_detail(s, "TTS SOCKET NONBLOCK SET FAILED");
        return false;
    }
    bool upgraded = ws_upgrade(s, &endpoint, deadline);
    if (upgraded) log_heap_summary("connect-ready", s->generation);
    return upgraded;
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
/* Bounded JSON serialization: no temporary cJSON tree or growable print buffer
 * on INTERNAL RAM. UTF-8 bytes pass through; JSON metacharacters are escaped. */
static bool json_string(char *out, size_t capacity, size_t *used, const char *text)
{
    if (*used + 1 >= capacity) return false;
    out[(*used)++] = '"';
    for (const unsigned char *p = (const unsigned char *)text; *p; ++p) {
        char escaped[7];
        size_t n = 1;
        escaped[0] = (char)*p;
        if (*p == '"' || *p == '\\') { escaped[0] = '\\'; escaped[1] = (char)*p; n = 2; }
        else if (*p < 32) { snprintf(escaped, sizeof(escaped), "\\u%04x", *p); n = 6; }
        if (*used + n + 1 >= capacity) return false;
        memcpy(out + *used, escaped, n);
        *used += n;
    }
    if (*used + 1 >= capacity) return false;
    out[(*used)++] = '"';
    out[*used] = 0;
    return true;
}

static char *start_body(const synthesis_t *s)
{
    char model[sizeof(s->model) * 6 + 3], voice[sizeof(s->voice) * 6 + 3];
    size_t m = 0, v = 0;
    if (!json_string(model, sizeof(model), &m, s->model) ||
        !json_string(voice, sizeof(voice), &v, s->voice)) return NULL;
    int n = snprintf(s->response, RESPONSE_MAX,
        "{\"header\":{\"action\":\"run-task\",\"task_id\":\"%s\",\"streaming\":\"duplex\"},"
        "\"payload\":{\"model\":%s,\"task_group\":\"audio\",\"task\":\"tts\","
        "\"function\":\"SpeechSynthesizer\",\"input\":{},\"parameters\":{\"voice\":%s,"
        "\"volume\":50,\"text_type\":\"PlainText\",\"sample_rate\":16000,\"rate\":1.0,"
        "\"format\":\"pcm\",\"enable_ssml\":true,\"pitch\":1.0,\"seed\":0,\"type\":0}}}",
        s->task_id, model, voice);
    return n >= 0 && (size_t)n < RESPONSE_MAX ? s->response : NULL;
}

static char *continue_body(const synthesis_t *s, const char *text)
{
    char model[sizeof(s->model) * 6 + 3];
    size_t m = 0;
    if (!json_string(model, sizeof(model), &m, s->model)) return NULL;
    int n = snprintf(s->response, RESPONSE_MAX,
        "{\"header\":{\"action\":\"continue-task\",\"task_id\":\"%s\",\"streaming\":\"duplex\"},"
        "\"payload\":{\"model\":%s,\"task_group\":\"audio\",\"task\":\"tts\","
        "\"function\":\"SpeechSynthesizer\",\"input\":{\"text\":", s->task_id, model);
    if (n < 0 || (size_t)n >= RESPONSE_MAX) return NULL;
    size_t used = (size_t)n;
    if (!json_string(s->response, RESPONSE_MAX, &used, text) || used + 4 > RESPONSE_MAX) return NULL;
    memcpy(s->response + used, "}}}", 4);
    return s->response;
}

static char *finish_body(const synthesis_t *s)
{
    int n = snprintf(s->response, RESPONSE_MAX,
        "{\"header\":{\"action\":\"finish-task\",\"task_id\":\"%s\",\"streaming\":\"duplex\"},"
        "\"payload\":{\"input\":{}}}", s->task_id);
    return n >= 0 && (size_t)n < RESPONSE_MAX ? s->response : NULL;
}
#else
static cJSON *message_header(cJSON *root, const char *action, const char *id)
{
    cJSON *header = cJSON_AddObjectToObject(root, "header");
    if (!header) return NULL;
    if (!cJSON_AddStringToObject(header, "action", action) ||
        !cJSON_AddStringToObject(header, "task_id", id) ||
        !cJSON_AddStringToObject(header, "streaming", "duplex")) {
        return NULL;
    }
    return header;
}

static char *start_body(const synthesis_t *s)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *payload = root ? cJSON_AddObjectToObject(root, "payload") : NULL;
    cJSON *parameters = payload ? cJSON_AddObjectToObject(payload, "parameters") : NULL;
    char *body = NULL;
    if (root && message_header(root, "run-task", s->task_id) && payload && parameters &&
        cJSON_AddStringToObject(payload, "model", s->model) &&
        cJSON_AddStringToObject(payload, "task_group", "audio") &&
        cJSON_AddStringToObject(payload, "task", "tts") &&
        cJSON_AddStringToObject(payload, "function", "SpeechSynthesizer") &&
        cJSON_AddObjectToObject(payload, "input") &&
        cJSON_AddStringToObject(parameters, "voice", s->voice) &&
        cJSON_AddNumberToObject(parameters, "volume", 50) &&
        cJSON_AddStringToObject(parameters, "text_type", "PlainText") &&
        cJSON_AddNumberToObject(parameters, "sample_rate", 22050) &&
        cJSON_AddNumberToObject(parameters, "rate", 1.0) &&
        cJSON_AddStringToObject(parameters, "format", "mp3") &&
        cJSON_AddBoolToObject(parameters, "enable_ssml", true) &&
        cJSON_AddNumberToObject(parameters, "pitch", 1.0) &&
        cJSON_AddNumberToObject(parameters, "seed", 0) &&
        cJSON_AddNumberToObject(parameters, "type", 0)) {
        body = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);
    return body;
}

static char *continue_body(const synthesis_t *s, const char *text)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *payload = root ? cJSON_AddObjectToObject(root, "payload") : NULL;
    cJSON *input = payload ? cJSON_AddObjectToObject(payload, "input") : NULL;
    char *body = NULL;
    if (root && message_header(root, "continue-task", s->task_id) && payload && input &&
        cJSON_AddStringToObject(payload, "model", s->model) &&
        cJSON_AddStringToObject(payload, "task_group", "audio") &&
        cJSON_AddStringToObject(payload, "task", "tts") &&
        cJSON_AddStringToObject(payload, "function", "SpeechSynthesizer") &&
        cJSON_AddStringToObject(input, "text", text)) {
        body = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);
    return body;
}

static char *finish_body(const synthesis_t *s)
{
    cJSON *root = cJSON_CreateObject();
    cJSON *payload = root ? cJSON_AddObjectToObject(root, "payload") : NULL;
    char *body = NULL;
    if (root && message_header(root, "finish-task", s->task_id) && payload &&
        cJSON_AddObjectToObject(payload, "input")) {
        body = cJSON_PrintUnformatted(root);
    }
    cJSON_Delete(root);
    return body;
}

#endif

static bool send_body(synthesis_t *s, char *body, const char *failure)
{
    bool ok = body && time_left(s) &&
              muse_ws_send_text(s->tls, body, strlen(body), io_deadline(s));
    if (body) {
        clear_memory(body, strlen(body));
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
        cJSON_free(body);
#endif
    }
    if (!ok && !cancelled(s)) {
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
        if (!body) s->no_mem = true;
#endif
        set_detail(s, body ? failure : "TTS REQUEST JSON LIMIT EXCEEDED");
    }
    return ok;
}

static void emit_event(uint32_t generation, muse_qwen_tts_event_type_t type,
                       esp_err_t error, const char *detail)
{
    pthread_mutex_lock(&s_lock);
    QueueHandle_t queue = s_events;
    pthread_mutex_unlock(&s_lock);
    if (!queue) return;
    event_item_t event = { .generation = generation, .type = type, .error = error };
    if (detail) copy_text(event.detail, sizeof(event.detail), detail);
    /* Lifecycle events never hold the network worker behind a stale consumer. */
    if (xQueueSend(queue, &event, 0) != pdTRUE) {
        ESP_LOGW(TAG, "event queue full gen=%u type=%u", (unsigned)generation, (unsigned)type);
    }
}

static void maybe_publish_terminal_locked(void)
{
    if (!s_terminal_pending || !s_events) return;
    bool audio_drained = !s_audio_mode || s_audio_cancelled ||
                         (s_audio_done && !s_read_chunk.data &&
                          uxQueueMessagesWaiting(s_audio) == 0);
    if (audio_drained && xQueueSend(s_events, &s_terminal, 0) == pdTRUE) {
        s_terminal_pending = false;
    }
}

static void schedule_terminal(uint32_t generation, muse_qwen_tts_event_type_t type,
                              esp_err_t error, const char *detail, bool after_audio)
{
    pthread_mutex_lock(&s_lock);
    if (!s_terminal_once || s_terminal.generation != generation) {
        s_terminal_once = true;
        s_terminal.generation = generation;
        s_terminal.type = type;
        s_terminal.error = error;
        memset(s_terminal.detail, 0, sizeof(s_terminal.detail));
        if (detail) copy_text(s_terminal.detail, sizeof(s_terminal.detail), detail);
        /* Keep it pending if the nonblocking queue is temporarily full. */
        s_terminal_pending = true;
        if (!after_audio && s_events) {
            if (xQueueSend(s_events, &s_terminal, 0) == pdTRUE) {
                s_terminal_pending = false;
            }
        }
    }
    maybe_publish_terminal_locked();
    pthread_mutex_unlock(&s_lock);
    log_heap_summary("terminal", generation);
}

static void free_chunk(audio_chunk_t *chunk)
{
    if (chunk && chunk->data) {
        clear_memory(chunk->data, chunk->bytes);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        for (unsigned i = 0; i < MUSE_QWEN_TTS_AUDIO_CHUNKS; ++i) {
            if (chunk->data == s_audio_pool + i * MUSE_QWEN_TTS_AUDIO_CHUNK_BYTES) {
                s_pool_used[i] = false;
                break;
            }
        }
#else
        heap_caps_free(chunk->data);
#endif
        chunk->data = NULL;
        chunk->bytes = 0;
    }
}

static void release_audio_pool_locked(void)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (!s_producer_done || !s_audio_pool) return;
    for (unsigned i = 0; i < MUSE_QWEN_TTS_AUDIO_CHUNKS; ++i) if (s_pool_used[i]) return;
    clear_memory(s_audio_pool, QWEN_STREAM_QUEUE_BYTES);
    heap_caps_free(s_audio_pool);
    s_audio_pool = NULL;
#endif
}

static void discard_audio_locked(void)
{
    if (s_read_chunk.data) {
        free_chunk(&s_read_chunk);
    }
    s_read_offset = 0;
    if (s_audio) {
        audio_chunk_t chunk;
        while (xQueueReceive(s_audio, &chunk, 0) == pdTRUE) {
            free_chunk(&chunk);
        }
    }
}

static bool audio_pending_locked(void)
{
    return s_read_chunk.data || (s_audio && uxQueueMessagesWaiting(s_audio) != 0);
}

static void reset_audio_for_job(uint32_t generation, bool stream)
{
    pthread_mutex_lock(&s_lock);
    discard_audio_locked();
    release_audio_pool_locked();
    s_audio_generation = generation;
    s_producer_done = false;
    s_audio_mode = stream;
    s_audio_done = false;
    s_audio_cancelled = false;
    s_terminal_pending = false;
    s_terminal = (event_item_t){ 0 };
    s_terminal_once = false;
    pthread_mutex_unlock(&s_lock);
}

static void finish_audio(uint32_t generation, bool discard)
{
    pthread_mutex_lock(&s_lock);
    if (s_audio_generation == generation) {
        if (discard) {
            discard_audio_locked();
            s_audio_cancelled = true;
        }
        s_audio_done = true;
        s_producer_done = true;
        release_audio_pool_locked();
        maybe_publish_terminal_locked();
    }
    pthread_mutex_unlock(&s_lock);
}

static bool push_stream_chunk(synthesis_t *s, const uint8_t *data, size_t bytes)
{
    int64_t deadline = io_deadline(s);
    while (bytes) {
        if (!time_left(s)) return false;
        size_t n = bytes < MUSE_QWEN_TTS_AUDIO_CHUNK_BYTES ? bytes : MUSE_QWEN_TTS_AUDIO_CHUNK_BYTES;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        bool sent = false;
        while (time_left(s) && esp_timer_get_time() < deadline) {
            pthread_mutex_lock(&s_lock);
            bool blocked = s_audio_cancelled || cancelled(s) || !s_audio || !s_audio_pool;
            if (!blocked) {
                for (unsigned i = 0; i < MUSE_QWEN_TTS_AUDIO_CHUNKS; ++i) {
                    if (s_pool_used[i]) continue;
                    audio_chunk_t chunk = { .data = s_audio_pool + i * MUSE_QWEN_TTS_AUDIO_CHUNK_BYTES, .bytes = n };
                    memcpy(chunk.data, data, n);
                    s_pool_used[i] = true;
                    sent = xQueueSend(s_audio, &chunk, 0) == pdTRUE;
                    if (!sent) s_pool_used[i] = false;
                    break;
                }
            }
            pthread_mutex_unlock(&s_lock);
            if (sent || blocked) break;
            ++s->backpressure_waits;
            vTaskDelay(1);
        }
#else
        audio_chunk_t chunk = { .data = heap_caps_malloc(n, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT),
                                .bytes = n };
        if (!chunk.data) {
            s->no_mem = true;
            set_detail(s, "TTS AUDIO CHUNK ALLOCATION FAILED");
            return false;
        }
        memcpy(chunk.data, data, n);
        bool sent = false;
        while (time_left(s) && esp_timer_get_time() < deadline) {
            pthread_mutex_lock(&s_lock);
            QueueHandle_t audio_queue = s_audio;
            bool blocked = s_audio_cancelled || cancelled(s) || !audio_queue;
            BaseType_t queued = blocked ? pdFALSE : xQueueSend(audio_queue, &chunk, 0);
            pthread_mutex_unlock(&s_lock);
            if (queued == pdTRUE) {
                sent = true;
                break;
            }
            if (blocked) break;
            ++s->backpressure_waits;
            int64_t remaining_ms = (deadline - esp_timer_get_time()) / 1000;
            if (remaining_ms <= 0) break;
            vTaskDelay(pdMS_TO_TICKS(remaining_ms < AUDIO_PUSH_TIMEOUT_MS ?
                                     (unsigned)remaining_ms : AUDIO_PUSH_TIMEOUT_MS));
        }
#endif
        if (!sent) {
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
            free_chunk(&chunk);
#endif
            if (!cancelled(s)) set_detail(s, "TTS AUDIO BACKPRESSURE TIMEOUT");
            return false;
        }
        ++s->chunks_pushed;
        data += n;
        bytes -= n;
    }
    return true;
}

static bool push_audio(synthesis_t *s, const uint8_t *data, size_t bytes)
{
    if (!bytes) return true;
    if (bytes > MUSE_QWEN_TTS_MAX_AUDIO_BYTES ||
        s->audio_total > MUSE_QWEN_TTS_MAX_AUDIO_BYTES - bytes) {
        ESP_LOGW(TAG, "audio overflow gen=%u have=%u incoming=%u limit=%u",
                 (unsigned)s->generation, (unsigned)s->audio_total, (unsigned)bytes,
                 (unsigned)MUSE_QWEN_TTS_MAX_AUDIO_BYTES);
        set_detail(s, "TTS AUDIO TOO LARGE");
        return false;
    }
    s->audio_total += bytes;
    if (!s->first_audio_logged) {
        s->first_audio_logged = true;
        log_heap_summary("first-audio", s->generation);
    }
    if (s->sink) {
        int64_t deadline = io_deadline(s);
        if (!time_left(s) || !s->sink(data, bytes, false, deadline, s->sink_context) ||
            !time_left(s) || esp_timer_get_time() >= deadline) {
            if (!cancelled(s)) set_detail(s, "TTS SINK BACKPRESSURE OR DEADLINE");
            return false;
        }
        ++s->chunks_pushed;
        return true;
    }
    if (s->mode == JOB_STREAM) {
        return push_stream_chunk(s, data, bytes);
    }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    set_detail(s, "TTS LEGACY MODE UNSUPPORTED ON C3");
    return false;
#else
    if (!s->legacy_audio) {
        s->legacy_audio = heap_caps_malloc(MUSE_QWEN_TTS_MAX_AUDIO_BYTES,
                                            MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s->legacy_audio) {
            s->no_mem = true;
            set_detail(s, "TTS AUDIO BUFFER ALLOCATION FAILED");
            return false;
        }
    }
    memcpy(s->legacy_audio + s->legacy_len, data, bytes);
    s->legacy_len += bytes;
    return true;
#endif
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
/* Fixed-memory event parser. Input is capped separately across ALL slices and
 * continuation frames. Depth and token budgets also bound adversarial tiny JSON
 * values; no cJSON hooks/global allocator changes affect other components. */
typedef struct {
    const char *p, *end;
    unsigned tokens;
    bool header_seen, event_seen, id_seen;
    char event[32], id[TASK_ID_LEN];
} event_reader_t;

static void json_space(event_reader_t *r)
{
    while (r->p < r->end && (*r->p == ' ' || *r->p == '\n' || *r->p == '\r' || *r->p == '\t')) ++r->p;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool event_string(event_reader_t *r, char *out, size_t capacity)
{
    if (r->p == r->end || *r->p++ != '"') return false;
    size_t have = 0;
    while (r->p < r->end) {
        unsigned char c = (unsigned char)*r->p++;
        if (c == '"') {
            if (out) out[have] = 0;
            return true;
        }
        if (c < 32) return false;
        if (c == '\\') {
            if (r->p == r->end) return false;
            c = (unsigned char)*r->p++;
            if (c == 'u') {
                unsigned code = 0;
                for (unsigned i = 0; i < 4; ++i) {
                    if (r->p == r->end) return false;
                    int digit = hex_digit(*r->p++);
                    if (digit < 0) return false;
                    code = (code << 4) | (unsigned)digit;
                }
                /* Captured protocol names/ids are ASCII, never free-form text. */
                if (out && (code == 0 || code > 127)) return false;
                c = code <= 127 ? (unsigned char)code : '?';
            } else {
                switch (c) {
                case '"': case '\\': case '/': break;
                case 'b': c = '\b'; break;
                case 'f': c = '\f'; break;
                case 'n': c = '\n'; break;
                case 'r': c = '\r'; break;
                case 't': c = '\t'; break;
                default: return false;
                }
            }
        }
        if (out) {
            if (have + 1 >= capacity) return false;
            out[have++] = (char)c;
        }
    }
    return false;
}

static bool event_value(event_reader_t *r, unsigned depth, bool header)
{
    json_space(r);
    if (depth > 8 || !r->tokens || r->p == r->end) return false;
    --r->tokens;
    char first = *r->p;
    if (first == '{' || first == '[') {
        bool object = first == '{';
        char close = object ? '}' : ']';
        ++r->p;
        json_space(r);
        if (r->p < r->end && *r->p == close) { ++r->p; return true; }
        for (;;) {
            char key[32] = {0};
            if (object) {
                /* Unknown long names need not be retained, but stay validated. */
                event_reader_t probe = *r;
                if (!event_string(&probe, key, sizeof(key))) key[0] = 0;
                if (!event_string(r, NULL, 0)) return false;
                json_space(r);
                if (r->p == r->end || *r->p++ != ':') return false;
            }
            json_space(r);
            bool capture_event = header && !strcmp(key, "event");
            bool capture_id = header && !strcmp(key, "task_id");
            if (capture_event || capture_id) {
                if (!r->tokens) return false;
                --r->tokens;
                bool *seen = capture_event ? &r->event_seen : &r->id_seen;
                if (*seen || !event_string(r, capture_event ? r->event : r->id,
                                           capture_event ? sizeof(r->event) : sizeof(r->id))) return false;
                *seen = true;
            } else {
                bool child_header = object && depth == 0 && !strcmp(key, "header");
                if (child_header) {
                    if (r->header_seen || r->p == r->end || *r->p != '{') return false;
                    r->header_seen = true;
                }
                if (!event_value(r, depth + 1, child_header)) return false;
            }
            json_space(r);
            if (r->p == r->end) return false;
            if (*r->p == close) { ++r->p; return true; }
            if (*r->p++ != ',') return false;
            json_space(r);
        }
    }
    if (first == '"') return event_string(r, NULL, 0);
    const char *literal = first == 't' ? "true" : first == 'f' ? "false" : first == 'n' ? "null" : NULL;
    if (literal) {
        size_t n = strlen(literal);
        if ((size_t)(r->end - r->p) < n || memcmp(r->p, literal, n)) return false;
        r->p += n;
        return true;
    }
    if (*r->p == '-') ++r->p;
    if (r->p == r->end) return false;
    if (*r->p == '0') ++r->p;
    else {
        if (*r->p < '1' || *r->p > '9') return false;
        do { ++r->p; } while (r->p < r->end && *r->p >= '0' && *r->p <= '9');
    }
    if (r->p < r->end && *r->p == '.') {
        ++r->p;
        if (r->p == r->end || *r->p < '0' || *r->p > '9') return false;
        do { ++r->p; } while (r->p < r->end && *r->p >= '0' && *r->p <= '9');
    }
    if (r->p < r->end && (*r->p == 'e' || *r->p == 'E')) {
        ++r->p;
        if (r->p < r->end && (*r->p == '+' || *r->p == '-')) ++r->p;
        if (r->p == r->end || *r->p < '0' || *r->p > '9') return false;
        do { ++r->p; } while (r->p < r->end && *r->p >= '0' && *r->p <= '9');
    }
    return true;
}
#endif

static void parse_event(synthesis_t *s, const char *json, size_t len)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    event_reader_t reader = { .p = json, .end = json + len, .tokens = 128 };
    json_space(&reader);
    bool valid = reader.p < reader.end && *reader.p == '{' && event_value(&reader, 0, false);
    json_space(&reader);
    if (!valid || reader.p != reader.end || !reader.header_seen || !reader.event_seen || !reader.id_seen) {
        set_detail(s, "TTS INVALID OR COMPLEX JSON EVENT");
        s->failed = true;
        return;
    }
    const char *event = reader.event, *id = reader.id;
#else
    cJSON *root = cJSON_ParseWithLength(json, len);
    if (!root) {
        set_detail(s, "TTS INVALID JSON EVENT");
        s->failed = true;
        return;
    }
    cJSON *header = cJSON_GetObjectItem(root, "header");
    const char *event = cJSON_GetStringValue(cJSON_GetObjectItem(header, "event"));
    const char *id = cJSON_GetStringValue(cJSON_GetObjectItem(header, "task_id"));
    const char *code = cJSON_GetStringValue(cJSON_GetObjectItem(header, "error_code"));
    const char *message = cJSON_GetStringValue(cJSON_GetObjectItem(header, "error_message"));
#endif
    if (!event || !id || strcmp(id, s->task_id)) {
        set_detail(s, "TTS TASK ID OR EVENT INVALID");
        s->failed = true;
    } else if (!strcmp(event, "task-started")) {
        if (s->state != STATE_WAIT_STARTED) {
            set_detail(s, "TTS TASK START EVENT OUT OF ORDER");
            s->failed = true;
        } else {
            s->started = true;
            s->state = STATE_STREAMING;
            if (s->mode == JOB_STREAM) {
                emit_event(s->generation, MUSE_QWEN_TTS_EVENT_TASK_STARTED, ESP_OK, NULL);
            }
        }
    } else if (!strcmp(event, "task-finished")) {
        if (!s->started || !s->finish_sent) {
            set_detail(s, "TTS TASK FINISH EVENT OUT OF ORDER");
            s->failed = true;
        } else {
            s->finished = true;
            s->state = STATE_FINISHED;
        }
    } else if (!strcmp(event, "task-failed")) {
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        set_detail(s, "TTS API TASK FAILED");
#else
        snprintf(s->error_detail, sizeof(s->error_detail), "TTS API %s: %.55s",
                 code && *code ? code : "FAILED", message && *message ? message : "request failed");
#endif
        s->failed = true;
    }
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    cJSON_Delete(root);
#endif
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
static bool receive_one(synthesis_t *s, bool wait)
{
    muse_ws_slice_t slice = {0};
    ssize_t count = muse_ws_recv_slice(s->tls, &s->rx, s->frame, WS_FRAME_MAX, wait,
                                       io_deadline(s), &slice);
    if (count == MUSE_WS_NO_DATA && !wait) return false;
    if (count == MUSE_WS_CONTROL) return true;
    if (count < 0) {
        if (!cancelled(s)) set_detail(s, count == MUSE_WS_EOF || count == MUSE_WS_CLOSED ?
                                      "TTS WEBSOCKET CLOSED" : "TTS WEBSOCKET READ FAILED");
        if (!s->finished) s->failed = true;
        return false;
    }
    if ((size_t)count > WS_FRAME_MAX) { s->failed = true; return false; }
    size_t bytes = (size_t)count;
    if (slice.message_opcode == MUSE_WS_BINARY) {
        if (!s->started) {
            set_detail(s, "TTS AUDIO BEFORE TASK START");
            s->failed = true;
            return false;
        }
        if (!push_audio(s, s->frame, bytes)) { s->failed = true; return false; }
        return true; /* includes an empty binary frame, NOT EOF */
    }
    if (slice.message_opcode != MUSE_WS_TEXT) {
        set_detail(s, "TTS UNSUPPORTED WEBSOCKET OPCODE");
        s->failed = true;
        return false;
    }
    if (slice.frame_start && slice.opcode == MUSE_WS_TEXT) s->response_len = 0;
    if (bytes >= RESPONSE_MAX || s->response_len > RESPONSE_MAX - bytes - 1) {
        ESP_LOGW(TAG, "json overflow gen=%u have=%u incoming=%u limit=%u",
                 (unsigned)s->generation, (unsigned)s->response_len, (unsigned)bytes,
                 (unsigned)(RESPONSE_MAX - 1));
        set_detail(s, "TTS RESPONSE TOO LARGE");
        s->failed = true;
        return false;
    }
    memcpy(s->response + s->response_len, s->frame, bytes);
    s->response_len += bytes;
    s->response[s->response_len] = 0;
    if (slice.message_complete) {
        parse_event(s, s->response, s->response_len);
        s->response_len = 0;
    }
    return true;
}
#else
static bool receive_one(synthesis_t *s, bool wait)
{
    muse_ws_frame_t frame = { 0 };
    ssize_t count = muse_ws_recv_frame(s->tls, s->frame, WS_FRAME_MAX, wait,
                                       io_deadline(s), &frame);
    if (count == MUSE_WS_NO_DATA && !wait) return false;
    if (count == MUSE_WS_CONTROL) return true;
    if (count <= 0) {
        if (!cancelled(s)) set_detail(s, count == 0 ? "TTS WEBSOCKET CLOSED" : "TTS WEBSOCKET READ FAILED");
        return false;
    }
    if ((size_t)count > WS_FRAME_MAX) {
        set_detail(s, "TTS WEBSOCKET FRAME TOO LARGE");
        s->failed = true;
        return false;
    }
    size_t bytes = (size_t)count;
    bool continuation = frame.opcode == MUSE_WS_CONTINUATION;
    if (!continuation && s->response_opcode) {
        set_detail(s, "TTS INTERLEAVED WEBSOCKET DATA");
        s->failed = true;
        return false;
    }
    bool binary = frame.opcode == MUSE_WS_BINARY ||
                  (continuation && s->response_opcode == MUSE_WS_BINARY);
    bool text = frame.opcode == MUSE_WS_TEXT ||
                (continuation && s->response_opcode == MUSE_WS_TEXT);
    if (frame.opcode == MUSE_WS_CONTINUATION && !s->response_opcode) {
        set_detail(s, "TTS UNEXPECTED WEBSOCKET CONTINUATION");
        s->failed = true;
        return false;
    }
    if (binary) {
        if (!s->started) {
            set_detail(s, "TTS AUDIO BEFORE TASK START");
            s->failed = true;
            return false;
        }
        if (!continuation) s->response_opcode = MUSE_WS_BINARY;
        if (!push_audio(s, s->frame, bytes)) {
            s->failed = true;
            return false;
        }
        if (frame.fin) s->response_opcode = 0;
        return true;
    }
    if (text) {
        if (!continuation) {
            s->response_opcode = MUSE_WS_TEXT;
            s->response_len = 0;
        }
        if (bytes >= RESPONSE_MAX || s->response_len > RESPONSE_MAX - bytes - 1) {
            set_detail(s, "TTS RESPONSE TOO LARGE");
            s->failed = true;
            return false;
        }
        memcpy(s->response + s->response_len, s->frame, bytes);
        s->response_len += bytes;
        s->response[s->response_len] = '\0';
        if (frame.fin) {
            parse_event(s, s->response, s->response_len);
            s->response_len = 0;
            s->response_opcode = 0;
        }
        return true;
    }
    set_detail(s, "TTS UNSUPPORTED WEBSOCKET OPCODE");
    s->failed = true;
    return false;
}

#endif

static void make_cancelled(synthesis_t *s)
{
    set_detail(s, "TTS CANCELLED");
    s->failed = true;
}

static muse_tts_result_t synthesize(const job_t *job)
{
    muse_tts_result_t result = { .generation = job->generation, .error = ESP_ERR_INVALID_RESPONSE };
    synthesis_t s = {
        .generation = job->generation,
        .mode = job->mode,
        .config = job->config,
        .fd = -1,
        .deadline = job->submitted_us + MUSE_QWEN_TTS_JOB_TIMEOUT_US,
        .submitted_us = job->submitted_us,
        .text_bytes = job->text_bytes,
        .sink = job->sink,
        .sink_context = job->sink_context,
        .state = STATE_CONNECT,
    };
    atomic_init(&s.cancel, false);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    s.rx.cancel = rx_cancel;
    s.rx.cancel_context = &s;
#endif
    log_job(&s, "start");
    if (!time_left(&s)) {
        set_detail(&s, "TTS QUEUED JOB DEADLINE EXCEEDED");
        s.failed = true;
        result.error = ESP_ERR_TIMEOUT;
        goto done;
    }
    copy_text(s.model, sizeof(s.model), job->config.model);
    copy_text(s.voice, sizeof(s.voice), job->config.voice);
    task_id(&s);

    if (!s.config.endpoint[0] || !s.config.api_key[0] || !s.config.model[0] || !s.config.voice[0]) {
        set_detail(&s, "TTS NOT CONFIGURED");
        s.failed = true;
        result.error = ESP_ERR_INVALID_ARG;
        goto done;
    }
    if (!endpoint_parse(s.config.endpoint, &(endpoint_t){ 0 })) {
        set_detail(&s, "TTS ENDPOINT MUST BE WSS");
        s.failed = true;
        result.error = ESP_ERR_INVALID_ARG;
        goto done;
    }
    if (s.mode == JOB_STREAM && !stream_psram_budget_ok(s.generation, "start")) {
        set_detail(&s, "TTS STREAM MEMORY BUDGET EXCEEDED");
        s.no_mem = true;
        s.failed = true;
        result.error = ESP_ERR_NO_MEM;
        goto done;
    }
    log_heap_summary("start", s.generation);
    s.frame = heap_caps_malloc(WS_FRAME_MAX, QWEN_PSRAM_CAPS);
    s.response = heap_caps_malloc(RESPONSE_MAX, QWEN_PSRAM_CAPS);
    if (!s.frame || !s.response) {
        s.no_mem = true;
        set_detail(&s, "TTS WORK BUFFER ALLOCATION FAILED");
        s.failed = true;
        result.error = ESP_ERR_NO_MEM;
        goto done;
    }

#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (!s.sink) {
        pthread_mutex_lock(&s_lock);
        if (!s_audio_pool) s_audio_pool = heap_caps_malloc(QWEN_STREAM_QUEUE_BYTES, QWEN_TASK_CAPS);
        bool pool_ok = s_audio_pool != NULL;
        pthread_mutex_unlock(&s_lock);
        if (!pool_ok) {
            s.no_mem = s.failed = true;
            set_detail(&s, "TTS AUDIO POOL ALLOCATION FAILED");
            goto done;
        }
    }
#endif
    pthread_mutex_lock(&s_lock);
    s_active = &s;
    if (s_pending_cancel == s.generation) {
        atomic_store_explicit(&s.cancel, true, memory_order_release);
        s_pending_cancel = 0;
    }
    pthread_mutex_unlock(&s_lock);
    if (connect_socket(&s)) {
        s.state = STATE_WAIT_STARTED;
        if (!send_body(&s, start_body(&s), "TTS RUN TASK SEND FAILED")) {
            s.failed = !cancelled(&s);
        }
        while (!s.failed && !s.started && !cancelled(&s) && time_left(&s)) {
            if (!receive_one(&s, true)) break;
        }
        if (!s.started && !s.failed && !cancelled(&s)) {
            set_detail(&s, "TTS TASK START TIMEOUT");
            s.failed = true;
        }
        if (!s.failed && !cancelled(&s) &&
            send_body(&s, continue_body(&s, job->text), "TTS CONTINUE TASK SEND FAILED")) {
            if (!s.failed && !cancelled(&s) &&
                !send_body(&s, finish_body(&s), "TTS FINISH TASK SEND FAILED")) {
                s.failed = !cancelled(&s);
            } else if (!s.failed && !cancelled(&s)) {
                s.finish_sent = true;
                s.state = STATE_FINISH_SENT;
                while (!s.failed && !s.finished && !cancelled(&s) && time_left(&s)) {
                    if (!receive_one(&s, true)) break;
                }
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
                while (!s.failed && s.finished && !cancelled(&s) && receive_one(&s, false)) {
                    /* Preserve the legacy PSRAM path's queued-frame behavior. */
                }
#endif
                if (!s.finished && !s.failed && !cancelled(&s)) {
                    set_detail(&s, "TTS TASK FINISH TIMEOUT");
                    s.failed = true;
                }
            }
        } else if (!cancelled(&s)) {
            s.failed = true;
        }
    } else {
        s.failed = !cancelled(&s);
    }
    if (!cancelled(&s) && s.finished && !s.failed && s.audio_total && s.sink) {
        int64_t deadline = io_deadline(&s);
        if (!time_left(&s) || !s.sink(NULL, 0, true, deadline, s.sink_context) ||
            !time_left(&s) || esp_timer_get_time() >= deadline) {
            s.failed = true;
            set_detail(&s, "TTS SINK FLUSH FAILED OR DEADLINE");
        }
    }
    if (cancelled(&s)) make_cancelled(&s);

done:
    /* Stop exposing the fd before TLS destroy, but keep cancellation's atomic
     * flag alive through teardown. Freeze the outcome under the same mutex used
     * by cancel(); after producer_done, no late cancel can change that outcome. */
    pthread_mutex_lock(&s_lock);
    s.fd = -1;
    pthread_mutex_unlock(&s_lock);
    if (s.tls) {
        esp_tls_conn_destroy(s.tls);
        s.tls = NULL;
    }
    pthread_mutex_lock(&s_lock);
    if (s_active == &s) s_active = NULL;
    if (s_pending_cancel == s.generation || s_last_cancelled_generation == s.generation) {
        atomic_store_explicit(&s.cancel, true, memory_order_release);
        s_pending_cancel = 0;
    }
    if (s_audio_generation == s.generation) s_producer_done = true;
    pthread_mutex_unlock(&s_lock);

    if (cancelled(&s)) {
        log_heap_summary("cancel", s.generation);
        result.error = ESP_ERR_TIMEOUT;
        copy_text(result.detail, sizeof(result.detail), "TTS CANCELLED");
        finish_audio(s.generation, true);
        if (s.mode == JOB_STREAM) {
            schedule_terminal(s.generation, MUSE_QWEN_TTS_EVENT_CANCELLED, result.error,
                              result.detail, false);
        }
    } else if (s.finished && !s.failed && s.audio_total) {
        result.error = ESP_OK;
        if (s.mode == JOB_LEGACY) {
            result.mp3 = s.legacy_audio;
            result.bytes = s.legacy_len;
            s.legacy_audio = NULL;
        }
        finish_audio(s.generation, false);
        if (s.mode == JOB_STREAM) {
            schedule_terminal(s.generation, MUSE_QWEN_TTS_EVENT_TASK_FINISHED, ESP_OK, NULL,
                              true);
        }
    } else {
        result.error = (result.error == ESP_ERR_INVALID_ARG || result.error == ESP_ERR_NO_MEM || s.no_mem)
                           ? (s.no_mem ? ESP_ERR_NO_MEM : result.error) :
                       (!time_left(&s) || result.error == ESP_ERR_TIMEOUT ? ESP_ERR_TIMEOUT : ESP_ERR_INVALID_RESPONSE);
        log_heap_summary(result.error == ESP_ERR_NO_MEM ? "fallback-no-mem" : "fallback", s.generation);
        if (s.error_detail[0]) copy_text(result.detail, sizeof(result.detail), s.error_detail);
        else copy_text(result.detail, sizeof(result.detail), "TTS SESSION FAILED");
        finish_audio(s.generation, true);
        if (s.mode == JOB_STREAM) {
            schedule_terminal(s.generation, MUSE_QWEN_TTS_EVENT_TASK_FAILED, result.error,
                              result.detail, false);
        }
    }

    log_job(&s, cancelled(&s) ? "cancelled" : result.error == ESP_OK ? "finished" : "failed");
    ESP_LOGI(TAG, "worker gen=%u stack_free_min=%u terminal=%d",
             (unsigned)s.generation, (unsigned)uxTaskGetStackHighWaterMark(NULL), result.error);
    if (s.legacy_audio) {
        clear_memory(s.legacy_audio, MUSE_QWEN_TTS_MAX_AUDIO_BYTES);
        heap_caps_free(s.legacy_audio);
    }
    if (s.frame) {
        clear_memory(s.frame, WS_FRAME_MAX);
        heap_caps_free(s.frame);
    }
    if (s.response) {
        clear_memory(s.response, RESPONSE_MAX);
        heap_caps_free(s.response);
    }
    clear_memory(&s.config, sizeof(s.config));
    return result;
}

/* C3 never self-deletes a caps stack and reports it freed prematurely. An
 * idle worker suspends after its last lock access. The next API call deletes
 * that suspended task from another task, reclaiming the stack synchronously.
 * Until then busy() remains true, keeping sink/context owners fenced. */
static void reap_worker_locked(void)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (s_worker_retiring && s_retired_worker && eTaskGetState(s_retired_worker) == eSuspended) {
        vTaskDeleteWithCaps(s_retired_worker);
        s_retired_worker = NULL;
        s_worker_retiring = false;
        s_worker_started = false;
        if (s_jobs) vQueueDeleteWithCaps(s_jobs);
        s_jobs = NULL;
        log_heap_summary("worker-reaped", s_audio_generation);
    }
    // Sink-mode consumers have already drained the terminal event when they
    // release the lease. Reclaim idle queue storage before Link reconnects.
    if (!s_worker_started && !s_worker_retiring && !s_busy && !s_queued_generation &&
        !s_terminal_pending && !audio_pending_locked() &&
        (!s_events || !uxQueueMessagesWaiting(s_events)) &&
        (!s_results || !uxQueueMessagesWaiting(s_results)) &&
        (!s_jobs || !uxQueueMessagesWaiting(s_jobs))) {
        release_audio_pool_locked();
        if (s_jobs) vQueueDeleteWithCaps(s_jobs);
        if (s_audio) vQueueDeleteWithCaps(s_audio);
        if (s_events) vQueueDeleteWithCaps(s_events);
        if (s_results) vQueueDeleteWithCaps(s_results);
        s_jobs = s_audio = s_events = s_results = NULL;
        s_audio_mode = false;
    }
#endif
}

static bool ensure_worker_locked(void)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    reap_worker_locked();
    if (s_worker_retiring) return false;
    if (s_worker_started) return true;
    if (!s_jobs) s_jobs = xQueueCreateWithCaps(JOB_QUEUE_COUNT, sizeof(job_t), QWEN_QUEUE_CAPS);
    if (!s_results) s_results = xQueueCreateWithCaps(RESULT_QUEUE_COUNT, sizeof(muse_tts_result_t), QWEN_QUEUE_CAPS);
    if (!s_audio) s_audio = xQueueCreateWithCaps(MUSE_QWEN_TTS_AUDIO_CHUNKS, sizeof(audio_chunk_t), QWEN_QUEUE_CAPS);
    if (!s_events) s_events = xQueueCreateWithCaps(EVENT_QUEUE_COUNT, sizeof(event_item_t), QWEN_QUEUE_CAPS);
    if (!s_jobs || !s_results || !s_audio || !s_events) {
        ESP_LOGW(TAG, "C3 TTS worker queue allocation failed");
        reap_worker_locked();
        return false;
    }
    BaseType_t ok = xTaskCreateWithCaps(worker, "qwen_tts", QWEN_TASK_STACK, NULL, 4,
                                       &s_retired_worker, QWEN_TASK_CAPS);
    if (ok != pdPASS) {
        vQueueDeleteWithCaps(s_jobs);
        s_jobs = NULL;
        s_retired_worker = NULL;
        return false;
    }
    s_worker_started = true;
    return true;
#else
    if (s_worker_started) return true;
    s_jobs = xQueueCreateWithCaps(JOB_QUEUE_COUNT, sizeof(job_t), MALLOC_CAP_SPIRAM);
    s_results = xQueueCreateWithCaps(RESULT_QUEUE_COUNT, sizeof(muse_tts_result_t), MALLOC_CAP_SPIRAM);
    s_audio = xQueueCreateWithCaps(MUSE_QWEN_TTS_AUDIO_CHUNKS, sizeof(audio_chunk_t), MALLOC_CAP_SPIRAM);
    s_events = xQueueCreateWithCaps(EVENT_QUEUE_COUNT, sizeof(event_item_t), MALLOC_CAP_SPIRAM);
    if (!s_jobs || !s_results || !s_audio || !s_events) {
        ESP_LOGW(TAG, "worker queue allocation failed jobs=%d results=%d audio=%d events=%d",
                 s_jobs != NULL, s_results != NULL, s_audio != NULL, s_events != NULL);
        if (s_jobs) vQueueDeleteWithCaps(s_jobs);
        if (s_results) vQueueDeleteWithCaps(s_results);
        if (s_audio) vQueueDeleteWithCaps(s_audio);
        if (s_events) vQueueDeleteWithCaps(s_events);
        s_jobs = s_results = s_audio = s_events = NULL;
        return false;
    }
    BaseType_t task_ok;
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    /* The 175C has enough PSRAM for this network-only worker; IDF owns and
     * releases the caps-selected stack on task teardown/failure. */
    ESP_LOGI(TAG, "worker stack path=spiram caps=0x%x", (unsigned)QWEN_TASK_CAPS);
    task_ok = xTaskCreateWithCaps(worker, "qwen_tts", QWEN_TASK_STACK, NULL, 4, NULL, QWEN_TASK_CAPS);
#else
    ESP_LOGI(TAG, "worker stack path=default");
    task_ok = xTaskCreate(worker, "qwen_tts", QWEN_TASK_STACK, NULL, 4, NULL);
#endif
    if (task_ok != pdPASS) {
        ESP_LOGW(TAG, "worker create failed; queues cleaned");
        if (s_jobs) vQueueDeleteWithCaps(s_jobs);
        if (s_results) vQueueDeleteWithCaps(s_results);
        if (s_audio) vQueueDeleteWithCaps(s_audio);
        if (s_events) vQueueDeleteWithCaps(s_events);
        s_jobs = s_results = s_audio = s_events = NULL;
        return false;
    }
    s_worker_started = true;
    return true;
#endif
}

static bool submit_common(uint32_t generation, const char *text, size_t bytes, job_mode_t mode,
                          muse_qwen_tts_audio_sink_fn sink, void *sink_context)
{
    if (!generation || !text || !bytes || bytes > TEXT_MAX || memchr(text, 0, bytes)) return false;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (mode == JOB_LEGACY) {
        ESP_LOGW(TAG, "legacy TTS unsupported on C3 gen=%u", (unsigned)generation);
        return false;
    }
#endif
    int64_t submitted_us = esp_timer_get_time();
    pthread_mutex_lock(&s_lock);
    reap_worker_locked();
    bool ok = generation != s_last_cancelled_generation;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (s_worker_retiring) ok = false;
#endif
    /* A cancelled active job is still busy, but its single worker can accept
     * the replacement now. It will consume the queued generation immediately
     * after the cancelled transport unwinds. */
    bool replacing_cancelled = s_busy && s_active &&
                               s_running_generation != generation &&
                               cancelled(s_active);
    if (ok && ((s_busy && !replacing_cancelled) || s_queued_generation ||
               (s_audio_mode && (!s_audio_done || audio_pending_locked() || s_terminal_pending)))) {
        ok = false;
    }
    /* A replacement reuses the already allocated job queue. Its start gate runs
     * AFTER the cancelled connection has freed TLS/buffers; do not demand a
     * second connection's headroom while the first is still unwinding. */
    if (ok && mode == JOB_STREAM && !replacing_cancelled &&
        !stream_psram_budget_ok(generation, "submit")) ok = false;
    if (ok) ok = ensure_worker_locked();
    if (ok) {
        job_t job = { .generation = generation, .mode = mode, .submitted_us = submitted_us,
                      .text_bytes = bytes, .sink = sink, .sink_context = sink_context };
        muse_device_config_get(&job.config);
        memcpy(job.text, text, bytes);
        job.text[bytes] = '\0';
        /* A completed stream must be drained before another one replaces it. */
        if (mode == JOB_STREAM && s_audio_mode && !s_audio_done) {
            ok = false;
        } else if (xQueueSend(s_jobs, &job, 0) != pdTRUE) {
            ok = false;
        } else {
            s_queued_generation = generation;
        }
        clear_memory(&job, sizeof(job));
    }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (!ok) ESP_LOGW(TAG, "TTS submit rejected gen=%u bytes=%u retiring=%d busy=%d queued=%u",
                     (unsigned)generation, (unsigned)bytes, s_worker_retiring, s_busy, (unsigned)s_queued_generation);
#endif
    pthread_mutex_unlock(&s_lock);
    return ok;
}

bool muse_qwen_tts_submit(uint32_t generation, const char *text, size_t bytes)
{
    return submit_common(generation, text, bytes, JOB_LEGACY, NULL, NULL);
}

bool muse_qwen_tts_submit_stream(uint32_t generation, const char *text, size_t bytes)
{
    return submit_common(generation, text, bytes, JOB_STREAM, NULL, NULL);
}

bool muse_qwen_tts_submit_sink(uint32_t generation, const char *text, size_t bytes,
                               muse_qwen_tts_audio_sink_fn sink, void *context)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    return sink && submit_common(generation, text, bytes, JOB_STREAM, sink, context);
#else
    (void)generation; (void)text; (void)bytes; (void)sink; (void)context;
    return false;
#endif
}

bool muse_qwen_tts_network_done(uint32_t generation)
{
    pthread_mutex_lock(&s_lock);
    bool done = generation && generation == s_audio_generation && s_producer_done &&
                generation != s_queued_generation;
    pthread_mutex_unlock(&s_lock);
    return done;
}

bool muse_qwen_tts_busy(void)
{
    pthread_mutex_lock(&s_lock);
    reap_worker_locked();
    bool busy = s_busy || s_queued_generation;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    busy = busy || s_worker_retiring;
#endif
    pthread_mutex_unlock(&s_lock);
    return busy;
}

bool muse_qwen_tts_is_cancelled(uint32_t generation)
{
    pthread_mutex_lock(&s_lock);
    bool stopped = !generation || (s_active && s_active->generation == generation && cancelled(s_active)) ||
                   generation == s_pending_cancel || generation == s_last_cancelled_generation;
    pthread_mutex_unlock(&s_lock);
    return stopped;
}

bool muse_qwen_tts_poll(muse_tts_result_t *result)
{
    if (!result) return false;
    pthread_mutex_lock(&s_lock);
    QueueHandle_t queue = s_results;
    pthread_mutex_unlock(&s_lock);
    return queue && xQueueReceive(queue, result, 0) == pdTRUE;
}

bool muse_qwen_tts_poll_event(muse_qwen_tts_event_t *event)
{
    if (!event) return false;
    pthread_mutex_lock(&s_lock);
    maybe_publish_terminal_locked();
    QueueHandle_t queue = s_events;
    pthread_mutex_unlock(&s_lock);
    if (!queue) return false;
    event_item_t item;
    if (xQueueReceive(queue, &item, 0) != pdTRUE) return false;
    event->generation = item.generation;
    event->type = item.type;
    event->error = item.error;
    copy_text(event->detail, sizeof(event->detail), item.detail);
    return true;
}

bool muse_qwen_tts_poll_audio(uint32_t generation, uint8_t *audio, size_t capacity,
                              size_t *bytes, bool *ended)
{
    if (!bytes || !ended || (!audio && capacity)) return false;
    *bytes = 0;
    *ended = false;
    pthread_mutex_lock(&s_lock);
    if (!s_audio_mode || generation != s_audio_generation || !s_audio) {
        pthread_mutex_unlock(&s_lock);
        return false;
    }
    if (s_audio_cancelled) {
        *ended = true;
        maybe_publish_terminal_locked();
        pthread_mutex_unlock(&s_lock);
        return true;
    }
    if (!s_read_chunk.data && xQueueReceive(s_audio, &s_read_chunk, 0) != pdTRUE) {
        if (s_audio_done) {
            *ended = true;
            maybe_publish_terminal_locked();
        }
        bool available = *ended;
        pthread_mutex_unlock(&s_lock);
        return available;
    }
    size_t available = s_read_chunk.bytes - s_read_offset;
    if (!capacity) {
        pthread_mutex_unlock(&s_lock);
        return false;
    }
    size_t n = available < capacity ? available : capacity;
    memcpy(audio, s_read_chunk.data + s_read_offset, n);
    s_read_offset += n;
    *bytes = n;
    if (s_read_offset == s_read_chunk.bytes) {
        free_chunk(&s_read_chunk);
        release_audio_pool_locked();
        s_read_offset = 0;
        if (s_audio_done && uxQueueMessagesWaiting(s_audio) == 0) {
            *ended = true;
            maybe_publish_terminal_locked();
        }
    }
    pthread_mutex_unlock(&s_lock);
    return true;
}

bool muse_qwen_tts_cancel(uint32_t generation)
{
    bool found = false;
    pthread_mutex_lock(&s_lock);
    if (s_active && (generation == 0 || generation == s_active->generation)) {
        atomic_store_explicit(&s_active->cancel, true, memory_order_release);
        /* Mask this generation before waking the producer. Any queued chunks are
         * released now, and push_stream_chunk observes s_audio_cancelled while
         * racing with this call. */
        if (s_audio_generation == s_active->generation) {
            discard_audio_locked();
            s_audio_cancelled = true;
            s_audio_done = true;
        }
        s_last_cancelled_generation = s_active->generation;
        if (s_active->fd >= 0) shutdown(s_active->fd, SHUT_RDWR);
        found = true;
    } else if (s_queued_generation &&
               (generation == 0 || generation == s_queued_generation)) {
        s_pending_cancel = s_queued_generation;
        s_last_cancelled_generation = s_queued_generation;
        found = true;
    } else if (s_running_generation && !s_producer_done &&
               (generation == 0 || generation == s_running_generation)) {
        s_pending_cancel = s_running_generation;
        s_last_cancelled_generation = s_running_generation;
        found = true;
    } else if (generation && generation == s_last_cancelled_generation) {
        found = true;
    }
    pthread_mutex_unlock(&s_lock);
    if (found) log_heap_summary("cancel-request", generation);
    return found;
}

static void publish_result(muse_tts_result_t *result)
{
    pthread_mutex_lock(&s_lock);
    QueueHandle_t queue = s_results;
    pthread_mutex_unlock(&s_lock);
    if (!queue || xQueueSend(queue, result, pdMS_TO_TICKS(RESULT_SEND_TIMEOUT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "result queue unavailable gen=%u", (unsigned)result->generation);
        if (result->mp3) {
            clear_memory(result->mp3, result->bytes);
            heap_caps_free(result->mp3);
            result->mp3 = NULL;
        }
    }
}

static void worker(void *unused)
{
    (void)unused;
    for (;;) {
        job_t job;
        pthread_mutex_lock(&s_lock);
        QueueHandle_t queue = s_jobs;
        pthread_mutex_unlock(&s_lock);
        if (!queue || xQueueReceive(queue, &job, pdMS_TO_TICKS(1000)) != pdTRUE) continue;

        pthread_mutex_lock(&s_lock);
        s_busy = true;
        s_producer_done = false;
        s_running_generation = job.generation;
        if (s_queued_generation == job.generation) s_queued_generation = 0;
        bool pending_cancel = s_pending_cancel &&
                              s_pending_cancel == job.generation;
        if (pending_cancel) s_pending_cancel = 0;
        pthread_mutex_unlock(&s_lock);

        if (pending_cancel) {
            log_heap_summary("cancel", job.generation);
            reset_audio_for_job(job.generation, job.mode == JOB_STREAM);
            finish_audio(job.generation, true);
            if (job.mode == JOB_STREAM) {
                schedule_terminal(job.generation, MUSE_QWEN_TTS_EVENT_CANCELLED, ESP_ERR_TIMEOUT,
                                  "TTS CANCELLED", false);
            }
            muse_tts_result_t result = {
                .generation = job.generation,
                .error = ESP_ERR_TIMEOUT,
            };
            copy_text(result.detail, sizeof(result.detail), "TTS CANCELLED");
            if (!job.sink) publish_result(&result);
        } else {
            reset_audio_for_job(job.generation, job.mode == JOB_STREAM);
            muse_tts_result_t result = synthesize(&job);
            if (!job.sink) publish_result(&result);
        }
        uint32_t completed_generation = job.generation;
        clear_memory(&job, sizeof(job));
        pthread_mutex_lock(&s_lock);
        s_busy = false;
        if (s_running_generation == completed_generation) s_running_generation = 0;
        if (s_pending_cancel == completed_generation) s_pending_cancel = 0;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        bool retire = !s_queued_generation;
        if (retire) s_worker_retiring = true;
#endif
        pthread_mutex_unlock(&s_lock);
        log_heap_summary("worker-cleanup", completed_generation);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        if (retire) {
            for (;;) vTaskSuspend(NULL); /* API reaper frees the suspended stack */
        }
#endif
    }
}
