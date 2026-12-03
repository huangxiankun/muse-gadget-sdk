# Copyright (c) Meta Platforms, Inc. and affiliates.
# SPDX-License-Identifier: Apache-2.0
"""Compiled state-machine harnesses for segmented Qwen TTS and base captions."""

import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"


def compile_cpp(out, source, extra=()):
    result = subprocess.run(
        [*shlex.split(os.environ.get("CXX", "c++")), "-std=gnu++17", "-Wall", "-Wextra", "-Werror",
         "-Wno-unused-function",   # source slices carry helpers this harness doesn't call
         "-I", str(ROOT / "tests"), "-I", str(MUSE),
         "-I", str(ROOT / "components/minimp3/include"), *extra, str(source), "-o", str(out)],
        capture_output=True, text=True,
    )
    if result.returncode:
        raise AssertionError(result.stdout + result.stderr)


class TtsFlow(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        session = (MUSE / "muse_chat_session.cpp").read_text()
        constants = session[session.index("#define MIC_RATE"):session.index("/* ---- Voice task")]
        types = session[session.index("enum phase_t"):session.index("/* 10 KB")]
        append = session[session.index("static size_t whole_chars"):session.index("/*\n * Shows a reply")]
        done = session[session.index("static void message_done"):session.index("static const char *msg_id")]
        msg_harness = r'''
#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include "host_compat.h"
#include "minimp3.h"
#define EXT_RAM_BSS_ATTR
#define ESP_LOGI(...) ((void)0)
typedef struct { char ids[8][80]; unsigned count; bool overflow; } muse_chat_rejected_t;
typedef struct { uint32_t version; bool chinese, tts_enabled, triggered, diy_enabled;
                 uint16_t segment_chars; char endpoint[256], model[96], voice[96], api_key[256];
                 int8_t actions[8]; uint16_t extras; } muse_device_config_t;
''' + constants + types + r'''
static turn_t s_turn;
enum mark_t { M_RELEASE, M_SENT, M_ACK, M_TEXT, M_DONE, M_TTS, M_MP3, M_AUDIO, M_COUNT };
static void mark(mark_t) {}
static void turn_fail(const char *) { s_turn.phase = P_IDLE; }
static void muse_hatch_console(const char *, const char *, const char *, ...) {}
static void show_reply_start(msg_t &) {}
''' + append + done + r'''
int main() {
    s_turn.phase = P_WAIT_REPLY;
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    s_turn.nmsgs = 1;
    msg_t &m = s_turn.msgs[0];
    strcpy(m.id, "reply");
    assert(append_text(m, "abc"));
    message_done(0, "xyz");
    /* The streamed deltas are what was said (the final can't rewrite the
     * captions already spoken): the kept text stays "abc". */
    assert(m.done && m.len == 3 && !strcmp(s_turn.texts, "abc"));

    s_turn = turn_t{};
    s_turn.phase = P_WAIT_REPLY;
    s_turn.texts = static_cast<char *>(calloc(MAX_MSGS, TEXT_MAX));
    s_turn.nmsgs = 1;
    msg_t &too_long = s_turn.msgs[0];
    char *large = static_cast<char *>(malloc(TEXT_MAX + 1));
    memset(large, 'x', TEXT_MAX);
    large[TEXT_MAX] = 0;
    message_done(0, large);
    /* A reply arriving only as the final: the kept caption clips to TEXT_MAX. */
    assert(s_turn.phase == P_WAIT_REPLY && too_long.done && too_long.len == TEXT_MAX);
    free(large);
    free(s_turn.texts);
}
'''
        session_path = out / "message.cpp"
        session_path.write_text(msg_harness)
        cls.message = out / "message"
        flags = ("-DCONFIG_MUSE_DEVICE_CONFIG=1", "-DCONFIG_MUSE_QWEN_TTS=1",
                 "-DCONFIG_MUSE_BOARD_WAVESHARE_S3_175C=0")
        compile_cpp(cls.message, session_path, flags)

        speech = session[session.index("#if CONFIG_MUSE_QWEN_TTS", session.index("/* ---- Turn: speech")):
                         session.index("static void tts_data")]
        decode = session[session.index("static void pace_silently"):session.index("/* Ends the turn once the reply")]
        check = session[session.index("static void check_turn"):session.index("/* ---- Inbound dispatch")]
        # Use the real shared timeout/API header; only the IDF error type is fake.
        (out / "esp_err.h").write_text("#pragma once\ntypedef int esp_err_t;\n")
        (out / "sdkconfig.h").write_text("#pragma once\n")
        flow_harness = msg_harness[:msg_harness.index("static turn_t s_turn;")] + r'''
#include <atomic>
#include <algorithm>
#include <cstdio>
#include "muse_qwen_tts.h"
#undef ESP_LOGI
#define ESP_LOGI(tag, ...) do { (void)(tag); std::printf(__VA_ARGS__); std::putchar('\n'); } while (0)
#define ESP_LOGW ESP_LOGI
#define TAG "session"
#define ESP_OK 0
#define ESP_ERR_INVALID_ARG 0x102
static turn_t s_turn;
static std::atomic<uint32_t> s_gen{1};
static std::atomic<bool> s_incoming_used{true};
static void turn_detach() {}
static void pending_arm() {}
static bool s_tts_waiting;
static int64_t clock_us = 1000000;
static unsigned submits, failures, completions;
static bool submit_ok = true, network_finished, audio_blocked, bad_mp3;
static unsigned cancels;
static uint32_t played;
static muse_device_config_t live;
enum mark_t { M_RELEASE, M_SENT, M_ACK, M_TEXT, M_DONE, M_TTS, M_MP3, M_AUDIO, M_COUNT };
static void mark(mark_t) {}
static int64_t now_us() { return clock_us; }
static void turn_fail(const char *) { ++failures; s_turn.phase = P_IDLE; }
static void turn_finish() { s_turn.phase = P_IDLE; }
static void turn_done(bool) { ++completions; s_turn.phase = P_IDLE; s_tts_waiting = false; }
static void log_marks() {}
static void on_dictation_end(bool) {}
static void show_reply_start(msg_t &) {}
static uint32_t playback_frames(uint32_t) { return played; }
static void muse_device_config_get(muse_device_config_t *out) { *out = live; }
bool muse_qwen_tts_submit_stream(uint32_t, const char *, size_t) { ++submits; return submit_ok; }
bool muse_qwen_tts_cancel(uint32_t) { ++cancels; return true; }
bool muse_qwen_tts_network_done(uint32_t gen) { return gen == s_turn.gen && network_finished; }
static uint8_t chunk_buf[8][2048];
static size_t chunk_len[8], chunk_at, chunk_count;
static bool chunk_ended;
static muse_qwen_tts_event_t event_queue[4];
static int event_count;
bool muse_qwen_tts_poll_audio(uint32_t gen, uint8_t *dst, size_t cap,
                             size_t *bytes, bool *ended) {
    *bytes = 0; *ended = false;
    if (gen != s_turn.gen || audio_blocked) return false;
    if (chunk_at >= chunk_count) { *ended = chunk_ended; return *ended; }
    size_t n = chunk_len[chunk_at] < cap ? chunk_len[chunk_at] : cap;
    memcpy(dst, chunk_buf[chunk_at], n);
    *bytes = n;
    if (n == chunk_len[chunk_at]) {
        ++chunk_at;
        if (chunk_at == chunk_count && chunk_ended) *ended = true;
    }
    return true;
}
bool muse_qwen_tts_poll_event(muse_qwen_tts_event_t *out) {
    if (!event_count) return false;
    if (event_queue[0].type == MUSE_QWEN_TTS_EVENT_TASK_FINISHED && chunk_at < chunk_count) return false;
    *out = event_queue[0];
    for (int i = 1; i < event_count; i++) event_queue[i - 1] = event_queue[i];
    --event_count;
    return true;
}
[[maybe_unused]] static void push_chunk(const char *data, size_t len) {
    assert(chunk_count < 8 && len <= sizeof(chunk_buf[0]));
    memcpy(chunk_buf[chunk_count], data, len);
    chunk_len[chunk_count++] = len;
}
[[maybe_unused]] static void push_event(uint32_t gen, muse_qwen_tts_event_type_t type, const char *detail = "") {
    assert(event_count < 4);
    if (gen == s_turn.gen && type == MUSE_QWEN_TTS_EVENT_TASK_FINISHED) {
        network_finished = chunk_ended = true;
    }
    event_queue[event_count] = {};
    event_queue[event_count].generation = gen;
    event_queue[event_count].type = type;
    strncpy(event_queue[event_count].detail, detail, sizeof(event_queue[0].detail) - 1);
    ++event_count;
}
static size_t muse_segment_bytes(const char *text, unsigned) { return std::min(strlen(text), size_t(3)); }
void mp3dec_init(mp3dec_t *) {}
// Exercise the real decode/drain state machine, not the codec: each fake MP3
// byte decodes to 1024 mono frames at 16 kHz (64 bytes = 4.096 s of playback).
int mp3dec_decode_frame(mp3dec_t *, const uint8_t *, int, mp3d_sample_t *, mp3dec_frame_info_t *info) {
    *info = {};
    if (bad_mp3) return 0;
    info->frame_bytes = 1; info->hz = MIC_RATE; info->channels = 1; info->bitrate_kbps = 64;
    return 1024;
}
static int16_t s_pcm[MINIMP3_MAX_SAMPLES_PER_FRAME], s_pcm16[MINIMP3_MAX_SAMPLES_PER_FRAME + 8];
static int s_out;
static size_t xStreamBufferSpacesAvailable(int) { return OUT_BYTES; }
static size_t xStreamBufferSend(int, const void *, size_t bytes, int) { return bytes; }
static void resampler_init(resampler_t *, int, int) {}
static size_t resample(resampler_t *, const int16_t *, size_t n, int16_t *) { return n; }
''' + speech + decode + check + r'''
static void reset() {
    static char text[MAX_MSGS * TEXT_MAX];
    static uint8_t audio[MP3_BUF];
    strcpy(text, "abcdef");
    s_turn = turn_t{}; s_turn.phase = P_WAIT_REPLY; s_turn.gen = 1;
    chunk_at = chunk_count = 0; chunk_ended = false; event_count = 0;
    network_finished = audio_blocked = bad_mp3 = false; played = cancels = 0;
    s_turn.use_qwen = true; s_turn.tts_msg = -1; s_turn.texts = text; s_turn.mp3 = audio;
    s_turn.nmsgs = 1; s_turn.msgs[0].tts = TTS_QUEUED;
    s_turn.msgs[0].done = true; s_turn.msgs[0].len = 6;
    s_turn.tts_config = live; s_turn.start_us = s_turn.last_event_us = clock_us;
    s_tts_waiting = false; submits = failures = completions = 0; submit_ok = true;
}
static void complete_segment() {
    char audio[64]; memset(audio, 'a', sizeof(audio));
    chunk_at = chunk_count = 0; event_count = 0;
    uint32_t before = s_turn.pcm_out;
    push_chunk(audio, sizeof(audio));
    push_event(s_turn.gen, MUSE_QWEN_TTS_EVENT_TASK_FINISHED);
    qwen_update(); decode(); check_turn();
    assert(s_turn.draining && s_turn.tts_audio_bytes == sizeof(audio) && !s_turn.silent);
    clock_us += (s_turn.pcm_out - before) * 1000000LL / MIC_RATE;
    played = s_turn.pcm_out - 1; qwen_update(); check_turn();
    assert(s_turn.draining && s_turn.phase == P_WAIT_REPLY);
    played = s_turn.pcm_out; qwen_update();
    assert(!s_turn.draining && s_turn.tts_msg == -1);
    chunk_at = chunk_count = 0; event_count = 0;
    chunk_ended = network_finished = false;
}
int main(int argc, char **argv) {
    assert(argc == 2);
    reset();
    if (!strcmp(argv[1], "trigger")) {
        s_turn.confirmation_due = true;
        start_tts();
        assert(s_tts_waiting && submits == 0 && s_turn.msgs[0].cursor == 0);
        clock_us += 9999999; qwen_update();
        assert(s_turn.phase == P_WAIT_REPLY && submits == 0);
        ++clock_us; qwen_update();
        assert(s_turn.phase == P_IDLE && completions == 1 && submits == 0);
        reset(); s_turn.confirmation_due = true; start_tts();
        s_tts_waiting = false; s_turn.confirmation_due = false;
        start_tts();
        assert(submits == 1 && s_turn.synthesizing && s_turn.msgs[0].cursor == 3);
    } else if (!strcmp(argv[1], "continuous")) {
        memset(s_turn.texts, 'x', 150); s_turn.texts[150] = 0; s_turn.msgs[0].len = 150;
        for (unsigned segment = 1; segment <= 50; ++segment) {
            start_tts();
            assert(submits == segment && s_turn.tts_segment == segment);
            assert(s_turn.tts_deadline_us == clock_us + MUSE_QWEN_TTS_JOB_TIMEOUT_US);
            complete_segment();
            assert(s_turn.msgs[0].cursor == segment * 3 && failures == 0 && cancels == 0);
        }
        assert(clock_us - s_turn.start_us > TURN_CAP_US && played == 50 * 64 * 1024);
        assert(turn_speech_us() == 204800000LL && s_turn.tts_silent_frames == 0);
        assert(s_turn.msgs[0].tts == TTS_FINISHED && s_turn.phase == P_WAIT_REPLY);
        check_turn(); assert(completions == 1 && failures == 0);
    } else if (!strcmp(argv[1], "fresh_deadline")) {
        memset(s_turn.texts, 'x', 141); s_turn.texts[141] = 0; s_turn.msgs[0].len = 141;
        int64_t first = clock_us + MUSE_QWEN_TTS_JOB_TIMEOUT_US;
        for (int segment = 0; segment < 46; ++segment) { start_tts(); complete_segment(); }
        assert(clock_us - s_turn.start_us > TURN_CAP_US && turn_speech_us() > TURN_CAP_US);
        start_tts();
        assert(submits == 47 && s_turn.tts_deadline_us > first);
        assert(s_turn.tts_start_us == clock_us && s_turn.tts_deadline_us == clock_us + MUSE_QWEN_TTS_JOB_TIMEOUT_US);
        clock_us += MUSE_QWEN_TTS_JOB_TIMEOUT_US - 1; qwen_update(); check_turn();
        assert(s_turn.synthesizing && !s_turn.silent && cancels == 0 && s_turn.phase == P_WAIT_REPLY);
    } else if (!strcmp(argv[1], "stalled")) {
        start_tts(); check_turn();
        clock_us = s_turn.tts_deadline_us - 1; qwen_update(); check_turn();
        assert(s_turn.synthesizing && !s_turn.silent && cancels == 0);
        ++clock_us; qwen_update(); check_turn();
        assert(!s_turn.synthesizing && s_turn.silent && cancels == 1);
        assert(s_turn.phase == P_WAIT_REPLY && failures == 0 && s_turn.tts_deadline_us == 0);
        push_event(s_turn.gen, MUSE_QWEN_TTS_EVENT_CANCELLED, "SECRET_CANCEL_DETAIL");
        qwen_update(); assert(cancels == 1); // Cancellation cannot restart caption fallback.
        decode(); assert(s_turn.msgs[0].tts == TTS_QUEUED && s_turn.tts_msg == -1);
        start_tts(); complete_segment();
        clock_us += SETTLE_US; check_turn();
        assert(submits == 2 && failures == 0 && completions == 1);
    } else if (!strcmp(argv[1], "network_tail")) {
        start_tts(); check_turn();
        push_chunk("abc", 3); push_event(s_turn.gen, MUSE_QWEN_TTS_EVENT_TASK_FINISHED);
        // Success is visible, but the terminal event is withheld until queued
        // audio is consumed. Decoder/output backpressure may outlast the budget.
        audio_blocked = true; clock_us = s_turn.tts_deadline_us;
        qwen_update(); assert(s_turn.tts_deadline_us == 0 && s_turn.synthesizing && cancels == 0);
        clock_us += 1000000LL; qwen_update(); check_turn();
        assert(s_turn.phase == P_WAIT_REPLY && s_turn.synthesizing && cancels == 0);
        audio_blocked = false; qwen_update(); decode(); qwen_update();
        assert(s_turn.draining && s_turn.tts_audio_bytes == 3 && !s_turn.silent);
        clock_us += 5000000LL; played = s_turn.pcm_out - 1; qwen_update(); check_turn();
        assert(s_turn.draining && s_turn.phase == P_WAIT_REPLY && cancels == 0);
        clock_us += 5000000LL; played = s_turn.pcm_out; qwen_update();
        assert(!s_turn.draining && s_turn.tts_msg == -1 && submits == 1);
    } else if (!strcmp(argv[1], "playback_stall")) {
        start_tts();
        push_chunk("abc", 3); push_event(s_turn.gen, MUSE_QWEN_TTS_EVENT_TASK_FINISHED);
        qwen_update(); decode(); qwen_update();
        assert(s_turn.draining && s_turn.tts_progress_us && s_turn.tts_deadline_us == 0);
        clock_us += 9999999; qwen_update(); check_turn();
        assert(s_turn.draining && !s_turn.silent && cancels == 0);
        ++clock_us; qwen_update(); check_turn();
        assert(s_turn.silent && !s_turn.draining && cancels == 1 && failures == 0);
        assert(s_turn.phase == P_WAIT_REPLY && turn_speech_us() == 0);
        decode(); assert(s_turn.tts_silent_frames > 0 && s_turn.msgs[0].tts == TTS_QUEUED);
    } else if (!strcmp(argv[1], "queued_audio_stall")) {
        start_tts();
        char audio[1536]; memset(audio, 'a', sizeof(audio)); push_chunk(audio, sizeof(audio));
        qwen_update(); decode(); qwen_update();
        assert(s_turn.synthesizing && !s_turn.draining && s_turn.pcm_out > 0);
        clock_us += 10000000LL; qwen_update(); check_turn();
        assert(s_turn.silent && !s_turn.synthesizing && cancels == 1 && failures == 0);
        assert(s_turn.phase == P_WAIT_REPLY && turn_speech_us() == 0);
    } else if (!strcmp(argv[1], "network_wait_credit")) {
        memset(s_turn.texts, 'x', 24); s_turn.texts[24] = 0; s_turn.msgs[0].len = 24;
        for (int attempt = 0; attempt < 3; ++attempt) {
            start_tts(); clock_us += MUSE_QWEN_TTS_JOB_TIMEOUT_US;
            qwen_update(); assert(s_turn.silent && turn_speech_us() == 0);
            uint32_t before = s_turn.pcm_out;
            decode(); played = s_turn.pcm_out;
            clock_us += (s_turn.pcm_out - before) * 1000000LL / MIC_RATE;
            assert(turn_speech_us() == 0); check_turn();
        }
        assert(completions == 1 && failures == 0 && s_turn.phase == P_IDLE && submits == 3);
        reset(); clock_us += TURN_CAP_US + 1; check_turn();
        assert(s_turn.phase == P_IDLE && completions == 1 && submits == 0);
    } else if (!strcmp(argv[1], "wait_cap")) {
        s_turn.nmsgs = 0; s_turn.agent_busy = true;
        check_turn(); clock_us += TURN_CAP_US; check_turn();
        assert(s_turn.phase == P_WAIT_REPLY);
        ++clock_us; check_turn(); assert(failures == 1 && completions == 0);
        reset(); s_turn.msgs[0].tts = TTS_FINISHED; s_turn.msgs[0].done = false;
        check_turn(); clock_us += TURN_CAP_US + 1; check_turn();
        assert(completions == 1 && failures == 0);
    } else if (!strcmp(argv[1], "submit_failure")) {
        submit_ok = false; start_tts();
        assert(submits == 1 && failures == 0 && s_turn.phase == P_WAIT_REPLY);
        assert(s_turn.silent && s_turn.tts_msg == 0);
    } else if (!strcmp(argv[1], "stale")) {
        start_tts();
        push_event(s_turn.gen + 1, MUSE_QWEN_TTS_EVENT_TASK_FAILED, "SECRET_STALE_DETAIL");
        qwen_update();
        assert(s_turn.synthesizing && !s_turn.mp3_len && failures == 0);
        live.triggered = !live.triggered; qwen_update();
        assert(failures == 1 && s_turn.phase == P_IDLE);
    } else if (!strcmp(argv[1], "stream")) {
        start_tts(); assert(submits == 1 && s_turn.synthesizing);
        push_chunk("abc", 3); push_chunk("def", 3); chunk_ended = true;
        qwen_update(); qwen_update();
        assert(s_turn.mp3_len == 6 && !s_turn.synthesizing && !s_turn.silent);
        played = 80; qwen_update();
        assert(s_turn.phase == P_WAIT_REPLY && completions == 0 && failures == 0);
    } else if (!strcmp(argv[1], "task_failure")) {
        start_tts(); assert(submits == 1 && s_turn.synthesizing);
        push_event(s_turn.gen, MUSE_QWEN_TTS_EVENT_TASK_FAILED, "SECRET_API_ERROR_REPLY");
        qwen_update();
        assert(failures == 0 && s_turn.phase == P_WAIT_REPLY && s_turn.silent);
        assert(s_turn.msgs[0].cursor == s_turn.msgs[0].segment_start + s_turn.msgs[0].segment_bytes);
        assert(submits == 1 && completions == 0);
    } else if (!strcmp(argv[1], "empty_or_bad_mp3")) {
        start_tts(); assert(submits == 1 && s_turn.synthesizing);
        chunk_ended = true;
        push_event(s_turn.gen, MUSE_QWEN_TTS_EVENT_TASK_FINISHED);
        qwen_update(); decode();
        assert(failures == 0 && s_turn.phase == P_WAIT_REPLY && s_turn.silent);
        assert(s_turn.msgs[0].cursor == s_turn.msgs[0].segment_start + s_turn.msgs[0].segment_bytes);
        reset(); start_tts(); bad_mp3 = true;
        push_chunk("bad", 3); push_event(s_turn.gen, MUSE_QWEN_TTS_EVENT_TASK_FINISHED);
        qwen_update(); decode();
        assert(s_turn.silent && failures == 0 && s_turn.phase == P_WAIT_REPLY);
    } else if (!strcmp(argv[1], "dma")) {
        start_tts(); assert(submits == 1 && s_turn.synthesizing);
        push_chunk("abc", 3); chunk_ended = true;
        qwen_update();
        assert(s_turn.mp3_len == 3 && !s_turn.synthesizing);
        s_turn.draining = true; s_turn.pcm_out = 40;
        played = 39; qwen_update();
        assert(s_turn.draining && submits == 1 && s_turn.msgs[0].cursor == 3);
        played = 40; qwen_update();
        assert(!s_turn.draining && s_turn.tts_msg == -1 && s_turn.msgs[0].cursor == 3);
        start_tts(); assert(submits == 2 && s_turn.msgs[0].cursor == 6);
    } else if (!strcmp(argv[1], "stale_stream")) {
        start_tts(); push_event(s_turn.gen + 1, MUSE_QWEN_TTS_EVENT_TASK_FAILED);
        push_chunk("zzz", 3);
        qwen_update();
        assert(failures == 0 && s_turn.synthesizing && s_turn.mp3_len == 3 && !s_turn.silent);
    } else { assert(false); }
}
'''
        flow_path = out / "flow.cpp"
        flow_path.write_text(flow_harness)
        cls.flow = out / "flow"
        compile_cpp(cls.flow, flow_path, (*flags, "-I", str(out)))

        base_harness = msg_harness[:msg_harness.index("static turn_t s_turn;")] + r'''
#include <atomic>
#include <cstdio>
#undef ESP_LOGI
#define ESP_LOGI(tag, ...) do { (void)(tag); std::printf(__VA_ARGS__); std::putchar('\n'); } while (0)
#define ESP_LOGW ESP_LOGI
#define TAG "session"
static turn_t s_turn;
[[maybe_unused]] static std::atomic<uint32_t> s_gen{1};
static std::atomic<bool> s_incoming_used{true};
static void turn_detach() {}
static void pending_arm() {}
static int64_t clock_us = 1000000;
static int64_t now_us() { return clock_us; }
static void turn_fail(const char *) { s_turn.phase = P_IDLE; }
static void turn_done(bool) { s_turn.phase = P_IDLE; }
static void log_marks() {}
static void on_dictation_end(bool) {}
static void show_reply_start(msg_t &) {}
static int s_out;
static size_t xStreamBufferSpacesAvailable(int) { return OUT_BYTES; }
static size_t xStreamBufferSend(int, const void *, size_t bytes, int) { return bytes; }
''' + speech + decode[:decode.index("/* Decodes buffered MP3")] + check + r'''
int main() {
    s_turn.phase = P_WAIT_REPLY; s_turn.gen = 1; s_turn.tts_msg = -1;
    s_turn.nmsgs = 1; s_turn.msgs[0].len = 6; s_turn.msgs[0].tts = TTS_QUEUED;
    start_tts(); assert(s_turn.silent && s_turn.msgs[0].tts == TTS_ACTIVE);
    pace_silently(); assert(s_turn.msgs[0].tts == TTS_FINISHED && s_turn.tts_msg == -1);
    s_turn.nmsgs = 0; s_turn.agent_busy = true; s_turn.start_us = clock_us;
    clock_us += TURN_CAP_US + 1; check_turn(); assert(s_turn.phase == P_IDLE);
}
'''
        base_path = out / "base.cpp"
        base_path.write_text(base_harness)
        cls.base = []
        for config in (0, 1):
            binary = out / f"base_{config}"
            compile_cpp(binary, base_path, (f"-DCONFIG_MUSE_DEVICE_CONFIG={config}",
                        "-DCONFIG_MUSE_QWEN_TTS=0", "-DCONFIG_MUSE_BOARD_WAVESHARE_S3_175C=0"))
            cls.base.append(binary)

        voice = (MUSE / "muse_voice.c").read_text()
        start = voice.index("typedef enum { CONTINUE_NONE")
        end = voice.index("\n}\n", start) + len("\n}\n")
        helper = voice[start:end]
        voice_harness = r'''
#include <cassert>
#include <cstdint>
#define CONFIG_MUSE_DEVICE_CONFIG 1
#define CONFIG_MUSE_QWEN_TTS 1
#define CONTINUE_TAP_US 1000000LL
typedef enum { MUSE_PTT_DOWN, MUSE_PTT_UP } muse_ptt_t;
''' + helper + r'''
int main() {
    int64_t down = -1;
    assert(continue_update(&down, 0, MUSE_PTT_DOWN, true, true, false) == CONTINUE_WAIT);
    assert(continue_update(&down, 900000, MUSE_PTT_UP, true, true, false) == CONTINUE_ACCEPT);
    assert(down < 0);
    down = -1;
    assert(continue_update(&down, 0, MUSE_PTT_DOWN, true, true, false) == CONTINUE_WAIT);
    assert(continue_update(&down, 1000001, MUSE_PTT_DOWN, false, true, false) == CONTINUE_RECORD);
    assert(down == 0);
    down = -1;
    assert(continue_update(&down, 0, MUSE_PTT_DOWN, true, true, false) == CONTINUE_WAIT);
    assert(continue_update(&down, 1200000, MUSE_PTT_UP, true, true, false) == CONTINUE_RECORD);
}
'''
        voice_path = out / "continue.cpp"
        voice_path.write_text(voice_harness)
        cls.continue_binary = out / "continue"
        compile_cpp(cls.continue_binary, voice_path)

    def test_streamed_text_outlives_the_final_and_a_long_final_clips(self):
        result = subprocess.run([str(self.message)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_trigger_confirmation_window_and_long_press_transition(self):
        result = subprocess.run([str(self.continue_binary)], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def check_flow(self, mode):
        result = subprocess.run([str(self.flow), mode], capture_output=True, text=True)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertNotIn("SECRET_", result.stdout + result.stderr)
        return result.stdout

    def test_base_captions_compile_with_qwen_off_and_device_config_on_or_off(self):
        for binary in self.base:
            with self.subTest(config=binary.name):
                result = subprocess.run([str(binary)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_no_synthesis_before_confirmation_and_ten_second_timeout(self):
        self.check_flow("trigger")

    def test_continuous_speech_completes_fifty_segments_beyond_180_seconds(self):
        log = self.check_flow("continuous")
        self.assertEqual(log.count("Qwen TTS start "), 50)
        self.assertEqual(log.count("Qwen TTS terminal "), 50)
        self.assertEqual(log.count("Qwen TTS drain "), 50)
        self.assertEqual(log.count("reason=playback-complete"), 50)
        self.assertIn("segment=50 textbytes=3", log)
        self.assertIn("mp3bytes=64", log)
        self.assertIn("speechms=204800 waitms=0 segments=50", log)
        for field in ("gen=", "msg=", "turnms=", "segmentms=", "budgetms=", "playbackframes=", "reason="):
            self.assertIn(field, log)
        self.assertNotIn("fallback", log)

    def test_later_segment_gets_fresh_shared_network_deadline(self):
        self.check_flow("fresh_deadline")

    def test_stalled_segment_times_out_to_captions_without_losing_turn(self):
        log = self.check_flow("stalled")
        self.assertEqual(log.count("Qwen TTS fallback "), 1)
        self.assertIn("reason=segment-network-timeout", log)

    def test_network_success_disarms_watchdog_before_queue_and_dma_drain(self):
        log = self.check_flow("network_tail")
        self.assertIn("reason=network-done", log)
        self.assertNotIn("fallback", log)

    def test_dma_no_playback_progress_falls_back_after_ten_seconds(self):
        log = self.check_flow("playback_stall")
        self.assertIn("reason=playback-no-progress", log)

    def test_queued_audio_no_playback_progress_falls_back_before_network_deadline(self):
        log = self.check_flow("queued_audio_stall")
        self.assertIn("reason=playback-no-progress", log)

    def test_repeated_network_wait_and_caption_silence_do_not_extend_turn_cap(self):
        log = self.check_flow("network_wait_credit")
        self.assertIn("turn hit the time cap gen=1", log)
        self.assertIn("speechms=0 waitms=186562 segments=3", log)

    def test_non_speech_wait_still_hits_turn_cap(self):
        self.check_flow("wait_cap")

    def test_submit_failure_falls_back_to_silence(self):
        self.check_flow("submit_failure")

    def test_stream_chunks_and_terminal_order(self):
        self.check_flow("stream")

    def test_task_failure_falls_back_without_ending_turn(self):
        self.check_flow("task_failure")

    def test_empty_and_invalid_mp3_fall_back_without_losing_turn(self):
        self.check_flow("empty_or_bad_mp3")

    def test_stale_terminal_does_not_discard_live_stream(self):
        self.check_flow("stale_stream")

    def test_stale_generation_dropped_and_config_change_cancels(self):
        self.check_flow("stale")

    def test_dma_ack_precedes_next_segment(self):
        self.check_flow("dma")


if __name__ == "__main__":
    unittest.main()
