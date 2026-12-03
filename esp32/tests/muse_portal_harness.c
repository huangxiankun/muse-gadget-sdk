/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <setjmp.h>
#include <sched.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host_compat.h"
#include "cJSON.h"
#include "muse_portal.h"
#include "muse_portal_auth.h"
#include "muse_device_config.h"
#include "muse_diy.h"
#include "muse_proxy.h"
#include "muse_settings.h"
#include "muse_wifi.h"
#include "secure_random.h"

/* A radio for secure_random(): the harness' host has none. */
bool secure_random_radio_on(void) { return true; }
bool secure_random_ready(void) { return true; }
bool secure_random(void *out, size_t n) { memset(out, 0x5a, n); return true; }

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(3); } } while (0)
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
static int64_t now_us = 1000000;
static int64_t esp_timer_get_time(void) { return now_us; }
static unsigned rng = 123450;
static uint32_t esp_random(void) { return ++rng; }
static void esp_fill_random(void *out, size_t n)
{ for (size_t i = 0; i < n; i++) ((uint8_t *)out)[i] = (uint8_t)++rng; }
static const char *esp_err_to_name(esp_err_t err)
{
    switch (err) {
        case ESP_OK: return "ESP_OK";
        case ESP_ERR_INVALID_ARG: return "ESP_ERR_INVALID_ARG";
        case ESP_ERR_INVALID_STATE: return "ESP_ERR_INVALID_STATE";
        case ESP_ERR_TIMEOUT: return "ESP_ERR_TIMEOUT";
        case ESP_ERR_NOT_SUPPORTED: return "ESP_ERR_NOT_SUPPORTED";
        default: return "ESP_FAIL";
    }
}

/* Keep real pthread mutual exclusion; track the exact lock used by production
 * for short portal state/config operations. Finish deliberately asserts that
 * the expensive path runs after s_lock is released. */
static pthread_mutex_t s_lock;
static pthread_mutex_t *held_mutex;
static unsigned lock_depth, abort_calls, config_writes, proxy_writes, wifi_writes, diy_writes;
static int tracked_lock(pthread_mutex_t *mutex)
{
    if (mutex != &s_lock) return pthread_mutex_lock(mutex);
    CHECK(!lock_depth);
    int err = pthread_mutex_lock(mutex);
    CHECK(!err);
    held_mutex = mutex;
    lock_depth++;
    return err;
}
static int tracked_unlock(pthread_mutex_t *mutex)
{
    if (mutex != &s_lock) return pthread_mutex_unlock(mutex);
    CHECK(lock_depth == 1 && held_mutex == mutex);
    lock_depth--;
    held_mutex = NULL;
    return pthread_mutex_unlock(mutex);
}
static void assert_portal_locked(void);

static muse_device_config_t config = {
    .version = 5, .segment_chars = 96, .tts_enabled = true,
    .endpoint = "https://example.test/tts", .model = "model", .voice = "voice",
    .api_key = "SENTINEL_PRIVATE_API_KEY", .actions = {-1, -1, -1, -1, -1, -1, -1, -1}
};
static muse_proxy_config_t proxy = {
    .on = true, .host = "proxy.example.test", .port = 1080, .auth = true,
    .username = "public-name", .password = "SENTINEL_PRIVATE_PROXY_PASSWORD"
};
static bool ble_on, wifi_on, wifi_connected;
static unsigned ble_enables, ble_disables;
static char saved_ssid[MUSE_SSID_MAX + 1] = "private-network";
static char saved_password[MUSE_PASS_MAX + 1] = "SENTINEL_PRIVATE_WIFI_PASSWORD";
void muse_device_config_get(muse_device_config_t *out) { *out = config; }
esp_err_t muse_device_config_set(const muse_device_config_t *in)
{ assert_portal_locked(); config_writes++; config = *in; return ESP_OK; }
void muse_proxy_get_config(muse_proxy_config_t *out) { *out = proxy; }
esp_err_t muse_proxy_set_config(const muse_proxy_config_t *in)
{ assert_portal_locked(); proxy_writes++; proxy = *in; return ESP_OK; }
bool muse_settings_ble_on(void) { return ble_on; }
void muse_settings_set_ble_on(bool on)
{ ble_on = on; if (on) ble_enables++; else ble_disables++; }
void muse_settings_set_wifi_on(bool on) { assert_portal_locked(); wifi_on = on; }
void muse_settings_set_wifi(const char *ssid, const char *password)
{
    assert_portal_locked(); wifi_writes++;
    strlcpy(saved_ssid, ssid, sizeof(saved_ssid));
    strlcpy(saved_password, password, sizeof(saved_password));
}
void muse_wifi_status(muse_wifi_status_t *out)
{
    memset(out, 0, sizeof(*out));
    strlcpy(out->ssid, saved_ssid, sizeof(out->ssid));
    strlcpy(out->ip, "192.168.4.2", sizeof(out->ip));
}
bool muse_wifi_connected(void) { return wifi_connected; }
void muse_wifi_apply(void) { assert_portal_locked(); }
#if CONFIG_MUSE_DIY
bool muse_diy_present(unsigned slot) { return slot == 3; }
static uint64_t diy_owner;
static bool finish_disconnect, finish_timeout;
static void (*finish_hook)(void);
esp_err_t muse_diy_begin_owned(unsigned slot, size_t bytes, const char *hash, uint64_t owner)
{
    assert_portal_locked(); CHECK(slot < 16 && bytes && hash && owner); diy_writes++;
    diy_owner = owner;
    return ESP_OK;
}
esp_err_t muse_diy_begin(unsigned slot, size_t bytes, const char *hash)
{ return muse_diy_begin_owned(slot, bytes, hash, 1); }
esp_err_t muse_diy_chunk(size_t offset, const void *data, size_t bytes)
{ assert_portal_locked(); (void)offset; CHECK(data && bytes <= 2048); diy_writes++; return ESP_OK; }
esp_err_t muse_diy_finish_owned(uint64_t owner, muse_diy_finish_cancel_fn cancelled,
                                muse_diy_finish_commit_fn commit, void *context)
{
    CHECK(!lock_depth && owner == diy_owner);
    diy_writes++;
    if (finish_hook) {
        void (*hook)(void) = finish_hook;
        finish_hook = NULL;
        hook();
    }
    if (finish_disconnect) {
        finish_disconnect = false;
        muse_portal_ble_disconnected(UINT16_MAX);
    }
    if (finish_timeout) {
        finish_timeout = false;
        now_us += 60000001;
    }
    if (cancelled && cancelled(context)) return ESP_ERR_INVALID_STATE;
    if (commit && !commit(context)) return ESP_ERR_INVALID_STATE;
    diy_owner = 0;
    return ESP_OK;
}
esp_err_t muse_diy_finish(void)
{ return muse_diy_finish_owned(0, NULL, NULL, NULL); }
void muse_diy_abort(void)
{
    if (lock_depth) assert_portal_locked();
    abort_calls++; diy_owner = 0;
}
esp_err_t muse_diy_delete(unsigned slot)
{ assert_portal_locked(); CHECK(slot < 16); diy_writes++; return ESP_OK; }
static int mbedtls_base64_decode(uint8_t *out, size_t cap, size_t *written, const uint8_t *src, size_t n)
{
    /* Only the known valid fixture is decoded; this test is not a codec test. */
    if (n != 4 || memcmp(src, "YWJj", 4) || cap < 3) return -1;
    memcpy(out, "abc", 3); *written = 3;
    return 0;
}

#endif

/* Execute the unchanged infinite task loops until their next blocking point. */
typedef struct { unsigned cap, size, count, head; unsigned char items[2][1024]; } fake_queue_t;
typedef fake_queue_t *QueueHandle_t;
static fake_queue_t queue;
static jmp_buf task_boundary;
static bool running_task;
static void (*worker_entry)(void *), (*supervisor_entry)(void *);
#define pdPASS 1
#define pdTRUE 1
#define portMAX_DELAY UINT32_MAX
#define pdMS_TO_TICKS(n) (n)
#define MUSE_BIG_CAPS 0x42
#define MALLOC_CAP_INTERNAL 0x01
#define PORTAL_SCRIPT_CSP_HASH "'sha256-host-test-script'"
#define PORTAL_STYLE_CSP_HASH "'sha256-host-test-style'"
#define MALLOC_CAP_SPIRAM 0x02
#define MALLOC_CAP_8BIT 0x04
typedef void *TaskHandle_t;
typedef int BaseType_t;
static unsigned fail_queue_create_at, fail_task_create_at, queue_create_count, task_create_count;
static unsigned queue_delete_caps_count, task_delete_caps_count;
static size_t free_heap = 256 * 1024, largest_heap = 64 * 1024;
static size_t __attribute__((unused)) heap_caps_get_free_size(unsigned caps) { (void)caps; return free_heap; }
static size_t __attribute__((unused)) heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return largest_heap; }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
enum { MUSE_RESOURCE_PORTAL = 1, MUSE_RESOURCE_TTS };
static int resource_owner;
static bool voice_busy;
static bool muse_voice_busy(void) { return voice_busy; }
static bool muse_link_ble_started(void) { return ble_on || resource_owner == MUSE_RESOURCE_PORTAL; }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static bool pause_blocked, pause_requested, pause_reclaims_heap;
static unsigned pause_steps, resume_steps;
static bool muse_link_portal_suspend(void) {
    pause_requested = true; pause_steps++;
    if (pause_blocked) return false;
    if (pause_reclaims_heap) { free_heap = 100 * 1024; largest_heap = 38 * 1024; }
    return true;
}
static void muse_link_portal_resume(void) { pause_requested = false; resume_steps++; }
#endif
static bool muse_resource_acquire(int owner)
{ if (resource_owner) return false; resource_owner = owner; return true; }
static void muse_resource_release(int owner)
{ CHECK(owner == resource_owner); resource_owner = 0; }
#endif
static QueueHandle_t xQueueCreateWithCaps(unsigned cap, unsigned size, unsigned caps)
{ CHECK(caps == MUSE_BIG_CAPS); if (++queue_create_count == fail_queue_create_at) return NULL; queue.cap = cap; queue.size = size; return &queue; }
static void vQueueDeleteWithCaps(QueueHandle_t q) { CHECK(q == &queue); queue_delete_caps_count++; memset(q, 0, sizeof(*q)); }
static int xTaskCreateWithCaps(void (*entry)(void *), const char *name, unsigned stack, void *arg, unsigned pri, TaskHandle_t *task, unsigned caps)
{
    CHECK(task);
    if (!strcmp(name, "diy_finish")) {
        CHECK(caps == (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) && arg && pri == 2 && stack == 8192);
        if (++task_create_count == fail_task_create_at) return 0;
        *task = (void *)(uintptr_t)task_create_count;
        entry(arg); /* Host scheduler runs this low-priority job at its boundary. */
        return pdPASS;
    }
    CHECK(caps == MUSE_BIG_CAPS && !arg && pri == 3);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    CHECK(stack == 8192);
#else
    CHECK(stack == (!strcmp(name, "config_window") ? 4096 : 8192));
#endif
    if (++task_create_count == fail_task_create_at) return 0;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (stack > largest_heap) return 0;
#endif
    *task = (void *)(uintptr_t)task_create_count;
    if (!strcmp(name, "config_ble")) worker_entry = entry;
    else { CHECK(!strcmp(name, "config_window")); supervisor_entry = entry; }
    return pdPASS;
}
static void vTaskDeleteWithCaps(TaskHandle_t task) {
    if (task) task_delete_caps_count++;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    else { CHECK(running_task && !lock_depth); task_delete_caps_count++; longjmp(task_boundary, 1); }
#endif
}
static int xQueueSend(QueueHandle_t q, const void *item, unsigned wait)
{
    CHECK(q == &queue && wait == 0);
    assert_portal_locked();
    if (q->count == q->cap) return 0;
    memcpy(q->items[(q->head + q->count) % q->cap], item, q->size); q->count++;
    return pdTRUE;
}
static int xQueueReceive(QueueHandle_t q, void *out, unsigned wait)
{
    CHECK(q == &queue && wait ==
#if CONFIG_MUSE_BOARD_AI_PASSPORT
          pdMS_TO_TICKS(100)
#else
          portMAX_DELAY
#endif
          && running_task && !lock_depth);
    if (!q->count) longjmp(task_boundary, 1);
    memcpy(out, q->items[q->head], q->size); q->count--; q->head = (q->head + 1) % q->cap;
    return pdTRUE;
}
static void vTaskDelay(unsigned ms)
{ CHECK(ms == 100 && running_task && !lock_depth); longjmp(task_boundary, 1); }
static void run_task(void (*entry)(void *))
{
    CHECK(entry && !running_task && !lock_depth);
    running_task = true;
    if (!setjmp(task_boundary)) entry(NULL);
    running_task = false;
    CHECK(!lock_depth);
}

/* Fake request/response transport, with real api() parsing/auth/dispatch. */
typedef void *httpd_handle_t;
typedef struct {
    size_t content_len, received, recv_chunk;
    const char *body, *type, *origin, *host;
    int status, header_count;
    char response[16384], response_type[48];
} httpd_req_t;
enum { HTTPD_400_BAD_REQUEST = 400, HTTPD_403_FORBIDDEN = 403, HTTPD_500_INTERNAL_SERVER_ERROR = 500 };
static esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *name, const char *value)
{ CHECK(name && value); req->header_count++; return ESP_OK; }
static esp_err_t httpd_resp_set_type(httpd_req_t *req, const char *type)
{ strlcpy(req->response_type, type, sizeof(req->response_type)); return ESP_OK; }
static esp_err_t httpd_resp_sendstr(httpd_req_t *req, const char *body)
{ req->status = 200; strlcpy(req->response, body, sizeof(req->response)); return ESP_OK; }
static esp_err_t httpd_resp_send_err(httpd_req_t *req, int status, const char *message)
{ req->status = status; strlcpy(req->response, message, sizeof(req->response)); return ESP_FAIL; }
static const char *request_header(httpd_req_t *req, const char *name)
{
    if (!strcmp(name, "Content-Type")) return req->type;
    if (!strcmp(name, "Origin")) return req->origin;
    if (!strcmp(name, "Host")) return req->host;
    CHECK(false); return NULL;
}
static size_t httpd_req_get_hdr_value_len(httpd_req_t *req, const char *name)
{ const char *value = request_header(req, name); return value ? strlen(value) : 0; }
static esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *req, const char *name, char *out, size_t cap)
{
    const char *value = request_header(req, name);
    if (!value || strlen(value) >= cap) return ESP_FAIL;
    strlcpy(out, value, cap); return ESP_OK;
}
static int httpd_req_recv(httpd_req_t *req, char *out, size_t cap)
{
    size_t n = strlen(req->body) - req->received;
    if (n > cap) n = cap;
    if (req->recv_chunk && n > req->recv_chunk) n = req->recv_chunk;
    memcpy(out, req->body + req->received, n); req->received += n;
    return (int)n;
}
static unsigned http_starts, http_stops;
static esp_err_t http_start_error;
static bool check_cleanup_barrier;
static esp_err_t start_http(void);
static void stop_http(void);
static esp_err_t httpd_ssl_stop(httpd_handle_t handle)
{
    CHECK(handle && !lock_depth);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    CHECK(resource_owner == MUSE_RESOURCE_PORTAL);
#endif
    if (check_cleanup_barrier) {
        char pin[8];
        CHECK(!muse_portal_status(pin, sizeof(pin), NULL));
    }
    http_stops++;
    return ESP_OK;
}

#define pthread_mutex_lock tracked_lock
#define pthread_mutex_unlock tracked_unlock
/* MUSE_PORTAL_PRODUCTION */
#undef pthread_mutex_lock
#undef pthread_mutex_unlock

static void assert_portal_locked(void)
{ CHECK(lock_depth == 1 && held_mutex == &s_lock); }
static esp_err_t start_http(void)
{
    CHECK(!lock_depth);
    http_starts++;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    if (free_heap < PORTAL_HTTPS_FREE_MIN || largest_heap < PORTAL_HTTPS_BLOCK_MIN)
        return ESP_ERR_NO_MEM;
#endif
    if (http_start_error == ESP_OK) s_http = (void *)1;
    return http_start_error;
}
static void stop_http(void)
{
    httpd_handle_t http = s_http;
    s_http = NULL;
    if (http) httpd_ssl_stop(http);
}

static void portal_step(void)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    muse_portal_prepare_worker();
    if (!s_supervisor_task) return;
#endif
    run_task(supervisor_entry);
}

static cJSON *http_request(const char *body, const char *type, const char *origin, int *status)
{
    httpd_req_t req = { .content_len = strlen(body), .body = body, .type = type, .origin = origin,
                       .host = "device.test", .recv_chunk = 7 };
    api(&req);
    CHECK(req.header_count >= 5 && !lock_depth);
    if (status) *status = req.status;
    return cJSON_Parse(req.response);
}
static cJSON *http_json(cJSON *o)
{
    char *body = cJSON_PrintUnformatted(o);
    CHECK(body); cJSON_Delete(o);
    int status;
    cJSON *r = http_request(body, "application/json", "https://device.test", &status);
    cJSON_free(body); CHECK(status == 200 && r); return r;
}
static bool response_ok(cJSON *r)
{ CHECK(r); bool ok = cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(r, "ok")); cJSON_Delete(r); return ok; }
static char session_token[33], physical_pin[7];
static cJSON *operation(const char *op)
{
    cJSON *o = cJSON_CreateObject();
    cJSON_AddStringToObject(o, "op", op);
    cJSON_AddStringToObject(o, "token", session_token);
    return o;
}
#if CONFIG_MUSE_DIY
static volatile bool close_done;
static pthread_t close_thread;
static void *close_request(void *unused)
{
    (void)unused;
    CHECK(response_ok(http_json(operation("close"))));
    __atomic_store_n(&close_done, true, __ATOMIC_RELEASE);
    return NULL;
}
static void close_hook(void)
{
    __atomic_store_n(&close_done, false, __ATOMIC_RELEASE);
    CHECK(!pthread_create(&close_thread, NULL, close_request, NULL));
    while (!__atomic_load_n(&close_done, __ATOMIC_ACQUIRE)) sched_yield();
    CHECK(!pthread_join(close_thread, NULL));
}
#endif
static void physical_open(void)
{
    CHECK(muse_portal_open() == ESP_OK);
    unsigned remaining;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    CHECK(muse_portal_status(physical_pin, sizeof(physical_pin), &remaining));
    CHECK(!physical_pin[0] && !remaining);
    wifi_connected = true;
    portal_step();
#endif
    CHECK(muse_portal_status(physical_pin, sizeof(physical_pin), &remaining));
    CHECK(strlen(physical_pin) == 6 && remaining == 60);
}
static void http_login(void)
{
    cJSON *o = operation("login"); cJSON_AddStringToObject(o, "pin", physical_pin);
    cJSON *r = http_json(o);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "ok")));
    const char *token = str(r, "token"); CHECK(token && strlen(token) == 32);
    strlcpy(session_token, token, sizeof(session_token)); cJSON_Delete(r);
}
static void start_session(void) { CHECK(muse_portal_init() == ESP_OK); physical_open(); http_login(); }
static bool ble_enqueue(uint16_t connection, cJSON *o)
{
    char *body = cJSON_PrintUnformatted(o); CHECK(body); cJSON_Delete(o);
    bool ok = muse_portal_ble_write(connection, body, strlen(body)); cJSON_free(body);
    return ok;
}
typedef struct { uint32_t sequence, total, offset; char body[16384]; } reply_t;
static reply_t ble_reply(uint16_t connection, size_t cap)
{
    uint8_t bytes[16396] = {0};
    CHECK(cap <= sizeof(bytes));
    size_t n = muse_portal_ble_read(connection, bytes, cap);
    reply_t r = {0};
    if (n) {
        CHECK(n >= 12); memcpy(&r.sequence, bytes, 4); memcpy(&r.total, bytes + 4, 4); memcpy(&r.offset, bytes + 8, 4);
        memcpy(r.body, bytes + 12, n - 12);
    }
    return r;
}
static void ble_login(uint16_t connection)
{
    cJSON *o = operation("login"); cJSON_AddStringToObject(o, "pin", physical_pin);
    CHECK(ble_enqueue(connection, o)); run_task(worker_entry);
    reply_t reply = ble_reply(connection, 4096);
    cJSON *r = cJSON_Parse(reply.body); CHECK(r);
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(r, "ok")));
    strlcpy(session_token, str(r, "token"), sizeof(session_token)); cJSON_Delete(r);
}
static void no_secrets(cJSON *r)
{
    CHECK(r);
    char *body = cJSON_PrintUnformatted(r); CHECK(body);
    CHECK(!strstr(body, "SENTINEL_PRIVATE_") && !strstr(body, "\"api_key\":") && !strstr(body, "\"password\":"));
    cJSON_free(body);
}

static void test_init_failures(void)
{
    fail_queue_create_at = 1; queue_create_count = task_create_count = 0;
    CHECK(muse_portal_init() == ESP_ERR_NO_MEM);
    fail_queue_create_at = 0; fail_task_create_at = 1; queue_create_count = task_create_count = 0;
    CHECK(muse_portal_init() == ESP_ERR_NO_MEM && queue_delete_caps_count >= 1);
    fail_task_create_at = 2; queue_create_count = task_create_count = 0;
    CHECK(muse_portal_init() == ESP_ERR_NO_MEM && task_delete_caps_count >= 1);
    fail_task_create_at = 0; queue_create_count = task_create_count = 0;
    CHECK(muse_portal_init() == ESP_OK && muse_portal_init() == ESP_OK);
}

static void test_closed(void)
{
    CHECK(muse_portal_init() == ESP_OK && muse_portal_init() == ESP_OK);
    unsigned remaining = 99; char pin[7] = "stale";
    CHECK(!muse_portal_status(pin, sizeof(pin), &remaining) && !pin[0] && !remaining);
    CHECK(!response_ok(http_json(operation("get"))));
    cJSON *o = operation("login"); cJSON_AddStringToObject(o, "pin", "000000");
    CHECK(!response_ok(http_json(o)));
    CHECK(!ble_enqueue(3, operation("get")));
    CHECK(!ble_reply(3, 256).total);
    portal_step();
    CHECK(!http_starts && !ble_enables && !abort_calls && !config_writes && !proxy_writes);
}
static void test_login_and_touch(void)
{
    CHECK(muse_portal_init() == ESP_OK); physical_open();
    CHECK(!response_ok(http_json(operation("touch"))));
    int64_t deadline = s_auth.deadline_us;
    now_us += 5000000;
    cJSON *o = operation("login"); cJSON_AddStringToObject(o, "pin", "bad");
    CHECK(!response_ok(http_json(o)) && s_auth.deadline_us == deadline);
    http_login(); CHECK(s_auth.deadline_us == now_us + 60000000);
    char pin[7]; unsigned remaining;
    CHECK(muse_portal_status(pin, sizeof(pin), &remaining) && !pin[0] && remaining == 60);
    now_us += 59000000;
    CHECK(response_ok(http_json(operation("touch"))));
    CHECK(s_auth.deadline_us == now_us + 60000000);
    deadline = s_auth.deadline_us;
    now_us += 59000000;
    CHECK(muse_portal_status(NULL, 0, &remaining) && remaining == 1);
    CHECK(s_auth.deadline_us == deadline); /* status/read are not touches */
    session_token[0] ^= 1;
    CHECK(!response_ok(http_json(operation("touch"))) && s_auth.deadline_us == deadline);
    now_us++;
    CHECK(s_auth.deadline_us == deadline);
    now_us = deadline;
    CHECK(!response_ok(http_json(operation("touch"))));
    CHECK(!s_auth.active && !s_auth.token[0]);
}
static void test_operations_touch(void)
{
    start_session();
    const char *ops[] = {"get", "set", "proxy", "wifi", "upload.begin", "upload.chunk",
                         "upload.finish", "upload.abort", "delete"};
    for (unsigned i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        cJSON *o = operation(ops[i]);
        cJSON_AddStringToObject(o, "ssid", "network"); cJSON_AddStringToObject(o, "password", "pass");
        cJSON_AddNumberToObject(o, "slot", 0); cJSON_AddNumberToObject(o, "bytes", 3);
        cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
        cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
        now_us += 59000000;
        CHECK(response_ok(http_json(o)) && s_auth.deadline_us == now_us + 60000000);
    }
    now_us += 59000000;
    int64_t deadline = s_auth.deadline_us;
    CHECK(ble_enqueue(18, operation("get")) && s_auth.deadline_us == deadline);
    run_task(worker_entry);
    CHECK(s_auth.deadline_us == now_us + 60000000);
    deadline = s_auth.deadline_us;
    now_us += 59000000;
    CHECK(ble_reply(18, 4096).total && s_auth.deadline_us == deadline);
    cJSON *o = operation("fetch"); cJSON_AddNumberToObject(o, "offset", 1);
    CHECK(ble_enqueue(18, o)); run_task(worker_entry);
    CHECK(s_auth.deadline_us == now_us + 60000000 && ble_reply(18, 64).offset == 1);
}
static void test_pin_attempts(void)
{
    CHECK(muse_portal_init() == ESP_OK); physical_open();
    int64_t deadline = s_auth.deadline_us;
    for (unsigned i = 0; i < 5; i++) {
        now_us++;
        cJSON *o = operation("login"); cJSON_AddStringToObject(o, "pin", "wrong!");
        CHECK(!response_ok(http_json(o)));
        if (i < 4) CHECK(s_auth.active && s_auth.deadline_us == deadline);
    }
    CHECK(!s_auth.active && !s_auth.pin[0] && !s_auth.token[0]);
    cJSON *o = operation("login"); cJSON_AddStringToObject(o, "pin", physical_pin);
    CHECK(!response_ok(http_json(o)));
    portal_step(); CHECK(abort_calls == 1);
}
static void test_secrets(void)
{
    start_session();
    cJSON *r = http_json(operation("get")); no_secrets(r);
    cJSON *c = cJSON_GetObjectItem(r, "config"), *p = cJSON_GetObjectItem(r, "proxy");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(c, "api_key_set")));
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(p, "password_set")));
    CHECK(cJSON_GetArraySize(cJSON_GetObjectItem(r, "files")) == 16);
    CHECK(cJSON_IsTrue(cJSON_GetArrayItem(cJSON_GetObjectItem(r, "files"), 3)));
    cJSON_Delete(r);
    cJSON *o = operation("set"); cJSON_AddStringToObject(o, "api_key", "SENTINEL_PRIVATE_REPLACEMENT");
    r = http_json(o); no_secrets(r); CHECK(response_ok(r) && config_writes == 1);
    o = operation("proxy"); cJSON_AddStringToObject(o, "password", "SENTINEL_PRIVATE_NEW_PROXY");
    r = http_json(o); no_secrets(r); CHECK(response_ok(r) && proxy_writes == 1);
    o = operation("wifi"); cJSON_AddStringToObject(o, "ssid", "new-network");
    cJSON_AddStringToObject(o, "password", "SENTINEL_PRIVATE_NEW_WIFI");
    r = http_json(o); no_secrets(r); CHECK(response_ok(r) && wifi_writes == 1);
    r = http_json(operation("get")); no_secrets(r); cJSON_Delete(r);
    CHECK(ble_enqueue(5, operation("get"))); run_task(worker_entry);
    reply_t reply = ble_reply(5, 4096); r = cJSON_Parse(reply.body); no_secrets(r); cJSON_Delete(r);
}
static void test_ble_owner(void)
{
    CHECK(muse_portal_init() == ESP_OK); physical_open(); ble_login(41);
    reply_t owner = ble_reply(41, 4096), other = ble_reply(42, 4096);
    CHECK(owner.total && strstr(owner.body, session_token));
    CHECK(!other.total && !other.offset && !other.body[0]);
    CHECK(!ble_enqueue(42, operation("get")));
    CHECK(ble_enqueue(41, operation("get"))); run_task(worker_entry);
    owner = ble_reply(41, 64);
    CHECK(owner.total > 52 && owner.offset == 0);
    cJSON *o = operation("fetch"); cJSON_AddNumberToObject(o, "offset", 31);
    CHECK(!ble_enqueue(42, o));
    o = operation("fetch"); cJSON_AddNumberToObject(o, "offset", 31);
    CHECK(ble_enqueue(41, o)); run_task(worker_entry);
    reply_t next = ble_reply(41, 64);
    CHECK(next.sequence == owner.sequence && next.offset == 31 && next.total == owner.total);
    CHECK(!ble_reply(42, 64).total);
    CHECK(muse_portal_ble_read(41, &owner, 11) == 0);
}
static void test_disconnect_generation(void)
{
    CHECK(muse_portal_init() == ESP_OK); physical_open(); ble_login(7);
    uint32_t generation = s_ble_generation, sequence = s_ble_sequence;
    cJSON *o = operation("set"); cJSON_AddBoolToObject(o, "chinese", true);
    CHECK(ble_enqueue(7, o) && queue.count == 1);
    muse_portal_ble_disconnected(8); CHECK(s_auth.authenticated && s_ble_generation == generation);
    muse_portal_ble_disconnected(7);
    CHECK(!s_auth.active && !s_auth.authenticated && !s_auth.token[0] && !s_ble_response);
    CHECK(s_ble_generation != generation && !ble_reply(7, 4096).total);
    CHECK(!ble_enqueue(7, operation("get")));
    CHECK(!response_ok(http_json(operation("get"))));
    portal_step();
    physical_open(); /* Reuse the same numeric connection in a new window. */
    CHECK(ble_enqueue(7, operation("touch")));
    run_task(worker_entry);
    CHECK(!config_writes && s_ble_sequence == sequence + 1 && !queue.count);
    CHECK(!s_auth.authenticated); /* Old job must not authenticate the new session. */
}
static void test_cleanup(bool initial_ble, bool expire)
{
    ble_on = initial_ble; start_session();
    wifi_connected = true; portal_step();
    CHECK(http_starts == 1 && s_http && ble_on);
    CHECK(ble_enqueue(9, operation("upload.begin")));
    cJSON *o = operation("set"); cJSON_AddBoolToObject(o, "chinese", true);
    CHECK(ble_enqueue(9, o));
    uint32_t generation = s_ble_generation;
    if (expire) now_us = s_auth.deadline_us;
    CHECK(!s_ble_response);
    check_cleanup_barrier = true;
    if (expire) portal_step();
    else muse_portal_close();
    check_cleanup_barrier = false;
    CHECK(abort_calls == 1 && !s_window_started && !s_http && !s_auth.active);
    CHECK(s_ble_generation != generation && s_ble_connection == UINT16_MAX);
    CHECK(http_stops == 1 && ble_on == initial_ble && ble_disables == !initial_ble);
    run_task(worker_entry); CHECK(!config_writes && !diy_writes);
    portal_step(); CHECK(abort_calls == 1);
    physical_open(); CHECK(ble_on);
}
static void test_http_start_failure(void)
{
    start_session();
    wifi_connected = true; http_start_error = ESP_FAIL;
    CHECK(ble_enqueue(19, operation("get")));
    portal_step();
    CHECK(http_starts == 1 && !s_http && !s_auth.active && !s_window_started);
    CHECK(abort_calls == 1 && !ble_on && !http_stops);
    portal_step();
    CHECK(abort_calls == 1 && !s_window_started && !ble_on && !http_stops);
    run_task(worker_entry);
    CHECK(!s_ble_response && !config_writes && !diy_writes);
}
static void test_bad_parameters(const char *json)
{
    start_session();
    cJSON *o = cJSON_Parse(json); CHECK(cJSON_IsObject(o));
    cJSON_Delete(o);
    /* Keep overflow-number fixtures intact instead of printing infinity as null. */
    char body[8192];
    CHECK(snprintf(body, sizeof(body), "{\"token\":\"%s\",%s", session_token, json + 1) < (int)sizeof(body));
    muse_device_config_t old = config; muse_proxy_config_t old_proxy = proxy;
    CHECK(!response_ok(http_request(body, "application/json", NULL, NULL)));
    CHECK(!config_writes && !proxy_writes && !wifi_writes && !diy_writes && !abort_calls);
    CHECK(!memcmp(&old, &config, sizeof(old)) && !memcmp(&old_proxy, &proxy, sizeof(proxy)));
}
#if CONFIG_MUSE_DIY
static void test_finish_task_failure(void)
{
    start_session();
    cJSON *o = operation("upload.begin");
    cJSON_AddNumberToObject(o, "slot", 0); cJSON_AddNumberToObject(o, "bytes", 3);
    cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(response_ok(http_json(o)));
    o = operation("upload.chunk");
    cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
    CHECK(response_ok(http_json(o)));
    fail_task_create_at = task_create_count + 1;
    CHECK(!response_ok(http_json(operation("upload.finish"))));
    CHECK(!s_finish_active && !s_upload_owner && s_finish_state == FINISH_IDLE && abort_calls == 1);
}

static void test_finish_owner_and_cancellation(void)
{
    start_session();
    cJSON *o = operation("upload.begin");
    cJSON_AddNumberToObject(o, "slot", 0); cJSON_AddNumberToObject(o, "bytes", 3);
    cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(response_ok(http_json(o)));
    o = operation("upload.chunk");
    cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
    CHECK(response_ok(http_json(o)));
    CHECK(response_ok(http_json(operation("upload.finish"))));
    CHECK(!response_ok(http_json(operation("upload.finish"))));

    o = operation("upload.begin");
    cJSON_AddNumberToObject(o, "slot", 0); cJSON_AddNumberToObject(o, "bytes", 3);
    cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(response_ok(http_json(o)));
    o = operation("upload.chunk");
    cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
    CHECK(response_ok(http_json(o)));
    finish_hook = close_hook;
    CHECK(!response_ok(http_json(operation("upload.finish"))));
    CHECK(!s_auth.active && s_finish_state == FINISH_IDLE);
    portal_step();
    CHECK(!s_window_started && abort_calls == 1);

    physical_open(); http_login();
    o = operation("upload.begin");
    cJSON_AddNumberToObject(o, "slot", 0); cJSON_AddNumberToObject(o, "bytes", 3);
    cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(response_ok(http_json(o)));
    o = operation("upload.chunk");
    cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
    CHECK(response_ok(http_json(o)));
    finish_disconnect = true;
    CHECK(!response_ok(http_json(operation("upload.finish"))));
    CHECK(!s_auth.active && s_finish_state == FINISH_IDLE);
    portal_step();
    CHECK(!s_window_started && abort_calls == 2);

    physical_open(); http_login();
    o = operation("upload.begin");
    cJSON_AddNumberToObject(o, "slot", 0); cJSON_AddNumberToObject(o, "bytes", 3);
    cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(response_ok(http_json(o)));
    o = operation("upload.chunk");
    cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
    CHECK(response_ok(http_json(o)));
    finish_timeout = true;
    CHECK(!response_ok(http_json(operation("upload.finish"))));
    CHECK(s_finish_state == FINISH_IDLE);
    portal_step();
    CHECK(!s_window_started);
}

static void test_ble_finish_unlock(void)
{
    start_session();
    cJSON *o = operation("upload.begin");
    cJSON_AddNumberToObject(o, "slot", 0); cJSON_AddNumberToObject(o, "bytes", 3);
    cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(response_ok(http_json(o)));
    o = operation("upload.chunk");
    cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
    CHECK(response_ok(http_json(o)));
    CHECK(ble_enqueue(9, operation("upload.finish"))); run_task(worker_entry);
    CHECK(!lock_depth && response_ok(cJSON_Parse(ble_reply(9, 4096).body)));
    CHECK(ble_enqueue(9, operation("touch"))); run_task(worker_entry);
    CHECK(response_ok(cJSON_Parse(ble_reply(9, 4096).body)));
    muse_portal_close();
    CHECK(!lock_depth && !s_window_started);
}
#endif

static void test_valid_parameters(void)
{
    start_session();
    cJSON *o = operation("set");
    cJSON_AddBoolToObject(o, "chinese", true); cJSON_AddBoolToObject(o, "diy_enabled", true);
    cJSON_AddNumberToObject(o, "segment_chars", 20); cJSON_AddNumberToObject(o, "extras", 65535);
    cJSON *a = cJSON_AddArrayToObject(o, "actions");
    for (int i = 0; i < 8; i++) cJSON_AddItemToArray(a, cJSON_CreateNumber(i - 1));
    CHECK(response_ok(http_json(o)) && config_writes == 1 && config.chinese && config.diy_enabled);
    CHECK(config.segment_chars == 20 && config.extras == 65535 && config.actions[0] == -1 && config.actions[7] == 6);
    o = operation("upload.begin"); cJSON_AddNumberToObject(o, "slot", 15);
    cJSON_AddNumberToObject(o, "bytes", 524288);
    cJSON_AddStringToObject(o, "sha256", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    CHECK(response_ok(http_json(o)));
    o = operation("upload.chunk"); cJSON_AddNumberToObject(o, "offset", 0); cJSON_AddStringToObject(o, "data", "YWJj");
    CHECK(response_ok(http_json(o)));
    CHECK(response_ok(http_json(operation("upload.finish"))) && diy_writes == 3);
    CHECK(response_ok(http_json(operation("upload.abort"))) && abort_calls == 1);
    o = operation("delete"); cJSON_AddNumberToObject(o, "slot", 3);
    CHECK(response_ok(http_json(o)) && diy_writes == 4);
}
static void test_malformed_body(const char *mode, const char *raw, bool ble)
{
    start_session();
    cJSON *o = operation("set"); cJSON_AddBoolToObject(o, "chinese", true);
    char *valid = cJSON_PrintUnformatted(o); cJSON_Delete(o); CHECK(valid);
    char body[8192];
    if (!strcmp(mode, "trailing")) snprintf(body, sizeof(body), "%sNOT-JSON", valid);
    else if (!strcmp(mode, "concatenated")) snprintf(body, sizeof(body), "%s{}", valid);
    else strlcpy(body, raw, sizeof(body));
    cJSON_free(valid);
    cJSON *r;
    if (ble) {
        CHECK(muse_portal_ble_write(20, body, strlen(body)));
        run_task(worker_entry);
        reply_t reply = ble_reply(20, 4096);
        r = cJSON_Parse(reply.body);
    } else r = http_request(body, "application/json", NULL, NULL);
    CHECK(!config_writes);
    CHECK(!proxy_writes && !wifi_writes && !diy_writes);
    if (r) CHECK(!response_ok(r));
}
static void test_http_guards(void)
{
    start_session();
    cJSON *o = operation("set"); cJSON_AddBoolToObject(o, "chinese", true);
    char *body = cJSON_PrintUnformatted(o); cJSON_Delete(o); CHECK(body);
    int status;
    cJSON *r = http_request(body, "text/plain", NULL, &status); cJSON_Delete(r); CHECK(status == 400);
    r = http_request(body, "application/json", "https://attacker.test", &status); cJSON_Delete(r); CHECK(status == 403);
    httpd_req_t req = {.content_len = 8193, .body = body}; api(&req); CHECK(req.status == 400);
    req = (httpd_req_t){.content_len = 0, .body = ""}; api(&req); CHECK(req.status == 400);
    CHECK(!config_writes);
    cJSON_free(body);
}
static void test_http_body_boundaries(void)
{
    start_session();
    cJSON *o = operation("set"); cJSON_AddBoolToObject(o, "chinese", true);
    char *valid = cJSON_PrintUnformatted(o); cJSON_Delete(o); CHECK(valid);
    httpd_req_t req = {.body = valid, .content_len = strlen(valid) + 5, .type = "application/json", .recv_chunk = 3};
    CHECK(api(&req) == ESP_FAIL && !config_writes && !lock_depth);
    char body[8192]; snprintf(body, sizeof(body), " \t\r\n%s \t\r\n", valid);
    cJSON_free(valid);
    CHECK(response_ok(http_request(body, "application/json", NULL, NULL)));
    CHECK(config_writes == 1 && config.chinese);
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
static void test_c3_capabilities(void)
{
    start_session();
    cJSON *r = http_json(operation("get")); no_secrets(r);
    cJSON *caps = cJSON_GetObjectItemCaseSensitive(r, "capabilities");
    CHECK(cJSON_IsTrue(cJSON_GetObjectItem(caps, "tts")));
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(caps, "diy")));
    CHECK(cJSON_IsFalse(cJSON_GetObjectItem(caps, "images")));
    CHECK(cJSON_GetNumberValue(cJSON_GetObjectItem(caps, "max_segment_chars")) == 64);
    CHECK(!strcmp(str(r, "board"), "FoloToy AI Passport"));
    CHECK(!cJSON_GetObjectItem(r, "files"));
    CHECK(!cJSON_GetObjectItem(cJSON_GetObjectItem(r, "config"), "actions"));
    cJSON_Delete(r);
    const char *ops[] = { "upload.begin", "upload.chunk", "upload.finish", "upload.abort", "delete" };
    for (size_t i = 0; i < sizeof(ops) / sizeof(ops[0]); i++) {
        r = http_json(operation(ops[i]));
        CHECK(!strcmp(str(r, "error"), "ESP_ERR_NOT_SUPPORTED"));
        CHECK(!response_ok(r));
    }
    const char *fields[] = { "diy_enabled", "actions", "image_sources", "extras", "extras_source" };
    for (size_t i = 0; i < sizeof(fields) / sizeof(fields[0]); i++) {
        cJSON *o = operation("set");
        cJSON_AddBoolToObject(o, "chinese", true);
        cJSON_AddBoolToObject(o, fields[i], false);
        CHECK(!response_ok(http_json(o)) && !config_writes);
    }
    muse_device_config_t before = config;
    cJSON *o = operation("set"); cJSON_AddBoolToObject(o, "chinese", true);
    cJSON_AddBoolToObject(o, "tts_enabled", false); cJSON_AddBoolToObject(o, "triggered", true);
    CHECK(response_ok(http_json(o)) && config.chinese && !config.tts_enabled && config.triggered);
    CHECK(config.version == before.version && config.extras == before.extras &&
          !memcmp(config.actions, before.actions, sizeof(before.actions)) &&
          !memcmp(config.image_sources, before.image_sources, sizeof(before.image_sources)));
    CHECK(!diy_writes && !abort_calls);
}
static void test_c3_auth_revocation(void)
{
    CHECK(muse_portal_init() == ESP_OK); physical_open();
    for (unsigned i = 0; i < 5; i++) {
        cJSON *o = operation("login"); cJSON_AddStringToObject(o, "pin", "wrong!");
        CHECK(!response_ok(http_json(o)));
    }
    CHECK(!s_auth.active && !s_auth.token[0]);
    CHECK(!s_ble_jobs && !s_ble_worker_task && resource_owner == MUSE_RESOURCE_PORTAL);
    muse_portal_close();
    CHECK(!resource_owner);
    CHECK(!response_ok(http_json(operation("get"))));
}

static void test_c3_bootstrap(void)
{
    CHECK(muse_portal_init() == ESP_OK);
    wifi_connected = true;
    free_heap = 25 * 1024; largest_heap = 7 * 1024;
    pause_blocked = true; pause_reclaims_heap = true;
    CHECK(muse_portal_open() == ESP_OK && !task_create_count && !pause_requested);
    muse_portal_prepare_worker();
    CHECK(pause_requested && pause_steps == 1 && !task_create_count && !s_supervisor_task);
    pause_blocked = false; fail_task_create_at = 1;
    muse_portal_prepare_worker();
    CHECK(task_create_count == 1 && !s_supervisor_task && s_link_suspended);
    CHECK(s_window_started && resource_owner == MUSE_RESOURCE_PORTAL && !s_http);
    CHECK(muse_portal_https_error() == ESP_ERR_NO_MEM);
    fail_task_create_at = 0;
    muse_portal_prepare_worker();
    CHECK(task_create_count == 2 && s_supervisor_task && pause_steps == 2);
    portal_step(); CHECK(s_http && muse_portal_ready());
    muse_portal_close(); portal_step();
    CHECK(!s_supervisor_task && !s_window_started && !resource_owner && !pause_requested);
    CHECK(muse_portal_open() == ESP_OK);
    now_us = s_auth.deadline_us;
    muse_portal_prepare_worker();
    CHECK(!s_window_started && !resource_owner && !pause_requested && task_create_count == 2);
    CHECK(muse_portal_https_error() == ESP_ERR_TIMEOUT);
}

static void test_c3_admission(void)
{
    CHECK(muse_portal_init() == ESP_OK && muse_portal_init() == ESP_OK);
    CHECK(!queue_create_count && !task_create_count);
    voice_busy = true;
    CHECK(muse_portal_open() == ESP_ERR_INVALID_STATE && !resource_owner);
    voice_busy = false;
    resource_owner = MUSE_RESOURCE_TTS;
    CHECK(muse_portal_open() == ESP_ERR_INVALID_STATE && resource_owner == MUSE_RESOURCE_TTS);
    resource_owner = 0;
    free_heap = PORTAL_HTTPS_FREE_MIN - 1;
    CHECK(muse_portal_open() == ESP_OK && resource_owner == MUSE_RESOURCE_PORTAL);
    wifi_connected = true;
    portal_step();
    CHECK(!s_http && muse_portal_https_error() == ESP_ERR_NO_MEM);
    muse_portal_close();
    portal_step();
    CHECK(!resource_owner);

    free_heap = 256 * 1024; largest_heap = 64 * 1024;
    wifi_connected = true; http_start_error = ESP_ERR_NO_MEM;
    CHECK(muse_portal_open() == ESP_OK && s_auth.active && s_window_started);
    portal_step();
    CHECK(!s_http && muse_portal_https_error() == ESP_ERR_NO_MEM);
    http_start_error = ESP_OK;
    now_us += 5000000;
    portal_step();
    CHECK(s_http && muse_portal_ready());
    muse_portal_close();
    CHECK(!resource_owner && !s_window_started && !s_ble_jobs);
}
static void test_c3_startup_wait(void)
{
    CHECK(muse_portal_init() == ESP_OK);
    wifi_connected = true; pause_blocked = true;
    CHECK(muse_portal_open() == ESP_OK);
    int64_t opened = now_us;
    portal_step();
    CHECK(pause_requested && pause_steps == 1 && !s_http && !http_starts);
    now_us = opened + 15000000;
    portal_step();
    CHECK(muse_portal_status(physical_pin, sizeof(physical_pin), NULL) && !physical_pin[0]);
    CHECK(s_window_started && !s_http && !http_starts);
    pause_blocked = false; now_us = opened + 20000000;
    portal_step();
    unsigned remaining;
    CHECK(muse_portal_status(physical_pin, sizeof(physical_pin), &remaining));
    CHECK(s_http && strlen(physical_pin) == 6 && remaining == 60);
    now_us += 59000000;
    CHECK(muse_portal_status(NULL, 0, &remaining) && remaining == 1);
    now_us += 1000000;
    portal_step();
    CHECK(!s_window_started && !pause_requested && !resource_owner && !s_supervisor_task);

    pause_blocked = true; CHECK(muse_portal_open() == ESP_OK);
    portal_step(); CHECK(pause_requested);
    muse_portal_close(); CHECK(!pause_requested && !resource_owner);
    portal_step(); CHECK(!s_supervisor_task);
    CHECK(muse_portal_open() == ESP_OK);
    portal_step();
    now_us = s_auth.deadline_us;
    portal_step();
    CHECK(!s_window_started && !pause_requested && !resource_owner);
    CHECK(muse_portal_https_error() == ESP_ERR_TIMEOUT);
}

static void test_c3_lifecycle(bool initial_ble, bool expire)
{
    (void)initial_ble;
    start_session();
    CHECK(task_create_count == 1 && queue_create_count == 0 && resource_owner == MUSE_RESOURCE_PORTAL);
    CHECK(muse_portal_open() == ESP_OK);
    wifi_connected = true;
    portal_step();
    CHECK(s_http && http_starts == 1);
    if (expire) now_us = s_auth.deadline_us;
    else CHECK(response_ok(http_json(operation("close"))));
    portal_step();
    CHECK(!resource_owner && !s_ble_jobs && !s_ble_worker_task && !s_ble_ready);
    CHECK(http_stops == 1);
    physical_open();
    wifi_connected = true;
    portal_step();
    CHECK(resource_owner == MUSE_RESOURCE_PORTAL && s_http);
    muse_portal_close();
    CHECK(!resource_owner && !s_http);
}
#endif

int main(int argc, char **argv)
{
    CHECK(argc >= 2);
    if (!strcmp(argv[1], "closed")) test_closed();
    else if (!strcmp(argv[1], "init_failures")) test_init_failures();
    else if (!strcmp(argv[1], "touch")) test_login_and_touch();
    else if (!strcmp(argv[1], "operations_touch")) test_operations_touch();
    else if (!strcmp(argv[1], "pin_attempts")) test_pin_attempts();
    else if (!strcmp(argv[1], "secrets")) test_secrets();
    else if (!strcmp(argv[1], "ble_owner")) test_ble_owner();
    else if (!strcmp(argv[1], "disconnect")) test_disconnect_generation();
    else if (!strcmp(argv[1], "cleanup")) { CHECK(argc == 4); test_cleanup(atoi(argv[2]), atoi(argv[3])); }
    else if (!strcmp(argv[1], "http_start_failure")) test_http_start_failure();
#if CONFIG_MUSE_DIY
    else if (!strcmp(argv[1], "finish_owner")) test_finish_owner_and_cancellation();
    else if (!strcmp(argv[1], "finish_task_failure")) test_finish_task_failure();
    else if (!strcmp(argv[1], "ble_finish_unlock")) test_ble_finish_unlock();
#endif
    else if (!strcmp(argv[1], "bad_parameters")) { CHECK(argc == 3); test_bad_parameters(argv[2]); }
    else if (!strcmp(argv[1], "valid_parameters")) test_valid_parameters();
    else if (!strcmp(argv[1], "malformed")) { CHECK(argc == 4); test_malformed_body(argv[2], argv[3], false); }
    else if (!strcmp(argv[1], "malformed_ble")) { CHECK(argc == 4); test_malformed_body(argv[2], argv[3], true); }
    else if (!strcmp(argv[1], "http_guards")) test_http_guards();
    else if (!strcmp(argv[1], "http_body_boundaries")) test_http_body_boundaries();
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    else if (!strcmp(argv[1], "c3_capabilities")) test_c3_capabilities();
    else if (!strcmp(argv[1], "c3_startup_wait")) test_c3_startup_wait();
    else if (!strcmp(argv[1], "c3_bootstrap")) test_c3_bootstrap();
    else if (!strcmp(argv[1], "c3_admission")) test_c3_admission();
    else if (!strcmp(argv[1], "c3_auth_revocation")) test_c3_auth_revocation();
    else if (!strcmp(argv[1], "c3_lifecycle")) { CHECK(argc == 4); test_c3_lifecycle(atoi(argv[2]), atoi(argv[3])); }
#endif
    else CHECK(false);
    puts("ok");
    return 0;
}
