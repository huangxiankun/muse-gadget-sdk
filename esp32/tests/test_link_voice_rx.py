"""Run C3's normal 16 KiB receive path and verify shared-buffer ownership.

The real WS parser, Noise framing/codecs and request callback dispatch execute;
only the crypto boundary and socket I/O use deterministic host fakes.
"""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_link_ble_lifecycle_contract import _function_body

ROOT = Path(__file__).resolve().parents[1]
CORE = ROOT / "components/noise_core"


class LinkVoiceRxTests(unittest.TestCase):
    def test_recording_readiness_and_recovery_do_not_keep_or_erase_wrong_caption(self):
        voice = (ROOT / "components/muse/muse_voice.c").read_text()
        readiness = _function_body(voice, "static bool can_record(")
        condition = "if (s_link_unavailable_hint && muse_hatch_ready() && muse_state_mode(NULL) == MUSE_MODE_IDLE)"
        recovery = _function_body(voice, condition)
        code = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#define CONFIG_MUSE_BOARD_AI_PASSPORT 1
#define MUSE_LOW_MEM 0
#define HOLD_NOTES 0
#define MUSE_MODE_IDLE 1
#define MUSE_CAPTION_MAX 128
#define ESP_LOGI(...) ((void)0)
static bool s_link_unavailable_hint, ready, wifi;
static void *s_rec;
static int mode = MUSE_MODE_IDLE;
static char shown[MUSE_CAPTION_MAX];
static bool muse_wifi_connected(void) { return wifi; }
static void muse_wifi_apply(void) {}
static bool muse_hatch_ready(void) { return ready; }
static int muse_state_mode(void *unused) { (void)unused; return mode; }
static const char *muse_locale_text(const char *text) { return text; }
static const char *not_ready_reason(void) { return "CAN'T REACH MUSE"; }
static void go_idle(const char *text) { mode = MUSE_MODE_IDLE; strcpy(shown, text); }
static void muse_state_caption(char *out, size_t n, uint32_t *version) {
    (void)n; (void)version; strcpy(out, shown);
}
static void muse_state_set_caption(const char *format, const char *text) {
    assert(!strcmp(format, "%s")); strcpy(shown, text);
}
'''
        code += "static bool can_record(void) {" + readiness + "}\n"
        code += "static void recover(void) {" + condition + " {" + recovery + "}}\n"
        code += r'''
int main(void) {
    wifi = true;
    assert(!can_record() && s_link_unavailable_hint && !strcmp(shown, "CAN'T REACH MUSE"));
    ready = true; recover(); assert(!shown[0] && !s_link_unavailable_hint);
    ready = false; assert(!can_record());
    strcpy(shown, "normal assistant reply"); ready = true; recover();
    assert(!strcmp(shown, "normal assistant reply") && !s_link_unavailable_hint);
    ready = false; assert(!can_record());
    ready = true; mode = 2; recover();
    assert(s_link_unavailable_hint && shown[0]);
    assert(can_record() && !s_link_unavailable_hint);
}
'''
        with tempfile.TemporaryDirectory() as tmp:
            path, binary = Path(tmp) / "voice_hint.c", Path(tmp) / "voice_hint"
            path.write_text(code)
            result = subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=c11", "-Wall", "-Wextra", "-Werror",
                                     str(path), "-o", str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
            result = subprocess.run([str(binary)], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_normal_16k_reply_and_buffer_cleanup_on_c3_and_s3(self):
        source = (ROOT / "main/noise_control.cpp").read_text()
        start = source.index("#if (CONFIG_MUSE_ENABLED && !CONFIG_SPIRAM")
        constants = source[start:source.index("static char s_node_id", start)]
        start = source.index("    size_t ws_buf_size = WS_BUF_SIZE;")
        allocations = source[start:source.index("    if (!ws_buf || !rx_buf", start)]
        start = source.index("    // Session buffer cleanup:", source.index("cleanup:"))
        cleanup = source[start:source.index("    esp_tls_conn_destroy(tls)", start)]
        ws = _function_body(source, "static ssize_t ws_recv_frame_nonblock(")
        start = source.index("struct noise_rx_state {")
        incremental = source[start:source.index("#endif\n\n// ---- WebSocket upgrade", start)]
        import re
        slice_transport = re.sub(r'^#include[^\n]*', '', (ROOT / 'components/muse/muse_ws_transport.c').read_text(), flags=re.M)
        dispatch = _function_body(source, "static bool req_on_frame(")
        code = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <atomic>
#include <unordered_map>
#include <vector>
#include "link_noise_control_test_support.h"
#include "muse_ws_transport.h"
#define ESP_LOGI(...) ((void)0)
#define ESP_LOGW(...) ((void)0)
#define ESP_LOGE(...) ((void)0)
#define MALLOC_CAP_SPIRAM 1
#define MALLOC_CAP_8BIT 2
#define MALLOC_CAP_INTERNAL 4
#define ESP_TLS_ERR_SSL_WANT_READ -10
#define ESP_TLS_ERR_SSL_WANT_WRITE -11
static constexpr int64_t WS_FRAME_TIMEOUT_US = 15000000;
static std::atomic<bool> s_running{true};
static bool s_req_too_large;
static int64_t clock_us = 1000000;
static int64_t esp_timer_get_time() { return clock_us; }
static void vTaskDelay(int) { assert(false && "nonblocking RX must not sleep"); }
struct esp_tls_t { std::vector<uint8_t> wire; size_t at = 0; size_t available = SIZE_MAX; };
static ssize_t esp_tls_conn_read(esp_tls_t *tls, void *out, size_t n) {
    if (tls->at == tls->wire.size() || tls->at >= tls->available) return ESP_TLS_ERR_SSL_WANT_READ;
    n = std::min(n, std::min(tls->wire.size() - tls->at, tls->available - tls->at));
    memcpy(out, tls->wire.data() + tls->at, n); tls->at += n; return n;
}
static ssize_t esp_tls_conn_write(esp_tls_t *, const void *, size_t n) { return (ssize_t)n; }
static uint32_t esp_random() { return 42; }
static bool write_all(esp_tls_t *, const void *, size_t) { return true; }
static unsigned allocation_count, fail_at;
static std::unordered_map<void *, size_t> live;
static void *tracked_malloc(size_t);
static void *heap_caps_malloc(size_t bytes, unsigned caps) {
    return caps == (MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) ? tracked_malloc(bytes) : nullptr;
}
static size_t heap_caps_get_free_size(unsigned) { return 100 * 1024; }
static size_t heap_caps_get_largest_free_block(unsigned) { return 38 * 1024; }
__attribute__((unused))
static void *heap_caps_aligned_alloc(size_t alignment, size_t bytes, unsigned caps) {
    (void)alignment; (void)caps; return tracked_malloc(bytes);
}
static void *tracked_malloc(size_t n) {
    if (++allocation_count == fail_at) return nullptr;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    size_t used = 0;
    for (const auto &entry : live) used += entry.second;
    if (n > 38 * 1024 || used + n > 100 * 1024) return nullptr;
#endif
    void *p = malloc(n); assert(p); live[p] = n; return p;
}
static void tracked_free(void *p) {
    if (!p) return;
    assert(live.erase(p) == 1); free(p);
}
#define malloc tracked_malloc
#define free tracked_free
'''
        code += constants
        start = source.index("struct passport_session_storage {")
        storage = source[start:source.index("#endif", start)]
        code += '#if PASSPORT_CONTROL_SESSION\n' + storage + '\n#endif\n'
        code += r'''
#define pdTRUE 1
static int s_connect_mutex = 1;
static void *s_task;
static bool mutex_free = true, mutex_held;
static int xSemaphoreTake(int mutex, unsigned wait) {
    assert(mutex == 1 && wait == 0 && !mutex_held);
    mutex_held = mutex_free; return mutex_held;
}
static void xSemaphoreGive(int mutex) { assert(mutex == 1 && mutex_held); mutex_held = false; }
'''
        code += 'extern "C" bool noise_ctrl_prepare_connection(void) {' + _function_body(source, 'extern "C" bool noise_ctrl_prepare_connection(') + '}\n'
        code += '\nextern "C" {\n' + slice_transport + '\n}\n'
        code += '__attribute__((unused)) static void io_retry_wait(void) {}\n'
        code += '#if PASSPORT_CONTROL_SESSION\n' + incremental + '\n#else\n'
        code += "static ssize_t ws_recv_frame_nonblock(esp_tls_t *tls, uint8_t *buf, size_t cap) {" + ws + "}\n#endif\n"
        code += r'''
static constexpr int64_t REQ_STREAM_BASE = 16;
[[maybe_unused]] static constexpr size_t NORMAL_BYTES = PASSPORT_CONTROL_SESSION ? 8192 : 16384;
struct req_stream {
    int64_t id;
    void (*cb)(void *, int, const uint8_t *, size_t, bool);
    void *ctx;
    uint8_t *replay;
    size_t open_len, replay_len;
    bool open_end, body_end, resent;
    int64_t opened_us;
    void (*hdr_cb)(void *, const char *, size_t, const char *, size_t);
    bool gadget_api;
};
static req_stream stream;
static req_stream *req_find(int64_t id) { return stream.id == id ? &stream : nullptr; }
static void req_fail(req_stream *s) { *s = {}; }
'''
        code += "static bool req_on_frame(const DecodedServiceFrame &frame) {" + dispatch + "}\n"
        code += r'''
static size_t received;
static unsigned statuses, ends;
static void on_reply(void *, int status, const uint8_t *data, size_t n, bool end) {
    if (status) { assert(status == 200); statuses++; }
    for (size_t i = 0; i < n; i++) assert(data[i] == 'a');
    received += n; ends += end;
}
static std::vector<uint8_t> normal_packet(size_t bytes, bool response, bool end, unsigned chunk_id,
                                          unsigned part = 0, unsigned total = 1) {
    std::vector<uint8_t> data(bytes, 'a'), service(17 * 1024), envelope(17 * 1024), transport(17 * 1024);
    ServiceFrameView frame;
    frame.stream_id = 17;
    frame.kind = response ? ServiceFrameKind::Response : ServiceFrameKind::BodyChunk;
    if (response) { frame.response.status = 200; frame.response.body = ConstByteSpan(data.data(), data.size()); frame.response.end_body = end; }
    else { frame.body_chunk.data = ConstByteSpan(data.data(), data.size()); frame.body_chunk.end_body = end; }
    auto encoded = EncodeServiceFrame(frame, ByteSpan(service.data(), service.size())); assert(encoded.ok());
    auto env = EncodeServiceResponseEnvelope(ConstByteSpan(service.data(), encoded.size()), ByteSpan(envelope.data(), envelope.size())); assert(env.ok());
    size_t begin = env.size() * part / total, end_at = env.size() * (part + 1) / total;
    TransportFrameView tf{chunk_id, part, total, ConstByteSpan(envelope.data() + begin, end_at - begin)};
    auto payload = EncodeTransportFrame(tf, ByteSpan(transport.data(), transport.size())); assert(payload.ok());
    // TestCrypto's wire boundary is plaintext followed by a 16-byte tag.
    transport.resize(payload.size() + CryptoBackend::kAes256GcmTagSize, 0);
    std::vector<uint8_t> wire{0x82};
    if (transport.size() < 126) wire.push_back(uint8_t(transport.size()));
    else { wire.push_back(126); wire.push_back(uint8_t(transport.size() >> 8)); wire.push_back(uint8_t(transport.size())); }
    wire.insert(wire.end(), transport.begin(), transport.end());
    return wire;
}
static void normal_send(uint8_t *service, uint8_t *envelope, uint8_t *websocket) {
    uint8_t bytes[1024]; memset(bytes, 'z', sizeof(bytes));
    BodyChunkView chunk{ConstByteSpan(bytes, sizeof(bytes)), false};
    assert(noise_session->StartOutboundBodyChunk(ServiceType::Daemon, 18, chunk,
        ByteSpan(service, OUT_SVC_SCRATCH), ByteSpan(envelope, OUT_ENV_SCRATCH)).ok());
    auto sent = noise_session->WriteNextOutboundWebSocketPayload(ByteSpan(websocket, WS_BUF_SIZE));
    assert(sent.ok() && !noise_session->HasOutboundWebSocketPayload());
    DecodedTransportFrame transport;
    assert(DecodeTransportFrame(ConstByteSpan(websocket, sent.size() - Transport::kTagSize), transport).ok());
    DecodedServiceRequestEnvelope request;
    assert(DecodeServiceRequestEnvelopeDetailed(transport.payload, request).ok());
    DecodedServiceFrame frame;
    assert(DecodeServiceFrameDetailed(request.payload, Span<HeaderView>(), frame).ok());
    assert(frame.stream_id == 18 && frame.body_chunk.data.size() == sizeof(bytes));
    assert(!memcmp(frame.body_chunk.data.data(), bytes, sizeof(bytes)));
}
static ssize_t normal_receive(esp_tls_t &tls, uint8_t *input, uint8_t *service,
                              uint8_t *envelope, uint8_t *output) {
#if PASSPORT_CONTROL_SESSION
    noise_rx_state state;
    // Header/body pauses must yield immediately, preserving ciphertext across TX.
    tls.available = 5;
    assert(ws_recv_frame_step(&tls, input, WS_RX_BUF_SIZE, state) == -2);
    std::vector<uint8_t> prefix(input, input + state.used);
    normal_send(service, envelope, output);
    assert(!memcmp(input, prefix.data(), prefix.size()));
    tls.available = SIZE_MAX;
    ssize_t n;
    do { n = ws_recv_frame_step(&tls, input, WS_RX_BUF_SIZE, state); } while (n == -2);
    return n;
#else
    (void)service; (void)envelope; (void)output;
    return ws_recv_frame_nonblock(&tls, input, WS_RX_BUF_SIZE);
#endif
}
static void check_allocations(unsigned fail) {
    allocation_count = 0; fail_at = fail;
    uint8_t *ws_buf = nullptr, *rx_buf = nullptr, *svc_scratch = nullptr,
            *env_scratch = nullptr, *tf_scratch = nullptr, *sr_scratch = nullptr;
    struct { void *body = nullptr; } identity;
#if PASSPORT_CONTROL_SESSION
    (void)reserve_session_storage();
#endif
'''
        code += allocations
        code += r'''
    (void)ws_buf_size; (void)ws_storage_size;
    if (!fail) {
        assert(ws_buf && rx_buf && svc_scratch && env_scratch && tf_scratch && sr_scratch);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        assert(rx_buf == tf_scratch && live.size() == 3 && rx_buf != ws_buf);
        assert(live.at(s_session_storage.rx) == SVC_FRAME_SCRATCH);
        assert(live.at(s_session_storage.reassembly) == SVC_FRAME_SCRATCH);
        assert(live.at(s_session_storage.tx) == PASSPORT_TX_STORAGE);
        assert(sr_scratch != tf_scratch && sr_scratch != ws_buf);
        unsigned before = allocation_count;
        assert(reserve_session_storage() && allocation_count == before);
        assert(svc_scratch == ws_buf + WS_BUF_SIZE + OUT_ENV_SCRATCH && env_scratch == ws_buf + WS_BUF_SIZE);
        assert(WS_RX_BUF_SIZE == 13 * 1024 && SVC_FRAME_SCRATCH == 12 * 1024);
        assert(WS_BUF_SIZE == 4 * 1024 && OUT_SVC_SCRATCH == 2304 && OUT_ENV_SCRATCH == 2304);
        reset_noise_session(); received = statuses = ends = 0;
        stream = {}; stream.id = 17; stream.cb = on_reply; stream.ctx = nullptr;
        for (unsigned i = 0; i < 3; i++) {
            size_t bytes = i == 1 ? NORMAL_BYTES : i == 2 ? 32 : 0;
            esp_tls_t tls{normal_packet(bytes, i == 0, i == 2, i + 1)};
            ssize_t n = normal_receive(tls, rx_buf, svc_scratch, env_scratch, ws_buf);
            assert(n > 0 && !s_req_too_large && tls.at == tls.wire.size());
            auto inbound = noise_session->ProcessInboundWebSocketPayload(
                ConstByteSpan(rx_buf, size_t(n)), ByteSpan(tf_scratch, SVC_FRAME_SCRATCH),
                ByteSpan(sr_scratch, SVC_FRAME_SCRATCH), Span<HeaderView>());
            assert(inbound.ok() && inbound.frame_status == InboundFrameStatus::Complete);
            assert(req_on_frame(inbound.frame));
            // Execute actual TX encoding in the reused spans, then receive again.
            normal_send(svc_scratch, env_scratch, ws_buf);
        }
        assert(statuses == 1 && ends == 1 && received == NORMAL_BYTES + 32 && !stream.id);
        // Partial inbound reassembly must survive intervening TX reuse of tf/ws.
        stream = {}; stream.id = 17; stream.cb = on_reply; stream.ctx = nullptr;
        for (unsigned part = 0; part < 2; part++) {
            esp_tls_t tls{normal_packet(NORMAL_BYTES, false, false, 4, part, 2)};
            ssize_t n = normal_receive(tls, rx_buf, svc_scratch, env_scratch, ws_buf); assert(n > 0);
            auto inbound = noise_session->ProcessInboundWebSocketPayload(
                ConstByteSpan(rx_buf, size_t(n)), ByteSpan(tf_scratch, SVC_FRAME_SCRATCH),
                ByteSpan(sr_scratch, SVC_FRAME_SCRATCH), Span<HeaderView>());
            assert(inbound.ok());
            if (!part) assert(inbound.frame_status == InboundFrameStatus::NeedMore);
            else assert(inbound.frame_status == InboundFrameStatus::Complete && req_on_frame(inbound.frame));
            normal_send(svc_scratch, env_scratch, ws_buf);
        }
        assert(received == 2 * NORMAL_BYTES + 32 && statuses == 1 && ends == 1);
        assert(noise_session->isEstablished());
        noise_rx_state idle;
        esp_tls_t no_data;
        assert(ws_recv_frame_step(&no_data, rx_buf, WS_RX_BUF_SIZE, idle) == -2);
        clock_us += 20000000;
        assert(ws_recv_frame_step(&no_data, rx_buf, WS_RX_BUF_SIZE, idle) == -2 && !idle.deadline);
#else
        assert(ws_buf != rx_buf && live.size() == 6);
        assert(SVC_FRAME_SCRATCH == 12288 && WS_BUF_SIZE == ClientSession::kMaxOutboundWebSocketPayloadSize);
        assert(OUT_SVC_SCRATCH == 12288 && OUT_ENV_SCRATCH == 12288);
#endif
    }
'''
        code += cleanup
        code += r'''
#if PASSPORT_CONTROL_SESSION
    // Network-only cleanup retains all workspaces; explicit shutdown releases them.
    if (!fail) assert(live.size() == 3);
    else assert(live.empty() && !s_session_storage.tx && !s_session_storage.rx && !s_session_storage.reassembly);
    release_session_storage();
    release_session_storage();
    assert(!s_session_storage.tx && !s_session_storage.rx && !s_session_storage.reassembly);
#endif
    assert(live.empty());
}
int main() {
    check_allocations(0);
    unsigned count = allocation_count;
    for (unsigned fail = 1; fail <= count; fail++) check_allocations(fail);
    fail_at = 0;
    for (unsigned cycle = 0; cycle < 8; cycle++) check_allocations(0);
#if PASSPORT_CONTROL_SESSION
    // Recovery keeps the existing task, admits TLS first, then reserves the app buffers.
    for (unsigned cycle = 0; cycle < 8; cycle++) {
        void *task_stack = malloc(12288), *tls_record = malloc(17058);
        assert(task_stack && tls_record && reserve_session_storage() && live.size() == 5);
        release_session_storage(); free(tls_record); free(task_stack);
        assert(live.empty());
    }
#endif
    assert(noise_ctrl_prepare_connection());
#if PASSPORT_CONTROL_SESSION
    assert(live.size() == 3 && !mutex_held);
    unsigned before = allocation_count;
    assert(noise_ctrl_prepare_connection() && allocation_count == before);
    s_task = (void *)1; s_running = false;
    assert(!noise_ctrl_prepare_connection() && allocation_count == before && !mutex_held);
    s_running = true;
    assert(noise_ctrl_prepare_connection() && allocation_count == before && !mutex_held);
    s_task = nullptr; release_session_storage(); mutex_free = false;
    assert(!noise_ctrl_prepare_connection() && live.empty() && !mutex_held);
#endif
    (void)xSemaphoreTake; (void)xSemaphoreGive; (void)s_connect_mutex; (void)s_task;
    (void)normal_packet; (void)normal_send; (void)normal_receive; (void)on_reply; (void)req_on_frame; (void)write_all;
    (void)heap_caps_get_free_size; (void)heap_caps_get_largest_free_block;
    (void)poison_noise_session; (void)reset_noise_session;
}
'''
        for passport in (1, 0):
            with self.subTest(passport=passport), tempfile.TemporaryDirectory() as tmp:
                path, binary = Path(tmp) / "voice_rx.cpp", Path(tmp) / "voice_rx"
                path.write_text(code)
                (Path(tmp) / 'esp_tls.h').write_text('#pragma once\ntypedef struct esp_tls_t esp_tls_t;\n')
                result = subprocess.run([
                    *shlex.split(os.environ.get("CXX", "c++")), "-std=c++17", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-g", "-O1", "-DCONFIG_MUSE_ENABLED=1",
                    f"-DCONFIG_SPIRAM={1 - passport}", "-DCONFIG_HOMEHUB_TUNNEL=0",
                    f"-DCONFIG_MUSE_BOARD_AI_PASSPORT={passport}",
                    "-I", tmp, "-I", str(ROOT / "components/muse"), "-I", str(ROOT / "tests"), "-I", str(CORE / "include"), str(path),
                    *(str(CORE / "src" / (name + ".cpp")) for name in
                      ("ClientSession", "InitiatorHandshake", "ServiceCodec", "Status", "Transport", "TransportFrameCodec")),
                    "-o", str(binary)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
