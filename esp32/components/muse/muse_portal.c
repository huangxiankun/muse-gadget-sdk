
#include "muse_portal.h"
#include "muse_portal_auth.h"
#include "muse_device_config.h"
#if CONFIG_MUSE_BOARD_AI_PASSPORT
#include "portal_csp.h"
#endif
#if CONFIG_MUSE_DIY
#include "muse_diy.h"
#endif
#include "muse_proxy.h"
#include "muse_settings.h"
#include "muse_ble.h"
#include "muse_wifi.h"
#include "muse_mem.h"
#include "secure_random.h"
#if CONFIG_MUSE_BOARD_AI_PASSPORT
#include "muse_voice.h"
#include "muse_link.h"
#endif

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <time.h>
#include "cJSON.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_https_server.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "mbedtls/base64.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "freertos/idf_additions.h"

/* No upload body or base64 buffer on the no-PSRAM board. A complete
 * configuration (including credentials) fits 2 KiB; JSON is never logged. */
#if CONFIG_MUSE_BOARD_AI_PASSPORT
#define REQUEST_MAX 2048
#define PORTAL_SUPERVISOR_STACK 8192
/* Link is stopped before HTTPS admission. Preserve room for a 16 KiB TLS record. */
#define PORTAL_HTTPS_FREE_MIN (48 * 1024)
#define PORTAL_HTTPS_BLOCK_MIN (16 * 1024)
#else
#define REQUEST_MAX 8192
#endif
#if CONFIG_MUSE_DIY
#define MUSE_FINISH_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
#endif
static const char *TAG = "muse_portal";
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_http_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t s_transition_lock = PTHREAD_MUTEX_INITIALIZER;
static muse_portal_auth_t s_auth;
static httpd_handle_t s_http;
static int s_https_error;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static int64_t s_https_retry_us;
#endif
static QueueHandle_t s_ble_jobs;
static TaskHandle_t s_ble_worker_task;
static TaskHandle_t s_supervisor_task;
static bool s_ble_ready;
static char *s_ble_response;
static size_t s_ble_offset;
static uint32_t s_ble_sequence;
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
static bool s_ble_was_on;
#endif
static bool s_window_started;
static uint16_t s_ble_connection = UINT16_MAX;
static uint32_t s_ble_generation;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static bool s_resource_held;
static bool s_link_suspended;
#endif
#if CONFIG_MUSE_DIY
static pthread_cond_t s_finish_done = PTHREAD_COND_INITIALIZER;
static bool s_finish_active;
static uint64_t s_finish_owner;
static TaskHandle_t s_finish_task;
static esp_err_t s_finish_result;
static uint64_t s_upload_owner;
static uint64_t s_upload_sequence;
static volatile int s_finish_state;
enum { FINISH_IDLE, FINISH_ACTIVE, FINISH_COMMITTING, FINISH_CANCELLED };
typedef struct { uint64_t owner; int64_t deadline_us; } finish_context_t;
typedef struct {
    finish_context_t context;
} finish_job_t;
#endif

typedef struct { uint16_t connection, bytes; uint32_t generation; char body[513]; } ble_job_t;

static void stop_http(void);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static void portal_supervisor(void *unused);
#endif
static const char *str(cJSON *o, const char *key);
static cJSON *answer(esp_err_t err);

#if CONFIG_MUSE_DIY
static int finish_state(void)
{
    return __atomic_load_n(&s_finish_state, __ATOMIC_ACQUIRE);
}

/* The close path only changes this atomic state. It never touches upload.tmp
 * while finish owns it; the transition waits for the owner to release it. */
static void cancel_finish_locked(void)
{
    int expected = FINISH_ACTIVE;
    (void)__atomic_compare_exchange_n(&s_finish_state, &expected, FINISH_CANCELLED,
                                      false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static bool finish_cancelled(void *opaque)
{
    finish_context_t *context = opaque;
    int state = finish_state();
    if (state == FINISH_CANCELLED || state == FINISH_IDLE) return true;
    if (state == FINISH_ACTIVE && esp_timer_get_time() >= context->deadline_us) {
        int expected = FINISH_ACTIVE;
        (void)__atomic_compare_exchange_n(&s_finish_state, &expected, FINISH_CANCELLED,
                                          false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
        state = finish_state();
    }
    return state == FINISH_CANCELLED || state == FINISH_IDLE;
}

static bool finish_commit(void *opaque)
{
    (void)opaque;
    int expected = FINISH_ACTIVE;
    return __atomic_compare_exchange_n(&s_finish_state, &expected, FINISH_COMMITTING,
                                       false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

static void finish_wait(void)
{
    pthread_mutex_lock(&s_lock);
    while (s_finish_active) pthread_cond_wait(&s_finish_done, &s_lock);
    pthread_mutex_unlock(&s_lock);
}

static void finish_worker(void *opaque)
{
    finish_job_t *job = opaque;
    esp_err_t err = muse_diy_finish_owned(job->context.owner, finish_cancelled,
                                          finish_commit, &job->context);
    pthread_mutex_lock(&s_lock);
    s_finish_result = err;
    if (s_finish_owner == job->context.owner) {
        s_finish_owner = 0;
        s_upload_owner = 0;
    }
    s_finish_task = NULL;
    __atomic_store_n(&s_finish_state, FINISH_IDLE, __ATOMIC_RELEASE);
    s_finish_active = false;
    pthread_cond_broadcast(&s_finish_done);
    pthread_mutex_unlock(&s_lock);
    free(job);
    vTaskDeleteWithCaps(NULL);
}

static void finish_deadline(struct timespec *out, unsigned milliseconds)
{
    clock_gettime(CLOCK_REALTIME, out);
    out->tv_sec += milliseconds / 1000;
    out->tv_nsec += (long)(milliseconds % 1000) * 1000000L;
    if (out->tv_nsec >= 1000000000L) {
        out->tv_sec++;
        out->tv_nsec -= 1000000000L;
    }
}

static cJSON *finish_upload(cJSON *o)
{
    finish_job_t *job = calloc(1, sizeof(*job));
    if (!job) return answer(ESP_ERR_NO_MEM);
    pthread_mutex_lock(&s_lock);
    int64_t now = esp_timer_get_time();
    bool authorized = str(o, "op") && muse_portal_auth_active(&s_auth, now) &&
        muse_portal_auth_check(&s_auth, now, str(o, "token"));
    if (!authorized || s_finish_active || !s_upload_owner) {
        pthread_mutex_unlock(&s_lock);
        free(job);
        return answer(ESP_ERR_INVALID_STATE);
    }
    job->context.owner = s_upload_owner;
    job->context.deadline_us = s_auth.deadline_us;
    s_finish_owner = job->context.owner;
    s_finish_active = true;
    s_finish_result = ESP_ERR_INVALID_STATE;
    __atomic_store_n(&s_finish_state, FINISH_ACTIVE, __ATOMIC_RELEASE);
    pthread_mutex_unlock(&s_lock);

    BaseType_t rc = xTaskCreateWithCaps(finish_worker, "diy_finish", 8192, job, 2,
                                        &s_finish_task, MUSE_FINISH_CAPS);
    if (rc != pdPASS) {
        ESP_LOGE(TAG, "finish task creation failed; internal free=%u largest=%u psram free=%u largest=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        pthread_mutex_lock(&s_lock);
        cancel_finish_locked();
        pthread_mutex_unlock(&s_lock);
        muse_diy_abort();
        pthread_mutex_lock(&s_lock);
        s_finish_owner = 0;
        s_upload_owner = 0;
        s_finish_task = NULL;
        __atomic_store_n(&s_finish_state, FINISH_IDLE, __ATOMIC_RELEASE);
        s_finish_active = false;
        pthread_cond_broadcast(&s_finish_done);
        pthread_mutex_unlock(&s_lock);
        free(job);
        return answer(ESP_ERR_NO_MEM);
    }

    pthread_mutex_lock(&s_lock);
    struct timespec deadline;
    finish_deadline(&deadline, 10000);
    int wait_rc = 0;
    while (s_finish_active && wait_rc == 0) {
        wait_rc = pthread_cond_timedwait(&s_finish_done, &s_lock, &deadline);
    }
    bool timed_out = s_finish_active;
    if (timed_out) cancel_finish_locked();
    esp_err_t err = timed_out ? ESP_ERR_TIMEOUT : s_finish_result;
    pthread_mutex_unlock(&s_lock);
    return answer(err);
}

#else
static void cancel_finish_locked(void) {}
#endif

/* Serialize open against timeout, explicit-close and HTTP-start cleanup. */
static void close_transition_held(void)
{
    bool had_window;
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    bool restore_ble;
#endif
    pthread_mutex_lock(&s_lock);
    had_window = s_window_started;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    (void)had_window;
#endif
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    restore_ble = had_window && !s_ble_was_on;
#endif
    cancel_finish_locked();
    muse_portal_auth_close(&s_auth);
    cJSON_free(s_ble_response); s_ble_response = NULL;
    s_window_started = false;
    s_ble_connection = UINT16_MAX;
    s_ble_generation++;
    pthread_mutex_unlock(&s_lock);

#if CONFIG_MUSE_DIY
    /* A finish may be hashing or inflating without s_lock. Wait for its owner
     * before aborting so close/timeout cannot close or unlink its temp file. */
    if (had_window) {
        finish_wait();
        muse_diy_abort();
        pthread_mutex_lock(&s_lock);
        s_upload_owner = 0;
        pthread_mutex_unlock(&s_lock);
    }
#endif
    stop_http();
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    s_link_suspended = false;
    // A pending pause request owns the latch even before Link has fully stopped.
    if (had_window) muse_link_portal_resume();
    if (s_resource_held) {
        s_resource_held = false;
        muse_resource_release(MUSE_RESOURCE_PORTAL);
    }
#endif
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    if (restore_ble) muse_settings_set_ble_on(false);
#endif
}

static const char *str(cJSON *o, const char *key)
{
    return cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(o, key));
}

static bool integer(cJSON *o, const char *key, int lo, int hi, int *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!cJSON_IsNumber(v) || !isfinite(v->valuedouble) ||
        v->valuedouble < lo || v->valuedouble > hi || floor(v->valuedouble) != v->valuedouble) return false;
    *out = v->valueint;
    return true;
}

static bool optional_bool(cJSON *o, const char *key, bool *out)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!v) return true;
    if (!cJSON_IsBool(v)) return false;
    *out = cJSON_IsTrue(v);
    return true;
}

static bool optional_str(cJSON *o, const char *key, char *out, size_t cap)
{
    cJSON *v = cJSON_GetObjectItemCaseSensitive(o, key);
    if (!v) return true;
    if (!cJSON_IsString(v) || strlen(v->valuestring) >= cap) return false;
    strlcpy(out, v->valuestring, cap);
    return true;
}

static cJSON *answer(esp_err_t err)
{
    cJSON *r = cJSON_CreateObject();
    cJSON_AddBoolToObject(r, "ok", err == ESP_OK);
    if (err != ESP_OK) cJSON_AddStringToObject(r, "error", esp_err_to_name(err));
    return r;
}

static cJSON *parse_json_complete(const char *body, size_t bytes)
{
    const char *end = NULL;
    cJSON *root = cJSON_ParseWithLengthOpts(body, bytes, &end, 0);
    if (!root || !end) {
        cJSON_Delete(root);
        return NULL;
    }
    while ((size_t)(end - body) < bytes && (*end == ' ' || *end == '\t' ||
           *end == '\r' || *end == '\n')) end++;
    if ((size_t)(end - body) != bytes) {
        cJSON_Delete(root);
        return NULL;
    }
    return root;
}

static cJSON *get_config(void)
{
    muse_device_config_t c;
    muse_device_config_get(&c);
    muse_proxy_config_t p;
    muse_proxy_get_config(&p);
    cJSON *r = answer(ESP_OK), *v = cJSON_AddObjectToObject(r, "config");
    cJSON *caps = cJSON_AddObjectToObject(r, "capabilities");
#if CONFIG_MUSE_QWEN_TTS
    cJSON_AddBoolToObject(caps, "tts", true);
#else
    cJSON_AddBoolToObject(caps, "tts", false);
#endif
#if CONFIG_MUSE_DIY
    cJSON_AddBoolToObject(caps, "diy", true);
    cJSON_AddBoolToObject(caps, "images", true);
#else
    cJSON_AddBoolToObject(caps, "diy", false);
    cJSON_AddBoolToObject(caps, "images", false);
#endif
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    cJSON_AddNumberToObject(caps, "max_segment_chars", 64);
    cJSON_AddStringToObject(r, "board", "FoloToy AI Passport");
#else
    cJSON_AddNumberToObject(caps, "max_segment_chars", 500);
    cJSON_AddStringToObject(r, "board", "Waveshare ESP32-S3-Touch-AMOLED-1.75C");
#endif
    cJSON_AddBoolToObject(v, "chinese", c.chinese);
    cJSON_AddBoolToObject(v, "tts_enabled", c.tts_enabled);
    cJSON_AddBoolToObject(v, "triggered", c.triggered);
#if CONFIG_MUSE_DIY
    cJSON_AddBoolToObject(v, "diy_enabled", c.diy_enabled);
#endif
    cJSON_AddNumberToObject(v, "segment_chars", c.segment_chars);
    cJSON_AddStringToObject(v, "endpoint", c.endpoint);
    cJSON_AddStringToObject(v, "model", c.model);
    cJSON_AddStringToObject(v, "voice", c.voice);
    cJSON_AddBoolToObject(v, "api_key_set", c.api_key[0] != 0);
#if CONFIG_MUSE_DIY
    cJSON *actions = cJSON_AddArrayToObject(v, "actions");
    for (unsigned i = 0; i < 8; i++) cJSON_AddItemToArray(actions, cJSON_CreateNumber(c.actions[i]));
    cJSON *sources = cJSON_AddArrayToObject(v, "image_sources");
    for (unsigned i = 0; i < 8; i++) cJSON_AddItemToArray(sources, cJSON_CreateNumber(c.image_sources[i]));
    cJSON_AddNumberToObject(v, "extras_source", c.extras_source);
    cJSON_AddNumberToObject(v, "extras", c.extras);
    cJSON_AddArrayToObject(r, "xiaoling_actions");
    cJSON *xiaoling = cJSON_GetObjectItemCaseSensitive(r, "xiaoling_actions");
    static const char *const names[] = { "boot", "idle", "listening", "thinking", "speaking", "error", "off", "happy" };
    for (unsigned i = 0; i < 8; i++) cJSON_AddItemToArray(xiaoling, cJSON_CreateString(names[i]));
#endif
    cJSON *proxy = cJSON_AddObjectToObject(r, "proxy");
    cJSON_AddBoolToObject(proxy, "on", p.on);
    cJSON_AddStringToObject(proxy, "host", p.host);
    cJSON_AddNumberToObject(proxy, "port", p.port);
    cJSON_AddBoolToObject(proxy, "auth", p.auth);
    cJSON_AddStringToObject(proxy, "username", p.username);
    cJSON_AddBoolToObject(proxy, "password_set", p.password[0] != 0);
#if CONFIG_MUSE_DIY
    cJSON *files = cJSON_AddArrayToObject(r, "files");
    for (unsigned i = 0; i < 16; i++) cJSON_AddItemToArray(files, cJSON_CreateBool(muse_diy_present(i)));
#endif
    muse_wifi_status_t w;
    muse_wifi_status(&w);
    cJSON *wifi = cJSON_AddObjectToObject(r, "wifi");
    cJSON_AddStringToObject(wifi, "ssid", w.ssid);
    cJSON_AddStringToObject(wifi, "ip", w.ip);
    memset(&c, 0, sizeof(c));
    memset(&p, 0, sizeof(p));
    return r;
}

static esp_err_t configure(cJSON *o)
{
    /* Reject the whole mutation, not just unsupported fields. Keep the NVSv2
     * layout and saved image values intact for firmware/profile rollback. */
#if !CONFIG_MUSE_DIY
    static const char *const image_fields[] = { "diy_enabled", "actions", "image_sources", "extras", "extras_source" };
    for (size_t i = 0; i < sizeof(image_fields) / sizeof(image_fields[0]); i++)
        if (cJSON_GetObjectItemCaseSensitive(o, image_fields[i])) return ESP_ERR_NOT_SUPPORTED;
#endif
#if !CONFIG_MUSE_QWEN_TTS
    static const char *const speech_fields[] = { "tts_enabled", "triggered", "endpoint", "model", "voice", "api_key", "segment_chars" };
    for (size_t i = 0; i < sizeof(speech_fields) / sizeof(speech_fields[0]); i++)
        if (cJSON_GetObjectItemCaseSensitive(o, speech_fields[i])) return ESP_ERR_NOT_SUPPORTED;
#endif
    muse_device_config_t c;
    muse_device_config_get(&c);
    bool valid = optional_bool(o, "chinese", &c.chinese) &&
        optional_bool(o, "tts_enabled", &c.tts_enabled) && optional_bool(o, "triggered", &c.triggered) &&
        optional_bool(o, "diy_enabled", &c.diy_enabled) &&
        optional_str(o, "endpoint", c.endpoint, sizeof(c.endpoint)) &&
        optional_str(o, "model", c.model, sizeof(c.model)) &&
        optional_str(o, "voice", c.voice, sizeof(c.voice)) &&
        optional_str(o, "api_key", c.api_key, sizeof(c.api_key));
    int n;
    if (cJSON_GetObjectItem(o, "segment_chars")) {
        valid &= integer(o, "segment_chars", 20, 500, &n);
        if (valid) c.segment_chars = n;
    }
    if (cJSON_GetObjectItem(o, "extras")) {
        valid &= integer(o, "extras", 0, 65535, &n);
        if (valid) c.extras = n;
    }
    cJSON *actions = cJSON_GetObjectItem(o, "actions");
    if (actions) {
        valid &= cJSON_IsArray(actions) && cJSON_GetArraySize(actions) == 8;
        for (int i = 0; valid && i < 8; i++) {
            cJSON *a = cJSON_GetArrayItem(actions, i);
            valid &= cJSON_IsNumber(a) && a->valuedouble >= -1 && a->valuedouble <= 15 &&
                     a->valuedouble == a->valueint;
            if (valid) c.actions[i] = a->valueint;
        }
    }
    cJSON *sources = cJSON_GetObjectItem(o, "image_sources");
    if (sources) {
        valid &= cJSON_IsArray(sources) && cJSON_GetArraySize(sources) == 8;
        for (int i = 0; valid && i < 8; i++) {
            cJSON *source = cJSON_GetArrayItem(sources, i);
            valid &= cJSON_IsNumber(source) && source->valuedouble >= MUSE_IMAGE_NATIVE &&
                     source->valuedouble <= MUSE_IMAGE_DIY && source->valuedouble == source->valueint;
            if (valid) c.image_sources[i] = source->valueint;
        }
    }
    if (cJSON_GetObjectItem(o, "extras_source")) {
        valid &= integer(o, "extras_source", MUSE_IMAGE_XIAOLING, MUSE_IMAGE_DIY, &n);
        if (valid) c.extras_source = n;
    }
    esp_err_t err = valid ? muse_device_config_set(&c) : ESP_ERR_INVALID_ARG;
    memset(&c, 0, sizeof(c));
    return err;
}

/* Called with s_lock held. A single physical window owns the upload and session. */
static cJSON *command(cJSON *o)
{
    const char *op = str(o, "op");
    int64_t now = esp_timer_get_time();
    if (!op || !muse_portal_auth_active(&s_auth, now)) return answer(ESP_ERR_INVALID_STATE);
    if (!strcmp(op, "login")) {
        if (!muse_portal_auth_login(&s_auth, now, str(o, "pin"))) return answer(ESP_ERR_INVALID_STATE);
        cJSON *r = answer(ESP_OK);
        cJSON_AddStringToObject(r, "token", s_auth.token);
        return r;
    }
    if (!muse_portal_auth_check(&s_auth, now, str(o, "token"))) return answer(ESP_ERR_INVALID_STATE);
    if (!strcmp(op, "touch")) return answer(ESP_OK);
    if (!strcmp(op, "get")) return get_config();
    if (!strcmp(op, "set")) return answer(configure(o));
    if (!strcmp(op, "close")) {
        cancel_finish_locked();
        muse_portal_auth_close(&s_auth);
        return answer(ESP_OK);
    }
#if CONFIG_MUSE_DIY
    if (s_finish_active && (!strcmp(op, "upload.begin") || !strcmp(op, "upload.chunk") ||
                            !strcmp(op, "upload.abort") || !strcmp(op, "delete")))
        return answer(ESP_ERR_INVALID_STATE);
#else
    if (!strncmp(op, "upload.", 7) || !strcmp(op, "delete")) return answer(ESP_ERR_NOT_SUPPORTED);
#endif
    if (!strcmp(op, "wifi")) {
        const char *ssid = str(o, "ssid"), *pass = str(o, "password");
        if (!ssid || !*ssid || strlen(ssid) > MUSE_SSID_MAX || !pass || strlen(pass) > MUSE_PASS_MAX)
            return answer(ESP_ERR_INVALID_ARG);
        muse_settings_set_wifi_on(true);
        muse_settings_set_wifi(ssid, pass);
        muse_wifi_apply();
        return answer(ESP_OK);
    }
    if (!strcmp(op, "proxy")) {
        muse_proxy_config_t p;
        muse_proxy_get_config(&p);
        bool valid = optional_bool(o, "on", &p.on) && optional_bool(o, "auth", &p.auth) &&
            optional_str(o, "host", p.host, sizeof(p.host)) &&
            optional_str(o, "username", p.username, sizeof(p.username)) &&
            optional_str(o, "password", p.password, sizeof(p.password));
        int n;
        if (cJSON_GetObjectItem(o, "port")) {
            valid &= integer(o, "port", 1, 65535, &n);
            if (valid) p.port = n;
        }
        esp_err_t err = valid ? muse_proxy_set_config(&p) : ESP_ERR_INVALID_ARG;
        memset(&p, 0, sizeof(p));
        return answer(err);
    }
#if CONFIG_MUSE_DIY
    int slot, n;
    if (!strcmp(op, "upload.begin") && integer(o, "slot", 0, 15, &slot) && integer(o, "bytes", 1, 512 * 1024, &n)) {
        uint64_t owner = ++s_upload_sequence;
        if (!owner) owner = ++s_upload_sequence;
        esp_err_t err = muse_diy_begin_owned(slot, n, str(o, "sha256"), owner);
        if (err == ESP_OK) s_upload_owner = owner;
        return answer(err);
    }
    if (!strcmp(op, "upload.chunk") && integer(o, "offset", 0, 512 * 1024, &n)) {
        const char *data = str(o, "data");
        uint8_t bytes[2048]; size_t len;
        if (!data || mbedtls_base64_decode(bytes, sizeof(bytes), &len, (const uint8_t *)data, strlen(data)))
            return answer(ESP_ERR_INVALID_ARG);
        return answer(muse_diy_chunk(n, bytes, len));
    }
    if (!strcmp(op, "upload.finish")) return answer(ESP_ERR_INVALID_STATE);
    if (!strcmp(op, "upload.abort")) {
        muse_diy_abort();
        s_upload_owner = 0;
        return answer(ESP_OK);
    }
    if (!strcmp(op, "delete") && integer(o, "slot", 0, 15, &slot)) return answer(muse_diy_delete(slot));
#endif
    return answer(ESP_ERR_INVALID_ARG);
}

static void headers(httpd_req_t *req)
{
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    httpd_resp_set_hdr(req, "X-Content-Type-Options", "nosniff");
    httpd_resp_set_hdr(req, "X-Frame-Options", "DENY");
    httpd_resp_set_hdr(req, "Referrer-Policy", "no-referrer");
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    static const char csp[] = "default-src 'self'; script-src 'self' " PORTAL_SCRIPT_CSP_HASH
        "; style-src 'self' " PORTAL_STYLE_CSP_HASH
        "; img-src 'self' blob:; connect-src 'self'; frame-ancestors 'none'";
    httpd_resp_set_hdr(req, "Content-Security-Policy", csp);
#else
    httpd_resp_set_hdr(req, "Content-Security-Policy", "default-src 'self'; script-src 'self'; style-src 'self'; img-src 'self' blob:; connect-src 'self'; frame-ancestors 'none'");
#endif
}

static esp_err_t api(httpd_req_t *req)
{
    headers(req);
    if (req->content_len <= 0 || req->content_len > REQUEST_MAX) return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "size");
    char type[40];
    if (httpd_req_get_hdr_value_str(req, "Content-Type", type, sizeof(type)) != ESP_OK || strcmp(type, "application/json"))
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "content type");
    /* Same-origin JSON POSTs only; a cross-site form cannot set this type. */
    char origin[160], host[96];
    if (httpd_req_get_hdr_value_len(req, "Origin")) {
        char expected[112];
        if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) != ESP_OK ||
            httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host)) != ESP_OK)
            return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "origin");
        snprintf(expected, sizeof(expected), "https://%s", host);
        if (strcmp(origin, expected)) return httpd_resp_send_err(req, HTTPD_403_FORBIDDEN, "origin");
    }
    char *body = malloc(req->content_len + 1);
    if (!body) return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "memory");
    size_t got = 0;
    int64_t deadline = esp_timer_get_time() + 10000000LL;
    while (got < req->content_len && esp_timer_get_time() < deadline) {
        int n = httpd_req_recv(req, body + got, req->content_len - got);
        if (n <= 0) { free(body); return ESP_FAIL; }
        got += n;
    }
    body[got] = 0;
    cJSON *o = got == req->content_len ? parse_json_complete(body, got) : NULL;
    memset(body, 0, req->content_len);
    free(body);
#if CONFIG_MUSE_DIY
    bool finish = cJSON_IsObject(o) && str(o, "op") && !strcmp(str(o, "op"), "upload.finish");
#endif
    cJSON *r;
#if CONFIG_MUSE_DIY
    if (finish) {
        /* Only auth/owner state is serialized. DIY validation and filesystem
         * commit run after finish_upload drops s_lock. */
        r = finish_upload(o);
    } else
#endif
    {
        pthread_mutex_lock(&s_lock);
        r = cJSON_IsObject(o) ? command(o) : answer(ESP_ERR_INVALID_ARG);
        pthread_mutex_unlock(&s_lock);
    }
    cJSON_Delete(o);
    char *json = cJSON_PrintUnformatted(r);
    cJSON_Delete(r);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = json ? httpd_resp_sendstr(req, json) : ESP_ERR_NO_MEM;
    cJSON_free(json);
    return err;
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
extern const uint8_t portal_html_start[] asm("_binary_portal_bundle_html_start");
extern const uint8_t portal_html_end[] asm("_binary_portal_bundle_html_end");
#else
extern const uint8_t portal_html_start[] asm("_binary_portal_html_start");
extern const uint8_t portal_html_end[] asm("_binary_portal_html_end");
extern const uint8_t portal_js_start[] asm("_binary_portal_js_start");
extern const uint8_t portal_js_end[] asm("_binary_portal_js_end");
extern const uint8_t portal_css_start[] asm("_binary_portal_css_start");
extern const uint8_t portal_css_end[] asm("_binary_portal_css_end");
#endif
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static void portal_heap(const char *stage)
{
    const unsigned caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
    ESP_LOGI(TAG, "%s: heap=%u largest=%u min=%u stack_free=%u", stage,
             (unsigned)heap_caps_get_free_size(caps),
             (unsigned)heap_caps_get_largest_free_block(caps),
             (unsigned)heap_caps_get_minimum_free_size(caps),
             (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static void portal_tls_event(esp_https_server_user_cb_arg_t *event)
{
    portal_heap(event->user_cb_state == HTTPD_SSL_USER_CB_SESS_CREATE ? "TLS connected" : "TLS closed");
}
#endif
static esp_err_t asset(httpd_req_t *req)
{
    headers(req);
    const uint8_t *start = portal_html_start, *end = portal_html_end;
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    if (!strcmp(req->uri, "/portal.js")) { start = portal_js_start; end = portal_js_end; httpd_resp_set_type(req, "text/javascript"); }
    else if (!strcmp(req->uri, "/portal.css")) { start = portal_css_start; end = portal_css_end; httpd_resp_set_type(req, "text/css"); }
    else httpd_resp_set_type(req, "text/html; charset=utf-8");
#else
    httpd_resp_set_type(req, "text/html; charset=utf-8");
#endif
    return httpd_resp_send(req, (const char *)start, end - start);
}

static esp_err_t start_http(void)
{
    pthread_mutex_lock(&s_http_lock);
    if (s_http) {
        pthread_mutex_unlock(&s_http_lock);
        return ESP_OK;
    }
    extern const uint8_t cert_start[] asm("_binary_portal_cert_pem_start");
    extern const uint8_t cert_end[] asm("_binary_portal_cert_pem_end");
    extern const uint8_t key_start[] asm("_binary_portal_key_pem_start");
    extern const uint8_t key_end[] asm("_binary_portal_key_pem_end");
    httpd_ssl_config_t c = HTTPD_SSL_CONFIG_DEFAULT();
    c.servercert = cert_start; c.servercert_len = cert_end - cert_start;
    c.prvtkey_pem = key_start; c.prvtkey_len = key_end - key_start;
    /* A single HTTPS client is enough for the bundled browser page and avoids
     * reserving four TLS contexts on the C3. The listener queues the next
     * request while Safari finishes the current response. */
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    c.httpd.max_open_sockets = 1;
    c.httpd.backlog_conn = 1;
    c.httpd.max_uri_handlers = 2;
    c.user_cb = portal_tls_event;
#else
    c.httpd.max_open_sockets = 4;
#endif
    c.httpd.lru_purge_enable = true;
    c.httpd.recv_wait_timeout = 3;
    c.httpd.send_wait_timeout = 3;
    c.tls_handshake_timeout_ms = 3000;
    c.httpd.stack_size = 10240;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    /* Conservative single-client admission; validate peak heap on hardware.
     * Keep room for the HTTP task and a full 16 KiB inbound TLS record. */
    if (heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < PORTAL_HTTPS_FREE_MIN ||
        heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) < PORTAL_HTTPS_BLOCK_MIN) {
        portal_heap("HTTPS waiting for memory");
        pthread_mutex_unlock(&s_http_lock);
        return ESP_ERR_NO_MEM;
    }
    portal_heap("HTTPS starting");
#endif
    esp_err_t err = httpd_ssl_start(&s_http, &c);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTPS start failed: 0x%x", err);
        pthread_mutex_unlock(&s_http_lock);
        return err;
    }
    ESP_LOGI(TAG, "HTTPS listening on port 443");
    const httpd_uri_t routes[] = {
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        { .uri = "/", .method = HTTP_GET, .handler = asset },
        { .uri = "/api", .method = HTTP_POST, .handler = api },
#else
        { .uri = "/", .method = HTTP_GET, .handler = asset },
        { .uri = "/portal.js", .method = HTTP_GET, .handler = asset },
        { .uri = "/portal.css", .method = HTTP_GET, .handler = asset },
        { .uri = "/api", .method = HTTP_POST, .handler = api },
#endif
    };
    for (unsigned i = 0; i < sizeof(routes) / sizeof(routes[0]); i++) {
        err = httpd_register_uri_handler(s_http, &routes[i]);
        if (err != ESP_OK) {
            httpd_ssl_stop(s_http);
            s_http = NULL;
            pthread_mutex_unlock(&s_http_lock);
            return err;
        }
    }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    portal_heap("HTTPS listening");
#endif
    pthread_mutex_unlock(&s_http_lock);
    return ESP_OK;
}

static void stop_http(void)
{
    pthread_mutex_lock(&s_http_lock);
    httpd_handle_t http = s_http;
    s_http = NULL;
    pthread_mutex_unlock(&s_http_lock);
    if (http) httpd_ssl_stop(http);
}

static void supervise_window(void)
{
    pthread_mutex_lock(&s_transition_lock);
    pthread_mutex_lock(&s_lock);
    bool active = muse_portal_auth_active(&s_auth, esp_timer_get_time());
    bool cleanup = !active && s_window_started;
    pthread_mutex_unlock(&s_lock);
    if (active && muse_wifi_connected() && !muse_portal_ready()
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        && s_link_suspended && esp_timer_get_time() >= s_https_retry_us
#endif
    ) {
        esp_err_t err = start_http();
        __atomic_store_n(&s_https_error, err, __ATOMIC_RELEASE);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        s_https_retry_us = esp_timer_get_time() + 5000000LL;
        if (err == ESP_OK) {
            pthread_mutex_lock(&s_lock);
            // Startup has its own bounded window; only a listening server gets
            // the full PIN/login interval. Never extend an authenticated session here.
            if (muse_portal_auth_active(&s_auth, esp_timer_get_time()) && !s_auth.authenticated)
                s_auth.deadline_us = esp_timer_get_time() + 60000000LL;
            pthread_mutex_unlock(&s_lock);
            ESP_LOGI(TAG, "HTTPS ready; login window is 60 seconds");
        } else if (err != ESP_ERR_NO_MEM) close_transition_held();
#else
        if (err != ESP_OK) close_transition_held();
#endif
    } else if (cleanup) {
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        __atomic_store_n(&s_https_error, ESP_ERR_TIMEOUT, __ATOMIC_RELEASE);
        ESP_LOGI(TAG, "configuration window expired (%s)", muse_portal_ready() ? "idle" : "startup timeout");
#endif
        close_transition_held();
    }
    pthread_mutex_unlock(&s_transition_lock);
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
/* The C3 allocates a worker only for an active HTTPS window. It stops Link and
 * starts TLS here rather than blocking the UI event task. */
static void portal_supervisor(void *unused)
{
    (void)unused;
    for (;;) {
        pthread_mutex_lock(&s_transition_lock);
        pthread_mutex_lock(&s_lock);
        bool active = s_window_started && muse_portal_auth_active(&s_auth, esp_timer_get_time());
        pthread_mutex_unlock(&s_lock);
        bool needs_pause = active && !s_link_suspended;
        pthread_mutex_unlock(&s_transition_lock);

        if (needs_pause) {
            // One short cooperative step, without UI/state locks. A busy gate
            // keeps us preparing instead of closing at 60 - 15 = 45 seconds.
            bool paused = muse_link_portal_suspend();
            pthread_mutex_lock(&s_transition_lock);
            pthread_mutex_lock(&s_lock);
            active = s_window_started && muse_portal_auth_active(&s_auth, esp_timer_get_time());
            pthread_mutex_unlock(&s_lock);
            if (!active) muse_link_portal_resume();
            else if (paused) {
                s_link_suspended = true;
                ESP_LOGI(TAG, "Link session paused for HTTPS configuration");
            }
            pthread_mutex_unlock(&s_transition_lock);
        }

        supervise_window();
        pthread_mutex_lock(&s_transition_lock);
        pthread_mutex_lock(&s_lock);
        active = s_window_started;
        pthread_mutex_unlock(&s_lock);
        if (!active) s_supervisor_task = NULL;
        pthread_mutex_unlock(&s_transition_lock);
        if (!active) break;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    vTaskDeleteWithCaps(NULL);
}
#else
static void supervisor(void *unused)
{
    (void)unused;
    for (;;) {
        supervise_window();
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}
#endif

static void process_ble_job(const ble_job_t *job)
{
    cJSON *o = parse_json_complete(job->body, job->bytes);
    pthread_mutex_lock(&s_lock);
    if (job->generation != s_ble_generation || job->connection != s_ble_connection) {
        pthread_mutex_unlock(&s_lock);
        cJSON_Delete(o);
        return;
    }
#if CONFIG_MUSE_DIY
    bool finish = str(o, "op") && !strcmp(str(o, "op"), "upload.finish");
    if (finish) {
        pthread_mutex_unlock(&s_lock);
        cJSON *r = finish_upload(o);
        pthread_mutex_lock(&s_lock);
        if (job->generation == s_ble_generation && job->connection == s_ble_connection) {
            cJSON_free(s_ble_response);
            s_ble_response = cJSON_PrintUnformatted(r);
            s_ble_offset = 0;
            s_ble_sequence++;
        }
        cJSON_Delete(r);
    } else
#endif
    if (str(o, "op") && !strcmp(str(o, "op"), "fetch") &&
        muse_portal_auth_check(&s_auth, esp_timer_get_time(), str(o, "token"))) {
        int offset;
        if (s_ble_response && integer(o, "offset", 0, strlen(s_ble_response), &offset)) s_ble_offset = offset;
    } else {
        cJSON *r = command(o);
        cJSON_free(s_ble_response);
        s_ble_response = cJSON_PrintUnformatted(r);
        s_ble_offset = 0;
        s_ble_sequence++;
        cJSON_Delete(r);
    }
    /* Includes upload.finish's reacquired lock; previously that branch leaked
     * s_lock and the next BLE read/close hung forever. */
    pthread_mutex_unlock(&s_lock);
    cJSON_Delete(o);
}

static void ble_worker(void *unused)
{
    (void)unused;
    ble_job_t job;
    for (;;) {
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        /* One on-demand stack services BLE and expiry, not two permanently
         * allocated workers. Never delete another task inside a mutex. */
        supervise_window();
        pthread_mutex_lock(&s_transition_lock);
        pthread_mutex_lock(&s_lock);
        if (!s_window_started) {
            QueueHandle_t jobs = s_ble_jobs;
            s_ble_ready = false;
            s_ble_jobs = NULL;
            s_ble_worker_task = NULL;
            pthread_mutex_unlock(&s_lock);
            vQueueDeleteWithCaps(jobs);
            if (s_resource_held) {
                s_resource_held = false;
                muse_resource_release(MUSE_RESOURCE_PORTAL);
            }
            pthread_mutex_unlock(&s_transition_lock);
            vTaskDeleteWithCaps(NULL);
            return;
        }
        pthread_mutex_unlock(&s_lock);
        pthread_mutex_unlock(&s_transition_lock);
        if (xQueueReceive(s_ble_jobs, &job, pdMS_TO_TICKS(100)) != pdTRUE) continue;
#else
        xQueueReceive(s_ble_jobs, &job, portMAX_DELAY);
#endif
        process_ble_job(&job);
        memset(&job, 0, sizeof(job));
    }
}

#if !CONFIG_MUSE_BOARD_AI_PASSPORT
static void log_init_failure(const char *stage)
{
    (void)stage;
    ESP_LOGE(TAG, "init failed at %s: internal free=%u largest=%u psram free=%u largest=%u",
             stage,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
}

#endif

#if CONFIG_MUSE_BOARD_AI_PASSPORT
static esp_err_t start_supervisor(void)
{
    if (xTaskCreateWithCaps(portal_supervisor, "config_window", PORTAL_SUPERVISOR_STACK,
                            NULL, 3, &s_supervisor_task, MUSE_BIG_CAPS) != pdPASS) {
        s_supervisor_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
#endif

void muse_portal_prepare_worker(void)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    pthread_mutex_lock(&s_transition_lock);
    pthread_mutex_lock(&s_lock);
    bool pending = s_window_started && !s_supervisor_task;
    bool active = pending && muse_portal_auth_active(&s_auth, esp_timer_get_time());
    pthread_mutex_unlock(&s_lock);
    if (!pending) {
        pthread_mutex_unlock(&s_transition_lock);
        return;
    }
    if (!active) {
        __atomic_store_n(&s_https_error, ESP_ERR_TIMEOUT, __ATOMIC_RELEASE);
        ESP_LOGI(TAG, "configuration window expired (preparation timeout)");
        close_transition_held();
        pthread_mutex_unlock(&s_transition_lock);
        return;
    }
    bool paused = s_link_suspended;
    pthread_mutex_unlock(&s_transition_lock);
    if (!paused && !muse_link_portal_suspend()) return;

    pthread_mutex_lock(&s_transition_lock);
    pthread_mutex_lock(&s_lock);
    active = s_window_started && muse_portal_auth_active(&s_auth, esp_timer_get_time());
    pthread_mutex_unlock(&s_lock);
    if (!active) {
        muse_link_portal_resume();
    } else if (!s_supervisor_task) {
        s_link_suspended = true;
        if (!paused) ESP_LOGI(TAG, "Link paused before HTTPS worker allocation");
        esp_err_t err = start_supervisor();
        __atomic_store_n(&s_https_error, err, __ATOMIC_RELEASE);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "HTTPS supervisor waiting for memory: heap=%u largest=%u",
                     (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        }
    }
    pthread_mutex_unlock(&s_transition_lock);
#endif
}

#if CONFIG_MUSE_BOARD_AI_PASSPORT
/* C3 uses HTTPS as its only browser configuration transport. BLE remains a
 * Link pairing transport, but this portal never allocates a second worker. */
static esp_err_t start_workers(void)
{
    pthread_mutex_lock(&s_lock);
    s_ble_ready = false;
    pthread_mutex_unlock(&s_lock);
    return ESP_OK;
}
#else
static esp_err_t start_workers(void)
{
    QueueHandle_t jobs = xQueueCreateWithCaps(2, sizeof(ble_job_t), MUSE_BIG_CAPS);
    if (!jobs) return ESP_ERR_NO_MEM;
    s_ble_jobs = jobs;
    if (xTaskCreateWithCaps(ble_worker, "config_ble", 8192, NULL, 3,
                            &s_ble_worker_task, MUSE_BIG_CAPS) != pdPASS) {
        s_ble_jobs = NULL;
        s_ble_worker_task = NULL;
        vQueueDeleteWithCaps(jobs);
        return ESP_ERR_NO_MEM;
    }
    pthread_mutex_lock(&s_lock);
    s_ble_ready = true;
    pthread_mutex_unlock(&s_lock);
    return ESP_OK;
}
#endif

esp_err_t muse_portal_init(void)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    /* C3 has no Portal worker until the user opens the HTTPS window. */
    return ESP_OK;
#else
    pthread_mutex_lock(&s_transition_lock);
    if (s_ble_ready) {
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_OK;
    }
    QueueHandle_t jobs = xQueueCreateWithCaps(2, sizeof(ble_job_t), MUSE_BIG_CAPS);
    if (!jobs) {
        log_init_failure("ble queue");
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_ERR_NO_MEM;
    }
    s_ble_jobs = jobs;
    s_ble_worker_task = NULL;
    s_supervisor_task = NULL;
    BaseType_t rc = xTaskCreateWithCaps(ble_worker, "config_ble", 8192, NULL, 3,
                                        &s_ble_worker_task, MUSE_BIG_CAPS);
    if (rc != pdPASS) {
        log_init_failure("ble worker task");
        goto fail;
    }
    rc = xTaskCreateWithCaps(supervisor, "config_window", 4096, NULL, 3,
                             &s_supervisor_task, MUSE_BIG_CAPS);
    if (rc != pdPASS) {
        log_init_failure("supervisor task");
        goto fail;
    }
    pthread_mutex_lock(&s_lock);
    s_ble_ready = true;
    pthread_mutex_unlock(&s_lock);
    pthread_mutex_unlock(&s_transition_lock);
    return ESP_OK;
fail:
    pthread_mutex_lock(&s_lock);
    s_ble_ready = false;
    pthread_mutex_unlock(&s_lock);
    if (s_supervisor_task) {
        vTaskDeleteWithCaps(s_supervisor_task);
        s_supervisor_task = NULL;
    }
    if (s_ble_worker_task) {
        vTaskDeleteWithCaps(s_ble_worker_task);
        s_ble_worker_task = NULL;
    }
    s_ble_jobs = NULL;
    vQueueDeleteWithCaps(jobs);
    pthread_mutex_unlock(&s_transition_lock);
    return ESP_ERR_NO_MEM;
#endif
}

esp_err_t muse_portal_open(void)
{
    pthread_mutex_lock(&s_transition_lock);
    pthread_mutex_lock(&s_lock);
    bool already_active = muse_portal_auth_active(&s_auth, esp_timer_get_time());
    pthread_mutex_unlock(&s_lock);
    if (already_active) {
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_OK;
    }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    /* A just-closed supervisor may still be unwinding. Do not start a second
     * task against the same Portal state; the next button press retries. */
    if (s_supervisor_task) {
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_ERR_INVALID_STATE;
    }
#endif
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    /* The resource lease covers the whole HTTPS window and excludes recording
     * or Qwen TTS. Suspend Link only after taking it, and recheck voice state
     * to close the PTT race. */
    if (s_resource_held || muse_voice_busy() || !muse_resource_acquire(MUSE_RESOURCE_PORTAL)) {
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_resource_held = true;
    if (muse_voice_busy()) {
        s_resource_held = false;
        muse_resource_release(MUSE_RESOURCE_PORTAL);
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t admission = start_workers();
    if (admission != ESP_OK) {
        s_link_suspended = false;
        muse_link_portal_resume();
        s_resource_held = false;
        muse_resource_release(MUSE_RESOURCE_PORTAL);
        pthread_mutex_unlock(&s_transition_lock);
        return admission;
    }
#endif
    char pin[7], token[33];
    uint8_t random[16];
    uint32_t n;
    /* The login token and PIN are secrets: secure_random(), never esp_random. */
    if (!secure_random(random, sizeof(random)) || !secure_random(&n, sizeof(n))) {
        secure_random_ready();   /* logs the refusal once */
        close_transition_held();
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_ERR_INVALID_STATE;
    }
    for (unsigned i = 0; i < sizeof(random); i++) snprintf(token + i * 2, 3, "%02x", random[i]);
    snprintf(pin, sizeof(pin), "%06u", (unsigned)(n % 1000000U));
    pthread_mutex_lock(&s_lock);
    if (muse_portal_auth_active(&s_auth, esp_timer_get_time())) {
        pthread_mutex_unlock(&s_lock);
        pthread_mutex_unlock(&s_transition_lock);
        return ESP_OK;
    }
    /* An expired window may not have been collected yet when the user taps
     * the switch again. Reuse the same server and create a fresh auth token,
     * but first wait for an owned finish to release upload.tmp. */
    bool reuse_window = s_window_started;
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    if (!reuse_window) s_ble_was_on = muse_settings_ble_on();
#endif
    s_window_started = true;
    s_ble_connection = UINT16_MAX;
    s_ble_generation++;
    if (reuse_window) {
        cancel_finish_locked();
        muse_portal_auth_close(&s_auth);
        cJSON_free(s_ble_response); s_ble_response = NULL;
    }
    pthread_mutex_unlock(&s_lock);
#if CONFIG_MUSE_DIY
    if (reuse_window) {
        finish_wait();
        muse_diy_abort();
        pthread_mutex_lock(&s_lock);
        s_upload_owner = 0;
        pthread_mutex_unlock(&s_lock);
    }
#endif
    pthread_mutex_lock(&s_lock);
    muse_portal_auth_open(&s_auth, esp_timer_get_time(), pin, token);
    cJSON_free(s_ble_response); s_ble_response = NULL;
    pthread_mutex_unlock(&s_lock);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    s_https_retry_us = 0;
    __atomic_store_n(&s_https_error, ESP_OK, __ATOMIC_RELEASE);
#endif
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    muse_settings_set_ble_on(true);
#endif
    esp_err_t err = ESP_OK;
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
    if (muse_wifi_connected()) err = start_http();
#endif
    __atomic_store_n(&s_https_error, err, __ATOMIC_RELEASE);
    ESP_LOGI(TAG, "configuration window opened; https=%s wifi=%s",
             err == ESP_OK && muse_portal_ready() ? "ready" : "waiting", muse_wifi_connected() ? "up" : "down");
    if (err != ESP_OK) {
        close_transition_held();
        pthread_mutex_unlock(&s_transition_lock);
        return err;
    }
    /* C3's keeper pauses Link before allocating the supervisor's stack. */
    pthread_mutex_unlock(&s_transition_lock);
    return ESP_OK;
}

void muse_portal_close(void)
{
    pthread_mutex_lock(&s_transition_lock);
    close_transition_held();
    pthread_mutex_unlock(&s_transition_lock);
    ESP_LOGI(TAG, "configuration window closed");
}

bool muse_portal_status(char *pin, size_t cap, unsigned *remaining)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    bool ready = muse_portal_ready();
#else
    bool ready = true;
#endif
    pthread_mutex_lock(&s_lock);
    int64_t now = esp_timer_get_time();
    bool active = muse_portal_auth_active(&s_auth, now);
    if (pin && cap) strlcpy(pin, active && ready && !s_auth.authenticated ? s_auth.pin : "", cap);
    if (remaining) *remaining = active && ready ? (s_auth.deadline_us - now + 999999) / 1000000 : 0;
    pthread_mutex_unlock(&s_lock);
    return active;
}

esp_err_t muse_portal_https_error(void)
{
    return __atomic_load_n(&s_https_error, __ATOMIC_ACQUIRE);
}

bool muse_portal_ready(void)
{
    pthread_mutex_lock(&s_http_lock);
    bool ready = s_http != NULL;
    pthread_mutex_unlock(&s_http_lock);
    return ready;
}

bool muse_portal_ble_write(uint16_t connection, const void *data, size_t bytes)
{
    if (!bytes || bytes > 512) return false;
    pthread_mutex_lock(&s_lock);
    bool ok = s_ble_ready && muse_portal_auth_active(&s_auth, esp_timer_get_time()) &&
        (s_ble_connection == UINT16_MAX || s_ble_connection == connection);
    if (ok) {
        s_ble_connection = connection;
        ble_job_t job = { .connection = connection, .bytes = bytes, .generation = s_ble_generation };
        memcpy(job.body, data, bytes);
        ok = xQueueSend(s_ble_jobs, &job, 0) == pdTRUE;
        memset(&job, 0, sizeof(job));
    }
    pthread_mutex_unlock(&s_lock);
    return ok;
}

size_t muse_portal_ble_read(uint16_t connection, void *out, size_t cap)
{
    if (cap < 12) return 0;
    pthread_mutex_lock(&s_lock);
    uint32_t header[3] = { s_ble_sequence, 0, 0 };
    size_t n = 0;
    if (connection == s_ble_connection && muse_portal_auth_active(&s_auth, esp_timer_get_time()) && s_ble_response) {
        header[1] = strlen(s_ble_response);
        header[2] = s_ble_offset;
        n = header[1] - s_ble_offset;
        if (n > cap - 12) n = cap - 12;
        memcpy((uint8_t *)out + 12, s_ble_response + s_ble_offset, n);
    }
    memcpy(out, header, 12);
    pthread_mutex_unlock(&s_lock);
    return n + 12;
}

void muse_portal_ble_disconnected(uint16_t connection)
{
    pthread_mutex_lock(&s_transition_lock);
    pthread_mutex_lock(&s_lock);
    if (connection == s_ble_connection) {
        /* Revoke queued work and credentials before this connection handle is reused. */
        s_ble_connection = UINT16_MAX;
        s_ble_generation++;
        cancel_finish_locked();
        muse_portal_auth_close(&s_auth);
        cJSON_free(s_ble_response); s_ble_response = NULL;
    }
    pthread_mutex_unlock(&s_lock);
    pthread_mutex_unlock(&s_transition_lock);
}
