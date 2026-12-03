#define _GNU_SOURCE
#include <assert.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "muse_qwen_tts_fakes.h"
#include "muse_device_config.h"

#include "../components/muse/muse_qwen_tts.c"

typedef struct {
    uint8_t opcode;
    bool fin;
    size_t bytes;
    uint8_t data[20000];
} fake_frame_t;

struct fake_tls {
    size_t http_offset;
    bool closed;
    char response[256];
    size_t frame_offset;
    void *tls_buffers[3];
};

struct fake_queue {
    unsigned item_size;
    unsigned capacity;
    unsigned head;
    unsigned tail;
    unsigned count;
    void *items;
    pthread_mutex_t lock;
};

static muse_device_config_t g_config;
static int g_mode;                 /* 0 success, 1 task-failed, 2 hold until cancel */
static bool g_proxy_on;
static bool g_hold_seen;
static bool g_audio_seen;
static bool g_bad_finish_order;
static char g_upgrade[8192];
static char g_start[4096], g_continue[4096], g_finish[4096];
static int64_t g_clock;
static fake_frame_t g_frames[32];
static unsigned g_frame_head, g_frame_tail;
static int g_proxy_calls;
static bool g_nonblock;
static bool g_block_connect;
static bool g_connect_started;
static int g_bad_accept;
static char g_host[256];
static int g_port;
static size_t g_psram_free;
static size_t g_psram_largest;
static bool g_reject_psram;
static size_t g_internal_free, g_internal_largest;
static bool g_reject_internal;
static size_t g_internal_live, g_internal_peak, g_internal_max_alloc;
static unsigned g_psram_allocs, g_task_stack, g_task_caps, g_task_deletes;
static int64_t g_last_io_deadline;
static bool g_stall_upgrade;
static bool g_hold_sink;
static bool g_sink_entered;
static bool g_sink_flushed;
static size_t g_sink_bytes;
static bool g_defer_worker;

struct tracked_alloc { void *ptr; size_t bytes; unsigned caps; };
static struct tracked_alloc g_allocs[256];
static pthread_mutex_t g_heap_lock = PTHREAD_MUTEX_INITIALIZER;
struct fake_task {
    pthread_t thread;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    _Atomic eTaskState state;
    bool deleted;
    void *stack;
    void *arg;
};
static _Thread_local struct fake_task *g_current_task;

int mbedtls_base64_encode(uint8_t *out, size_t cap, size_t *written,
                         const uint8_t *in, size_t bytes)
{
    static const char table[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t n = ((bytes + 2) / 3) * 4;
    if (cap <= n) return -1;
    for (size_t i = 0, j = 0; i < bytes; i += 3) {
        uint32_t value = (uint32_t)in[i] << 16;
        if (i + 1 < bytes) value |= (uint32_t)in[i + 1] << 8;
        if (i + 2 < bytes) value |= in[i + 2];
        out[j++] = table[value >> 18];
        out[j++] = table[(value >> 12) & 63];
        out[j++] = i + 1 < bytes ? table[(value >> 6) & 63] : '=';
        out[j++] = i + 2 < bytes ? table[value & 63] : '=';
    }
    out[n] = 0;
    *written = n;
    return 0;
}

/* Independent SHA-1 oracle for the real randomized RFC6455 accept calculation. */
static uint32_t rol(uint32_t x, unsigned n) { return (x << n) | (x >> (32 - n)); }
psa_status_t psa_hash_compute(int alg, const uint8_t *in, size_t bytes,
                             uint8_t *out, size_t cap, size_t *written)
{
    assert(alg == PSA_ALG_SHA_1 && bytes <= 64 && cap >= 20);
    uint8_t padded[128] = {0};
    memcpy(padded, in, bytes);
    padded[bytes] = 0x80;
    size_t total = bytes < 56 ? 64 : 128;
    uint64_t bits = bytes * 8;
    for (unsigned i = 0; i < 8; ++i) padded[total - 1 - i] = (uint8_t)(bits >> (i * 8));
    uint32_t h[5] = {0x67452301,0xefcdab89,0x98badcfe,0x10325476,0xc3d2e1f0};
    for (size_t block = 0; block < total; block += 64) {
        uint32_t w[80];
        for (unsigned i = 0; i < 16; ++i) {
            const uint8_t *p = padded + block + i * 4;
            w[i] = ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
        }
        for (unsigned i = 16; i < 80; ++i) w[i] = rol(w[i-3]^w[i-8]^w[i-14]^w[i-16],1);
        uint32_t a=h[0],b=h[1],c=h[2],d=h[3],e=h[4];
        for (unsigned i=0;i<80;++i) {
            uint32_t f,k;
            if (i<20) { f=(b&c)|(~b&d); k=0x5a827999; }
            else if (i<40) { f=b^c^d; k=0x6ed9eba1; }
            else if (i<60) { f=(b&c)|(b&d)|(c&d); k=0x8f1bbcdc; }
            else { f=b^c^d; k=0xca62c1d6; }
            uint32_t t=rol(a,5)+f+e+k+w[i]; e=d; d=c; c=rol(b,30); b=a; a=t;
        }
        h[0]+=a;h[1]+=b;h[2]+=c;h[3]+=d;h[4]+=e;
    }
    for (unsigned i=0;i<20;++i) out[i]=(uint8_t)(h[i/4]>>(24-8*(i%4)));
    *written = 20;
    return PSA_SUCCESS;
}


static void reset_frames(void)
{
    g_frame_head = g_frame_tail = 0;
    memset(g_frames, 0, sizeof(g_frames));
}

static void reset_capture(void)
{
    memset(g_upgrade, 0, sizeof(g_upgrade));
    memset(g_start, 0, sizeof(g_start));
    memset(g_continue, 0, sizeof(g_continue));
    memset(g_finish, 0, sizeof(g_finish));
    g_hold_seen = false;
    g_audio_seen = false;
    g_bad_finish_order = false;
    g_proxy_calls = 0;
    g_nonblock = false;
    g_block_connect = false;
    g_connect_started = false;
    g_bad_accept = false;
    memset(g_host, 0, sizeof(g_host));
    g_port = 0;
    g_psram_free = 1024u * 1024u;
    g_psram_largest = 128u * 1024u;
    g_reject_psram = false;
    g_internal_free = 128u * 1024u;
    g_internal_largest = 48u * 1024u;
    g_reject_internal = false;
    g_stall_upgrade = g_hold_sink = g_sink_entered = g_sink_flushed = false;
    g_defer_worker = false;
    g_sink_bytes = 0;
    reset_frames();
}

static void queue_frame(uint8_t opcode, bool fin, const void *data, size_t bytes)
{
    assert(bytes <= sizeof(g_frames[0].data));
    assert(g_frame_tail < sizeof(g_frames) / sizeof(g_frames[0]));
    fake_frame_t *f = &g_frames[g_frame_tail++];
    f->opcode = opcode;
    f->fin = fin;
    f->bytes = bytes;
    memcpy(f->data, data, bytes);
}

static void task_event(const char *event)
{
    char json[512];
    const char *id = strstr(g_start, "\"task_id\":\"");
    id = id ? id + strlen("\"task_id\":\"") : "";
    if (g_mode == 1 && !strcmp(event, "task-failed")) {
        snprintf(json, sizeof(json),
                 "{\"header\":{\"event\":\"%s\",\"task_id\":\"%.*s\","
                 "\"error_code\":\"InvalidParameter\",\"error_message\":\"bad voice\"}}",
                 event, 32, id);
    } else {
        snprintf(json, sizeof(json),
                 "{\"header\":{\"event\":\"%s\",\"task_id\":\"%.*s\"}}",
                 event, 32, id);
    }
    size_t len = strlen(json), first = len / 2;
    queue_frame(MUSE_WS_TEXT, false, json, first);
    queue_frame(MUSE_WS_CONTINUATION, true, json + first, len - first);
}

static void emit_binary(void)
{
    if (g_mode == 3 || g_mode == 5) {
        uint8_t audio[10000];
        for (size_t i = 0; i < sizeof(audio); ++i) audio[i] = (uint8_t)i;
        queue_frame(MUSE_WS_BINARY, true, audio, sizeof(audio));
        return;
    }
    if (g_mode == 4) {
        char json[RESPONSE_MAX];
        memset(json, ' ', sizeof(json));
        queue_frame(MUSE_WS_TEXT, false, json, sizeof(json) - 1);
        queue_frame(MUSE_WS_CONTINUATION, true, json, 2);
        return;
    }
    static const char first[] = "MP3-SPEECH";
    static const char second[] = "-DATA";
    queue_frame(MUSE_WS_BINARY, false, first, sizeof(first) - 1);
    queue_frame(MUSE_WS_CONTINUATION, true, second, sizeof(second) - 1);
}

esp_tls_t *esp_tls_init(void)
{
    /* Each TLS connection has its own server stream and HTTP response. */
    reset_frames();
    g_upgrade[0] = 0;
    struct fake_tls *tls = heap_caps_malloc(sizeof(*tls), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!tls) return NULL;
    memset(tls, 0, sizeof(*tls));
    /* Simulate the admission's full TLS reserve, including a 16 KiB inbound
     * record. The harness accounts app buffers, queues and task stack too. */
    for (unsigned i = 0; i < 3; ++i) {
        tls->tls_buffers[i] = heap_caps_malloc(16u * 1024u, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        if (!tls->tls_buffers[i]) {
            for (unsigned j = 0; j < i; ++j) heap_caps_free(tls->tls_buffers[j]);
            heap_caps_free(tls);
            return NULL;
        }
    }
    return tls;
}

void esp_tls_conn_destroy(esp_tls_t *tls)
{
    for (unsigned i = 0; i < 3; ++i) heap_caps_free(tls->tls_buffers[i]);
    heap_caps_free(tls);
}

int esp_tls_conn_new_sync(const char *hostname, int hostlen, int port,
                          const esp_tls_cfg_t *cfg, esp_tls_t *tls)
{
    (void)tls;
    assert(cfg->crt_bundle_attach == esp_crt_bundle_attach && !cfg->skip_common_name && !cfg->common_name);
    assert(cfg->timeout_ms > 0 && cfg->timeout_ms <= IO_TIMEOUT_MS);
    g_connect_started = true;
    snprintf(g_host, sizeof(g_host), "%.*s", hostlen, hostname);
    g_port = port;
    if (g_block_connect) {
        usleep(100000);
        g_block_connect = false;
    }
    return 1;
}

int esp_tls_conn_new_async(const char *host, int hostlen, int port,
                           const esp_tls_cfg_t *cfg, esp_tls_t *tls)
{
    assert(cfg->non_block);
    g_connect_started = true;
    if (g_block_connect) { usleep(1000); return 0; }
    if (g_mode == 6) {
        int64_t step = (int64_t)cfg->timeout_ms * 1000;
        g_clock += step < 1000000 ? step : 1000000;
        return 0;
    }
    return esp_tls_conn_new_sync(host, hostlen, port, cfg, tls);
}

ssize_t esp_tls_conn_read(esp_tls_t *tls, void *data, size_t len)
{
    if (!tls || tls->closed) return 0;
    if (g_stall_upgrade) return ESP_TLS_ERR_SSL_WANT_READ;
    if (!tls->response[0]) {
        char challenge[61], accept[29];
        uint8_t digest[20];
        size_t bytes;
        const char *key = strstr(g_upgrade, "Sec-WebSocket-Key: ");
        assert(key);
        key += strlen("Sec-WebSocket-Key: ");
        snprintf(challenge, sizeof(challenge), "%.*s258EAFA5-E914-47DA-95CA-C5AB0DC85B11", 24, key);
        psa_hash_compute(PSA_ALG_SHA_1, (const uint8_t *)challenge, 60, digest, sizeof(digest), &bytes);
        mbedtls_base64_encode((uint8_t *)accept, sizeof(accept), &bytes, digest, sizeof(digest));
        snprintf(tls->response, sizeof(tls->response),
                 "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\nConnection: Upgrade\r\nSec-WebSocket-Accept: %s\r\n\r\n",
                 g_bad_accept ? "bad" : accept);
    }
    const char *response = tls->response;
    size_t response_len = strlen(response);
    if (!tls || tls->closed) return 0;
    if (tls->http_offset >= response_len) return ESP_TLS_ERR_SSL_WANT_READ;
    if (!len) return 0;
    ((uint8_t *)data)[0] = (uint8_t)response[tls->http_offset++];
    return 1;
}

ssize_t esp_tls_conn_write(esp_tls_t *tls, const void *data, size_t len)
{
    (void)tls; (void)data;
    return (ssize_t)len;
}

esp_err_t esp_tls_get_conn_sockfd(const esp_tls_t *tls, int *sockfd)
{
    (void)tls;
    if (sockfd) *sockfd = 42;
    return ESP_OK;
}

esp_err_t esp_crt_bundle_attach(void *cfg) { (void)cfg; return ESP_OK; }
void *heap_caps_malloc(size_t bytes, unsigned caps)
{
    if ((caps & MALLOC_CAP_SPIRAM) && g_reject_psram) return NULL;
    if ((caps & MALLOC_CAP_INTERNAL) && g_reject_internal) return NULL;
    void *p = malloc(bytes);
    if (!p) return NULL;
    pthread_mutex_lock(&g_heap_lock);
    unsigned i;
    for (i = 0; i < 256 && g_allocs[i].ptr; ++i) {}
    assert(i < 256);
    g_allocs[i] = (struct tracked_alloc){p, bytes, caps};
    if (caps & MALLOC_CAP_SPIRAM) ++g_psram_allocs;
    if (caps & MALLOC_CAP_INTERNAL) {
        g_internal_live += bytes;
        if (g_internal_live > g_internal_peak) g_internal_peak = g_internal_live;
        if (bytes > g_internal_max_alloc) g_internal_max_alloc = bytes;
    }
    pthread_mutex_unlock(&g_heap_lock);
    return p;
}
void heap_caps_free(void *ptr)
{
    if (!ptr) return;
    pthread_mutex_lock(&g_heap_lock);
    for (unsigned i = 0; i < 256; ++i) {
        if (g_allocs[i].ptr != ptr) continue;
        if (g_allocs[i].caps & MALLOC_CAP_INTERNAL) g_internal_live -= g_allocs[i].bytes;
        g_allocs[i] = (struct tracked_alloc){0};
        break;
    }
    pthread_mutex_unlock(&g_heap_lock);
    free(ptr);
}
size_t heap_caps_get_free_size(unsigned caps)
{
    return (caps & MALLOC_CAP_SPIRAM) ? g_psram_free : g_internal_free - g_internal_live;
}
size_t heap_caps_get_largest_free_block(unsigned caps)
{
    return (caps & MALLOC_CAP_SPIRAM) ? g_psram_largest : g_internal_largest;
}
int64_t esp_timer_get_time(void) { return g_clock; }
uint32_t esp_random(void)
{
    static uint32_t x = 0x87654321;
    x = x * 1664525u + 1013904223u;
    return x;
}
void esp_fill_random(void *buffer, size_t length)
{
    static uint32_t x = 0x12345678;
    uint8_t *p = buffer;
    while (length--) { x = x * 1664525u + 1013904223u; *p++ = (uint8_t)(x >> 24); }
}

bool muse_proxy_on(void) { return g_proxy_on; }
int muse_proxy_tls_connect(const char *hostname, int hostlen, int port,
                           const esp_tls_cfg_t *cfg, esp_tls_t *tls)
{
    (void)cfg; (void)hostname; (void)hostlen; (void)port; (void)tls;
    ++g_proxy_calls;
    return -1;
}

int lwip_fcntl(int fd, int cmd, int flags)
{
    (void)fd;
    if (cmd == F_GETFL) return 0;
    g_nonblock = (flags & O_NONBLOCK) != 0;
    return g_nonblock ? 0 : -1;
}

static void check_io_deadline(int64_t deadline)
{
    assert(deadline <= g_clock + (int64_t)IO_TIMEOUT_MS * 1000);
    if (s_active) assert(deadline <= s_active->deadline);
    g_last_io_deadline = deadline;
}

bool muse_ws_write_all(esp_tls_t *tls, const void *data, size_t bytes, int64_t deadline_us)
{
    check_io_deadline(deadline_us);
    (void)tls;
    size_t have = strlen(g_upgrade);
    if (have + bytes + 1 >= sizeof(g_upgrade)) return false;
    memcpy(g_upgrade + have, data, bytes);
    g_upgrade[have + bytes] = '\0';
    return true;
}

bool muse_ws_read_all(esp_tls_t *tls, void *data, size_t bytes, int64_t deadline_us)
{
    (void)tls; (void)data; (void)bytes; (void)deadline_us;
    return true;
}

bool muse_ws_send_frame(esp_tls_t *tls, uint8_t opcode, const void *payload,
                        size_t bytes, int64_t deadline_us)
{
    (void)tls; (void)opcode; (void)payload; (void)bytes; (void)deadline_us;
    return true;
}

bool muse_ws_send_text(esp_tls_t *tls, const char *data, size_t bytes, int64_t deadline_us)
{
    check_io_deadline(deadline_us);
    (void)tls;
    if (bytes >= sizeof(g_start)) return false;
    if (strstr(data, "\"action\":\"run-task\"")) {
        snprintf(g_start, sizeof(g_start), "%.*s", (int)bytes, data);
        task_event("task-started");
    } else if (strstr(data, "\"action\":\"continue-task\"")) {
        snprintf(g_continue, sizeof(g_continue), "%.*s", (int)bytes, data);
        if (g_mode == 1) task_event("task-failed");
    } else if (strstr(data, "\"action\":\"finish-task\"")) {
        if (g_audio_seen) g_bad_finish_order = true;
        snprintf(g_finish, sizeof(g_finish), "%.*s", (int)bytes, data);
        if (g_mode != 1 && g_mode != 2 && g_mode != 7) {
            emit_binary();
            task_event("task-finished");
        }
    }
    return true;
}

bool muse_ws_send_binary(esp_tls_t *tls, const void *payload, size_t bytes, int64_t deadline_us)
{
    (void)tls; (void)payload; (void)bytes; (void)deadline_us;
    return true;
}

bool muse_ws_send_ping(esp_tls_t *tls, int64_t deadline_us)
{
    (void)tls; (void)deadline_us;
    return true;
}

ssize_t muse_ws_recv_frame(esp_tls_t *tls, uint8_t *payload, size_t capacity, bool wait,
                           int64_t deadline_us, muse_ws_frame_t *frame)
{
    check_io_deadline(deadline_us);
    (void)tls; (void)wait;
    if (g_frame_head < g_frame_tail) {
        fake_frame_t *f = &g_frames[g_frame_head++];
        if (f->bytes > capacity) return -1;
        memcpy(payload, f->data, f->bytes);
        frame->opcode = f->opcode;
        frame->fin = f->fin;
        if (f->opcode == MUSE_WS_BINARY) g_audio_seen = true;
        return (ssize_t)f->bytes;
    }
    if (g_mode == 7) { g_clock = deadline_us; return -1; }
    if (g_mode == 2) {
        g_hold_seen = true;
        g_clock += 1000;
        usleep(1000);
        return MUSE_WS_CONTROL;
    }
    return MUSE_WS_NO_DATA;
}

ssize_t muse_ws_recv_slice(esp_tls_t *tls, muse_ws_rx_t *rx, uint8_t *payload,
                          size_t capacity, bool wait, int64_t deadline_us, muse_ws_slice_t *slice)
{
    (void)wait;
    check_io_deadline(deadline_us);
    if (rx->cancel && rx->cancel(rx->cancel_context)) return MUSE_WS_CANCELLED;
    if (g_frame_head < g_frame_tail) {
        fake_frame_t *f = &g_frames[g_frame_head];
        size_t n = f->bytes - tls->frame_offset;
        if (n > capacity) n = capacity;
        if (n > 257) n = 257; /* also slice within the caller's buffer */
        if (f->opcode != MUSE_WS_CONTINUATION && !tls->frame_offset) rx->message_opcode = f->opcode;
        *slice = (muse_ws_slice_t){ .opcode=f->opcode, .message_opcode=rx->message_opcode,
            .fin=f->fin, .frame_start=tls->frame_offset==0,
            .frame_complete=tls->frame_offset+n==f->bytes,
            .message_complete=f->fin && tls->frame_offset+n==f->bytes };
        memcpy(payload, f->data + tls->frame_offset, n);
        tls->frame_offset += n;
        if (slice->frame_complete) { tls->frame_offset=0; ++g_frame_head; }
        if (f->opcode == MUSE_WS_BINARY) g_audio_seen = true;
        return (ssize_t)n;
    }
    if (g_mode == 7) { g_clock = deadline_us; return -1; }
    if (g_mode == 2) {
        g_hold_seen = true;
        if (g_clock >= deadline_us) return -1;
        g_clock += 1000;
        usleep(1000);
        return MUSE_WS_CONTROL;
    }
    return MUSE_WS_NO_DATA;
}

void muse_device_config_get(muse_device_config_t *out) { *out = g_config; }

static QueueHandle_t create_queue(unsigned count, unsigned size, unsigned caps)
{
    struct fake_queue *q = heap_caps_malloc(sizeof(*q), caps);
    if (!q) return NULL;
    memset(q, 0, sizeof(*q));
    q->item_size = size;
    q->capacity = count;
    q->items = heap_caps_malloc(count * (size_t)size, caps);
    if (!q->items) { heap_caps_free(q); return NULL; }
    memset(q->items, 0, count * (size_t)size);
    pthread_mutex_init(&q->lock, NULL);
    return q;
}
QueueHandle_t xQueueCreate(unsigned count, unsigned size)
{
    return create_queue(count, size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
}
QueueHandle_t xQueueCreateWithCaps(unsigned count, unsigned size, unsigned caps)
{
    return create_queue(count, size, caps);
}

BaseType_t xQueueReceive(QueueHandle_t queue, void *out, TickType_t wait)
{
    (void)wait;
    if (!queue) return pdFALSE;
    pthread_mutex_lock(&queue->lock);
    if (!queue->count) {
        pthread_mutex_unlock(&queue->lock);
        return pdFALSE;
    }
    memcpy(out, (uint8_t *)queue->items + queue->head * queue->item_size, queue->item_size);
    memset((uint8_t *)queue->items + queue->head * queue->item_size, 0, queue->item_size);
    queue->head = (queue->head + 1) % queue->capacity;
    --queue->count;
    pthread_mutex_unlock(&queue->lock);
    return pdTRUE;
}

BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait)
{
    (void)wait;
    if (!queue) return pdFALSE;
    pthread_mutex_lock(&queue->lock);
    if (queue->count == queue->capacity) {
        pthread_mutex_unlock(&queue->lock);
        return pdFALSE;
    }
    memcpy((uint8_t *)queue->items + queue->tail * queue->item_size, item, queue->item_size);
    queue->tail = (queue->tail + 1) % queue->capacity;
    ++queue->count;
    pthread_mutex_unlock(&queue->lock);
    return pdTRUE;
}

unsigned uxQueueMessagesWaiting(QueueHandle_t queue)
{
    if (!queue) return 0;
    pthread_mutex_lock(&queue->lock);
    unsigned count = queue->count;
    pthread_mutex_unlock(&queue->lock);
    return count;
}

void vQueueDelete(QueueHandle_t queue)
{
    if (!queue) return;
    pthread_mutex_destroy(&queue->lock);
    heap_caps_free(queue->items);
    heap_caps_free(queue);
}

void vQueueDeleteWithCaps(QueueHandle_t queue)
{
    vQueueDelete(queue);
}

static void *thread_entry(void *arg);
static BaseType_t create_task(void *arg, unsigned stack, unsigned caps, void *handle)
{
    struct fake_task *task = calloc(1, sizeof(*task));
    assert(task);
    task->stack = heap_caps_malloc(stack, caps);
    if (!task->stack) { free(task); return pdFAIL; }
    task->arg = arg;
    pthread_mutex_init(&task->lock, NULL);
    pthread_cond_init(&task->cond, NULL);
    atomic_init(&task->state, eRunning);
    g_task_stack = stack;
    g_task_caps = caps;
    if (handle) *(TaskHandle_t *)handle = task;
    return pthread_create(&task->thread, NULL, thread_entry, task) == 0 ? pdPASS : pdFAIL;
}
BaseType_t xTaskCreate(void (*entry)(void *), const char *name, unsigned stack,
                       void *arg, unsigned priority, void *handle)
{
    (void)entry; (void)name; (void)priority;
    return create_task(arg, stack, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT, handle);
}

BaseType_t xTaskCreateWithCaps(void (*entry)(void *), const char *name, unsigned stack,
                               void *arg, unsigned priority, void *handle, unsigned caps)
{
    (void)entry; (void)name; (void)priority;
    return create_task(arg, stack, caps, handle);
}

eTaskState eTaskGetState(TaskHandle_t task) { return atomic_load(&task->state); }
void vTaskSuspend(TaskHandle_t task)
{
    assert(task == NULL);
    task = g_current_task;
    pthread_mutex_lock(&task->lock);
    atomic_store(&task->state, eSuspended);
    while (!task->deleted) pthread_cond_wait(&task->cond, &task->lock);
    pthread_mutex_unlock(&task->lock);
    pthread_exit(NULL);
}
void vTaskDeleteWithCaps(TaskHandle_t task)
{
    assert(eTaskGetState(task) == eSuspended);
    pthread_mutex_lock(&task->lock);
    task->deleted = true;
    pthread_cond_signal(&task->cond);
    pthread_mutex_unlock(&task->lock);
    pthread_join(task->thread, NULL);
    heap_caps_free(task->stack);
    pthread_mutex_destroy(&task->lock);
    pthread_cond_destroy(&task->cond);
    free(task);
    ++g_task_deletes;
}
unsigned uxTaskGetStackHighWaterMark(TaskHandle_t task) { (void)task; return 1024; }
void vTaskDelay(uint32_t ticks) { g_clock += (int64_t)ticks * 1000; usleep(100); }
static void *thread_entry(void *arg)
{
    g_current_task = arg;
    while (g_defer_worker) usleep(1000);
    worker(g_current_task->arg);
    return NULL;
}

static void configure(void)
{
    memset(&g_config, 0, sizeof(g_config));
    g_config.version = 2;
    g_config.segment_chars = 200;
    snprintf(g_config.endpoint, sizeof(g_config.endpoint),
             "wss://token-plan.maas.qianwenaiapi.com/api-ws/v1/inference");
    snprintf(g_config.model, sizeof(g_config.model), "qwen-audio-3.0-tts-plus");
    snprintf(g_config.voice, sizeof(g_config.voice), "longanhuan_v3.6");
    snprintf(g_config.api_key, sizeof(g_config.api_key), "sk-sp-test");
    g_clock = 0;
    g_mode = 0;
    g_proxy_on = false;
    reset_capture();
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    g_psram_free = g_psram_largest = 0;
    g_reject_psram = true;
#endif
}

static void drain_events(void)
{
    muse_qwen_tts_event_t event;
    while (muse_qwen_tts_poll_event(&event)) {}
}

static int wait_legacy(muse_tts_result_t *result)
{
    for (int i = 0; i < 5000 && !muse_qwen_tts_poll(result); ++i) usleep(1000);
    return result->error == ESP_OK || result->error == ESP_ERR_INVALID_RESPONSE ||
           result->error == ESP_ERR_TIMEOUT;
}

static int case_format(void)
{
    configure();
    g_proxy_on = true; /* Qwen must bypass the device proxy. */
    muse_tts_result_t result = { 0 };
    if (!muse_qwen_tts_submit(42, "say \\\"hello\\\"", strlen("say \\\"hello\\\"")) ||
        !wait_legacy(&result)) return 1;
    if (result.error != ESP_OK || result.bytes != strlen("MP3-SPEECH-DATA") ||
        memcmp(result.mp3, "MP3-SPEECH-DATA", result.bytes)) {
        fprintf(stderr, "format error=%d bytes=%zu detail=%s\n", result.error,
                result.bytes, result.detail);
        heap_caps_free(result.mp3);
        return 2;
    }
    if (!strstr(g_upgrade, "GET /api-ws/v1/inference HTTP/1.1") ||
        !strstr(g_upgrade, "Authorization: Bearer sk-sp-test") ||
        g_proxy_calls != 0 || !g_nonblock || strcmp(g_host, "token-plan.maas.qianwenaiapi.com") || g_port != 443) return 3;
    if (!strstr(g_start, "\"action\":\"run-task\"") ||
        !strstr(g_start, "\"streaming\":\"duplex\"") ||
        !strstr(g_start, "\"task_group\":\"audio\"") ||
        !strstr(g_start, "\"function\":\"SpeechSynthesizer\"") ||
        !strstr(g_start, "\"sample_rate\":22050") ||
        !strstr(g_start, "\"format\":\"mp3\"") ||
        !strstr(g_start, "\"enable_ssml\":true")) return 4;
    const char *id = strstr(g_start, "\"task_id\":\"");
    const char *id2 = strstr(g_continue, "\"task_id\":\"");
    const char *id3 = strstr(g_finish, "\"task_id\":\"");
    if (!id || !id2 || !id3 || strncmp(id, id2, 32) || strncmp(id, id3, 32)) return 5;
    if (g_bad_finish_order) return 6;
    if (g_task_stack != 16384) return 7;
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    if (g_task_caps != (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)) return 8;
#endif
    heap_caps_free(result.mp3);
    drain_events();
    return 0;
}

static int case_failure(void)
{
    configure();
    drain_events();
    g_mode = 1;
    muse_tts_result_t result = { 0 };
    if (!muse_qwen_tts_submit(43, "bad", 3) || !wait_legacy(&result)) return 1;
    if (result.error == ESP_OK || !strstr(result.detail, "InvalidParameter") ||
        !strstr(result.detail, "bad voice")) {
        fprintf(stderr, "failure error=%d detail=%s\n", result.error, result.detail);
        heap_caps_free(result.mp3);
        return 2;
    }
    heap_caps_free(result.mp3);
    drain_events();
    return 0;
}

static int case_stream(void)
{
    configure();
    drain_events();
    if (!muse_qwen_tts_submit_stream(44, "stream", 6)) return 1;
    muse_qwen_tts_event_t event = { 0 };
    bool started = false;
    for (int i = 0; i < 5000 && !started; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.type != MUSE_QWEN_TTS_EVENT_TASK_STARTED || event.generation != 44) return 2;
            started = true;
        } else usleep(1000);
    }
    if (!started) return 3;

    char audio[64] = { 0 };
    size_t total = 0;
    bool ended = false;
    for (int i = 0; i < 5000 && !ended; ++i) {
        uint8_t chunk[4];
        size_t bytes = 0;
        if (muse_qwen_tts_poll_audio(44, chunk, sizeof(chunk), &bytes, &ended)) {
            if (total + bytes > sizeof(audio)) return 4;
            memcpy(audio + total, chunk, bytes);
            total += bytes;
        } else usleep(1000);
    }
    if (!ended || total != strlen("MP3-SPEECH-DATA") || memcmp(audio, "MP3-SPEECH-DATA", total)) return 5;
    bool finished = false;
    for (int i = 0; i < 100 && !finished; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.type != MUSE_QWEN_TTS_EVENT_TASK_FINISHED || event.generation != 44) return 6;
            finished = true;
        }
    }
    if (!finished) return 7;
    muse_tts_result_t result = { 0 };
    if (!wait_legacy(&result) || result.error != ESP_OK || result.mp3 || result.bytes) return 8;
    drain_events();
    return 0;
}

static int case_bad_accept(void)
{
    configure();
    g_bad_accept = true;
    muse_tts_result_t result = { 0 };
    if (!muse_qwen_tts_submit(48, "bad", 3) || !wait_legacy(&result)) return 1;
    bool rejected = result.error != ESP_OK && strstr(result.detail, "ACCEPT INVALID");
    heap_caps_free(result.mp3);
    drain_events();
    return rejected ? 0 : 2;
}

static int case_cancel_connect_and_replace(void)
{
    configure();
    g_block_connect = true;
    if (!muse_qwen_tts_submit_stream(46, "old", 3)) return 1;
    for (int i = 0; i < 5000 && !g_connect_started; ++i) usleep(1000);
    if (!g_connect_started) return 2;
    if (!muse_qwen_tts_cancel(46)) return 3;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    g_block_connect = false;
#endif
    /* The old worker is still inside connect; the replacement must be queued
     * rather than rejected behind s_busy and must run after cancellation. */
    if (!muse_qwen_tts_submit_stream(47, "new", 3)) return 4;

    muse_qwen_tts_event_t event = { 0 };
    bool started = false;
    for (int i = 0; i < 5000 && !started; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.generation == 47 && event.type == MUSE_QWEN_TTS_EVENT_TASK_STARTED) {
                started = true;
            }
        } else {
            usleep(1000);
        }
    }
    if (!started) return 5;
    uint8_t audio[8];
    size_t bytes = 0;
    bool ended = false;
    for (int i = 0; i < 5000 && !ended; ++i) {
        if (!muse_qwen_tts_poll_audio(47, audio, sizeof(audio), &bytes, &ended)) usleep(1000);
    }
    if (!ended || bytes == 0) return 6;
    bool finished = false;
    for (int i = 0; i < 5000 && !finished; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.generation == 47 && event.type == MUSE_QWEN_TTS_EVENT_TASK_FINISHED) {
                finished = true;
            }
        } else {
            usleep(1000);
        }
    }
    return finished ? 0 : 7;
}

static int case_cancel(void)
{
    configure();
    drain_events();
    g_mode = 2;
    if (!muse_qwen_tts_submit_stream(45, "hold", 4)) return 1;
    for (int i = 0; i < 5000 && !g_hold_seen; ++i) usleep(1000);
    if (!g_hold_seen) return 2;
    if (!muse_qwen_tts_cancel(45)) return 3;
    uint64_t start = (uint64_t)g_clock;
    muse_qwen_tts_event_t event = { 0 };
    bool cancelled_event = false;
    for (int i = 0; i < 5000 && !cancelled_event; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.type == MUSE_QWEN_TTS_EVENT_CANCELLED && event.generation == 45) cancelled_event = true;
        } else usleep(1000);
    }
    if (!cancelled_event || (uint64_t)g_clock - start > 2000000u) return 4;
    uint8_t data[8]; size_t bytes = 0; bool ended = false;
    if (!muse_qwen_tts_poll_audio(45, data, sizeof(data), &bytes, &ended) ||
        bytes != 0 || !ended) return 5;
    muse_tts_result_t result = { 0 };
    if (!wait_legacy(&result) || result.error != ESP_ERR_TIMEOUT) return 6;
    drain_events();
    return 0;
}

static int case_memory_reject(void)
{
    configure();
    g_psram_free = 128u * 1024u;
    g_psram_largest = 64u * 1024u;
    g_reject_psram = true;
    if (muse_qwen_tts_submit_stream(49, "memory gate", 11)) return 1;
    if (g_connect_started || g_proxy_calls) return 2;
    return 0;
}

static int case_allocation_reject_and_reuse(void)
{
    configure();
    pthread_mutex_lock(&s_lock);
    bool worker_ready = ensure_worker_locked();
    pthread_mutex_unlock(&s_lock);
    if (!worker_ready) return 10;
    g_reject_psram = true;
    if (!muse_qwen_tts_submit_stream(50, "allocation reject", 17)) return 1;
    muse_qwen_tts_event_t event = { 0 };
    bool failed = false;
    for (int i = 0; i < 5000 && !failed; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.generation == 50 && event.type == MUSE_QWEN_TTS_EVENT_TASK_FAILED) {
                failed = true;
                if (event.error != ESP_ERR_NO_MEM) return 2;
            }
        } else {
            usleep(1000);
        }
    }
    if (!failed) return 3;
    g_reject_psram = false;
    g_mode = 2;
    if (!muse_qwen_tts_submit_stream(51, "reuse", 5)) return 4;
    bool started = false;
    for (int i = 0; i < 5000 && !started; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.generation == 51 && event.type == MUSE_QWEN_TTS_EVENT_TASK_STARTED) started = true;
        } else {
            usleep(1000);
        }
    }
    if (!started || !muse_qwen_tts_cancel(51)) return 5;
    bool cancelled_event = false;
    for (int i = 0; i < 5000 && !cancelled_event; ++i) {
        if (muse_qwen_tts_poll_event(&event)) {
            if (event.generation == 51 && event.type == MUSE_QWEN_TTS_EVENT_CANCELLED) cancelled_event = true;
        } else {
            usleep(1000);
        }
    }
    return cancelled_event ? 0 : 6;
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
static muse_qwen_tts_event_t g_terminal_event;
static bool wait_idle(void)
{
    for (unsigned i=0; i<5000; ++i) {
        if (!muse_qwen_tts_busy()) return true;
        usleep(1000);
    }
    return false;
}

static bool sink(const uint8_t *audio, size_t bytes, bool ended, int64_t deadline, void *context)
{
    uint32_t generation = *(uint32_t *)context;
    check_io_deadline(deadline);
    g_sink_entered = true;
    while (g_hold_sink && !muse_qwen_tts_is_cancelled(generation) && esp_timer_get_time()<deadline) vTaskDelay(1);
    if (muse_qwen_tts_is_cancelled(generation) || esp_timer_get_time()>=deadline) return false;
    if (ended) {
        assert(!audio && !bytes && !g_sink_flushed);
        assert(!muse_qwen_tts_network_done(generation));
        g_sink_flushed = true;
    } else {
        assert(audio && bytes && !g_sink_flushed);
        if (g_mode==3 || g_mode==5) for(size_t i=0;i<bytes;++i) assert(audio[i]==(uint8_t)(g_sink_bytes+i));
        g_sink_bytes+=bytes;
    }
    return true;
}
static bool wait_terminal(uint32_t generation, muse_qwen_tts_event_type_t type)
{
    muse_qwen_tts_event_t event;
    for(unsigned i=0;i<5000;++i) {
        if(muse_qwen_tts_poll_event(&event)) {
            if(event.generation==generation && event.type!=MUSE_QWEN_TTS_EVENT_TASK_STARTED) {
                g_terminal_event=event;
                return event.type==type;
            }
        } else usleep(1000);
    }
    return false;
}
static bool submit_sink_retry(uint32_t *generation)
{
    for(unsigned i=0;i<5000;++i) {
        if(muse_qwen_tts_submit_sink(*generation,"safe",4,sink,generation)) return true;
        (void)muse_qwen_tts_busy();
        usleep(1000);
    }
    return false;
}
static int case_c3_sink(void)
{
    configure(); g_mode=3;
    uint32_t gen=601;
    if(!muse_qwen_tts_submit_sink(gen,"stream",6,sink,&gen)) return 1;
    if(!wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FINISHED) || !g_sink_flushed || g_sink_bytes!=10000) return 2;
    if(!muse_qwen_tts_network_done(gen) || muse_qwen_tts_network_done(gen+1)) return 3;
    if(!wait_idle() || g_task_deletes!=1 || s_worker_started) return 4;
    if(g_psram_allocs || g_task_stack!=16384 || g_task_caps!=(MALLOC_CAP_INTERNAL|MALLOC_CAP_8BIT)) return 5;
    if(g_internal_peak>80u*1024u || g_internal_max_alloc>16384 || g_internal_live>2048) return 6;
    if(s_audio_pool || !strstr(g_start,"\"format\":\"pcm\"") || !strstr(g_start,"\"sample_rate\":16000")) return 7;
    if(!g_last_io_deadline || strstr(g_upgrade,"dGhlIHNhbXBsZSBub25jZQ==")) return 8;
    size_t persistent=g_internal_live;
    for(unsigned round=0;round<3;++round) {
        ++gen; g_sink_flushed=false; g_sink_bytes=0;
        if(!submit_sink_retry(&gen) || !wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FINISHED) || !wait_idle()) return 9;
        if(g_sink_bytes!=10000 || !g_sink_flushed || uxQueueMessagesWaiting(s_results)!=0 ||
           g_internal_live!=persistent) return 10;
    }
    if(g_task_deletes!=4) return 11;
    printf("C3 peak_internal=%zu persistent_internal=%zu largest_alloc=%zu TLS_reserve=49152\n",g_internal_peak,g_internal_live,g_internal_max_alloc);
    return 0;
}
static int case_c3_memory(void)
{
    configure(); uint32_t gen=610;
    if(muse_qwen_tts_submit(gen,"legacy",6)) return 1;
    g_internal_free=64u*1024u;
    if(muse_qwen_tts_submit_sink(gen,"free",4,sink,&gen) || g_connect_started || g_task_stack) return 2;
    g_internal_free=128u*1024u; g_internal_largest=QWEN_INTERNAL_LARGEST-1;
    if(muse_qwen_tts_submit_sink(gen,"largest",7,sink,&gen) || g_task_stack) return 3;
    g_internal_largest=48u*1024u;
    if(!muse_qwen_tts_submit_sink(gen,"fits",4,sink,&gen) || !wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FINISHED)) return 4;
    return wait_idle() && !g_psram_allocs ? 0:5;
}
static int case_c3_network_done(void)
{
    configure();
    if(!muse_qwen_tts_submit_stream(620,"queue",5)) return 1;
    for(unsigned i=0;i<5000 && !muse_qwen_tts_network_done(620);++i) usleep(1000);
    if(!muse_qwen_tts_network_done(620)) return 2;
    muse_qwen_tts_event_t event;
    while(muse_qwen_tts_poll_event(&event)) if(event.type==MUSE_QWEN_TTS_EVENT_TASK_FINISHED) return 3;
    if(!wait_idle() || g_task_deletes!=1 || !s_audio_pool) return 4;
    uint8_t audio[3]; size_t total=0,bytes; bool ended=false;
    while(!ended) {
        if(!muse_qwen_tts_poll_audio(620,audio,sizeof(audio),&bytes,&ended)) return 5;
        total+=bytes;
    }
    if(total!=15 || s_audio_pool || !wait_terminal(620,MUSE_QWEN_TTS_EVENT_TASK_FINISHED)) return 6;
    return 0;
}
static int case_c3_cancel_backpressure(void)
{
    configure(); g_mode=5;
    if(!muse_qwen_tts_submit_stream(630,"pressure",8)) return 1;
    bool full=false;
    for(unsigned i=0;i<5000 && !full;++i) {
        pthread_mutex_lock(&s_lock);
        full=s_audio && uxQueueMessagesWaiting(s_audio)==MUSE_QWEN_TTS_AUDIO_CHUNKS;
        pthread_mutex_unlock(&s_lock);
        if(!full) usleep(1000);
    }
    if(!full || !muse_qwen_tts_cancel(630) || !muse_qwen_tts_cancel(630)) return 2;
    if(!wait_terminal(630,MUSE_QWEN_TTS_EVENT_CANCELLED) || !wait_idle()) return 3;
    if(muse_qwen_tts_submit_stream(630,"stale",5)) return 4;
    muse_qwen_tts_event_t event;
    while(muse_qwen_tts_poll_event(&event)) if(event.generation==630 && event.type==MUSE_QWEN_TTS_EVENT_CANCELLED) return 5;
    uint32_t gen=631; g_mode=0;
    if(!submit_sink_retry(&gen) || !wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FINISHED) || !wait_idle()) return 6;
    return g_sink_flushed && !s_audio_pool && g_task_deletes==2 ? 0:7;
}
static int case_c3_cancel_sink(void)
{
    configure(); g_hold_sink=true; uint32_t gen=640;
    if(!muse_qwen_tts_submit_sink(gen,"hold",4,sink,&gen)) return 1;
    for(unsigned i=0;i<5000 && !g_sink_entered;++i) usleep(1000);
    if(!g_sink_entered || !muse_qwen_tts_busy() || muse_qwen_tts_network_done(gen)) return 2;
    if(!muse_qwen_tts_cancel(gen) || !wait_terminal(gen,MUSE_QWEN_TTS_EVENT_CANCELLED) || !wait_idle() || g_sink_flushed) return 3;
    g_hold_sink=false; g_sink_entered=false; gen=641;
    if(!submit_sink_retry(&gen) || !wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FINISHED) || !wait_idle()) return 4;
    return g_sink_flushed ? 0:5;
}
static int case_c3_overflow(void)
{
    configure(); g_mode=4; uint32_t gen=650;
    if(!muse_qwen_tts_submit_sink(gen,"overflow",8,sink,&gen)) return 1;
    if(!wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FAILED) || !wait_idle() || g_sink_flushed) return 2;
    muse_tts_result_t result={0};
    if(muse_qwen_tts_poll(&result) || !strstr(g_terminal_event.detail,"RESPONSE TOO LARGE")) return 3;
    return g_internal_peak<80u*1024u && !g_psram_allocs ? 0:4;
}
static int case_c3_queued_timeout(void)
{
    configure(); g_defer_worker=true; uint32_t gen=660;
    if(!muse_qwen_tts_submit_sink(gen,"queued",6,sink,&gen) || muse_qwen_tts_network_done(gen)) return 1;
    g_clock=MUSE_QWEN_TTS_JOB_TIMEOUT_US+1;
    g_defer_worker=false;
    if(!wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FAILED) || !wait_idle() || g_connect_started) return 2;
    muse_tts_result_t result={0};
    if(muse_qwen_tts_poll(&result) || g_terminal_event.error!=ESP_ERR_TIMEOUT ||
       !strstr(g_terminal_event.detail,"QUEUED JOB")) return 3;
    return 0;
}
static int case_c3_io_timeout(int mode)
{
    configure(); uint32_t gen=670;
    g_mode=mode; g_stall_upgrade=mode==8;
    if(!muse_qwen_tts_submit_sink(gen,"timeout",7,sink,&gen)) return 1;
    if(!wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FAILED) || !wait_idle()) return 2;
    if(g_clock<(int64_t)IO_TIMEOUT_MS*1000 || g_clock>(int64_t)IO_TIMEOUT_MS*1000+1000 || g_sink_flushed) return 3;
    return 0;
}
static int case_c3_backpressure_timeout(void)
{
    configure(); g_mode=5;
    if(!muse_qwen_tts_submit_stream(680,"blocked",7)) return 1;
    if(!wait_terminal(680,MUSE_QWEN_TTS_EVENT_TASK_FAILED) || !wait_idle()) return 2;
    if(g_clock<(int64_t)IO_TIMEOUT_MS*1000 || g_clock>(int64_t)IO_TIMEOUT_MS*1000+1000) return 3;
    muse_tts_result_t result={0};
    if(!muse_qwen_tts_poll(&result) || !strstr(result.detail,"BACKPRESSURE TIMEOUT")) return 4;
    return !s_audio_pool && g_internal_live<2048 ? 0:5;
}
static int case_c3_allocation_recovery(void)
{
    configure(); g_defer_worker=true; uint32_t gen=690;
    if(!muse_qwen_tts_submit_sink(gen,"reject",6,sink,&gen)) return 1;
    g_reject_internal=true; g_defer_worker=false;
    if(!wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FAILED) || !wait_idle()) return 2;
    g_reject_internal=false; gen=691;
    if(!submit_sink_retry(&gen) || !wait_terminal(gen,MUSE_QWEN_TTS_EVENT_TASK_FINISHED) || !wait_idle()) return 3;
    return g_task_deletes==2 && !g_psram_allocs ? 0:4;
}

#endif

int main(int argc, char **argv)
{
    if (argc != 2) return 99;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (!strcmp(argv[1], "c3-sink")) return case_c3_sink();
    if (!strcmp(argv[1], "c3-memory")) return case_c3_memory();
    if (!strcmp(argv[1], "c3-network-done")) return case_c3_network_done();
    if (!strcmp(argv[1], "c3-cancel-backpressure")) return case_c3_cancel_backpressure();
    if (!strcmp(argv[1], "c3-cancel-sink")) return case_c3_cancel_sink();
    if (!strcmp(argv[1], "c3-overflow")) return case_c3_overflow();
    if (!strcmp(argv[1], "c3-queued-timeout")) return case_c3_queued_timeout();
    if (!strcmp(argv[1], "c3-connect-timeout")) return case_c3_io_timeout(6);
    if (!strcmp(argv[1], "c3-read-timeout")) return case_c3_io_timeout(7);
    if (!strcmp(argv[1], "c3-upgrade-timeout")) return case_c3_io_timeout(8);
    if (!strcmp(argv[1], "c3-backpressure-timeout")) return case_c3_backpressure_timeout();
    if (!strcmp(argv[1], "c3-allocation-recovery")) return case_c3_allocation_recovery();
#endif
    if (!strcmp(argv[1], "format")) return case_format();
    if (!strcmp(argv[1], "failure")) return case_failure();
    if (!strcmp(argv[1], "bad-accept")) return case_bad_accept();
    if (!strcmp(argv[1], "stream")) return case_stream();
    if (!strcmp(argv[1], "cancel")) return case_cancel();
    if (!strcmp(argv[1], "cancel-connect")) return case_cancel_connect_and_replace();
    if (!strcmp(argv[1], "memory-reject")) return case_memory_reject();
    if (!strcmp(argv[1], "allocation-reject")) return case_allocation_reject_and_reuse();
    return 98;
}
