/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "muse_emoji.h"

#if CONFIG_MUSE_EMOJI_AVATAR

#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "esp_random.h"
#include "esp_spiffs.h"
#include "lvgl.h"

static const char *TAG = "muse_emoji";
static bool s_mounted;
static char s_src[32];
static muse_mode_t s_last_mode = MUSE_MODE_COUNT;
static int s_last_extra = -1;
static bool s_last_happy;
static uint8_t s_last_mask;
static const char *s_file;

static const char *const s_mode_files[MUSE_MODE_COUNT] = {
    [MUSE_MODE_BOOT] = "boot.gif",
    [MUSE_MODE_IDLE] = "idle.gif",
    [MUSE_MODE_LISTENING] = "listening.gif",
    [MUSE_MODE_THINKING] = "thinking.gif",
    [MUSE_MODE_SPEAKING] = "speaking.gif",
    [MUSE_MODE_ERROR] = "error.gif",
    [MUSE_MODE_OFF] = "off.gif",
};

static const char *const s_extras[] = {
    "extra1.gif", "extra2.gif", "extra3.gif", "extra4.gif",
    "extra5.gif", "extra6.gif", "extra7.gif", "extra8.gif",
};

bool muse_emoji_mount(void)
{
    if (s_mounted) {
        return true;
    }
    esp_vfs_spiffs_conf_t conf = {
        .base_path = "/spiffs",
        .partition_label = "assets",
        .max_files = 20,
        .format_if_mount_failed = false,
    };
    esp_err_t err = esp_vfs_spiffs_register(&conf);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPIFFS assets mount failed: %s", esp_err_to_name(err));
        return false;
    }
    size_t total = 0, used = 0;
    if (esp_spiffs_info("assets", &total, &used) == ESP_OK) {
        ESP_LOGI(TAG, "assets mounted: %u/%u bytes", (unsigned)used, (unsigned)total);
    }
    s_mounted = true;
    return true;
}

const char *muse_emoji_src_select(muse_mode_t mode, float happy, uint8_t extras)
{
    if (!s_mounted) return NULL;
    bool reaction = happy > 0.1f;
    bool changed = mode != s_last_mode || reaction != s_last_happy || extras != s_last_mask;
    if (changed || !s_file) {
        s_file = reaction ? "happy.gif" : mode >= 0 && mode < MUSE_MODE_COUNT ? s_mode_files[mode] : "idle.gif";
        bool extra_mode = mode == MUSE_MODE_IDLE || mode == MUSE_MODE_LISTENING ||
                          mode == MUSE_MODE_THINKING || mode == MUSE_MODE_SPEAKING;
        if (!reaction && extra_mode && extras && esp_random() % 5 == 0) {
            unsigned candidates[8], count = 0;
            for (unsigned i = 0; i < 8; i++) if (extras & (1u << i)) candidates[count++] = i;
            unsigned pick = esp_random() % count;
            if (count > 1 && (int)candidates[pick] == s_last_extra) pick = (pick + 1) % count;
            int next = candidates[pick];
            s_last_extra = next;
            s_file = s_extras[next];
        }
    }
    s_last_mode = mode;
    s_last_happy = reaction;
    s_last_mask = extras;
    snprintf(s_src, sizeof(s_src), "A:%s", s_file);
    return s_src;
}

const char *muse_emoji_src_for(muse_mode_t mode, float happy)
{
    return muse_emoji_src_select(mode, happy, 0xff);
}

#endif
