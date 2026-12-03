#include "muse_ws_transport.h"

#include <string.h>

#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static bool deadline_ok(int64_t deadline_us)
{
    return deadline_us <= 0 || esp_timer_get_time() < deadline_us;
}

bool muse_ws_write_all(esp_tls_t *tls, const void *data, size_t bytes, int64_t deadline_us)
{
    if (!tls || (!data && bytes)) {
        return false;
    }
    const uint8_t *p = (const uint8_t *)data;
    while (bytes) {
        if (!deadline_ok(deadline_us)) {
            return false;
        }
        ssize_t n = esp_tls_conn_write(tls, p, bytes);
        if (n > 0) {
            p += (size_t)n;
            bytes -= (size_t)n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            return false;
        }
    }
    return true;
}

bool muse_ws_read_all(esp_tls_t *tls, void *data, size_t bytes, int64_t deadline_us)
{
    if (!tls || (!data && bytes)) {
        return false;
    }
    uint8_t *p = (uint8_t *)data;
    while (bytes) {
        if (!deadline_ok(deadline_us)) {
            return false;
        }
        ssize_t n = esp_tls_conn_read(tls, p, bytes);
        if (n > 0) {
            p += (size_t)n;
            bytes -= (size_t)n;
        } else if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            vTaskDelay(1);
        } else {
            return false;
        }
    }
    return true;
}

bool muse_ws_send_frame(esp_tls_t *tls, uint8_t opcode, const void *payload,
                        size_t bytes, int64_t deadline_us)
{
    if (bytes && !payload) {
        return false;
    }
    /* Control frames cannot be fragmented or exceed 125 bytes. */
    if ((opcode & 0x08) && bytes > 125) {
        return false;
    }
    uint8_t header[14];
    size_t header_bytes = 2;
    header[0] = (uint8_t)(0x80 | (opcode & 0x0f));
    if (bytes < 126) {
        header[1] = (uint8_t)(0x80 | bytes);
    } else if (bytes <= UINT16_MAX) {
        header[1] = 0x80 | 126;
        header[2] = (uint8_t)(bytes >> 8);
        header[3] = (uint8_t)bytes;
        header_bytes = 4;
    } else {
        header[1] = 0x80 | 127;
        for (unsigned i = 0; i < 8; ++i) {
            header[2 + i] = (uint8_t)((uint64_t)bytes >> (56 - 8 * i));
        }
        header_bytes = 10;
    }
    uint32_t key = esp_random();
    memcpy(header + header_bytes, &key, sizeof(key));
    header_bytes += sizeof(key);
    if (!muse_ws_write_all(tls, header, header_bytes, deadline_us)) {
        return false;
    }

    const uint8_t *p = (const uint8_t *)payload;
    const uint8_t *mask = (const uint8_t *)&key;
    uint8_t scratch[512];
    for (size_t offset = 0; offset < bytes;) {
        size_t n = bytes - offset < sizeof(scratch) ? bytes - offset : sizeof(scratch);
        for (size_t i = 0; i < n; ++i) {
            scratch[i] = p[offset + i] ^ mask[(offset + i) & 3];
        }
        if (!muse_ws_write_all(tls, scratch, n, deadline_us)) {
            return false;
        }
        offset += n;
    }
    return true;
}

bool muse_ws_send_text(esp_tls_t *tls, const char *text, size_t bytes, int64_t deadline_us)
{
    return muse_ws_send_frame(tls, MUSE_WS_TEXT, text, bytes, deadline_us);
}

bool muse_ws_send_binary(esp_tls_t *tls, const void *payload, size_t bytes, int64_t deadline_us)
{
    return muse_ws_send_frame(tls, MUSE_WS_BINARY, payload, bytes, deadline_us);
}

bool muse_ws_send_ping(esp_tls_t *tls, int64_t deadline_us)
{
    return muse_ws_send_frame(tls, MUSE_WS_PING, NULL, 0, deadline_us);
}

static bool rx_cancelled(const muse_ws_rx_t *rx)
{
    return rx->cancel && rx->cancel(rx->cancel_context);
}

static ssize_t slice_read(esp_tls_t *tls, muse_ws_rx_t *rx, void *data, size_t bytes,
                          bool wait)
{
    for (;;) {
        if (rx_cancelled(rx)) return MUSE_WS_CANCELLED;
        if (!deadline_ok(rx->read_deadline_us)) return -1;
        ssize_t n = esp_tls_conn_read(tls, data, bytes);
        if (n > 0) return n;
        if (n == 0) return MUSE_WS_EOF;
        if (n != ESP_TLS_ERR_SSL_WANT_READ && n != ESP_TLS_ERR_SSL_WANT_WRITE) return -1;
        if (!wait) return MUSE_WS_NO_DATA;
        vTaskDelay(1);
    }
}

static bool parse_slice_header(muse_ws_rx_t *rx)
{
    uint8_t first = rx->header[0], second = rx->header[1];
    rx->opcode = first & 0x0f;
    rx->fin = (first & 0x80) != 0;
    if ((first & 0x70) || (second & 0x80)) return false;
    bool control = (rx->opcode & 8) != 0;
    if (rx->opcode != MUSE_WS_CONTINUATION && rx->opcode != MUSE_WS_TEXT &&
        rx->opcode != MUSE_WS_BINARY && rx->opcode != MUSE_WS_PING &&
        rx->opcode != MUSE_WS_PONG && rx->opcode != MUSE_WS_CLOSE) return false;
    uint8_t encoded = second & 0x7f;
    uint64_t length = encoded;
    if (encoded == 126) {
        length = ((uint64_t)rx->header[2] << 8) | rx->header[3];
        if (length < 126) return false;
    } else if (encoded == 127) {
        if (rx->header[2] & 0x80) return false;
        length = 0;
        for (unsigned i = 2; i < 10; ++i) length = (length << 8) | rx->header[i];
        if (length <= UINT16_MAX) return false;
    }
    if (control) {
        if (!rx->fin || length > 125 || (rx->opcode == MUSE_WS_CLOSE && length == 1)) return false;
    } else if (rx->opcode == MUSE_WS_CONTINUATION) {
        if (!rx->fragmented) return false;
    } else {
        if (rx->fragmented) return false;
        rx->message_opcode = rx->opcode;
    }
    rx->remaining = length;
    rx->active = true;
    rx->first_slice = true;
    rx->control_have = 0;
    return true;
}

static void slice_frame_done(muse_ws_rx_t *rx)
{
    if (!(rx->opcode & 8)) rx->fragmented = !rx->fin;
    rx->active = false;
    rx->header_have = rx->header_need = 0;
    rx->read_deadline_us = 0;
}

ssize_t muse_ws_recv_slice(esp_tls_t *tls, muse_ws_rx_t *rx, uint8_t *payload,
                          size_t capacity, bool wait, int64_t deadline_us,
                          muse_ws_slice_t *slice)
{
    if (!tls || !rx || !payload || !capacity || !slice || rx->failed) return -1;
    memset(slice, 0, sizeof(*slice));
    if (!rx->read_deadline_us || (deadline_us > 0 && deadline_us < rx->read_deadline_us)) {
        rx->read_deadline_us = deadline_us;
    }
    if (!rx->active) {
        if (!rx->header_need) rx->header_need = 2;
        while (rx->header_have < rx->header_need) {
            ssize_t n = slice_read(tls, rx, rx->header + rx->header_have,
                                   rx->header_need - rx->header_have, wait);
            if (n <= 0) {
                if (n != MUSE_WS_NO_DATA) rx->failed = true;
                /* EOF halfway through a header is malformed, not clean EOF. */
                return n == MUSE_WS_EOF && rx->header_have ? -1 : n;
            }
            rx->header_have += (uint8_t)n;
            if (rx->header_have == 2 && rx->header_need == 2) {
                uint8_t length = rx->header[1] & 0x7f;
                rx->header_need = length == 126 ? 4 : length == 127 ? 10 : 2;
            }
        }
        if (!parse_slice_header(rx)) {
            rx->failed = true;
            return -1;
        }
    }
    if (rx->opcode & 8) {
        while (rx->remaining) {
            ssize_t n = slice_read(tls, rx, rx->control + rx->control_have,
                                   (size_t)rx->remaining, wait);
            if (n <= 0) {
                if (n != MUSE_WS_NO_DATA) rx->failed = true;
                return n == MUSE_WS_EOF ? -1 : n;
            }
            rx->remaining -= (size_t)n;
            rx->control_have += (size_t)n;
        }
        if (rx_cancelled(rx)) { rx->failed = true; return MUSE_WS_CANCELLED; }
        if (rx->opcode == MUSE_WS_PING &&
            !muse_ws_send_frame(tls, MUSE_WS_PONG, rx->control, rx->control_have,
                               rx->read_deadline_us)) {
            rx->failed = true;
            return -1;
        }
        if (rx->opcode == MUSE_WS_CLOSE) {
            /* Echo a complete close frame, never confuse it with empty data. */
            (void)muse_ws_send_frame(tls, MUSE_WS_CLOSE, rx->control, rx->control_have,
                                    rx->read_deadline_us);
            rx->failed = true;
            return MUSE_WS_CLOSED;
        }
        slice_frame_done(rx);
        return MUSE_WS_CONTROL;
    }
    size_t bytes = rx->remaining < capacity ? (size_t)rx->remaining : capacity;
    ssize_t n = bytes ? slice_read(tls, rx, payload, bytes, wait) : 0;
    if (n < 0) {
        if (n != MUSE_WS_NO_DATA) rx->failed = true;
        return n == MUSE_WS_EOF ? -1 : n;
    }
    rx->remaining -= (size_t)n;
    slice->opcode = rx->opcode;
    slice->message_opcode = rx->message_opcode;
    slice->fin = rx->fin;
    slice->frame_start = rx->first_slice;
    slice->frame_complete = rx->remaining == 0;
    slice->message_complete = slice->frame_complete && rx->fin;
    rx->first_slice = false;
    if (slice->frame_complete) slice_frame_done(rx);
    return n;
}

static int read_first_byte(esp_tls_t *tls, uint8_t *out, bool wait, int64_t deadline_us)
{
    for (;;) {
        if (deadline_us > 0 && esp_timer_get_time() >= deadline_us) {
            return -1;
        }
        ssize_t n = esp_tls_conn_read(tls, out, 1);
        if (n == 1) {
            return 1;
        }
        if (n == 0) {
            return 0;
        }
        if (n == ESP_TLS_ERR_SSL_WANT_READ || n == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (!wait) {
                return MUSE_WS_NO_DATA;
            }
            vTaskDelay(1);
            continue;
        }
        return -1;
    }
}

ssize_t muse_ws_recv_frame(esp_tls_t *tls, uint8_t *payload, size_t capacity, bool wait,
                           int64_t deadline_us, muse_ws_frame_t *frame)
{
    if (!tls || (!payload && capacity) || !frame) {
        return -1;
    }
    uint8_t first;
    int first_result = read_first_byte(tls, &first, wait, deadline_us);
    if (first_result <= 0) {
        return first_result;
    }
    uint8_t second;
    if (!muse_ws_read_all(tls, &second, 1, deadline_us)) {
        return -1;
    }
    uint8_t opcode = first & 0x0f;
    if (first & 0x70) {
        return -1; /* RSV1/2/3 require a negotiated extension. */
    }
    bool masked = (second & 0x80) != 0;
    if (masked) {
        return -1; /* server-to-client frames must not be masked */
    }
    uint64_t length = second & 0x7f;
    if ((opcode & 0x08) && (!(first & 0x80) || length > 125)) {
        return -1;
    }
    uint8_t ext[8];
    if (length == 126) {
        if (!muse_ws_read_all(tls, ext, 2, deadline_us)) {
            return -1;
        }
        length = ((uint64_t)ext[0] << 8) | ext[1];
    } else if (length == 127) {
        if (!muse_ws_read_all(tls, ext, sizeof(ext), deadline_us)) {
            return -1;
        }
        /* RFC 6455 reserves the high bit of a 64-bit payload length. */
        if (ext[0] & 0x80) {
            return -1;
        }
        length = 0;
        for (unsigned i = 0; i < sizeof(ext); ++i) {
            length = (length << 8) | ext[i];
        }
    }
    if (length > capacity) {
        return -1;
    }
    if (length && !muse_ws_read_all(tls, payload, (size_t)length, deadline_us)) {
        return -1;
    }
    frame->opcode = opcode;
    frame->fin = (first & 0x80) != 0;

    if (opcode == MUSE_WS_CLOSE) {
        return -1;
    }
    if (opcode == MUSE_WS_PING) {
        /* Server-to-client control frames are not masked. */
        bool ok = muse_ws_send_frame(tls, MUSE_WS_PONG, payload, (size_t)length, deadline_us);
        return ok ? MUSE_WS_CONTROL : -1;
    }
    if (opcode == MUSE_WS_PONG) {
        return MUSE_WS_CONTROL;
    }
    if (opcode != MUSE_WS_CONTINUATION && opcode != MUSE_WS_TEXT && opcode != MUSE_WS_BINARY) {
        return -1;
    }
    return (ssize_t)length;
}
