#include "muse_device_config.h"

#include <pthread.h>
#include <string.h>
#include "nvs.h"

#if defined(ESP_PLATFORM)
#include "sdkconfig.h"
#endif

/* Host harnesses do not have an ESP-IDF-generated sdkconfig.h. Keep their
 * defaults identical to Kconfig while allowing them to inject a test key with
 * -DCONFIG_MUSE_QWEN_TTS_API_KEY=\"...\". */
#ifndef CONFIG_MUSE_QWEN_TTS_API_KEY
#define CONFIG_MUSE_QWEN_TTS_API_KEY ""
#endif
#ifndef CONFIG_MUSE_QWEN_TTS_ENDPOINT
#define CONFIG_MUSE_QWEN_TTS_ENDPOINT "wss://token-plan.maas.qianwenaiapi.com/api-ws/v1/inference"
#endif
#ifndef CONFIG_MUSE_QWEN_TTS_MODEL
#define CONFIG_MUSE_QWEN_TTS_MODEL "qwen-audio-3.0-tts-plus"
#endif
#ifndef CONFIG_MUSE_QWEN_TTS_VOICE
#define CONFIG_MUSE_QWEN_TTS_VOICE "longanhuan_v3.6"
#endif

static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
static muse_device_config_t s_config = {
    .version = 2, .chinese = true, .segment_chars = 200,
    .model = CONFIG_MUSE_QWEN_TTS_MODEL, .voice = CONFIG_MUSE_QWEN_TTS_VOICE,
    .endpoint = CONFIG_MUSE_QWEN_TTS_ENDPOINT,
    .actions = { -1, -1, -1, -1, -1, -1, -1, -1 },
    .image_sources = { 1, 1, 1, 1, 1, 1, 1, 1 },
    .extras_source = MUSE_IMAGE_XIAOLING,
    .extras = 0xff,
};

bool muse_device_config_build_api_key(void)
{
    /* This returns only presence, never the secret itself. */
    return CONFIG_MUSE_QWEN_TTS_API_KEY[0] != '\0';
}

bool muse_device_config_valid(const muse_device_config_t *c)
{
    if (!c || c->version != 2 || c->segment_chars < 20 || c->segment_chars > 500 ||
        !memchr(c->endpoint, 0, sizeof(c->endpoint)) ||
        !memchr(c->model, 0, sizeof(c->model)) ||
        !memchr(c->voice, 0, sizeof(c->voice)) ||
        !memchr(c->api_key, 0, sizeof(c->api_key))) return false;
    if (c->endpoint[0] && ((strncmp(c->endpoint, "wss://", 6) &&
        strncmp(c->endpoint, "https://", 8)) ||
        !c->endpoint[8] || strpbrk(c->endpoint, "\r\n\t @#"))) return false;
    if (strpbrk(c->api_key, "\r\n") || strpbrk(c->model, "\r\n") ||
        strpbrk(c->voice, "\r\n")) return false;
    /* The TTS switch is intentionally independent from its credentials.  This
     * lets the device remember the user's choice while the endpoint/key/voice
     * are being entered; playback reports an actionable configuration error. */
    for (unsigned i = 0; i < 8; i++) {
        if (c->actions[i] < -1 || c->actions[i] > 15) return false;
        if (c->image_sources[i] > MUSE_IMAGE_DIY) return false;
    }
    if (c->extras_source != MUSE_IMAGE_XIAOLING && c->extras_source != MUSE_IMAGE_DIY) return false;
    return true;
}

static void load(void)
{
    nvs_handle_t h;
    if (nvs_open("muse_device", NVS_READONLY, &h) != ESP_OK) return;
    muse_device_config_t config;
    size_t n = sizeof(config);
    if (nvs_get_blob(h, "config_v2", &config, &n) == ESP_OK &&
        n == sizeof(config) && muse_device_config_valid(&config)) {
        s_config = config;
    } else {
        /* Migrate the previous layout: an assigned slot was already DIY;
         * an unassigned action fell through to the bundled 小聆 avatar. */
        struct old_config {
            uint32_t version; bool chinese, tts_enabled, triggered, diy_enabled;
            uint16_t segment_chars; char endpoint[256], model[96], voice[96], api_key[256];
            int8_t actions[8]; uint16_t extras;
        } old;
        n = sizeof(old);
        if (nvs_get_blob(h, "config_v1", &old, &n) == ESP_OK && n == sizeof(old) && old.version == 1) {
            muse_device_config_t migrated = s_config;
            migrated.chinese = old.chinese; migrated.tts_enabled = old.tts_enabled;
            migrated.triggered = old.triggered; migrated.diy_enabled = old.diy_enabled;
            migrated.segment_chars = old.segment_chars; migrated.extras = old.extras;
            migrated.extras_source = MUSE_IMAGE_DIY;
            memcpy(migrated.endpoint, old.endpoint, sizeof(old.endpoint));
            memcpy(migrated.model, old.model, sizeof(old.model));
            memcpy(migrated.voice, old.voice, sizeof(old.voice));
            memcpy(migrated.api_key, old.api_key, sizeof(old.api_key));
            memcpy(migrated.actions, old.actions, sizeof(old.actions));
            for (unsigned i = 0; i < 8; i++)
                migrated.image_sources[i] = old.actions[i] >= 0 ? MUSE_IMAGE_DIY : MUSE_IMAGE_XIAOLING;
            if (muse_device_config_valid(&migrated)) s_config = migrated;
            memset(&migrated, 0, sizeof(migrated));
        }
        memset(&old, 0, sizeof(old));
    }
    memset(&config, 0, sizeof(config));
    nvs_close(h);
}

void muse_device_config_get(muse_device_config_t *out)
{
    if (!out) return;
    pthread_once(&s_once, load);
    pthread_mutex_lock(&s_lock);
    *out = s_config;
    if (muse_device_config_build_api_key()) {
        /* The generated sdkconfig value wins without ever entering NVS. */
        strlcpy(out->api_key, CONFIG_MUSE_QWEN_TTS_API_KEY, sizeof(out->api_key));
    }
    pthread_mutex_unlock(&s_lock);
}

esp_err_t muse_device_config_set(const muse_device_config_t *config)
{
    if (!muse_device_config_valid(config)) return ESP_ERR_INVALID_ARG;
    pthread_once(&s_once, load);
    pthread_mutex_lock(&s_lock);
    /* Keep the effective build key out of NVS. Preserve an older runtime key
     * as an unused compatibility fallback rather than destroying it; the build
     * key still wins on every read and cannot be replaced through the portal. */
    muse_device_config_t stored = *config;
    if (muse_device_config_build_api_key()) {
        memcpy(stored.api_key, s_config.api_key, sizeof(stored.api_key));
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open("muse_device", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "config_v2", &stored, sizeof(stored));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err == ESP_OK) s_config = stored;
    memset(&stored, 0, sizeof(stored));
    pthread_mutex_unlock(&s_lock);
    return err;
}
