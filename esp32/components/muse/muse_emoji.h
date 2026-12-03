/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#pragma once

#include <stdbool.h>

#include "muse_state.h"

#if CONFIG_MUSE_EMOJI_AVATAR

/* Mount the read-only assets partition at /spiffs and register LVGL's POSIX
 * drive (A:). Idempotent; called once from muse_ui_start on the LVGL task. */
bool muse_emoji_mount(void);

/* Return an LVGL file source such as "A:idle.gif". The returned pointer is
 * static and remains valid until the next call. happy is the pet reaction. */
const char *muse_emoji_src_for(muse_mode_t mode, float happy);
const char *muse_emoji_src_select(muse_mode_t mode, float happy, uint8_t extras);

#endif
