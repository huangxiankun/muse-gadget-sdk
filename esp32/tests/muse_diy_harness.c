/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#include <assert.h>
#include <pthread.h>
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <zlib.h>
#ifdef __APPLE__
#include <CommonCrypto/CommonDigest.h>
#else
#include <openssl/sha.h>
#endif

typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG, ESP_ERR_INVALID_SIZE, ESP_ERR_INVALID_STATE,
       ESP_ERR_NO_MEM, ESP_ERR_NOT_FOUND, ESP_ERR_INVALID_CRC, ESP_ERR_INVALID_RESPONSE };
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_INTERNAL 2
#define MALLOC_CAP_8BIT 4
static bool fail_psram_alloc;
static size_t fake_psram_free = 8u * 1024u * 1024u;
static size_t fake_psram_largest = 8u * 1024u * 1024u;
static void *heap_caps_malloc(size_t n, int caps)
{
    (void)caps;
    if (fail_psram_alloc) return NULL;
    return malloc(n);
}
static void heap_caps_free(void *p) { free(p); }
static size_t heap_caps_get_free_size(int caps) { (void)caps; return fake_psram_free; }
static size_t heap_caps_get_largest_free_block(int caps) { (void)caps; return fake_psram_largest; }
typedef pthread_mutex_t *SemaphoreHandle_t;
#define portMAX_DELAY 0
static SemaphoreHandle_t xSemaphoreCreateMutex(void)
{
    SemaphoreHandle_t p = malloc(sizeof(*p));
    assert(p && !pthread_mutex_init(p, NULL));
    return p;
}
static int xSemaphoreTake(SemaphoreHandle_t p, int delay) { (void)delay; return !pthread_mutex_lock(p); }
static int xSemaphoreGive(SemaphoreHandle_t p) { return !pthread_mutex_unlock(p); }
static unsigned random_value, random_calls;
static uint32_t esp_random(void)
{
    __atomic_fetch_add(&random_calls, 1, __ATOMIC_RELAXED);
    return __atomic_fetch_add(&random_value, 1, __ATOMIC_RELAXED);
}
typedef struct {
    const char *base_path, *partition_label;
    unsigned max_files;
    bool format_if_mount_failed;
} esp_vfs_spiffs_conf_t;
static int mount_error;
static bool mounted;
static unsigned format_calls, partition_reads;
static int partition_mode; /* 0=erased, 1=used, 2=read error, 3=missing */
typedef struct { size_t size; } esp_partition_t;
enum { ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS };
static const esp_partition_t *esp_partition_find_first(int type, int subtype, const char *label)
{
    assert(type == ESP_PARTITION_TYPE_DATA && subtype == ESP_PARTITION_SUBTYPE_DATA_SPIFFS);
    assert(!strcmp(label, "diy"));
    static const esp_partition_t partition = {8u * 1024u * 1024u};
    return partition_mode == 3 ? NULL : &partition;
}
static esp_err_t esp_partition_read(const esp_partition_t *part, size_t offset, void *out, size_t n)
{
    assert(offset <= part->size && n <= part->size - offset);
    partition_reads++;
    if (partition_mode == 2) return ESP_FAIL;
    memset(out, 0xff, n);
    /* A used byte at the very end catches prefix-only blank checks. */
    if (partition_mode == 1 && offset + n == part->size) ((uint8_t *)out)[n - 1] = 0;
    return ESP_OK;
}
static esp_err_t esp_spiffs_format(const char *label)
{
    assert(!strcmp(label, "diy") && partition_mode == 0);
    format_calls++;
    mount_error = 0;
    return ESP_OK;
}
static bool esp_spiffs_mounted(const char *label) { assert(!strcmp(label, "diy")); return mounted; }
static esp_err_t esp_vfs_spiffs_register(const esp_vfs_spiffs_conf_t *c)
{
    assert(!strcmp(c->partition_label, "diy") && !c->format_if_mount_failed);
    if (!mount_error) mounted = true;
    return mount_error;
}
typedef int psa_status_t;
#define PSA_SUCCESS 0
#define PSA_ALG_SHA_256 1
static psa_status_t psa_crypto_init(void) { return PSA_SUCCESS; }
static psa_status_t psa_hash_compute(int alg, const uint8_t *data, size_t bytes,
                                    uint8_t *out, size_t cap, size_t *written)
{
    assert(alg == PSA_ALG_SHA_256 && cap >= 32);
#ifdef __APPLE__
    CC_SHA256(data, (CC_LONG)bytes, out);
#else
    SHA256(data, bytes, out);
#endif
    *written = 32;
    return PSA_SUCCESS;
}
typedef int tinfl_decompressor;
typedef int tinfl_status;
#define TINFL_STATUS_DONE 0
#define TINFL_FLAG_PARSE_ZLIB_HEADER 1
#define TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF 4
static unsigned inflate_calls;
static void tinfl_init(tinfl_decompressor *s) { *s = 0; }
static tinfl_status tinfl_decompress(tinfl_decompressor *s, const uint8_t *in, size_t *bytes,
                                   uint8_t *base, uint8_t *out, size_t *cap, unsigned flags)
{
    (void)s;
    assert(base == out && flags == 5);
    inflate_calls++;
    z_stream z = {0};
    z.next_in = (Bytef *)in; z.avail_in = (uInt)*bytes;
    z.next_out = out; z.avail_out = (uInt)*cap;
    if (inflateInit(&z) != Z_OK) return -1;
    int err = inflate(&z, Z_FINISH);
    *bytes = z.total_in; *cap = z.total_out;
    inflateEnd(&z);
    return err == Z_STREAM_END ? 0 : -1;
}

static bool fail_write, fail_sync, fail_rename, fail_unlink;
static size_t write_file(const void *p, size_t size, size_t n, FILE *f)
{
    if (fail_write) { fail_write = false; return fwrite(p, size, n / 2, f); }
    return fwrite(p, size, n, f);
}
static int sync_file(int fd)
{
    if (fail_sync) { fail_sync = false; return -1; }
    return fsync(fd);
}
static int rename_file(const char *old, const char *next)
{
    if (fail_rename) { fail_rename = false; return -1; }
    return rename(old, next);
}
static int unlink_file(const char *path)
{
    if (fail_unlink) { fail_unlink = false; return -1; }
    return unlink(path);
}
#define fwrite write_file
#define fsync sync_file
#define rename rename_file
#define unlink unlink_file
#include "../components/muse/muse_diy.c"
#undef fwrite
#undef fsync
#undef rename
#undef unlink

static muse_device_config_t config;
void muse_device_config_get(muse_device_config_t *out) { *out = config; }

static uint8_t *read_file(const char *path, size_t *bytes)
{
    FILE *f = fopen(path, "rb");
    assert(f && !fseek(f, 0, SEEK_END));
    long n = ftell(f);
    assert(n >= 0 && !fseek(f, 0, SEEK_SET));
    uint8_t *p = malloc((size_t)n + 1);
    assert(p && fread(p, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    *bytes = (size_t)n;
    return p;
}

static int upload(unsigned slot, const char *path, const char *hash)
{
    size_t n;
    uint8_t *p = read_file(path, &n);
    int err = muse_diy_begin(slot, n, hash);
    for (size_t pos = 0; err == ESP_OK && pos < n;) {
        size_t chunk = n - pos > 113 ? 113 : n - pos;
        err = muse_diy_chunk(pos, p + pos, chunk);
        pos += chunk;
    }
    if (err == ESP_OK) err = muse_diy_finish();
    free(p);
    return err;
}

static bool running;
static unsigned reader_errors;
static void *reader(void *arg)
{
    (void)arg;
    while (__atomic_load_n(&running, __ATOMIC_RELAXED)) {
        const char *src = muse_diy_source(MUSE_MODE_IDLE, false);
        if (src) {
            char path[512];
            snprintf(path, sizeof(path), "%s/%s", MUSE_DIY_ROOT, src + 2);
            FILE *f = fopen(path, "rb");
            if (!f) reader_errors++;
            else { if (fgetc(f) == EOF) reader_errors++; fclose(f); }
        }
        muse_diy_displayed(src);
    }
    return NULL;
}

int main(void)
{
    config.diy_enabled = true;
    memset(config.image_sources, MUSE_IMAGE_DIY, sizeof(config.image_sources));
    config.extras_source = MUSE_IMAGE_DIY;
    memset(config.actions, -1, sizeof(config.actions));
    char op[32], path[1024], hash[128];
    const char *last_source = NULL;
    while (scanf("%31s", op) == 1) {
        unsigned slot = 0;
        size_t a = 0, b = 0;
        int result = 0;
        if (!strcmp(op, "init")) result = muse_diy_init();
        else if (!strcmp(op, "enabled")) { int v; assert(scanf("%d", &v) == 1); config.diy_enabled = v; }
        else if (!strcmp(op, "action")) {
            int value; assert(scanf("%u %d", &slot, &value) == 2 && slot < 8); config.actions[slot] = value;
        } else if (!strcmp(op, "image_source")) {
            unsigned value; assert(scanf("%u %u", &slot, &value) == 2 && slot < 8); config.image_sources[slot] = value;
        } else if (!strcmp(op, "extras_source")) {
            assert(scanf("%u", &slot) == 1); config.extras_source = slot;
        } else if (!strcmp(op, "extras")) { assert(scanf("%u", &slot) == 1); config.extras = slot; }
        else if (!strcmp(op, "rng")) { assert(scanf("%u", &random_value) == 1); }
        else if (!strcmp(op, "mount_error")) { assert(scanf("%d", &mount_error) == 1); }
        else if (!strcmp(op, "partition")) { assert(scanf("%d", &partition_mode) == 1); }
        else if (!strcmp(op, "alloc_fail")) { int v; assert(scanf("%d", &v) == 1); fail_psram_alloc = v; }
        else if (!strcmp(op, "psram_largest")) { assert(scanf("%zu", &fake_psram_largest) == 1); }
        else if (!strcmp(op, "psram_free")) { assert(scanf("%zu", &fake_psram_free) == 1); }
        else if (!strcmp(op, "mount_stats")) {
            printf("{\"formats\":%u,\"reads\":%u}\n", format_calls, partition_reads); continue;
        }
        else if (!strcmp(op, "upload")) {
            assert(scanf("%u %1023s %127s", &slot, path, hash) == 3); result = upload(slot, path, hash);
        } else if (!strcmp(op, "begin")) {
            assert(scanf("%u %zu %127s", &slot, &a, hash) == 3); result = muse_diy_begin(slot, a, hash);
        } else if (!strcmp(op, "chunk")) {
            assert(scanf("%zu %1023s %zu", &a, path, &b) == 3);
            size_t n; uint8_t *data = read_file(path, &n);
            assert(b <= n); result = muse_diy_chunk(a, data, b); free(data);
        } else if (!strcmp(op, "null_chunk")) result = muse_diy_chunk(0, NULL, 1);
        else if (!strcmp(op, "finish")) result = muse_diy_finish();
        else if (!strcmp(op, "abort")) muse_diy_abort();
        else if (!strcmp(op, "delete")) { assert(scanf("%u", &slot) == 1); result = muse_diy_delete(slot); }
        else if (!strcmp(op, "collect")) collect();
        else if (!strcmp(op, "meta")) {
            assert(scanf("%u", &slot) == 1);
            muse_diy_meta_t m;
            result = muse_diy_meta(slot, &m);
            printf("{\"err\":%d,\"present\":%d,\"bytes\":%zu,\"width\":%u,\"height\":%u,"
                   "\"frames\":%u,\"format\":%d,\"version\":%" PRIu64 ",\"source\":\"%s\",\"sha256\":\"%s\"}\n",
                   result, m.present, m.bytes, m.image.width, m.image.height, m.image.frames,
                   m.image.format, m.version, m.source, m.sha256);
            continue;
        } else if (!strcmp(op, "present")) {
            assert(scanf("%u", &slot) == 1); printf("{\"present\":%d}\n", muse_diy_present(slot)); continue;
        } else if (!strcmp(op, "source")) {
            int mode, happy; assert(scanf("%d %d", &mode, &happy) == 2);
            last_source = muse_diy_source((muse_mode_t)mode, happy);
            printf("{\"source\":\"%s\",\"rng\":%u}\n", last_source ? last_source : "", random_calls); continue;
        } else if (!strcmp(op, "display")) muse_diy_displayed(last_source);
        else if (!strcmp(op, "release")) muse_diy_displayed(NULL);
        else if (!strcmp(op, "pins")) {
            printf("{\"displayed\":%d,\"pending\":%d,\"display_exists\":%d,\"pending_exists\":%d}\n",
                   s_displayed != NULL, s_pending != NULL,
                   s_displayed && !access(s_displayed->path, F_OK), s_pending && !access(s_pending->path, F_OK));
            continue;
        } else if (!strcmp(op, "fault")) {
            assert(scanf("%31s", op) == 1);
            if (!strcmp(op, "write")) fail_write = true;
            else if (!strcmp(op, "sync")) fail_sync = true;
            else if (!strcmp(op, "rename")) fail_rename = true;
            else if (!strcmp(op, "unlink")) fail_unlink = true;
            else abort();
        } else if (!strcmp(op, "validate")) {
            assert(scanf("%1023s", path) == 1);
            size_t n; uint8_t *data = read_file(path, &n); muse_diy_image_t m;
            bool ok = muse_diy_validate(data, n, &m, inflate_png);
            printf("{\"valid\":%d,\"width\":%u,\"height\":%u,\"frames\":%u,\"format\":%d,\"inflate\":%u}\n",
                   ok, m.width, m.height, m.frames, m.format, inflate_calls);
            free(data); continue;
        } else if (!strcmp(op, "stress")) {
            assert(scanf("%1023s %127s", path, hash) == 2);
            config.actions[1] = 0; config.extras = 0;
            pthread_t thread;
            __atomic_store_n(&running, true, __ATOMIC_RELAXED);
            assert(!pthread_create(&thread, NULL, reader, NULL));
            for (unsigned i = 0; i < 80; i++) assert(upload(0, path, hash) == ESP_OK);
            __atomic_store_n(&running, false, __ATOMIC_RELAXED);
            assert(!pthread_join(thread, NULL));
            result = (int)reader_errors;
        } else abort();
        printf("{\"err\":%d}\n", result);
    }
    return 0;
}
