/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include "esp_err.h"
#include "muse_diy_validate.h"
#include "muse_state.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MUSE_DIY_SOURCE_MAX 40

/* Config actions[0..7]: boot, idle, listening, thinking, speaking, error, off,
 * happy. The separate image_sources field selects native, 小聆, or DIY.
 * Config extras is a 16-bit slot mask. Extras are chosen once per mode entry. */
typedef struct {
    bool present;
    unsigned slot;
    size_t bytes;
    uint64_t version;
    muse_diy_image_t image;
    char sha256[65];
    char source[MUSE_DIY_SOURCE_MAX];
} muse_diy_meta_t;

/* Init once before starting the portal/UI; mounts the dedicated diy SPIFFS at
 * /diy. Only a completely erased (all-FF) diy partition is formatted on failure;
 * existing data and assets are never formatted. LVGL's D: must map to /diy.
 * Startup validates committed files and removes interrupted/obsolete uploads. */
esp_err_t muse_diy_init(void);
typedef bool (*muse_diy_finish_cancel_fn)(void *context);
typedef bool (*muse_diy_finish_commit_fn)(void *context);

/* These mutating calls belong to ONE serial portal worker, including abort.
 * Upload ownership is nonzero for portal sessions and prevents a stale finish
 * from consuming a newer upload. The finish callbacks run without the portal
 * lock; cancellation is checked before commit and commit arbitrates against a
 * concurrent close/disconnect. */
esp_err_t muse_diy_begin_owned(unsigned slot, size_t bytes, const char *sha256_hex,
                              uint64_t owner);
esp_err_t muse_diy_finish_owned(uint64_t owner, muse_diy_finish_cancel_fn cancelled,
                                muse_diy_finish_commit_fn commit, void *context);
/* These mutating calls belong to ONE serial portal worker, including abort.
 * Uploads require diy_enabled throughout; chunks must be strictly sequential.
 * A failed finish discards the upload, leaving the previous slot untouched. */
esp_err_t muse_diy_begin(unsigned slot, size_t bytes, const char *sha256_hex);
esp_err_t muse_diy_chunk(size_t offset, const void *data, size_t bytes);
esp_err_t muse_diy_finish(void);
void muse_diy_abort(void);
esp_err_t muse_diy_delete(unsigned slot);
bool muse_diy_present(unsigned slot);
/* Copies metadata, including a false present flag for empty slots. Safe from
 * any task. Enumerate [0, MUSE_DIY_SLOTS); no filesystem access from readers. */
esp_err_t muse_diy_meta(unsigned slot, muse_diy_meta_t *out);

/* ONE LVGL consumer, with the existing board display lock held:
 * source reserves the returned immutable filename until the next source call.
 * After closing the OLD decoder and setting the new source, acknowledge it with
 * displayed(source). displayed(NULL) releases the displayed file. A displayed
 * version survives slot replacement/deletion until this acknowledgement.
 * Do not use returned metadata paths to open an unpinned decoder. */
const char *muse_diy_source(muse_mode_t mode, bool happy);
void muse_diy_displayed(const char *source);

#ifdef __cplusplus
}
#endif
