/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#include "muse_diy.h"

#include <dirent.h>
#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_partition.h"
#include "esp_random.h"
#include "esp_spiffs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "miniz.h"
#include "psa/crypto.h"

#include "muse_device_config.h"

#ifndef ESP_LOGI
#define ESP_LOGI(tag, ...) ((void)(tag))
#endif
#ifndef ESP_LOGE
#define ESP_LOGE(tag, ...) ((void)(tag))
#endif

#ifndef MUSE_DIY_ROOT
#define MUSE_DIY_ROOT "/diy"
#endif
#define UPLOAD_PATH MUSE_DIY_ROOT "/upload.tmp"
#define DIY_PSRAM_CAPS (MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT)
static const char *TAG = "muse_diy";

typedef struct {
    size_t limit;
    size_t reserved;
} diy_psram_budget_t;

typedef struct {
    muse_diy_finish_cancel_fn cancelled;
    void *context;
    diy_psram_budget_t *budget;
} diy_validation_context_t;

typedef struct diy_file {
    muse_diy_meta_t meta;
    char path[sizeof(MUSE_DIY_ROOT) + MUSE_DIY_SOURCE_MAX];
    struct diy_file *next;
} diy_file_t;

static void diy_memory_log(const char *stage, const diy_psram_budget_t *budget)
{
    (void)stage;
    (void)budget;
    ESP_LOGI(TAG, "validation %s: reserved=%u free=%u largest=%u",
             stage, (unsigned)(budget ? budget->reserved : 0),
             (unsigned)heap_caps_get_free_size(DIY_PSRAM_CAPS),
             (unsigned)heap_caps_get_largest_free_block(DIY_PSRAM_CAPS));
}

static void *diy_psram_alloc(size_t bytes, void *opaque)
{
    diy_validation_context_t *validation = opaque;
    diy_psram_budget_t *budget = validation ? validation->budget : NULL;
    size_t free_bytes = heap_caps_get_free_size(DIY_PSRAM_CAPS);
    size_t largest = heap_caps_get_largest_free_block(DIY_PSRAM_CAPS);
    if (!budget || bytes > budget->limit - (budget->reserved <= budget->limit ? budget->reserved : budget->limit) ||
        largest < bytes || free_bytes < bytes) return NULL;
    void *ptr = heap_caps_malloc(bytes, DIY_PSRAM_CAPS);
    if (ptr) budget->reserved += bytes;
    return ptr;
}

static void diy_psram_free(void *ptr, void *opaque)
{
    (void)opaque;
    heap_caps_free(ptr);
}

static bool diy_validation_yield(void *opaque)
{
    diy_validation_context_t *context = opaque;
    bool cancelled = context && context->cancelled && context->cancelled(context->context);
    if (cancelled) return true;
#if defined(ESP_PLATFORM)
    vTaskDelay(1);
#endif
    return false;
}

static SemaphoreHandle_t s_mutex;
static bool s_ready;
static diy_file_t *s_slots[MUSE_DIY_SLOTS], *s_retired, *s_pending, *s_displayed;
static uint64_t s_generation;
static FILE *s_upload;
static uint64_t s_upload_owner;
static unsigned s_upload_slot;
static size_t s_expected, s_received;
static uint8_t s_digest[32];
static int s_choice = -1;
static muse_mode_t s_mode = MUSE_MODE_COUNT;
static bool s_happy, s_enabled;
static int8_t s_actions[8];
static uint8_t s_sources[8];
static uint8_t s_extra_source;
static uint16_t s_extras;

static void lock(void) { xSemaphoreTake(s_mutex, portMAX_DELAY); }
static void unlock(void) { xSemaphoreGive(s_mutex); }

static bool enabled(void)
{
    muse_device_config_t config;
    muse_device_config_get(&config);
    return config.diy_enabled;
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_digest(const char *hex, uint8_t out[32])
{
    if (!hex || strnlen(hex, 65) != 64) return false;
    for (unsigned i = 0; i < 32; i++) {
        int a = hex_digit(hex[i * 2]), b = hex_digit(hex[i * 2 + 1]);
        if (a < 0 || b < 0) return false;
        out[i] = (uint8_t)(a * 16 + b);
    }
    return true;
}

static bool inflate_png(const uint8_t *in, size_t bytes, uint8_t *out, size_t expected)
{
    tinfl_decompressor *state = calloc(1, sizeof(*state));
    if (!state) return false;
    tinfl_init(state);
    size_t consumed = bytes, produced = expected;
    tinfl_status status = tinfl_decompress(state, in, &consumed, out, out, &produced,
        TINFL_FLAG_PARSE_ZLIB_HEADER | TINFL_FLAG_USING_NON_WRAPPING_OUTPUT_BUF);
    free(state);
    return status == TINFL_STATUS_DONE && consumed == bytes && produced == expected;
}

/* No catalog/display lock during flash reads, hashing or decompression. */
static esp_err_t inspect_file(diy_file_t *file, const uint8_t *expected_hash,
                              muse_diy_finish_cancel_fn cancelled, void *cancel_context)
{
    struct stat st;
    if (stat(file->path, &st) || st.st_size <= 0 || st.st_size > MUSE_DIY_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    size_t bytes = (size_t)st.st_size;
    diy_psram_budget_t budget = {
        .limit = heap_caps_get_free_size(DIY_PSRAM_CAPS),
    };
    diy_validation_context_t validation = {
        .cancelled = cancelled, .context = cancel_context, .budget = &budget,
    };
    uint8_t *data = diy_psram_alloc(bytes, &validation);
    if (!data) {
        diy_memory_log("data allocation failed", &budget);
        return ESP_ERR_NO_MEM;
    }
    FILE *fp = fopen(file->path, "rb");
    bool read = fp && fread(data, 1, bytes, fp) == bytes && !ferror(fp);
    if (fp) fclose(fp);
    esp_err_t err = ESP_ERR_INVALID_RESPONSE;
    uint8_t hash[32];
    size_t hash_bytes = 0;
    if (!read) {
        err = ESP_FAIL;
    } else if (psa_hash_compute(PSA_ALG_SHA_256, data, bytes, hash, sizeof(hash), &hash_bytes) != PSA_SUCCESS ||
               hash_bytes != sizeof(hash)) {
        err = ESP_FAIL;
    } else {
        diy_memory_log("hash complete", &budget);
        if (diy_validation_yield(&validation)) {
            err = ESP_ERR_INVALID_STATE;
        } else if (expected_hash && memcmp(hash, expected_hash, sizeof(hash))) {
            err = ESP_ERR_INVALID_CRC;
        } else {
            muse_diy_validate_result_t valid = muse_diy_validate_ex(
                data, bytes, &file->meta.image, inflate_png, diy_psram_alloc,
                diy_psram_free, diy_validation_yield, &validation);
            if (valid == MUSE_DIY_VALIDATE_NO_MEM) {
                diy_memory_log("compressed/raw allocation failed", &budget);
                err = ESP_ERR_NO_MEM;
            } else if (valid == MUSE_DIY_VALIDATE_OK) {
                file->meta.bytes = bytes;
                file->meta.present = true;
                for (unsigned i = 0; i < sizeof(hash); i++) snprintf(file->meta.sha256 + 2 * i, 3, "%02x", hash[i]);
                err = ESP_OK;
            }
        }
    }
    heap_caps_free(data);
    return err;
}

static const char *extension(muse_diy_format_t format)
{
    return format == MUSE_DIY_PNG ? "png" : format == MUSE_DIY_GIF ? "gif" : "del";
}

static void name_file(diy_file_t *file, const char *ext)
{
    snprintf(file->meta.source, sizeof(file->meta.source), "D:s%02u-%016" PRIx64 ".%s",
             file->meta.slot, file->meta.version, ext);
    snprintf(file->path, sizeof(file->path), "%s/%s", MUSE_DIY_ROOT, file->meta.source + 2);
}

static diy_file_t *new_file(unsigned slot)
{
    if (s_generation == UINT64_MAX) return NULL;
    diy_file_t *file = calloc(1, sizeof(*file));
    if (file) {
        file->meta.slot = slot;
        file->meta.version = ++s_generation;
    }
    return file;
}

static void publish(diy_file_t *file)
{
    lock();
    diy_file_t *old = s_slots[file->meta.slot];
    s_slots[file->meta.slot] = file;
    if (old) {
        old->next = s_retired;
        s_retired = old;
    }
    unlock();
}

/* Only the serial worker unlinks. The UI just pins/releases immutable records. */
static void collect(void)
{
    lock();
    diy_file_t *garbage = NULL;
    diy_file_t **link = &s_retired;
    while (*link) {
        diy_file_t *file = *link;
        if (file == s_pending || file == s_displayed) {
            link = &file->next;
        } else {
            *link = file->next;
            file->next = garbage;
            garbage = file;
        }
    }
    unlock();
    while (garbage) {
        diy_file_t *file = garbage;
        garbage = file->next;
        if (unlink(file->path) && errno != ENOENT) {
            lock();
            file->next = s_retired;
            s_retired = file;
            unlock();
        } else {
            free(file);
        }
    }
}

static bool parse_name(const char *name, unsigned *slot, uint64_t *version, char ext[4])
{
    int count = 0;
    if (sscanf(name, "s%2u-%16" SCNx64 ".%3s%n", slot, version, ext, &count) != 3 ||
        name[count] || *slot >= MUSE_DIY_SLOTS || !*version ||
        (strcmp(ext, "png") && strcmp(ext, "gif") && strcmp(ext, "del"))) return false;
    char canonical[32];
    snprintf(canonical, sizeof(canonical), "s%02u-%016" PRIx64 ".%s", *slot, *version, ext);
    return !strcmp(name, canonical);
}

static bool blank_partition(void)
{
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "diy");
    if (!part || !part->size) return false;
    uint8_t buf[1024];
    for (size_t offset = 0; offset < part->size;) {
        size_t bytes = part->size - offset;
        if (bytes > sizeof(buf)) bytes = sizeof(buf);
        if (esp_partition_read(part, offset, buf, bytes) != ESP_OK) return false;
        for (size_t i = 0; i < bytes; i++) if (buf[i] != 0xff) return false;
        offset += bytes;
    }
    return true;
}

esp_err_t muse_diy_init(void)
{
    if (s_ready) return ESP_OK;
    if (!s_mutex) s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex) return ESP_ERR_NO_MEM;
    esp_vfs_spiffs_conf_t conf = {
        .base_path = MUSE_DIY_ROOT,
        .partition_label = "diy",
        .max_files = 6,
        .format_if_mount_failed = false,
    };
    if (!esp_spiffs_mounted("diy")) {
        esp_err_t err = esp_vfs_spiffs_register(&conf);
        if (err == ESP_FAIL && blank_partition()) {
            err = esp_spiffs_format("diy");
            if (err == ESP_OK) err = esp_vfs_spiffs_register(&conf);
        }
        if (err != ESP_OK) return err;
    }
    if (psa_crypto_init() != PSA_SUCCESS) return ESP_FAIL;
    DIR *dir = opendir(MUSE_DIY_ROOT);
    if (!dir) return ESP_FAIL;
    /* Failed startup is retryable; discard the previous incomplete catalog. */
    for (unsigned i = 0; i < MUSE_DIY_SLOTS; i++) {
        free(s_slots[i]);
        s_slots[i] = NULL;
    }
    struct dirent *entry;
    esp_err_t err = ESP_OK;
    while ((entry = readdir(dir))) {
        unsigned slot;
        uint64_t version;
        char ext[4];
        if (!parse_name(entry->d_name, &slot, &version, ext)) continue;
        if (version > s_generation) s_generation = version;
        if (s_slots[slot] && s_slots[slot]->meta.version >= version) continue;
        diy_file_t *file = calloc(1, sizeof(*file));
        if (!file) { err = ESP_ERR_NO_MEM; break; }
        file->meta.slot = slot;
        file->meta.version = version;
        name_file(file, ext);
        free(s_slots[slot]);
        s_slots[slot] = file;
    }
    closedir(dir);
    if (err != ESP_OK) return err;
    for (unsigned i = 0; i < MUSE_DIY_SLOTS; i++) {
        diy_file_t *file = s_slots[i];
        if (!file || !strcmp(strrchr(file->path, '.'), ".del")) continue;
        esp_err_t inspected = inspect_file(file, NULL, NULL, NULL);
        if (inspected == ESP_ERR_NO_MEM) return inspected;
        /* A corrupt latest version is not permission to resurrect an older one. */
        if (inspected != ESP_OK || strcmp(strrchr(file->path, '.') + 1, extension(file->meta.image.format))) {
            file->meta.present = false;
        }
    }
    dir = opendir(MUSE_DIY_ROOT);
    if (!dir) return ESP_FAIL;
    while ((entry = readdir(dir))) {
        unsigned slot;
        uint64_t version;
        char ext[4];
        if (!parse_name(entry->d_name, &slot, &version, ext) ||
            !strcmp(entry->d_name, s_slots[slot]->meta.source + 2)) continue;
        char path[sizeof(MUSE_DIY_ROOT) + MUSE_DIY_SOURCE_MAX];
        snprintf(path, sizeof(path), "%s/s%02u-%016" PRIx64 ".%s", MUSE_DIY_ROOT, slot, version, ext);
        unlink(path);
    }
    closedir(dir);
    unlink(UPLOAD_PATH);
    s_ready = true;
    return ESP_OK;
}

void muse_diy_abort(void)
{
    if (s_upload) fclose(s_upload);
    s_upload = NULL;
    s_upload_owner = 0;
    s_expected = s_received = 0;
    if (s_ready) unlink(UPLOAD_PATH);
}

esp_err_t muse_diy_begin_owned(unsigned slot, size_t bytes, const char *sha256_hex,
                               uint64_t owner)
{
    if (!s_ready || s_upload || !enabled()) return ESP_ERR_INVALID_STATE;
    if (slot >= MUSE_DIY_SLOTS || !parse_digest(sha256_hex, s_digest)) return ESP_ERR_INVALID_ARG;
    if (!bytes || bytes > MUSE_DIY_MAX_BYTES) return ESP_ERR_INVALID_SIZE;
    collect();
    s_upload = fopen(UPLOAD_PATH, "wb");
    if (!s_upload) return ESP_FAIL;
    s_upload_owner = owner;
    s_upload_slot = slot;
    s_expected = bytes;
    s_received = 0;
    return ESP_OK;
}

esp_err_t muse_diy_begin(unsigned slot, size_t bytes, const char *sha256_hex)
{
    return muse_diy_begin_owned(slot, bytes, sha256_hex, 0);
}

esp_err_t muse_diy_chunk(size_t offset, const void *data, size_t bytes)
{
    if (!s_upload) return ESP_ERR_INVALID_STATE;
    if (!enabled()) { muse_diy_abort(); return ESP_ERR_INVALID_STATE; }
    if (offset != s_received || bytes > s_expected - s_received || (!data && bytes)) return ESP_ERR_INVALID_ARG;
    if (bytes && fwrite(data, 1, bytes, s_upload) != bytes) {
        muse_diy_abort();
        return ESP_FAIL;
    }
    s_received += bytes;
    return ESP_OK;
}

static bool sync_close(void)
{
    bool ok = !ferror(s_upload) && fflush(s_upload) == 0;
    if (ok && fsync(fileno(s_upload))) ok = false;
    if (fclose(s_upload)) ok = false;
    s_upload = NULL;
    return ok;
}

static bool finish_cancelled(muse_diy_finish_cancel_fn cancelled, void *context)
{
    return cancelled && cancelled(context);
}

esp_err_t muse_diy_finish_owned(uint64_t owner, muse_diy_finish_cancel_fn cancelled,
                                muse_diy_finish_commit_fn commit, void *context)
{
    if (!s_upload || s_upload_owner != owner) return ESP_ERR_INVALID_STATE;
    if (finish_cancelled(cancelled, context)) {
        muse_diy_abort();
        return ESP_ERR_INVALID_STATE;
    }
    if (!enabled()) { muse_diy_abort(); return ESP_ERR_INVALID_STATE; }
    if (s_received != s_expected) { muse_diy_abort(); return ESP_ERR_INVALID_SIZE; }
    if (!sync_close()) { muse_diy_abort(); return ESP_FAIL; }
    if (finish_cancelled(cancelled, context)) {
        muse_diy_abort();
        return ESP_ERR_INVALID_STATE;
    }
    diy_file_t *file = new_file(s_upload_slot);
    if (!file) { muse_diy_abort(); return ESP_ERR_NO_MEM; }
    snprintf(file->path, sizeof(file->path), "%s", UPLOAD_PATH);
    esp_err_t err = inspect_file(file, s_digest, cancelled, context);
    if (finish_cancelled(cancelled, context)) err = ESP_ERR_INVALID_STATE;
    else if (err == ESP_OK && !enabled()) err = ESP_ERR_INVALID_STATE;
    bool renamed = false;
    if (err == ESP_OK && finish_cancelled(cancelled, context)) err = ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) {
        name_file(file, extension(file->meta.image.format));
        if (rename(UPLOAD_PATH, file->path)) err = ESP_FAIL;
        else renamed = true;
    }
    /* Close/disconnect may win until the commit gate. If it does, remove only
     * this new pathname; the old published record and file remain untouched. */
    if (err == ESP_OK && commit && !commit(context)) err = ESP_ERR_INVALID_STATE;
    if (err == ESP_OK) {
        publish(file);
    } else {
        if (renamed) unlink(file->path);
        free(file);
    }
    muse_diy_abort();
    collect();
    return err;
}

esp_err_t muse_diy_finish(void)
{
    return muse_diy_finish_owned(0, NULL, NULL, NULL);
}

esp_err_t muse_diy_delete(unsigned slot)
{
    if (!s_ready || s_upload) return ESP_ERR_INVALID_STATE;
    if (slot >= MUSE_DIY_SLOTS) return ESP_ERR_INVALID_ARG;
    collect();
    lock();
    bool exists = s_slots[slot] && s_slots[slot]->meta.present;
    unlock();
    if (!exists) return ESP_ERR_NOT_FOUND;
    diy_file_t *file = new_file(slot);
    if (!file) return ESP_ERR_NO_MEM;
    name_file(file, "del");
    s_upload = fopen(UPLOAD_PATH, "wb");
    if (!s_upload) { free(file); return ESP_FAIL; }
    if (!sync_close() || rename(UPLOAD_PATH, file->path)) {
        muse_diy_abort(); free(file);
        return ESP_FAIL;
    }
    publish(file);
    collect();
    return ESP_OK;
}

esp_err_t muse_diy_meta(unsigned slot, muse_diy_meta_t *out)
{
    if (!out || slot >= MUSE_DIY_SLOTS) return ESP_ERR_INVALID_ARG;
    memset(out, 0, sizeof(*out));
    out->slot = slot;
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    lock();
    if (s_slots[slot]) *out = s_slots[slot]->meta;
    unlock();
    return ESP_OK;
}

bool muse_diy_present(unsigned slot)
{
    muse_diy_meta_t meta;
    return muse_diy_meta(slot, &meta) == ESP_OK && meta.present;
}

const char *muse_diy_source(muse_mode_t mode, bool happy)
{
    if (!s_ready) return NULL;
    muse_device_config_t config;
    muse_device_config_get(&config);
    lock();
    bool changed = mode != s_mode || happy != s_happy || config.diy_enabled != s_enabled ||
        config.extras != s_extras || config.extras_source != s_extra_source ||
        memcmp(config.actions, s_actions, sizeof(s_actions)) ||
        memcmp(config.image_sources, s_sources, sizeof(s_sources));
    s_mode = mode; s_happy = happy; s_enabled = config.diy_enabled;
    s_extras = config.extras;
    memcpy(s_actions, config.actions, sizeof(s_actions));
    memcpy(s_sources, config.image_sources, sizeof(s_sources));
    s_extra_source = config.extras_source;
    if (!s_enabled || mode < MUSE_MODE_BOOT || mode >= MUSE_MODE_COUNT) {
        s_pending = NULL;
        s_choice = -1;
    } else {
        if (changed) {
            unsigned action = happy ? 7 : (unsigned)mode;
            s_choice = config.image_sources[action] == MUSE_IMAGE_DIY ? s_actions[action] : -1;
            bool extra_mode = mode == MUSE_MODE_IDLE || mode == MUSE_MODE_LISTENING ||
                              mode == MUSE_MODE_THINKING || mode == MUSE_MODE_SPEAKING;
            if (!happy && extra_mode && config.extras_source == MUSE_IMAGE_DIY && esp_random() % 5 == 0) {
                unsigned candidates[MUSE_DIY_SLOTS], count = 0;
                for (unsigned i = 0; i < MUSE_DIY_SLOTS; i++) {
                    if ((s_extras & (1u << i)) && s_slots[i] && s_slots[i]->meta.present) candidates[count++] = i;
                }
                if (count) s_choice = (int)candidates[esp_random() % count];
            }
        }
        s_pending = s_choice >= 0 && s_choice < (int)MUSE_DIY_SLOTS ? s_slots[s_choice] : NULL;
        if (s_pending && !s_pending->meta.present) s_pending = NULL;
    }
    const char *source = s_pending ? s_pending->meta.source : NULL;
    unlock();
    return source;
}

void muse_diy_displayed(const char *source)
{
    if (!s_ready) return;
    lock();
    s_displayed = source && s_pending && source == s_pending->meta.source ? s_pending : NULL;
    unlock();
}
