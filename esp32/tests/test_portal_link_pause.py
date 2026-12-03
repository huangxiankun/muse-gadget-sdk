"""Execute the production Portal pause steps and Noise shutdown deadline."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_link_ble_lifecycle_contract import _function_body

ROOT = Path(__file__).resolve().parents[1]


class PortalLinkPauseTests(unittest.TestCase):
    def compile_run(self, source, *, cxx=False):
        with tempfile.TemporaryDirectory() as tmp:
            path = Path(tmp) / ("case.cpp" if cxx else "case.c")
            path.write_text(source)
            binary = Path(tmp) / "case"
            compiler = shlex.split(os.environ.get("CXX" if cxx else "CC", "c++" if cxx else "cc"))
            result = subprocess.run([*compiler, "-std=c++17" if cxx else "-std=c11",
                                     "-Wall", "-Wextra", "-Werror", str(path), "-o", str(binary)],
                                    capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_pause_requests_before_gate_and_keeps_intent_until_resume(self):
        app = (ROOT / "main/app.c").read_text()
        source = r'''
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdatomic.h>
#define CONFIG_MUSE_BOARD_AI_PASSPORT 1
#define CONFIG_MUSE_ENABLED 1
#define pdTRUE 1
static void fake_log(const char *format, ...) { (void)format; }
#define ESP_LOGI(tag, ...) ((void)(tag), fake_log(__VA_ARGS__))
static const char *TAG = "test";
static atomic_bool s_muse_portal_suspended, s_muse_speech_suspended;
static _Atomic(const char *) s_operation_owner;
static atomic_uint s_operation_since_ms;
static bool s_muse_resume_vm, api_paused, gate_free, gate_held, running, stopped;
static unsigned disconnects, wakes;
static void *s_operation_gate = (void *)1, *s_muse_joined = (void *)2;
static long long esp_timer_get_time(void) { return 1000000; }
static int xSemaphoreTake(void *gate, int wait) {
    assert(gate == s_operation_gate && wait == 0);
    if (!gate_free) return 0;
    gate_free = false; gate_held = true; return pdTRUE;
}
static void xSemaphoreGive(void *gate) {
    if (gate == s_muse_joined) { wakes++; return; }
    assert(gate_held); gate_held = false; gate_free = true;
}
static void operation_gate_give(void) { atomic_store(&s_operation_owner, NULL); xSemaphoreGive(s_operation_gate); }
static void vm_api_pause_requests(bool pause) { api_paused = pause; }
static bool noise_ctrl_is_running(void) { return running; }
static bool noise_ctrl_disconnect_timed(int timeout) {
    assert(gate_held && api_paused && (atomic_load(&s_muse_portal_suspended) || atomic_load(&s_muse_speech_suspended)));
    assert(timeout == 100); disconnects++; return stopped;
}
'''
        source += "static bool portal_requested(void) {" + _function_body(app, "static bool portal_requested(") + "}\n"
        source += "bool app_portal_suspend(void) {" + _function_body(app, "bool app_portal_suspend(") + "}\n"
        source += "void app_portal_resume(void) {" + _function_body(app, "void app_portal_resume(") + "}\n"
        source += "bool app_speech_suspend(void) {" + _function_body(app, "bool app_speech_suspend(") + "}\n"
        source += "void app_speech_resume(void) {" + _function_body(app, "void app_speech_resume(") + "}\n"
        source += r'''
int main(void) {
    atomic_store(&s_operation_owner, "cloud request");
    assert(!app_portal_suspend());
    assert(api_paused && atomic_load(&s_muse_portal_suspended) && !disconnects);
    gate_free = true; running = true;
    assert(!app_portal_suspend());
    assert(api_paused && atomic_load(&s_muse_portal_suspended) && !gate_held && s_muse_resume_vm);
    stopped = true;
    assert(app_portal_suspend() && disconnects == 2 && !gate_held);
    app_portal_resume();
    assert(!api_paused && !atomic_load(&s_muse_portal_suspended) && wakes == 1);
    app_portal_resume(); assert(wakes == 1);
    gate_free = false; assert(!app_portal_suspend());
    app_portal_resume(); assert(!api_paused && !atomic_load(&s_muse_portal_suspended) && wakes == 2);
    gate_free = true;
    assert(app_speech_suspend() && app_portal_suspend());
    app_portal_resume(); assert(api_paused && portal_requested() && wakes == 2);
    app_speech_resume(); assert(!api_paused && !portal_requested() && wakes == 3);
}
'''
        self.compile_run(source)

    def test_noise_shutdown_has_one_budget_including_mutex_wait(self):
        noise = (ROOT / "main/noise_control.cpp").read_text()
        source = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#define pdTRUE 1
#define portMAX_DELAY 0xffffffffu
#define pdMS_TO_TICKS(x) (x)
using TickType_t = unsigned;
static void *s_connect_mutex = (void *)1, *s_task;
static bool s_running, held;
static int64_t now_us, exit_us;
static unsigned initial_wait, calls, reserves;
static int64_t esp_timer_get_time() { return now_us; }
static int xSemaphoreTake(void *, TickType_t wait) {
    unsigned delay = calls++ == 0 ? initial_wait : 0;
    if (wait != portMAX_DELAY && delay > wait) { now_us += wait * 1000; return 0; }
    now_us += delay * 1000; held = true; return pdTRUE;
}
static void xSemaphoreGive(void *) { assert(held); held = false; }
static void vTaskDelay(TickType_t ticks) {
    assert(!held); now_us += ticks * 1000;
    if (now_us >= exit_us) s_task = nullptr;
}
static void reserve_stack() { reserves++; }
struct pending_result { char *request_id; void *result; };
static void *s_result_q;
static int xQueueReceive(void *, pending_result *, int) { return 0; }
static void cJSON_Delete(void *) {}
'''
        source += 'extern "C" bool noise_ctrl_disconnect_timed(int timeout_ms) {' + _function_body(noise, 'extern "C" bool noise_ctrl_disconnect_timed(') + "}\n"
        source += r'''
static void reset(unsigned lock_ms, int exit_ms) {
    now_us = 1000000; exit_us = now_us + exit_ms * 1000;
    s_task = (void *)1; s_running = true; held = false;
    initial_wait = lock_ms; calls = reserves = 0;
}
int main() {
    reset(80, 1000);
    assert(!noise_ctrl_disconnect_timed(100));
    assert(now_us <= 1100000 && !held && !s_running && !reserves);
    reset(200, 1000);
    assert(!noise_ctrl_disconnect_timed(100));
    assert(now_us == 1100000 && !held && s_running);
    reset(20, 60);
    assert(noise_ctrl_disconnect_timed(100));
    assert(now_us <= 1100000 && !held && !s_running && reserves == 1);
    reset(0, 125);
    assert(noise_ctrl_disconnect_timed(0));
    assert(now_us == 1150000 && !held && reserves == 1);
}
'''
        self.compile_run(source, cxx=True)

    def test_non_muse_app_preprocess_has_no_portal_atomic_references(self):
        import re
        source = re.sub(r"^#include[^\n]*", "", (ROOT / "main/app.c").read_text(), flags=re.M)
        result = subprocess.run(["cc", "-E", "-P", "-x", "c", "-", "-DCONFIG_MUSE_ENABLED=0"],
                                input=source, text=True, capture_output=True)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotIn("s_muse_portal_suspended", result.stdout)


if __name__ == "__main__":
    unittest.main()
