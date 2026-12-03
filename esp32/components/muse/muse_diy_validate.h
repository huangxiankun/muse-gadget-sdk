/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MUSE_DIY_SLOTS 16u
#define MUSE_DIY_MAX_BYTES (512u * 1024u)
#define MUSE_DIY_MAX_DIMENSION 320u
#define MUSE_DIY_MAX_FRAMES 128u

typedef enum {
    MUSE_DIY_NONE = 0,
    MUSE_DIY_PNG,
    MUSE_DIY_GIF,
} muse_diy_format_t;

typedef struct {
    muse_diy_format_t format;
    uint16_t width, height, frames;
} muse_diy_image_t;

/* Validation distinguishes malformed input from a bounded-workspace failure.
 * The legacy bool API below remains source-compatible with host callers. */
typedef enum {
    MUSE_DIY_VALIDATE_INVALID = 0,
    MUSE_DIY_VALIDATE_OK = 1,
    MUSE_DIY_VALIDATE_NO_MEM = 2,
} muse_diy_validate_result_t;

/* Must consume exactly one complete zlib stream and produce exactly out_bytes.
 * The caller supplies the platform's inflater; the parser has no ESP/LVGL state. */
typedef bool (*muse_diy_inflate_fn)(const uint8_t *data, size_t bytes,
                                  uint8_t *out, size_t out_bytes);
typedef void *(*muse_diy_validate_alloc_fn)(size_t bytes, void *context);
typedef void (*muse_diy_validate_free_fn)(void *ptr, void *context);
typedef bool (*muse_diy_validate_yield_fn)(void *context); /* true cancels validation */

muse_diy_validate_result_t muse_diy_validate_ex(const void *data, size_t bytes,
                                                muse_diy_image_t *out,
                                                muse_diy_inflate_fn inflate,
                                                muse_diy_validate_alloc_fn alloc,
                                                muse_diy_validate_free_fn dealloc,
                                                muse_diy_validate_yield_fn yield,
                                                void *context);
bool muse_diy_validate(const void *data, size_t bytes, muse_diy_image_t *out,
                      muse_diy_inflate_fn inflate);
