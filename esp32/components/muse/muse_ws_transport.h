#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>

#include "esp_tls.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The caller owns `tls`, payload buffers, and all frame state. The helper is
 * deliberately not thread-safe: one task must serialize reads/writes for a TLS
 * connection. It never allocates payload storage and never closes `tls`.
 * For wait=false, the caller must put the underlying TLS socket in
 * O_NONBLOCK mode; wait=true still obeys the supplied absolute deadline.
 */

/* WebSocket opcodes used by the small client-side transport. */
#define MUSE_WS_CONTINUATION 0x0
#define MUSE_WS_TEXT         0x1
#define MUSE_WS_BINARY       0x2
#define MUSE_WS_CLOSE        0x8
#define MUSE_WS_PING         0x9
#define MUSE_WS_PONG         0xA

/* Negative values returned by muse_ws_recv_frame(). */
#define MUSE_WS_NO_DATA      (-2) /* wait=false and no decrypted byte is ready */
#define MUSE_WS_CONTROL      (-3) /* ping/pong was consumed; continue polling */

typedef struct {
    uint8_t opcode;
    bool fin;
} muse_ws_frame_t;

/* Slice API distinguishes an empty data frame (0) from transport EOF. */
#define MUSE_WS_EOF         (-4)
#define MUSE_WS_CLOSED      (-5)
#define MUSE_WS_CANCELLED   (-6)

typedef bool (*muse_ws_cancel_fn)(void *context);

/* One instance per connection, zero-initialized before the first read. Never
 * share it with recv_frame(). No payload allocation; control storage <=125 B.
 * The caller may set cancel/context before reading. Failed states are sticky. */
typedef struct {
    uint8_t header[10];
    uint8_t header_have;
    uint8_t header_need;
    uint8_t opcode;
    uint8_t message_opcode;
    bool fin;
    bool active;
    bool first_slice;
    bool fragmented;
    bool failed;
    uint64_t remaining;
    uint8_t control[125];
    size_t control_have;
    int64_t read_deadline_us;
    muse_ws_cancel_fn cancel;
    void *cancel_context;
} muse_ws_rx_t;

typedef struct {
    uint8_t opcode;          /* wire opcode, including continuation */
    uint8_t message_opcode;  /* text/binary, resolved across continuation frames */
    bool fin;               /* wire FIN, NOT end of this returned slice */
    bool frame_start;
    bool frame_complete;
    bool message_complete;  /* frame_complete && fin */
} muse_ws_slice_t;

/* Returns data bytes (including 0 for an empty frame), CONTROL, NO_DATA, EOF,
 * CLOSED, CANCELLED, or -1. Partial headers/control/data survive NO_DATA.
 * A frame can be arbitrarily larger than capacity; no unread data is discarded.
 * wait=false never waits for more incoming bytes. The first call's deadline
 * persists across partial reads of a frame, and can only be shortened. */
ssize_t muse_ws_recv_slice(esp_tls_t *tls, muse_ws_rx_t *rx, uint8_t *payload,
                          size_t capacity, bool wait, int64_t deadline_us,
                          muse_ws_slice_t *slice);

/* All I/O has an absolute esp_timer_get_time() deadline in microseconds. */
bool muse_ws_write_all(esp_tls_t *tls, const void *data, size_t bytes, int64_t deadline_us);
bool muse_ws_read_all(esp_tls_t *tls, void *data, size_t bytes, int64_t deadline_us);

/* Client frames are masked as required by RFC 6455. */
bool muse_ws_send_frame(esp_tls_t *tls, uint8_t opcode, const void *payload,
                        size_t bytes, int64_t deadline_us);
bool muse_ws_send_text(esp_tls_t *tls, const char *text, size_t bytes, int64_t deadline_us);
bool muse_ws_send_binary(esp_tls_t *tls, const void *payload, size_t bytes, int64_t deadline_us);
bool muse_ws_send_ping(esp_tls_t *tls, int64_t deadline_us);

/*
 * Reads one complete frame into payload. Server frames must be unmasked. Ping is
 * answered with pong and returns MUSE_WS_CONTROL. A close or malformed/oversized
 * MUSE_WS_CONTROL. A close or malformed/oversized frame returns -1, EOF 0,
 * and a nonblocking no-data probe returns MUSE_WS_NO_DATA.
 */
ssize_t muse_ws_recv_frame(esp_tls_t *tls, uint8_t *payload, size_t capacity, bool wait,
                           int64_t deadline_us, muse_ws_frame_t *frame);

#ifdef __cplusplus
}
#endif
