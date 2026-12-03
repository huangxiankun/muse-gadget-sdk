#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include "cJSON.h"

typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_INVALID_RESPONSE 0x108
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4

typedef int psa_status_t;
#define PSA_SUCCESS 0
#define PSA_ALG_SHA_1 1
psa_status_t psa_hash_compute(int alg, const uint8_t *input, size_t input_len,
                             uint8_t *output, size_t output_size, size_t *output_length);
int mbedtls_base64_encode(uint8_t *out, size_t capacity, size_t *written,
                         const uint8_t *input, size_t bytes);

#define ESP_TLS_ERR_SSL_WANT_READ (-0x6900)
#define ESP_TLS_ERR_SSL_WANT_WRITE (-0x6880)

#define ESP_LOGI(tag, format, ...) do { (void)(tag); if (0) fprintf(stderr, format, ##__VA_ARGS__); } while (0)
#define ESP_LOGW(tag, format, ...) do { (void)(tag); if (0) fprintf(stderr, format, ##__VA_ARGS__); } while (0)
#define ESP_LOGE(tag, format, ...) do { (void)(tag); if (0) fprintf(stderr, format, ##__VA_ARGS__); } while (0)

typedef int esp_event_base_t;
typedef struct fake_tls esp_tls_t;
typedef struct {
    esp_err_t (*crt_bundle_attach)(void *);
    int timeout_ms;
    bool non_block;
    const char *common_name;
    bool skip_common_name;
} esp_tls_cfg_t;
esp_tls_t *esp_tls_init(void);
void esp_tls_conn_destroy(esp_tls_t *tls);
int esp_tls_conn_new_sync(const char *hostname, int hostlen, int port,
                          const esp_tls_cfg_t *cfg, esp_tls_t *tls);
int esp_tls_conn_new_async(const char *hostname, int hostlen, int port,
                           const esp_tls_cfg_t *cfg, esp_tls_t *tls);
ssize_t esp_tls_conn_read(esp_tls_t *tls, void *data, size_t len);
ssize_t esp_tls_conn_write(esp_tls_t *tls, const void *data, size_t len);
esp_err_t esp_tls_get_conn_sockfd(const esp_tls_t *tls, int *sockfd);

esp_err_t esp_crt_bundle_attach(void *cfg);
void *heap_caps_malloc(size_t bytes, unsigned caps);
void heap_caps_free(void *ptr);
size_t heap_caps_get_free_size(unsigned caps);
size_t heap_caps_get_largest_free_block(unsigned caps);
int64_t esp_timer_get_time(void);
uint32_t esp_random(void);
void esp_fill_random(void *buffer, size_t length);

bool muse_proxy_on(void);
int muse_proxy_tls_connect(const char *hostname, int hostlen, int port,
                          const esp_tls_cfg_t *cfg, esp_tls_t *tls);
int lwip_fcntl(int fd, int cmd, int flags);

typedef struct fake_queue *QueueHandle_t;
typedef struct fake_task *TaskHandle_t;
typedef enum { eRunning, eSuspended, eDeleted } eTaskState;
eTaskState eTaskGetState(TaskHandle_t task);
void vTaskSuspend(TaskHandle_t task);
void vTaskDeleteWithCaps(TaskHandle_t task);
unsigned uxTaskGetStackHighWaterMark(TaskHandle_t task);
typedef int BaseType_t;
typedef uint32_t TickType_t;
#define pdMS_TO_TICKS(ms) (ms)
#define pdTRUE 1
#define pdPASS 1
#define pdFALSE 0
#define pdFAIL 0
#define portMAX_DELAY UINT32_MAX
QueueHandle_t xQueueCreate(unsigned count, unsigned size);
QueueHandle_t xQueueCreateWithCaps(unsigned count, unsigned size, unsigned caps);
BaseType_t xQueueReceive(QueueHandle_t queue, void *out, TickType_t wait);
BaseType_t xQueueSend(QueueHandle_t queue, const void *item, TickType_t wait);
unsigned uxQueueMessagesWaiting(QueueHandle_t queue);
void vQueueDelete(QueueHandle_t queue);
void vQueueDeleteWithCaps(QueueHandle_t queue);
BaseType_t xTaskCreate(void (*entry)(void *), const char *name, unsigned stack,
                       void *arg, unsigned priority, void *handle);
BaseType_t xTaskCreateWithCaps(void (*entry)(void *), const char *name, unsigned stack,
                               void *arg, unsigned priority, void *handle, unsigned caps);
void vTaskDelay(uint32_t ticks);
