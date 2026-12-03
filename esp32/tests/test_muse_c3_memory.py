"""C3 resource scheduling and bounded UI/audio memory, using production bodies."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_link_ble_lifecycle_contract import _function_body

ROOT = Path(__file__).resolve().parents[1]


class MuseC3MemoryTests(unittest.TestCase):
    def compile_run(self, code, passport, *, cxx=False):
        with tempfile.TemporaryDirectory() as tmp:
            source, binary = Path(tmp) / ("memory.cpp" if cxx else "memory.c"), Path(tmp) / "memory"
            source.write_text(code)
            result = subprocess.run([
                *shlex.split(os.environ.get("CXX" if cxx else "CC", "c++" if cxx else "cc")),
                "-std=c++17" if cxx else "-std=c11", "-Wall", "-Wextra", "-Werror",
                f"-DCONFIG_MUSE_BOARD_AI_PASSPORT={passport}", str(source), "-lm", "-o", str(binary),
            ], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=15)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_local_memory_wait_cached_resume_and_end_based_backoff(self):
        source = (ROOT / "main/app.c").read_text()
        body = _function_body(source, "static void muse_keep_vm_session(")
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define MUSE_VM_RETRY_MIN_US 5000000LL
#define MUSE_VM_RETRY_MAX_US 60000000LL
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define LED_STATE_WIFI_CONNECTED 1
#define LED_STATE_AUTH_OK 2
#define LED_STATE_ERROR 3
static bool paused, wifi = true, paired = true, running, held, gate_free = true;
static bool memory_ready, start_ok, token_ok, s_muse_resume_vm;
static int64_t now = 1000000, request_us;
static unsigned prepares, tokens, fetches, resumes;
static int led;
static char status[32], s_ui_wifi[] = "up";
static bool portal_requested(void) { return paused; }
static bool wifi_mgr_is_connected(void) { return wifi; }
static bool config_is_provisioned(void) { return paired; }
static bool noise_ctrl_is_running(void) { return running; }
static int64_t esp_timer_get_time(void) { return now; }
static bool operation_gate_take(int wait, const char *owner) {
    assert(wait == 0 && !strcmp(owner, "Muse VM connect") && !held);
    held = gate_free; return held;
}
static void operation_gate_give(void) { assert(held); held = false; }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static bool noise_ctrl_prepare_connection(void) { assert(held); prepares++; return memory_ready; }
#endif
static void led_status_set_state(int state) { led = state; }
static void ui_set_status(const char *state) { strcpy(status, state); }
static bool noise_ctrl_reconnect(const char *network) {
    assert(held && network && !strcmp(network, "up")); resumes++; return start_ok;
}
static bool ensure_access_token_ready_with_gate_held(bool force, bool initial) {
    assert(held && !force && initial); tokens++; return token_ok;
}
static bool connect_preferred_vm_with_gate_held(unsigned generation) {
    assert(held && generation == 0); fetches++; now += request_us; return start_ok;
}
'''
        code += "static void muse_keep_vm_session(void) {" + body + "}\n"
        code += r'''
static void reset(void) {
    paused = true; muse_keep_vm_session(); paused = false;
    wifi = paired = gate_free = token_ok = true;
    running = held = start_ok = s_muse_resume_vm = false;
    memory_ready = false; request_us = 0; now = 1000000;
    prepares = tokens = fetches = resumes = 0; status[0] = 0;
}
int main(void) {
    reset(); s_muse_resume_vm = true;
    muse_keep_vm_session(); assert(!held);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    assert(prepares == 1 && !tokens && !fetches && !resumes && s_muse_resume_vm);
    assert(!strcmp(status, "wifi_connected") && led == LED_STATE_WIFI_CONNECTED);
    now += 4999999; muse_keep_vm_session(); assert(prepares == 1);
    now++; memory_ready = true; muse_keep_vm_session();
    assert(prepares == 2 && resumes == 1 && !tokens && !fetches && s_muse_resume_vm);
    now += 10000000; start_ok = true; muse_keep_vm_session();
    assert(resumes == 2 && !s_muse_resume_vm && !fetches);
    assert(!strcmp(status, "auth_ok"));
#else
    assert(!prepares && resumes == 1 && tokens == 1 && fetches == 1 && !s_muse_resume_vm);
#endif
    reset(); memory_ready = true; request_us = 120000000;
    muse_keep_vm_session(); assert(fetches == 1 && !held && !strcmp(status, "auth_failed"));
    request_us = 0; now += 4000000; muse_keep_vm_session();
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    assert(fetches == 1);
    now += 1000000; muse_keep_vm_session(); assert(fetches == 2);
#else
    assert(fetches == 2);
#endif
    reset(); memory_ready = start_ok = true;
    paused = true; muse_keep_vm_session(); assert(!tokens && !fetches && !prepares);
    paused = false; gate_free = false; muse_keep_vm_session(); assert(!tokens && !prepares);
    gate_free = true; running = true; muse_keep_vm_session(); assert(!tokens && !prepares);
    running = false; paired = false; muse_keep_vm_session(); assert(!tokens && !prepares);
    paired = true; wifi = false; muse_keep_vm_session(); assert(!tokens && !prepares);
    wifi = true; muse_keep_vm_session(); assert(fetches == 1 && !held);
    return 0;
}
'''
        for passport in (1, 0):
            with self.subTest(passport=passport):
                self.compile_run(code, passport)

    def test_start_allocation_failures_release_workspaces_and_keep_cached_credentials(self):
        source = (ROOT / "main/noise_control.cpp").read_text()
        start = source.index("struct passport_session_storage {")
        storage = source[start:source.index("#endif", start)]
        connect = _function_body(source, 'extern "C" bool noise_ctrl_connect(')
        code = r'''
#include <cassert>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <unordered_map>
#define PASSPORT_CONTROL_SESSION 1
#define SVC_FRAME_SCRATCH (17u * 1024u)
#define PASSPORT_TX_STORAGE 8704u
#define PASSPORT_SESSION_STORAGE_BYTES 43520u
#define NOISE_CTRL_STACK 12288
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(n) (n)
#define pdPASS 1
static void fake_log(const char *, ...) {}
#define ESP_LOGW(tag, ...) ((void)(tag), fake_log(__VA_ARGS__))
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
static const char *TAG = "test";
static std::unordered_map<void *, size_t> live;
static unsigned allocations, fail_at;
static void *tracked_malloc(size_t n) {
    if (++allocations == fail_at) return nullptr;
    assert(n <= 38 * 1024);
    void *p = malloc(n); assert(p); live[p] = n; return p;
}
static void tracked_free(void *p) { if (p) { assert(live.erase(p) == 1); free(p); } }
static char *tracked_strdup(const char *s) {
    auto *p = static_cast<char *>(tracked_malloc(strlen(s) + 1));
    if (p) strcpy(p, s);
    return p;
}
static void *heap_caps_malloc(size_t n, unsigned caps) { assert(caps == 3); return tracked_malloc(n); }
static size_t heap_caps_get_free_size(unsigned) { return 100 * 1024; }
static size_t heap_caps_get_largest_free_block(unsigned) { return 38 * 1024; }
#define free tracked_free
#define strdup tracked_strdup
static void *s_connect_mutex = (void *)1, *s_task;
static std::atomic<bool> s_running{false};
static bool held, task_ok;
static char s_vm_id[128], *s_auth_token;
static void xSemaphoreTake(void *mutex, unsigned wait) { assert(mutex && wait == portMAX_DELAY && !held); held = true; }
static void xSemaphoreGive(void *mutex) { assert(mutex && held); held = false; }
static void vTaskDelay(unsigned) { assert(false); }
static void store_wifi_ssid(const char *s) { assert(!strcmp(s, "synthetic-network")); }
static void reserve_stack(void) {}
static void release_stack(void) {}
static void noise_ctrl_task(void *) {}
static int xTaskCreate(void (*task)(void *), const char *, unsigned stack, void *, unsigned priority, void **out) {
    assert(task == noise_ctrl_task && stack == NOISE_CTRL_STACK && priority == 5 && held);
    if (!task_ok) return 0;
    *out = (void *)2; return pdPASS;
}
/* The session task's reusable slot (muse_stack.h): the merged source starts the
 * task through it. Delegate to the same fakes. */
static const int tskNO_AFFINITY = 0;
typedef struct { int started; } muse_task_slot_t;
static muse_task_slot_t s_task_slot;
static int muse_task_slot_run(muse_task_slot_t *slot, void (*task)(void *), const char *name,
                              unsigned stack, void *arg, unsigned priority, void **out, int affinity) {
    (void)slot; (void)name; (void)affinity;
    return xTaskCreate(task, name, stack, arg, priority, out);
}
'''
        code += storage + '\nextern "C" bool noise_ctrl_connect(const char *vm_id, const char *auth_token, const char *network_ssid) {' + connect + '}\n'
        code += r'''
int main(void) {
    s_auth_token = tracked_strdup("synthetic-previous-credential"); strcpy(s_vm_id, "previous-vm");
    fail_at = allocations + 4;
    assert(!noise_ctrl_connect("next-vm", "synthetic-next-credential", "synthetic-network"));
    assert(!held && !s_running && !s_task && live.size() == 1 && !s_session_storage.tx);
    assert(!strcmp(s_auth_token, "synthetic-previous-credential") && !strcmp(s_vm_id, "previous-vm"));
    fail_at = 0; task_ok = false;
    assert(!noise_ctrl_connect("next-vm", "synthetic-next-credential", "synthetic-network"));
    assert(!held && !s_running && !s_task && live.size() == 1 && !s_session_storage.tx);
    assert(!strcmp(s_auth_token, "synthetic-next-credential"));
    task_ok = true;
    assert(noise_ctrl_connect("next-vm", "synthetic-next-credential", "synthetic-network"));
    assert(!held && s_running && s_task && live.size() == 4 && s_session_storage.tx);
    s_task = nullptr; s_running = false; release_session_storage(); free(s_auth_token);
    assert(live.empty());
    return 0;
}
'''
        self.compile_run(code, 1, cxx=True)

    def test_local_tls_pressure_does_not_request_credential_refresh(self):
        source = (ROOT / "main/noise_control.cpp").read_text()
        start = source.index("enum session_result_t {")
        policy = source[start:source.index("static void reconnect_delay(", start)]
        pressure = _function_body(source, "static bool session_tls_workspace_pressure(")
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstddef>
#include <climits>
#define PASSPORT_CONTROL_SESSION CONFIG_MUSE_BOARD_AI_PASSPORT
#define RECONNECT_MIN_MS 1000u
#define RECONNECT_MAX_MS 15000u
#define RECONNECT_AUTH_FAILED_MS 60000u
#define STABLE_SESSION_MS 30000u
#define VM_REFRESH_FAILURES 3u
#define SVC_FRAME_SCRATCH (17u * 1024u)
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
'''
        code += policy
        code += r'''
#if PASSPORT_CONTROL_SESSION
static size_t largest;
static size_t heap_caps_get_largest_free_block(unsigned caps) { assert(caps == 3); return largest; }
'''
        code += 'static bool session_tls_workspace_pressure(void) {' + pressure + '}\n#endif\n'
        code += r'''
int main(void) {
    uint32_t backoff = RECONNECT_MIN_MS;
    uint8_t failures = 0;
#if PASSPORT_CONTROL_SESSION
    largest = 15 * 1024; assert(session_tls_workspace_pressure());
    largest = 17 * 1024; assert(!session_tls_workspace_pressure());
    for (unsigned i = 0; i < 20; i++) {
        assert(!update_reconnect_policy(SESSION_MEMORY_PRESSURE, 0, &backoff, &failures));
        assert(backoff == RECONNECT_MAX_MS && failures == 0);
    }
#endif
    backoff = RECONNECT_MIN_MS;
    assert(!update_reconnect_policy(SESSION_FAILED, 0, &backoff, &failures));
    assert(!update_reconnect_policy(SESSION_FAILED, 0, &backoff, &failures));
    assert(update_reconnect_policy(SESSION_FAILED, 0, &backoff, &failures));
    assert(!update_reconnect_policy(SESSION_AUTH_FAILED, 0, &backoff, &failures));
    assert(backoff == RECONNECT_AUTH_FAILED_MS && failures == 0);
    return 0;
}
'''
        for passport in (1, 0):
            with self.subTest(passport=passport):
                self.compile_run(code, passport, cxx=True)

    def test_chirp_keeps_normal_samples_with_bounded_c3_blocks(self):
        source = (ROOT / "components/muse/muse_audio.c").read_text()
        write = _function_body(source, "esp_err_t muse_audio_write(")
        chirp = _function_body(source, "void muse_audio_chirp(")
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <math.h>
#define MUSE_AUDIO_RATE 16000
#define MUSE_AUDIO_CHUNK 320
#define CHANNELS 2
#define ESP_CODEC_DEV_OK 0
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_INVALID_ARG -2
#define ESP_RETURN_ON_FALSE(cond, err, ...) do { if (!(cond)) return (err); } while (0)
typedef int esp_err_t;
static void *s_spk;
static int16_t s_out_stereo[MUSE_AUDIO_CHUNK * CHANNELS] __attribute__((unused));
static int16_t captured[1440 * CHANNELS];
static size_t captured_frames, calls, max_frames, fail_call;
static bool speaker = true;
static bool muse_settings_speaker_on(void) __attribute__((unused));   /* the fake above reads `speaker` */
static bool muse_settings_speaker_on(void) { return speaker; }
static int esp_codec_dev_write(void *codec, const void *samples, size_t bytes) {
    (void)codec; calls++;
    size_t frames = bytes / (CHANNELS * sizeof(int16_t));
    if (frames > max_frames) max_frames = frames;
    if (calls == fail_call) return -1;
    assert(captured_frames + frames <= 1440);
    const int16_t *pcm = samples;
    for (size_t i = 0; i < frames * CHANNELS; i++) captured[captured_frames * CHANNELS + i] = pcm[i];
    captured_frames += frames; return ESP_CODEC_DEV_OK;
}
/* muse_audio_write()'s un-chained path (no speech chain on the C3) and the
 * sources the chained body names when the real write is extracted. */
static void *s_chain = NULL;
static int64_t s_chain_us;
#define CHAIN_IDLE_US 100000
static int64_t esp_timer_get_time(void) { return 0; }
static void muse_spk_chain_reset(void *chain) { (void)chain; }
static void muse_spk_chain_run(void *chain, int16_t *pcm, size_t frames, int rate) {
    (void)chain; (void)pcm; (void)frames; (void)rate;
}
static esp_err_t muse_audio_write_chained(const int16_t *mono, size_t frames) {
    static int16_t stereo[MUSE_AUDIO_CHUNK * CHANNELS];
    while (frames) {
        size_t n = frames > MUSE_AUDIO_CHUNK ? MUSE_AUDIO_CHUNK : frames;
        for (size_t i = 0; i < n; i++) {
            int16_t v = speaker ? mono[i] : 0;
            stereo[i * CHANNELS] = stereo[i * CHANNELS + 1] = v;
        }
        if (esp_codec_dev_write(s_spk, stereo, n * CHANNELS * sizeof(int16_t)) != ESP_CODEC_DEV_OK) {
            return ESP_FAIL;
        }
        mono += n;
        frames -= n;
    }
    return ESP_OK;
}
static void muse_audio_write_end(void) __attribute__((unused));
static void muse_audio_write_end(void) {}
'''
        code += "esp_err_t muse_audio_write(const int16_t *mono, size_t frames) {" + write + "}\n"
        code += "void muse_audio_chirp(int rising) {" + chirp + "}\n"
        code += r'''
static void reset(void) { captured_frames = calls = max_frames = fail_call = 0; }
int main(void) {
    for (int rising = 0; rising <= 1; rising++) {
        reset(); muse_audio_chirp(rising);
        assert(captured_frames == 1440);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        assert(max_frames == 160 && calls == 9);
#else
        assert(max_frames == 320 && calls == 5);
#endif
        float phase = 0, f0 = rising ? 620.0f : 980.0f, f1 = rising ? 1180.0f : 560.0f;
        for (int i = 0; i < 1440; i++) {
            float x = (float)i / 1440;
            float f = f0 + (f1 - f0) * x;
            phase += 2.0f * (float)M_PI * f / MUSE_AUDIO_RATE;
            float env = (x < 0.1f ? x / 0.1f : 1.0f) * (1.0f - x) * (1.0f - x);
            float s = sinf(phase) + 0.3f * sinf(3.0f * phase);
            int16_t expected = (int16_t)(s * env * 7000.0f);
            assert(captured[2 * i] == expected && captured[2 * i + 1] == expected);
        }
    }
    reset(); speaker = false; muse_audio_chirp(1); assert(captured_frames == 1440);
    for (size_t i = 0; i < 1440 * CHANNELS; i++) assert(captured[i] == 0);
    reset(); speaker = true; fail_call = 3; muse_audio_chirp(0);
    assert(calls == 3 && captured_frames < 1440);
    return 0;
}
'''
        code = "#define _DEFAULT_SOURCE\n#include <string.h>\n#ifndef M_PI\n#define M_PI 3.14159265358979323846\n#endif\n" + code
        for passport in (1, 0):
            with self.subTest(passport=passport):
                self.compile_run(code, passport)

    def test_avatar_row_allocation_and_layout_capacity(self):
        source = (ROOT / "components/muse/muse_ui.c").read_text()
        start = source.index("    s_cells = heap_caps_malloc(")
        allocation = source[start:source.index("\n}", start)]
        resize = _function_body(source, "static void set_canvas_px(")
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#define MUSE_PX_W 64
#define MUSE_PX_H 64
#define MUSE_PIXEL_MAX_PX 512
#define MUSE_BIG_CAPS 1
static uint16_t *s_cells, *s_cell_row;
static bool s_cells_valid;
static int s_canvas_px = 240;
/* A custom avatar's cell accessor (a weak symbol in the firmware): absent here,
 * so the allocation takes the row buffer. */
static uint16_t (*muse_pixel_cell_rgb565)(int x, int y) __attribute__((unused)) = NULL;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static int s_cell_row_px;
#endif
static struct { struct { unsigned w, h, stride; } header; } s_muse_src;
static void *s_canvas;
static unsigned allocations, failure;
static size_t sizes[2];
static void *heap_caps_malloc(size_t bytes, unsigned caps) {
    assert(caps == MUSE_BIG_CAPS && allocations < 2); sizes[allocations++] = bytes;
    return allocations == failure ? NULL : malloc(bytes);
}
static void muse_pixel_set_size(int px) {
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    assert(px > 0 && px <= s_cell_row_px);
#else
    assert(px > 0 && px <= MUSE_PIXEL_MAX_PX);
#endif
}
static void lv_image_set_src(void *obj, const void *src) { (void)obj; (void)src; }
'''
        code += "static void allocate(void) {" + allocation + "}\n"
        code += "static void set_canvas_px(int px) {" + resize + "}\n"
        code += r'''
int main(void) {
    allocate(); assert(s_cells && s_cell_row && allocations == 2 && sizes[0] == 8192);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    assert(sizes[1] == 480 && s_cell_row_px == s_canvas_px);
#else
    assert(sizes[1] == 1024);
    (void)s_canvas_px;
#endif
    set_canvas_px(240); set_canvas_px(128); set_canvas_px(240);
    assert(s_muse_src.header.w == 240 && s_muse_src.header.stride == 480);
    set_canvas_px(512);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    assert(s_muse_src.header.w == 240);
    set_canvas_px(0); assert(s_muse_src.header.w == 1);
#else
    assert(s_muse_src.header.w == 512);
#endif
    free(s_cells); free(s_cell_row);
    for (failure = 1; failure <= 2; failure++) {
        allocations = 0; allocate(); assert(!s_cells && !s_cell_row);
    }
    (void)s_cells_valid;
    return 0;
}
'''
        for passport in (1, 0):
            with self.subTest(passport=passport):
                self.compile_run(code, passport)


if __name__ == "__main__":
    unittest.main()
