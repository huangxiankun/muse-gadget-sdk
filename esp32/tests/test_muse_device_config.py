"""Exercise the real persisted configuration, including the v1 image migration."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]


class DeviceConfigTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix="muse-config-")
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        (out / "esp_err.h").write_text("""#pragma once
typedef int esp_err_t;
enum { ESP_OK, ESP_FAIL, ESP_ERR_INVALID_ARG };
""")
        (out / "nvs.h").write_text("""#pragma once
#include <stddef.h>
#include "esp_err.h"
typedef unsigned nvs_handle_t;
enum { NVS_READONLY, NVS_READWRITE };
esp_err_t nvs_open(const char *, int, nvs_handle_t *);
esp_err_t nvs_get_blob(nvs_handle_t, const char *, void *, size_t *);
esp_err_t nvs_set_blob(nvs_handle_t, const char *, const void *, size_t);
esp_err_t nvs_commit(nvs_handle_t);
void nvs_close(nvs_handle_t);
""")
        (out / "test.c").write_text(r'''
#include <assert.h>
#include <stdlib.h>
#include <string.h>
#include "nvs.h"
#include "muse_device_config.h"
static int mode, fail;
static unsigned writes;
static muse_device_config_t written;
struct old_config {
    uint32_t version; bool chinese, tts_enabled, triggered, diy_enabled;
    uint16_t segment_chars; char endpoint[256], model[96], voice[96], api_key[256];
    int8_t actions[8]; uint16_t extras;
};
esp_err_t nvs_open(const char *ns, int access, nvs_handle_t *h) {
    assert(!strcmp(ns, "muse_device")); (void)access; *h = 1; return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *n) {
    assert(h == 1);
    if ((mode == 2 || mode == 4) && !strcmp(key, "config_v2")) {
        muse_device_config_t c = {.version=2, .segment_chars=99, .model="custom", .voice="voice",
            .extras_source=MUSE_IMAGE_XIAOLING, .extras=0};
        strcpy(c.api_key, "runtime");
        memset(c.actions, -1, sizeof(c.actions));
        c.image_sources[0]=MUSE_IMAGE_NATIVE; c.image_sources[1]=MUSE_IMAGE_DIY; c.actions[1]=15;
        assert(*n == sizeof(c)); memcpy(out, &c, sizeof(c)); return ESP_OK;
    }
    if ((mode == 1 || mode == 3) && !strcmp(key, "config_v1")) {
        struct old_config c = {.version=1, .chinese=false, .tts_enabled=true, .diy_enabled=true,
            .segment_chars=77, .endpoint="https://example.test/tts", .model="old-model", .voice="old-voice",
            .api_key="private", .extras=0x1234};
        memset(c.actions, -1, sizeof(c.actions)); c.actions[2]=5;
        if (mode == 3) c.actions[3]=16;
        assert(*n == sizeof(c)); memcpy(out, &c, sizeof(c)); return ESP_OK;
    }
    return ESP_FAIL;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *in, size_t n) {
    assert(h == 1 && !strcmp(key, "config_v2") && n == sizeof(written));
    writes++; memcpy(&written, in, n); return fail == 1 ? ESP_FAIL : ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h) { assert(h == 1); return fail == 2 ? ESP_FAIL : ESP_OK; }
void nvs_close(nvs_handle_t h) { assert(h == 1); }
int main(int argc, char **argv) {
    assert(argc == 2); mode = atoi(argv[1]);
    muse_device_config_t c, before, bad;
    muse_device_config_get(&c); assert(c.version == 2 && muse_device_config_valid(&c));
    if (mode == 0 || mode == 3) {
        assert(c.chinese && !c.tts_enabled && !c.diy_enabled && c.extras == 255);
        assert(!strcmp(c.model, "qwen-audio-3.0-tts-plus"));
        for (unsigned i=0;i<8;i++) assert(c.actions[i] == -1 && c.image_sources[i] == MUSE_IMAGE_XIAOLING);
    } else if (mode == 1) {
        assert(!c.chinese && c.tts_enabled && c.diy_enabled && c.segment_chars == 77);
        assert(c.image_sources[2] == MUSE_IMAGE_DIY && c.actions[2] == 5);
        assert(c.image_sources[0] == MUSE_IMAGE_XIAOLING && c.actions[0] == -1);
        assert(c.extras_source == MUSE_IMAGE_DIY && c.extras == 0x1234);
        assert(!strcmp(c.api_key, "private") && !strcmp(c.model, "old-model"));
    } else if (mode == 4) {
        assert(muse_device_config_build_api_key());
        assert(!strcmp(c.api_key, "test-build-key"));
        assert(!strcmp(c.model, "custom") && !strcmp(c.api_key, "test-build-key"));
    } else assert(c.segment_chars == 99 && c.image_sources[0] == MUSE_IMAGE_NATIVE && c.actions[1] == 15);
    before = c;
    c.image_sources[0] = MUSE_IMAGE_NATIVE; c.actions[7]=15; c.extras_source=MUSE_IMAGE_DIY;
    fail=1; assert(muse_device_config_set(&c) == ESP_FAIL);
    muse_device_config_get(&bad); assert(!memcmp(&before, &bad, sizeof(bad)));
    fail=2; assert(muse_device_config_set(&c) == ESP_FAIL);
    muse_device_config_get(&bad); assert(!memcmp(&before, &bad, sizeof(bad)));
    fail=0; assert(muse_device_config_set(&c) == ESP_OK && writes == 3);
    muse_device_config_get(&bad); assert(!memcmp(&c, &bad, sizeof(c)));
    if (mode == 4) assert(!strcmp(written.api_key, "runtime") && !strcmp(bad.api_key, "test-build-key"));
    else assert(!memcmp(&c, &written, sizeof(c)));
    bad=c; bad.image_sources[0]=3; assert(!muse_device_config_valid(&bad));
    bad=c; bad.actions[0]=16; assert(!muse_device_config_valid(&bad));
    bad=c; bad.actions[0]=-2; assert(!muse_device_config_valid(&bad));
    bad=c; bad.extras_source=0; assert(!muse_device_config_valid(&bad));
    bad=c; memset(bad.model, 'x', sizeof(bad.model)); assert(!muse_device_config_valid(&bad));
    bad=c; strcpy(bad.endpoint, "http://example.test"); assert(!muse_device_config_valid(&bad));
    bad=c; bad.tts_enabled=true; bad.api_key[0]=0;
    /* The switch is persisted independently; playback validates readiness. */
    assert(muse_device_config_valid(&bad));
    assert(muse_device_config_set(&bad) == ESP_OK && writes == 4);
}
''')
        cls.binary = out / "config"
        command = [*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                   "-fsanitize=address,undefined", "-pthread", "-I", str(out),
                   "-I", str(ROOT / "components/muse"), str(out / "test.c"),
                   str(ROOT / "components/muse/muse_device_config.c"), "-o", str(cls.binary)]
        subprocess.run(command, check=True)
        # Exercise the real sdkconfig injection path in a separate binary. The
        # value is test-only and exists only in this temporary build directory.
        (out / "sdkconfig.h").write_text(
            '#define CONFIG_MUSE_QWEN_TTS_API_KEY "test-build-key"\n'
            '#define CONFIG_MUSE_QWEN_TTS_ENDPOINT "wss://build.example/tts"\n'
            '#define CONFIG_MUSE_QWEN_TTS_MODEL "build-model"\n'
            '#define CONFIG_MUSE_QWEN_TTS_VOICE "build-voice"\n'
        )
        cls.build_key_binary = out / "config-build-key"
        subprocess.run([*command[:-3], "-DESP_PLATFORM", "-include", str(out / "sdkconfig.h"),
                        str(ROOT / "components/muse/muse_device_config.c"), "-o", str(cls.build_key_binary)], check=True)

    def run_mode(self, mode):
        subprocess.run([str(self.binary), str(mode)], check=True, timeout=10)

    def test_build_key_wins_without_nvs_writeback(self):
        subprocess.run([str(self.build_key_binary), "4"], check=True, timeout=10)

    def test_defaults_xiaoling_and_atomic_save_failures(self):
        self.run_mode(0)

    def test_old_configuration_migrates_sources_without_losing_secrets(self):
        self.run_mode(1)

    def test_v2_sources_survive_load_and_save(self):
        self.run_mode(2)

    def test_invalid_old_configuration_uses_defaults(self):
        self.run_mode(3)
