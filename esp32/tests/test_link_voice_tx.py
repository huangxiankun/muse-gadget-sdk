"""Execute real request producers/consumer under bounded C3 upload pressure."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_link_ble_lifecycle_contract import _function_body

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "components/noise_core"


class LinkVoiceTxTests(unittest.TestCase):
    def test_payload_budget_lifetime_and_cleanup_on_c3_and_s3(self):
        source = (ROOT / "main/noise_control.cpp").read_text()
        begin = source.index("#if (CONFIG_MUSE_ENABLED && !CONFIG_SPIRAM")
        constants = source[begin:source.index("static char s_node_id", begin)]
        begin = source.index("#define REQ_STREAM_BASE")
        requests = source[begin:source.index("#else\nstatic void req_init(void)", begin)]
        public = ""
        for signature in (
            'extern "C" int64_t noise_ctrl_req_open(const char *verb, const char *path,\n                                       const char *const *headers, bool end_body,\n                                       noise_ctrl_req_cb cb, void *ctx)',
            'extern "C" bool noise_ctrl_req_send(int64_t id, const void *data, size_t len,\n                                    bool end_body, int wait_ms)',
            'extern "C" void noise_ctrl_req_cancel(int64_t id)',
            'extern "C" int64_t noise_ctrl_req_open_hdr(const char *verb, const char *path,\n                                           const char *const *headers, bool end_body,\n                                           noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr_cb,\n                                           void *ctx)',
        ):
            public += signature + " {" + _function_body(source, signature + " {") + "}\n"
        code = r'''
#include <cassert>
#include <atomic>
#include <cstdint>
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <vector>
#include <unordered_map>
#include "link_noise_control_test_support.h"
#define CONFIG_MBEDTLS_SSL_OUT_CONTENT_LEN (CONFIG_MUSE_BOARD_AI_PASSPORT ? 1024 : 16384)
#define pdTRUE 1
#define pdMS_TO_TICKS(ms) (ms)
#define MALLOC_CAP_8BIT 1
#define MALLOC_CAP_INTERNAL 2
#define MALLOC_CAP_DMA 4
#define NOISE_CTRL_REQ_TOO_LARGE -2
using TickType_t = unsigned;
using QueueHandle_t = void *;
using noise_ctrl_req_cb = void (*)(void *, int, const uint8_t *, size_t, bool);
using noise_ctrl_req_hdr_cb = void (*)(void *, const char *, size_t, const char *, size_t);
struct esp_tls_t {};
static bool s_connected = true, s_req_too_large, fail_malloc, fail_queue, fail_wire, model_heap;
static size_t dma_free = 65536, largest = 65536, item_size;
static int64_t now_us = 1000000;
static unsigned malloc_attempts, sends, callbacks;
static size_t payload_peak;
static std::unordered_map<void *, size_t> live;
static std::deque<std::vector<uint8_t>> queue;
static void (*delay_hook)();
static int64_t esp_timer_get_time() { return now_us; }
static void vTaskDelay(unsigned ticks) { now_us += ticks * 1000; if (delay_hook) delay_hook(); }
static QueueHandle_t xQueueCreate(unsigned count, size_t size) { assert(count == 6); item_size = size; return (void *)1; }
static int xQueueSend(QueueHandle_t, const void *item, unsigned) {
    if (fail_queue || queue.size() == 6) return 0;
    auto p = static_cast<const uint8_t *>(item); queue.emplace_back(p, p + item_size); return pdTRUE;
}
static int xQueueReceive(QueueHandle_t, void *out, unsigned) {
    if (queue.empty()) return 0;
    memcpy(out, queue.front().data(), item_size); queue.pop_front(); return pdTRUE;
}
static unsigned uxQueueMessagesWaiting(QueueHandle_t) { return unsigned(queue.size()); }
static size_t heap_caps_get_free_size(unsigned) { return dma_free; }
static size_t heap_caps_get_largest_free_block(unsigned) { return largest; }
static constexpr size_t dma_reserve = CONFIG_MUSE_BOARD_AI_PASSPORT ? 8192 : 16384;
static bool noise_tx_has_dma_headroom(size_t *) { return dma_free >= dma_reserve; }
static bool noise_tx_has_dma_headroom_reclaiming(size_t bytes) { return dma_free + bytes >= dma_reserve; }
static bool noise_tx_has_contiguous_dma_headroom() { return largest >= 2048; }
static void log_message(const char *, const char *, ...) {}
#define TAG "test"
#define ESP_LOGW log_message
#define ESP_LOGI log_message
#define ESP_LOGE log_message
static void *tracked_malloc(size_t);
static void tracked_free(void *);
static bool ws_send_binary(esp_tls_t *, const uint8_t *, size_t);
static bool ws_send_frame_inplace(esp_tls_t *, uint8_t *, size_t);
extern "C" int64_t noise_ctrl_req_open_hdr(const char *verb, const char *path,
                                           const char *const *headers, bool end_body,
                                           noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr_cb,
                                           void *ctx);
template <class Session> struct tx_needs_dma_reserve { static constexpr bool value = false; };
#define malloc tracked_malloc
#define free tracked_free
'''
        code += constants
        code += "static bool flush_outbound(esp_tls_t *tls, ClientSession &session, uint8_t *ws_buf) {"
        code += _function_body(source, "static bool flush_outbound(") + "}\n"
        code += requests + public
        code += 'static int64_t req_open_on(bool gadget_api, const char *verb, const char *path,\n                           const char *const *headers, bool end_body,\n                           noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr_cb, void *ctx) {' + _function_body(source, 'static int64_t req_open_on(bool gadget_api, const char *verb, const char *path,\n                           const char *const *headers, bool end_body,\n                           noise_ctrl_req_cb cb, noise_ctrl_req_hdr_cb hdr_cb, void *ctx) {') + '}\n'
        code += 'static bool ws_send_frame_inplace(esp_tls_t *tls, uint8_t *payload, size_t n) { return ws_send_binary(tls, payload, n); }\n'
        code += r'''
#undef malloc
#undef free
#if PASSPORT_CONTROL_SESSION
static req_tx_stage stage;
#endif
static size_t live_bytes() { size_t sum = 0; for (auto p : live) sum += p.second; return sum; }
static void *tracked_malloc(size_t n) {
    malloc_attempts++;
    if (fail_malloc) return nullptr;
#if PASSPORT_CONTROL_SESSION
    assert(s_req_reserved_bytes >= int32_t(n) && s_req_reserved_bytes <= REQ_QUEUE_BYTES);
#endif
    void *p = malloc(n); assert(p); live[p] = n;
    if (model_heap) { assert(dma_free >= n); dma_free -= n; }
    if (live_bytes() > payload_peak) payload_peak = live_bytes();
    return p;
}
static void tracked_free(void *p) {
    if (p) { assert(live.count(p)); if (model_heap) dma_free += live.at(p); live.erase(p); free(p); }
}
static bool ws_send_binary(esp_tls_t *, const uint8_t *bytes, size_t n) {
    sends++;
#if PASSPORT_CONTROL_SESSION
    // The consumer must free the encoded operation BEFORE entering TLS.
    assert(stage.active && !stage.op.heap_owned);
    assert(live_bytes() + stage.op.len == size_t(s_req_reserved_bytes.load()));
    assert(s_req_reserved_bytes == s_req_queued_bytes + int32_t(stage.op.len));
    assert(dma_free >= dma_reserve);
#endif
    DecodedTransportFrame tf;
    assert(DecodeTransportFrame(ConstByteSpan(bytes, n - Transport::kTagSize), tf).ok());
    DecodedServiceRequestEnvelope envelope;
    assert(DecodeServiceRequestEnvelopeDetailed(tf.payload, envelope).ok());
    DecodedServiceFrame frame;
    HeaderView headers[6];
    assert(DecodeServiceFrameDetailed(envelope.payload, Span<HeaderView>(headers, 6), frame).ok());
    if (frame.kind == ServiceFrameKind::BodyChunk) {
        for (size_t i = 0; i < frame.body_chunk.data.size(); i++) assert(frame.body_chunk.data.data()[i] == 'a');
    }
    return !fail_wire;
}
static void callback(void *, int, const uint8_t *, size_t, bool) { callbacks++; }
static void drain_one() {
    bool did = false;
    assert(req_pump_tx(nullptr, *noise_session, svc_scratch, env_scratch, ws_buf, &did
#if PASSPORT_CONTROL_SESSION
                       , stage
#endif
                       ));
}
static void empty() {
    delay_hook = nullptr; fail_malloc = fail_queue = fail_wire = false; s_connected = true;
    req_end_all();
#if PASSPORT_CONTROL_SESSION
    req_stage_clear(stage);
#endif
    assert(live.empty() && !s_req_queued_bytes);
#if PASSPORT_CONTROL_SESSION
    assert(!s_req_reserved_bytes);
#endif
    dma_free = largest = 65536;
    reset_noise_session();
}
int main() {
    req_init(); reset_noise_session();
    const char *headers[] = {"Content-Type", "application/json", nullptr};
    char audio[1024]; memset(audio, 'a', sizeof(audio));
    int64_t id = noise_ctrl_req_open("POST", "/chat/stream", headers, false, callback, nullptr);
    assert(id >= 16); drain_one(); assert(live.empty());
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
#if PASSPORT_CONTROL_SESSION
    assert(s_req_reserved_bytes == 2048 && live_bytes() == 2048);
    unsigned before = malloc_attempts;
    assert(!noise_ctrl_req_send(id, audio, sizeof(audio), false, 10));
    assert(malloc_attempts == before && live_bytes() == 2048); // no waiting copy
    delay_hook = drain_one;
    // Opening the reply subscription at release must wait for the queued audio,
    // not fail immediately just because both 1 KiB slots were occupied.
    int64_t sub = noise_ctrl_req_open("POST", "/chat/subscribe", headers, false, callback, nullptr);
    assert(sub >= 16);
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    delay_hook = nullptr; assert(payload_peak <= 2048);
    while (!queue.empty()) drain_one();
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    model_heap = true; dma_free = dma_reserve - 312;
    unsigned sent = sends;
    drain_one(); assert(sends == sent + 1 && !stage.active);
    assert(dma_free >= dma_reserve && live_bytes() == 1024);
    while (!queue.empty()) drain_one();
    model_heap = false; dma_free = 65536;
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    model_heap = true; dma_free = 6000; sent = sends;
    drain_one(); assert(stage.active && sends == sent && live_bytes() == 1024);
    assert(s_req_reserved_bytes == 2048 && s_req_queued_bytes == 1024);
    before = malloc_attempts;
    assert(!noise_ctrl_req_send(id, audio, sizeof(audio), false, 10));
    assert(malloc_attempts == before && noise_session->isEstablished());
    dma_free = 65536; largest = 1535;
    drain_one(); assert(stage.active && sends == sent);
    largest = 65536;
    drain_one(); assert(!stage.active && sends == sent + 1);
    while (!queue.empty()) drain_one();
    model_heap = false;
#else
    assert(REQ_QUEUE_BYTES == 16384 && live_bytes() == 2048);
#endif
    while (!queue.empty()) drain_one();
    assert(live.empty());
    // The maximum legal 2 KiB request must still encode completely with the
    // compact C3 2304-byte service/envelope workspaces.
    char maximum[2048]; memset(maximum, 'a', sizeof(maximum));
    assert(noise_ctrl_req_send(id, maximum, sizeof(maximum), false, 200));
    while (!queue.empty()) drain_one();
    assert(live.empty());
    empty();
#if PASSPORT_CONTROL_SESSION
    s_connected = false; unsigned before_disconnected = malloc_attempts;
    assert(!noise_ctrl_req_send(16, audio, 1024, false, 100));
    assert(malloc_attempts == before_disconnected); s_connected = true;
    assert(!noise_ctrl_req_send(16, audio, REQ_QUEUE_BYTES + 1, false, 100));
#endif
    fail_malloc = true;
    assert(!noise_ctrl_req_send(16, audio, sizeof(audio), false, 200));
    assert(!noise_ctrl_req_open("POST", "/chat/stream", headers, false, callback, nullptr));
    assert(live.empty()); fail_malloc = false;
#if PASSPORT_CONTROL_SESSION
    assert(!s_req_reserved_bytes);
#endif
    fail_queue = true;
    assert(!noise_ctrl_req_send(16, audio, sizeof(audio), false, 200));
    assert(!noise_ctrl_req_open("POST", "/chat/stream", headers, false, callback, nullptr));
    assert(live.empty()); fail_queue = false;
#if PASSPORT_CONTROL_SESSION
    assert(!s_req_reserved_bytes && payload_peak <= 2048);
#endif
    // Queued cancel/teardown releases every payload and reports failed opens.
    id = noise_ctrl_req_open("POST", "/chat/stream", headers, false, callback, nullptr);
    assert(id); assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    noise_ctrl_req_cancel(id);
    unsigned cb = callbacks; empty(); assert(callbacks > cb);
    // Unknown/stale stream operations also release their budget.
    assert(noise_ctrl_req_send(9999, audio, sizeof(audio), false, 200)); drain_one();
    assert(live.empty()); empty();
    // Once a TLS send is attempted and fails, do not retry the sealed frame.
    id = noise_ctrl_req_open("POST", "/chat/stream", headers, false, callback, nullptr);
    assert(id); drain_one();
    assert(noise_ctrl_req_send(id, audio, sizeof(audio), false, 200));
    fail_wire = true; bool did = false; unsigned wire_attempts = sends;
    assert(!req_pump_tx(nullptr, *noise_session, svc_scratch, env_scratch, ws_buf, &did
#if PASSPORT_CONTROL_SESSION
                        , stage
#endif
                        ));
    assert(did && sends == wire_attempts + 1 && live.empty());
    empty();
    (void)noise_tx_has_dma_headroom; (void)noise_tx_has_dma_headroom_reclaiming;
    (void)heap_caps_get_free_size; (void)heap_caps_get_largest_free_block;
    (void)req_on_frame; (void)poison_noise_session; (void)uxQueueMessagesWaiting;
}
'''
        for passport in (1, 0):
            with self.subTest(passport=passport), tempfile.TemporaryDirectory() as tmp:
                path, binary = Path(tmp) / "voice_tx.cpp", Path(tmp) / "voice_tx"
                path.write_text(code)
                result = subprocess.run([
                    *shlex.split(os.environ.get("CXX", "c++")), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-function", "-Wno-unused-variable",
                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-O1", "-DCONFIG_MUSE_ENABLED=1",
                    f"-DCONFIG_SPIRAM={1 - passport}", "-DCONFIG_HOMEHUB_TUNNEL=0", f"-DCONFIG_MUSE_BOARD_AI_PASSPORT={passport}",
                    "-I", str(ROOT / "tests"), "-I", str(CORE / "include"), str(path),
                    *(str(CORE / "src" / (name + ".cpp")) for name in
                      ("ClientSession", "InitiatorHandshake", "ServiceCodec", "Status", "Transport", "TransportFrameCodec")),
                    "-o", str(binary)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
