#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* AI Passport allocates no worker until open. Busy/low-memory admission is a
 * recoverable error; callers should leave the normal UI/voice pipeline running. */
esp_err_t muse_portal_init(void);
esp_err_t muse_portal_open(void);
/* C3 keeper step: pause Link before allocating the HTTPS supervisor stack.
 * Call from the existing background task, never from the UI/HTTP callbacks. */
void muse_portal_prepare_worker(void);
/* Revokes auth synchronously. On AI Passport the on-demand worker then reclaims
 * its queue/stack and resource lease; an immediate reopen may report busy. */
void muse_portal_close(void);
/* True includes bounded startup. C3 returns an empty PIN and zero remaining
 * until HTTPS is ready, then exposes a full 60-second login window. */
bool muse_portal_status(char *pin, size_t cap, unsigned *remaining);
/* True only after the local HTTPS server has registered all portal routes. */
bool muse_portal_ready(void);
esp_err_t muse_portal_https_error(void);
/* BLE callbacks enqueue only; flash and JSON processing run on a worker. */
bool muse_portal_ble_write(uint16_t connection, const void *data, size_t bytes);
size_t muse_portal_ble_read(uint16_t connection, void *out, size_t cap);
void muse_portal_ble_disconnected(uint16_t connection);

#ifdef __cplusplus
}
#endif
