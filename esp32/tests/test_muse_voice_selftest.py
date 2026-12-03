"""Execute the USB-only fixed-text speech diagnostic without any microphone API."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_link_ble_lifecycle_contract import _function_body

ROOT = Path(__file__).resolve().parents[1]


class VoiceSelftestTests(unittest.TestCase):
    def test_fixed_text_pcm_playback_drain_and_failure_are_not_chat_or_recording(self):
        source = (ROOT / "components/muse/muse_voice.c").read_text()
        body = _function_body(source, "static void direct_speech_selftest(")
        self.assertNotIn("muse_audio_read", body)
        self.assertNotIn("muse_hatch_turn_begin", body)
        self.assertNotIn("muse_link_req_", body)
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define ESP_OK 0
#define MUSE_MODE_THINKING 1
#define MUSE_MODE_SPEAKING 2
#define MUSE_PTT_DOWN 1
#define MUSE_AUDIO_CHUNK 320
#define PLAYBACK_TAIL_FRAMES 1280
#define ESP_LOGI(...) ((void)0)
static int16_t s_chunk[MUSE_AUDIO_CHUNK];
static int64_t now;
static unsigned reads, written, acknowledgements, appends, cancels;
static bool complete, inject_failure, inject_cancel;
static const char *caption;
static int64_t esp_timer_get_time(void) { return now; }
static void muse_state_set_mode(int mode) { assert(mode == 1 || mode == 2); }
static void muse_state_set_caption(const char *text) { caption = text; }
static void muse_state_set_level(float value) { (void)value; }
static float muse_audio_level(const int16_t *pcm, size_t n) { assert(pcm && n); return .5f; }
static void muse_link_tts_begin(void) { complete = false; }
static bool muse_link_tts_append(const char *text) { assert(!strcmp(text, "这是设备语音自检。")); appends++; return true; }
static void muse_link_tts_reply_complete(void) { complete = true; }
static uint32_t muse_link_tts_generation(void) { return 17; }
static bool muse_link_tts_pending(void) { return !inject_failure && acknowledgements < 640; }
static bool got_event(int event) { assert(event == MUSE_PTT_DOWN); return inject_cancel; }
static size_t muse_link_tts_read(int16_t *pcm, size_t n, int wait) {
    assert(complete && n == 320 && (wait == 0 || wait == 20));
    if (reads++ >= 2) return 0;
    for (unsigned i = 0; i < 320; i++) pcm[i] = 123;
    return 320;
}
static int muse_audio_write(const int16_t *pcm, size_t n) {
    assert(pcm && n == 320); written += n; now += 20000; return ESP_OK;
}
static void muse_link_tts_played(uint32_t generation, size_t frames) { assert(generation == 17); acknowledgements = frames; }
static bool muse_link_tts_take_fallback(size_t *offset) { (void)offset; return inject_failure; }
static void muse_link_tts_cancel(void) { cancels++; }
static void go_idle(const char *text) { caption = text; }
'''
        code += "static void direct_speech_selftest(void) {" + body + "}\n"
        code += r'''
int main(void) {
    direct_speech_selftest();
    assert(appends == 1 && cancels == 1 && written == 640 + 1280 && acknowledgements == 640);
    assert(!strcmp(caption, "SPEECH TEST FINISHED"));
    inject_failure = true; direct_speech_selftest();
    assert(!strcmp(caption, "SPEECH TEST FAILED") && cancels == 2);
    inject_failure = false; inject_cancel = true; acknowledgements = 0;
    direct_speech_selftest(); assert(!strcmp(caption, "SPEECH TEST FAILED") && cancels == 3);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, binary = Path(tmp) / "selftest.c", Path(tmp) / "selftest"
            path.write_text(code)
            result = subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                                     str(path), "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=5)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
