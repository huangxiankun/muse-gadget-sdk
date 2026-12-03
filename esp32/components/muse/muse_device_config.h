#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t version;
    bool chinese;
    bool tts_enabled;
    bool triggered;
    bool diy_enabled;
    uint16_t segment_chars;
    char endpoint[256];
    char model[96];
    char voice[96];
    char api_key[256];
    int8_t actions[8];
    uint8_t image_sources[8]; /* 0 native, 1 小聆, 2 DIY */
    uint8_t extras_source;     /* 1 小聆, 2 DIY */
    uint16_t extras;
} muse_device_config_t;

/*
 * API-key precedence is deliberately explicit:
 *
 *   CONFIG_MUSE_QWEN_TTS_API_KEY (when non-empty) > config_v2/config_v1 NVS.
 *
 * The build key is overlaid only on reads, so it is never written back to NVS
 * by muse_device_config_set() and a portal/runtime key cannot replace it. When
 * no build key is configured, the v2 runtime key and the v1 migration remain
 * compatible with existing devices. No accessor logs or prints the key.
 */
bool muse_device_config_build_api_key(void);

typedef enum {
    MUSE_IMAGE_NATIVE = 0,
    MUSE_IMAGE_XIAOLING = 1,
    MUSE_IMAGE_DIY = 2,
} muse_image_source_t;

void muse_device_config_get(muse_device_config_t *out);
esp_err_t muse_device_config_set(const muse_device_config_t *config);
bool muse_device_config_valid(const muse_device_config_t *config);

#ifdef __cplusplus
}
#endif
