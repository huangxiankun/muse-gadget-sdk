/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

void muse_link_tts_begin(void);
void muse_link_tts_cancel(void);
bool muse_link_tts_append(const char *text);
void muse_link_tts_update(void);
/* C3 collects complete text before releasing Link for direct speech. */
void muse_link_tts_reply_complete(void);
bool muse_link_tts_preparing(void);
bool muse_link_tts_pending(void);
bool muse_link_tts_take_fallback(size_t *offset);
bool muse_link_tts_caption(char *out, size_t cap);
size_t muse_link_tts_read(int16_t *pcm, size_t frames, int wait_ms);
uint32_t muse_link_tts_generation(void);
void muse_link_tts_played(uint32_t generation, size_t frames);
int64_t muse_link_tts_speech_us(void);
bool muse_link_tts_awaiting_continue(void);
void muse_link_tts_continue(void);
