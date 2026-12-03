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

#include "sdkconfig.h"
#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_MUSE_DEVICE_CONFIG
/* Exact UI keys only. Never pass user names, credentials or Muse replies. */
const char *muse_locale_text(const char *english);
/* Call on the LVGL task; returned fonts live for the lifetime of the UI. */
const lv_font_t *muse_locale_font(const lv_font_t *base);
#else
static inline const char *muse_locale_text(const char *english) { return english; }
static inline const lv_font_t *muse_locale_font(const lv_font_t *base) { return base; }
#endif

#ifdef __cplusplus
}
#endif
