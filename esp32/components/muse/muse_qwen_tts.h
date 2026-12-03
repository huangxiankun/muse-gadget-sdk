#pragma once

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

/* The legacy result path is deliberately capped; it never grows without bound. */
#define MUSE_QWEN_TTS_JOB_TIMEOUT_US (60LL * 1000000LL)
#if CONFIG_MUSE_BOARD_AI_PASSPORT
/* PCM count cap only; never allocated as a whole (mono S16LE 16 kHz). */
#define MUSE_QWEN_TTS_MAX_AUDIO_BYTES (2u * 1024u * 1024u)
#define MUSE_QWEN_TTS_AUDIO_CHUNK_BYTES 2048u
#define MUSE_QWEN_TTS_AUDIO_CHUNKS 2u
#else
#define MUSE_QWEN_TTS_MAX_AUDIO_BYTES (512u * 1024u)
#define MUSE_QWEN_TTS_AUDIO_CHUNK_BYTES 4096u
#define MUSE_QWEN_TTS_AUDIO_CHUNKS 16u
#endif

typedef struct {
    uint32_t generation;
    uint8_t *mp3;
    size_t bytes;
    esp_err_t error;
    char detail[96];
} muse_tts_result_t;

/* Events are produced by the worker and consumed without blocking the network task. */
typedef enum {
    MUSE_QWEN_TTS_EVENT_TASK_STARTED = 1,
    MUSE_QWEN_TTS_EVENT_TASK_FINISHED,
    MUSE_QWEN_TTS_EVENT_TASK_FAILED,
    MUSE_QWEN_TTS_EVENT_CANCELLED,
} muse_qwen_tts_event_type_t;

typedef struct {
    uint32_t generation;
    muse_qwen_tts_event_type_t type;
    esp_err_t error;
    char detail[96];
} muse_qwen_tts_event_t;

/*
 * Legacy API. submit copies text and the current settings. The worker collects
 * at most MUSE_QWEN_TTS_MAX_AUDIO_BYTES and poll transfers ownership of result->mp3
 * to the caller (free it on every returned result, including failures). Network
 * work never runs on the caller's task. One legacy job is allowed at a time.
 */
bool muse_qwen_tts_submit(uint32_t generation, const char *text, size_t bytes);
bool muse_qwen_tts_poll(muse_tts_result_t *result);

/*
 * Realtime API. This has the same copied-input and single-worker rules as submit,
 * but audio is delivered as bounded chunks through poll_audio. `audio` is caller
 * storage; no pointer returned by this API needs to be freed. poll_audio returns
 * false when no chunk is ready or when generation does not match. On a successful
 * call, *bytes may be zero; *ended is true only after task-finished/task-failed/
 * cancelled has been observed and all queued audio has been drained. A caller
 * must keep polling until ended, and must call it from one consumer task only.
 * TASK_STARTED may be observed before audio; successful terminal events are
 * withheld until the final audio chunk is copied out. Failed/cancelled streams
 * discard queued audio and report their terminal event without audio.
 */
bool muse_qwen_tts_submit_stream(uint32_t generation, const char *text, size_t bytes);
bool muse_qwen_tts_poll_audio(uint32_t generation, uint8_t *audio, size_t capacity,
                              size_t *bytes, bool *ended);

/* C3-only worker sink: mono S16LE PCM at 16000 Hz (not the S3 MP3 stream).
 * Audio slices are borrowed until the callback returns.
 * A successful stream receives one (NULL,0,true) flush BEFORE terminal delivery.
 * Failed/cancelled streams do not flush. Callback must obey deadline_us and poll
 * is_cancelled(), returning false on failure/backpressure timeout. Context must
 * remain alive until busy() is false, even after cancel() or a terminal event.
 * Other boards return false; their existing PSRAM queues/API are unchanged. */
typedef bool (*muse_qwen_tts_audio_sink_fn)(const uint8_t *mp3, size_t bytes, bool ended,
                                         int64_t deadline_us, void *context);
bool muse_qwen_tts_submit_sink(uint32_t generation, const char *text, size_t bytes,
                               muse_qwen_tts_audio_sink_fn sink, void *context);

/* Producer finished, independent of queued audio/terminal event delivery. This
 * remains false for a queued job and for a cancellation still unwinding TLS. */
bool muse_qwen_tts_network_done(uint32_t generation);
/* Callback/context teardown fence; includes queued jobs and worker cleanup. */
bool muse_qwen_tts_busy(void);
bool muse_qwen_tts_is_cancelled(uint32_t generation);

/* Poll lifecycle events without waiting. The returned event contains no owned pointers. */
bool muse_qwen_tts_poll_event(muse_qwen_tts_event_t *event);

/*
 * Cancel a pending or active generation. A zero generation cancels the current
 * job. Cancellation marks the job first, then interrupts its socket and causes
 * the worker to close TLS, drain/free audio chunks and publish CANCELLED. The
 * caller must not call poll_audio concurrently with another audio consumer.
 */
bool muse_qwen_tts_cancel(uint32_t generation);

#ifdef __cplusplus
}
#endif
