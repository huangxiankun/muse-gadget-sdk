# Copyright (c) Meta Platforms, Inc. and affiliates.
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

"""Compile locale/state/settings with a host LVGL object and event model.

Deferred deletion marks the whole old tree dead, so language rebuilds and text
entry tests detect use of stale children as well as checking persisted values.
No ESP-IDF installation, generated config, hardware or managed LVGL is needed.
"""

from __future__ import annotations

import ast
import os
import re
import shlex
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

LVGL = r'''
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "host_compat.h"
#define CHECK(c) do { if (!(c)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #c); exit(3); } } while (0)
typedef struct lv_font_t {
    void *get_glyph_dsc;
    int line_height;
    const struct lv_font_t *fallback;
} lv_font_t;
typedef struct { int box_h, box_w, ofs_x, ofs_y, adv_w; } lv_font_glyph_dsc_t;
typedef int lv_color_t;
typedef int lv_style_selector_t;
typedef struct { int dummy; } lv_image_dsc_t;
/* The host has no glyphs: every letter is present and zero-sized. */
static bool lv_font_get_glyph_dsc(const lv_font_t *font, lv_font_glyph_dsc_t *dsc, uint32_t letter, uint32_t letter_next)
{
    (void)font; (void)letter; (void)letter_next;
    dsc->box_h = dsc->box_w = dsc->ofs_x = dsc->ofs_y = dsc->adv_w = 0;
    return true;
}
typedef struct { int x, y; } lv_point_t;
/* The host cannot measure glyphs; every string is zero wide. */
static void lv_text_get_size(lv_point_t *p, const char *text, const lv_font_t *font,
                             int letter_space, int line_space, int max_width, int flags)
{
    (void)text; (void)font; (void)letter_space; (void)line_space; (void)max_width; (void)flags;
    p->x = 0; p->y = 0;
}
#define LV_FONT_DECLARE(name) extern const lv_font_t name;
LV_FONT_DECLARE(lv_font_montserrat_16)
LV_FONT_DECLARE(lv_font_montserrat_20)
LV_FONT_DECLARE(lv_font_unscii_16)
typedef int lv_align_t;
typedef void lv_display_t;
typedef void lv_indev_t;
typedef struct lv_obj_t lv_obj_t;
typedef struct { lv_obj_t *target; int code; void *user; } lv_event_t;
typedef void (*lv_event_cb_t)(lv_event_t *);
struct lv_obj_t {
    lv_obj_t *parent, *children[96];
    unsigned child_count, flags, states;
    bool alive, pending, password;
    int value, kind, max_length;
    void *user_data;
    const lv_font_t *font;
    char text[2048];
    struct { lv_event_cb_t cb; int code; void *user; } events[4];
    int event_count;
};
extern int lv_slider_class;
static lv_obj_t *objects[12000];
static size_t object_count;
static void valid(const lv_obj_t *o) { CHECK(o && o->alive); }
static lv_obj_t *lv_obj_create(lv_obj_t *parent)
{
    CHECK(object_count < sizeof(objects) / sizeof(objects[0]));
    lv_obj_t *o = calloc(1, sizeof(*o));
    CHECK(o);
    o->alive = true;
    o->parent = parent;
    objects[object_count++] = o;
    if (parent) { valid(parent); CHECK(parent->child_count < 96); parent->children[parent->child_count++] = o; }
    return o;
}
static void dead_tree(lv_obj_t *o)
{
    o->alive = false;
    for (unsigned i = 0; i < o->child_count; i++) dead_tree(o->children[i]);
}
static void flush_deletes(void)
{
    for (size_t i = 0; i < object_count; i++) if (objects[i]->pending) dead_tree(objects[i]);
}
static void lv_obj_delete_async(lv_obj_t *o) { valid(o); o->pending = true; }
static void lv_obj_clean(lv_obj_t *o)
{
    valid(o);
    for (unsigned i = 0; i < o->child_count; i++) dead_tree(o->children[i]);
    o->child_count = 0;
}
static void fake_style(lv_obj_t *o, ...) { valid(o); }
/* muse_theme_lvgl.h aliases these to LVGL's setters when the theme is off. */
#define lv_obj_set_style_bg_color(...) fake_style(__VA_ARGS__)
#define lv_obj_set_style_text_color(...) fake_style(__VA_ARGS__)
#define lv_obj_set_style_arc_color(...) fake_style(__VA_ARGS__)
#define lv_obj_set_style_border_color(...) fake_style(__VA_ARGS__)
#define lv_obj_set_style_outline_color(...) fake_style(__VA_ARGS__)
#define lv_obj_set_style_line_color(...) fake_style(__VA_ARGS__)
#define lv_obj_set_style_image_recolor(...) fake_style(__VA_ARGS__)
static void lv_obj_set_user_data(lv_obj_t *o, void *data) { valid(o); o->user_data = data; }
static void *lv_obj_get_user_data(lv_obj_t *o) { valid(o); return o->user_data; }
static void lv_obj_set_style_text_font(lv_obj_t *o, const lv_font_t *f, int part)
{ (void)part; valid(o); o->font = f; }
static const lv_font_t *lv_obj_get_style_text_font(lv_obj_t *o, int part)
{ (void)part; valid(o); return o->font; }
static void lv_label_set_text(lv_obj_t *o, const char *text)
{ valid(o); strlcpy(o->text, text, sizeof(o->text)); }
static const char *lv_label_get_text(lv_obj_t *o) { valid(o); return o->text; }
static void lv_obj_add_flag(lv_obj_t *o, unsigned f) { valid(o); o->flags |= f; }
static void lv_obj_remove_flag(lv_obj_t *o, unsigned f) { valid(o); o->flags &= ~f; }
static void lv_obj_set_flag(lv_obj_t *o, unsigned f, bool v)
{ if (v) lv_obj_add_flag(o, f); else lv_obj_remove_flag(o, f); }
static void lv_obj_add_state(lv_obj_t *o, unsigned f) { valid(o); o->states |= f; }
static void lv_obj_set_state(lv_obj_t *o, unsigned f, bool v)
{ valid(o); if (v) o->states |= f; else o->states &= ~f; }
static bool lv_obj_has_state(lv_obj_t *o, unsigned f) { valid(o); return (o->states & f) != 0; }
static bool lv_obj_has_flag(lv_obj_t *o, unsigned f) { valid(o); return (o->flags & f) != 0; }
static int lv_obj_get_scroll_y(lv_obj_t *o) { valid(o); return 0; }
static int lv_obj_get_scroll_bottom(lv_obj_t *o) { valid(o); return 0; }
static int lv_obj_get_content_height(lv_obj_t *o) { valid(o); return 0; }
static int lv_obj_get_style_text_line_space(lv_obj_t *o, int part) { (void)part; valid(o); return 0; }
static int lv_obj_get_index(lv_obj_t *o)
{
    valid(o);
    if (!o->parent) return 0;
    for (unsigned i = 0; i < o->parent->child_count; i++) if (o->parent->children[i] == o) return (int)i;
    return 0;
}
static void lv_obj_move_to_index(lv_obj_t *o, int index) { (void)index; valid(o); }
static lv_obj_t *lv_obj_get_parent(lv_obj_t *o) { valid(o); return o->parent; }
static lv_obj_t *lv_obj_get_child(lv_obj_t *o, int i)
{ valid(o); CHECK(i >= 0 && (unsigned)i < o->child_count); return o->children[i]; }
static void lv_obj_add_event_cb(lv_obj_t *o, lv_event_cb_t cb, int code, void *user)
{
    valid(o); CHECK(o->event_count < 4);
    o->events[o->event_count].cb = cb;
    o->events[o->event_count].code = code;
    o->events[o->event_count++].user = user;
}
static void *lv_event_get_user_data(lv_event_t *e) { return e->user; }
static lv_obj_t *lv_event_get_target(lv_event_t *e) { return e->target; }
static int lv_event_get_code(lv_event_t *e) { return e->code; }
static int lv_slider_get_value(lv_obj_t *o) { valid(o); return o->value; }
static void lv_slider_set_value(lv_obj_t *o, int v, int anim) { (void)anim; valid(o); o->value = v; }
static lv_obj_t *lv_slider_create(lv_obj_t *p) { lv_obj_t *o = lv_obj_create(p); o->kind = 1; return o; }
static bool lv_obj_check_type(lv_obj_t *o, const void *type) { (void)type; valid(o); return o->kind == 1; }
static void lv_textarea_set_password_mode(lv_obj_t *o, bool v) { valid(o); o->password = v; }
static bool lv_textarea_get_password_mode(lv_obj_t *o) { valid(o); return o->password; }
static void lv_textarea_set_max_length(lv_obj_t *o, int n) { valid(o); o->max_length = n; }
static int lv_font_get_line_height(const lv_font_t *f) { return f->line_height; }
#define lv_pct(x) (x)
#define lv_color_hex(x) (x)
#define LV_MIN(a,b) ((a) < (b) ? (a) : (b))
#define lv_textarea_set_text lv_label_set_text
#define lv_textarea_get_text lv_label_get_text
#define lv_indev_get_active_obj() NULL
#define lv_indev_active() NULL
#define lv_indev_get_gesture_dir(x) 0
#define lv_indev_wait_release(x) ((void)(x))
'''

PLATFORM = r'''
#include <errno.h>
#include <math.h>
#include "sdkconfig.h"
#include "lvgl.h"
#include "esp_app_desc.h"
#include "esp_mac.h"
#include "muse_audio.h"
#include "muse_battery.h"
#include "muse_ble.h"
#include "muse_board.h"
#include "muse_chat.h"
#include "muse_keypad.h"
#include "muse_link.h"
#include "muse_locale.h"
#include "muse_settings.h"
#include "muse_settings_ui.h"
#include "muse_state.h"
#include "muse_text.h"
#include "muse_ui.h"
#include "muse_wifi.h"
#include "esp_timer.h"
const lv_font_t lv_font_montserrat_16 = { (void *)1, 16, NULL };
const lv_font_t lv_font_montserrat_20 = { (void *)1, 20, NULL };
const lv_font_t lv_font_unscii_16 = { (void *)1, 16, NULL };
const lv_font_t muse_font_cjk_16 = { (void *)2, 16, NULL };
const lv_font_t lv_font_montserrat_28 = { (void *)1, 28, NULL };
/* Upstream's menu language (PT-BR/vi) is not compiled here: keep English. */
const char *muse_lang_menu(const char *en) { return en; }
const lv_font_t *muse_lang_label_font(const char *text, const lv_font_t *font) { (void)text; return font; }
const lv_font_t *muse_lang_montserrat(const lv_font_t *font) { return font; }
bool muse_lang_showable(const char *text) { (void)text; return true; }
/* The type scale (muse_type.h): one set for every size, the same fonts. */
typedef struct {
    const lv_font_t *time, *date, *title, *conn, *row, *label, *value, *small, *digit;
} muse_type_t;
static const muse_type_t type_set = {
    .time = &lv_font_montserrat_20, .date = &lv_font_montserrat_16,
    .title = &lv_font_montserrat_20, .conn = &lv_font_montserrat_16,
    .row = &lv_font_montserrat_16, .label = &lv_font_montserrat_16,
    .value = &lv_font_montserrat_16, .small = &lv_font_montserrat_16,
    .digit = &lv_font_montserrat_20,
};
const muse_type_t *muse_type(int s) { (void)s; return &type_set; }
int muse_type_ink_top(const lv_font_t *font, uint32_t letter) { (void)font; (void)letter; return 0; }
double muse_home_safe_half(double y, double inset) { (void)inset; return y; }
int muse_home_top_h(void) { return 0; }
bool muse_vol_muted(bool speaker_on, int volume) { (void)speaker_on; (void)volume; return false; }
/* muse_passcode.h / muse_passcode_core.h / muse_passcode_ui.h. */
typedef enum { MUSE_PASS_LOCK_SCREEN_OFF, MUSE_PASS_LOCK_AFTER_5_MIN } muse_pass_lock_t;
typedef enum { MUSE_PASS_FLOW_SETUP, MUSE_PASS_FLOW_CHANGE, MUSE_PASS_FLOW_OFF } muse_pass_flow_t;
bool muse_passcode_supported(void) { return false; }
bool muse_passcode_on(void) { return false; }
void muse_passcode_ui_flow(muse_pass_flow_t flow, void (*done)(bool changed))
{ (void)flow; (void)done; }
muse_pass_lock_t muse_passcode_lock_mode(void) { return MUSE_PASS_LOCK_SCREEN_OFF; }
void muse_passcode_set_lock_mode(muse_pass_lock_t mode) { (void)mode; }
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGW(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define ESP_LOGD(tag, ...) ((void)(tag))

/* Theme setters (muse_theme_lvgl.h aliases them when the theme is off). */
static void muse_theme_set_style_text_color(lv_obj_t *o, lv_color_t c, lv_style_selector_t part)
{ lv_obj_set_style_text_color(o, c, part); }
static void muse_theme_set_style_bg_color(lv_obj_t *o, lv_color_t c, lv_style_selector_t part)
{ lv_obj_set_style_bg_color(o, c, part); }
static void muse_theme_set_style_arc_color(lv_obj_t *o, lv_color_t c, lv_style_selector_t part)
{ (void)c; (void)part; valid(o); }
static void muse_theme_set_style_border_color(lv_obj_t *o, lv_color_t c, lv_style_selector_t part)
{ (void)c; (void)part; valid(o); }
static void muse_theme_set_style_outline_color(lv_obj_t *o, lv_color_t c, lv_style_selector_t part)
{ (void)c; (void)part; valid(o); }
static void muse_theme_set_style_line_color(lv_obj_t *o, lv_color_t c, lv_style_selector_t part)
{ (void)c; (void)part; valid(o); }
static void muse_theme_set_style_image_recolor(lv_obj_t *o, lv_color_t c, lv_style_selector_t part)
{ (void)c; (void)part; valid(o); }

/* Icons (muse_icons.h): the host draws none, so rows carry a stand-in. */
typedef enum {
    MUSE_ICON_CALL, MUSE_ICON_VOLUME_UP, MUSE_ICON_VOLUME_OFF, MUSE_ICON_MIC,
    MUSE_ICON_BLUETOOTH, MUSE_ICON_WIFI, MUSE_ICON_POWER, MUSE_ICON_INFO,
    MUSE_ICON_VIDEOCAM, MUSE_ICON_DISPLAY, MUSE_ICON_BATTERY, MUSE_ICON_HOME,
    MUSE_ICON_DEVELOPER, MUSE_ICON_LOCK, MUSE_ICON_TOUCH,
} muse_icon_t;
static const char *muse_icon_symbol(muse_icon_t icon) { (void)icon; return "icon"; }
static lv_obj_t *muse_icon_create(lv_obj_t *parent, muse_icon_t icon, int px, uint32_t color)
{ (void)icon; (void)px; (void)color; return lv_obj_create(parent); }
static const lv_image_dsc_t *muse_icon_ink(muse_icon_t icon, int ink_h)
{ (void)icon; (void)ink_h; static const lv_image_dsc_t d = {0}; return &d; }

/* The status page's reset reason. */
typedef enum { ESP_RST_POWERON, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT,
               ESP_RST_TASK_WDT, ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT, ESP_RST_USB } esp_reset_reason_t;
esp_reset_reason_t esp_reset_reason(void) { return ESP_RST_POWERON; }
/* muse_settings_card.h's geometry record (its functions live in Settings). */
typedef struct {
    int row_h, list_w, list_top, title_top, pad, icon_px, icon_gap;
    const lv_font_t *title, *label, *value;
} muse_settings_ui_geom_t;
void muse_settings_ui_card_fit(lv_obj_t *card, int card_w, int trailing);
static void muse_icon_set(lv_obj_t *img, muse_icon_t icon, int px, uint32_t color)
{ (void)icon; (void)px; (void)color; valid(img); }
/* muse_input.h / muse_home.h / esp_heap_caps.h, which Settings reads. */
static bool muse_input_talk_choice(void) { return false; }
static void muse_input_request_restart(void) {}
static bool muse_home_wifi_build(void) { return true; }
bool muse_touch_tap_obj(lv_obj_t *obj, int ms, muse_touch_gesture_t *g)
{ (void)obj; (void)ms; (void)g; return false; }
bool muse_touch_slide_obj(lv_obj_t *slider, int value, muse_touch_gesture_t *g)
{ (void)slider; (void)value; (void)g; return false; }
bool muse_ui_text_size_applies(void) { return false; }
#define MALLOC_CAP_INTERNAL (1u << 0)
static size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return 100000; }
int lv_slider_class;
static muse_board_t board = { .width = 466, .height = 466, .round = true, .diagonal_in = 1.75f,
    .talk_button = "top", .aux_button = "bottom" };
const muse_board_t *muse_board = &board;
static muse_wifi_status_t wifi = { .state = MUSE_WIFI_CONNECTED, .ssid = "Sound", .ip = "192.168.4.2", .rssi = -45 };
static bool monitor;
void muse_wifi_status(muse_wifi_status_t *out) { *out = wifi; }
void muse_wifi_apply(void) {}
esp_err_t muse_wifi_scan(void) { return ESP_OK; }
bool muse_wifi_scanning(void) { return false; }
int muse_wifi_scan_results(muse_wifi_ap_t *out, int max, uint32_t *gen)
{ (void)out; (void)max; *gen = 1; return 0; }
int muse_wifi_saved(muse_wifi_saved_t *out, int max) { (void)out; (void)max; return 0; }
void muse_wifi_forget(const char *ssid) { (void)ssid; }
void muse_hatch_status(muse_hatch_status_t *out) { memset(out, 0, sizeof(*out)); }
const char *muse_hatch_state_name(muse_hatch_state_t state) { (void)state; return "Not set up"; }
void muse_hatch_test(void) {}
bool muse_link_hatch_linked(void) { return false; }
muse_link_state_t muse_link_state(void) { return MUSE_LINK_UNPAIRED; }
const char *muse_link_state_name(muse_link_state_t state) { (void)state; return "Ready to pair"; }
void muse_link_reset_setup(void) {}
/* Upstream's Link extras the Settings pages show. */
bool muse_link_sdk_token_set(const char *token) { (void)token; return false; }
bool muse_link_sdk_token_changed(void) { return false; }
bool muse_link_sdk_token_fp(unsigned *len, char hex[MUSE_LINK_FP_HEX])
{ (void)hex; if (len) *len = 0; return false; }
bool muse_link_face_available(void) { return false; }
void muse_link_face_label(char *out, size_t cap) { if (cap) out[0] = 0; }
bool muse_link_face_avatar_picked(void) { return false; }
void muse_link_face_pick(bool avatar) { (void)avatar; }
bool muse_link_face_size_small(void) { return false; }
void muse_link_face_size_set(bool small) { (void)small; }
bool muse_link_image_test(void) { return false; }
bool muse_link_image_ask(char *why, size_t why_cap) { if (why_cap) why[0] = 0; return false; }
bool muse_link_image_status(char *out, size_t cap) { if (cap) out[0] = 0; return false; }
int muse_link_wifi_proxy_get(const char *ssid, network_proxy_config_t *out) { (void)ssid; (void)out; return 0; }
bool muse_link_wifi_proxy_set(const char *ssid, const network_proxy_config_t *proxy)
{ (void)ssid; (void)proxy; return false; }
/* network_proxy.h's record, which muse_link.h only forward-declares. */
typedef enum {
    NETWORK_PROXY_OFF, NETWORK_PROXY_HTTP, NETWORK_PROXY_SOCKS5, NETWORK_PROXY_INVALID,
} network_proxy_type_t;
#define NETWORK_PROXY_HOST_MAX 127
#define NETWORK_PROXY_AUTH_MAX 63
struct network_proxy_config {
    network_proxy_type_t type;
    char host[NETWORK_PROXY_HOST_MAX + 1];
    unsigned short port;
    char username[NETWORK_PROXY_AUTH_MAX + 1];
    char password[NETWORK_PROXY_AUTH_MAX + 1];
};
static bool network_proxy_valid(const network_proxy_config_t *p) { (void)p; return true; }
static void network_proxy_wipe(void *data, unsigned len) { memset(data, 0, len); }
/* muse_restart.h. */
typedef enum { MUSE_RESTART_CONSOLE, MUSE_RESTART_WATCHDOG, MUSE_RESTART_CRASH } muse_restart_why_t;
static void muse_restart(muse_restart_why_t why) { (void)why; }
void muse_ble_status(muse_ble_status_t *out) { memset(out, 0, sizeof(*out)); }
void muse_ble_forget_all(void) {}
void muse_battery_reset(void) {}
void muse_battery_read(muse_battery_t *out) { memset(out, 0, sizeof(*out)); }
bool muse_battery_drain(const muse_battery_t *b, int *r, int *h) { (void)b; (void)r; (void)h; return false; }
void muse_input_request_power_off(void) {}
void muse_ui_show_face(void) {}
void muse_ui_set_swipe_enabled(bool on) { (void)on; }
void muse_ui_preview_brightness(int v) { (void)v; }
void muse_audio_set_volume(int v) { (void)v; }
void muse_audio_set_mic_gain(int v) { (void)v; }
void muse_voice_set_monitor(bool on) { monitor = on; }
float muse_voice_monitor_db(void) { return -40; }
void muse_voice_request_chirp(void) {}
lv_obj_t *muse_keypad_create(lv_obj_t *p, lv_obj_t *ta, bool round)
{ (void)ta; (void)round; return lv_obj_create(p); }
void muse_keypad_reset(lv_obj_t *kp, bool pw) { (void)pw; valid(kp); }
#define SETTING(name, type, value) type muse_settings_##name(void) { return value; } \
    void muse_settings_set_##name(type v) { (void)v; }
SETTING(volume, int, 60)
SETTING(speaker_on, bool, true)
SETTING(mic_gain, int, 6)
SETTING(brightness, int, 70)
SETTING(sleep_s, int, 60)
SETTING(wifi_on, bool, true)
SETTING(ble_on, bool, true)
SETTING(developer, bool, false)
SETTING(haptics, bool, true)
SETTING(sleep_when_charged, bool, false)
SETTING(text_size, int, 2)
muse_talk_mode_t muse_settings_talk_mode(void) { return (muse_talk_mode_t)0; }
void muse_settings_set_talk_mode(muse_talk_mode_t mode) { (void)mode; }
void muse_ble_phone_setup(bool on) { (void)on; }
const char *muse_lang_message(const char *en) { return en; }
void muse_settings_hatch_host(char *out) { strcpy(out, "Sound"); }
void muse_settings_hatch_vm(char *out) { strcpy(out, "Off"); }
bool muse_settings_set_hatch_host(const char *text) { (void)text; return true; }
void muse_settings_set_hatch_vm(const char *text) { (void)text; }
size_t muse_settings_hatch_token_len(void) { return 0; }
esp_err_t muse_settings_set_hatch_token(const char *text, bool append) { (void)text; (void)append; return ESP_OK; }
void muse_settings_set_wifi(const char *ssid, const char *pass) { (void)ssid; (void)pass; }
#if CONFIG_MUSE_DEVICE_CONFIG
#include "muse_device_config.h"
#include "muse_portal.h"
#include "muse_proxy.h"
static muse_device_config_t config = { .version = 7, .tts_enabled = true, .segment_chars = 96, .extras = 123,
    .actions = { 1, -1, 2 }, .model = "Off", .api_key = "private-api-key" };
static muse_proxy_config_t proxy;
static bool config_fail, proxy_fail, portal_fail, portal_active;
static unsigned portal_remaining = 60;
void muse_device_config_get(muse_device_config_t *out) { *out = config; }
bool muse_device_config_build_api_key(void) { return false; }
esp_err_t muse_device_config_set(const muse_device_config_t *in)
{ if (config_fail) return ESP_FAIL; config = *in; return ESP_OK; }
void muse_proxy_get_config(muse_proxy_config_t *out) { *out = proxy; }
esp_err_t muse_proxy_set_config(const muse_proxy_config_t *in)
{
    if (proxy_fail || (in->on && (!in->host[0] || !in->port)) ||
        (in->auth && (!in->username[0] || !in->password[0]))) return ESP_FAIL;
    proxy = *in;
    return ESP_OK;
}
esp_err_t muse_portal_open(void)
{ if (portal_fail) return ESP_FAIL; portal_active = true; return ESP_OK; }
void muse_portal_close(void) { portal_active = false; }
bool muse_portal_status(char *pin, size_t cap, unsigned *remaining)
{ if (pin && cap) strlcpy(pin, portal_active ? "123456" : "", cap); if (remaining) *remaining = portal_remaining; return portal_active; }
bool muse_portal_ready(void) { return portal_active; }
#endif
'''

CASES = r'''
static void caption_is(const char *expected)
{
    char text[MUSE_CAPTION_MAX];
    uint32_t version = UINT32_MAX;
    CHECK(muse_state_caption(text, sizeof(text), &version));
    CHECK(!strcmp(text, expected));
}
#if CONFIG_MUSE_DEVICE_CONFIG
static void nav(const page_t *page)
{ lv_event_t e = { .user = (void *)page }; on_nav(&e); }
static void changed(lv_obj_t *target, lv_event_cb_t cb, bool on)
{ lv_obj_set_state(target, LV_STATE_CHECKED, on); lv_event_t e = { .target = target }; cb(&e); }
static void locale_case(void)
{
    const char *unknown = "My Muse reply: Sound";
    CHECK(muse_locale_text(unknown) == unknown);
    CHECK(!strcmp(muse_locale_text("SETTINGS"), "SETTINGS"));
    config.chinese = true;
    CHECK(!strcmp(muse_locale_text("SETTINGS"), "设置"));
    CHECK(!strcmp(muse_locale_text("Continuous"), "持续"));
    CHECK(muse_locale_text(unknown) == unknown);
    CHECK(!strcmp(muse_locale_text("SETTINGS extra"), "SETTINGS extra"));
    CHECK(muse_locale_text(NULL) == NULL);
    CHECK(!strcmp(muse_locale_text(""), ""));
    const lv_font_t *font = muse_locale_font(&lv_font_montserrat_20);
#if CONFIG_MUSE_CJK_FONT
    CHECK(font != &lv_font_montserrat_20 && font->fallback == &muse_font_cjk_16);
    CHECK(font->get_glyph_dsc == lv_font_montserrat_20.get_glyph_dsc);
    CHECK(font->line_height == 20);
    CHECK(lv_font_montserrat_20.fallback == NULL);
    CHECK(muse_locale_font(&lv_font_montserrat_16)->fallback == &muse_font_cjk_16);
    CHECK(muse_locale_font(&lv_font_unscii_16)->fallback == &muse_font_cjk_16);
    CHECK(muse_locale_font(&muse_font_cjk_16) == &muse_font_cjk_16);
#else
    CHECK(font == &lv_font_montserrat_20);
#endif
    config.chinese = false;
    CHECK(muse_locale_font(&lv_font_montserrat_20) == font);
    CHECK(muse_locale_font(NULL) == NULL);
}
static void config_case(void)
{
    nav(&CONFIG);
    CHECK(!strcmp(lv_label_get_text(s_model_val), "Off"));
    CHECK(!strcmp(lv_label_get_text(s_key_val), "********"));
    lv_obj_t *old = s_config;
    lv_event_t language = { .user = (void *)(intptr_t)1 };
    on_language(&language);
    CHECK(config.chinese && s_config == old && !old->pending);
    muse_settings_ui_tick(true);
    CHECK(s_config != old && old->pending && s_current == s_config);
    flush_deletes();
    tick_config();
    CHECK(!strcmp(lv_label_get_text(s_model_val), "Off"));
    CHECK(config.version == 7 && config.extras == 123 && config.actions[1] == -1);
    config_fail = true;
    changed(s_tts_sw, on_tts_switch, false);
    CHECK(config.tts_enabled && lv_obj_has_state(s_tts_sw, LV_STATE_CHECKED));
    CHECK(!strcmp(lv_label_get_text(s_config_status), "保存失败"));
    language.user = 0;
    on_language(&language);
    CHECK(config.chinese);
    config_fail = false;
#if CONFIG_MUSE_DIY
    changed(s_diy_sw, on_config_switch, true);
    CHECK(config.diy_enabled);
#endif
    lv_event_t mode = { .user = (void *)(intptr_t)1 };
    on_tts_mode(&mode);
    CHECK(config.triggered && config.tts_enabled);
    changed(s_tts_sw, on_tts_switch, false);
    CHECK(!config.tts_enabled && config.triggered);
    changed(s_tts_sw, on_tts_switch, true);
    s_config_field = FIELD_SEGMENT;
    on_config_text_done("0");
    CHECK(config.segment_chars == 96 && !strcmp(s_config_notice, "Invalid number"));
    on_config_text_done("19");
    CHECK(config.segment_chars == 96 && !strcmp(s_config_notice, "Invalid number"));
    on_config_text_done("501");
    CHECK(config.segment_chars == 96 && !strcmp(s_config_notice, "Invalid number"));
    on_config_text_done("20");
    CHECK(config.segment_chars == 20);
    on_config_text_done("500");
    CHECK(config.segment_chars == 500);
    s_config_field = FIELD_VOICE;
    char long_text[300]; memset(long_text, 'x', sizeof(long_text) - 1); long_text[299] = 0;
    on_config_text_done(long_text);
    CHECK(!config.voice[0] && !strcmp(s_config_notice, "Value too long"));
    for (int i = 0; i < 12; i++) {
        language.user = (void *)(intptr_t)(i % 2);
        on_language(&language);
        muse_settings_ui_tick(true);
        flush_deletes();
        CHECK(s_current == s_config);
        tick_config();
    }
    show(s_home);
    tick_home();
    CHECK(!strcmp(lv_label_get_text(s_home_wifi), "Sound"));
    lv_obj_t *v;
    lv_obj_t *r = raw_row(s_home, NULL, "Never", &v, on_back, NULL);
    CHECK(!strcmp(lv_label_get_text(lv_obj_get_child(r, 0)), "Never"));
}
static void text_case(void)
{
    nav(&CONFIG);
    lv_event_t edit = { .user = (void *)(intptr_t)FIELD_KEY };
    on_config_text(&edit);
    CHECK(s_current == s_text && s_text_kp && !s_text_kb);
    CHECK(lv_textarea_get_password_mode(s_text_ta));
    CHECK(!lv_textarea_get_text(s_text_ta)[0]);
    lv_obj_t *old_ta = s_text_ta;
    lv_textarea_set_text(s_text_ta, "new-private-key");
    on_text_ready(NULL);
    CHECK(s_current == s_config && !strcmp(config.api_key, "new-private-key"));
    CHECK(!old_ta->text[0]);
    flush_deletes();
    board.diagonal_in = 2.16f;
    on_config_text(&edit);
    CHECK(s_current == s_text && !s_text_kp && s_text_kb);
    CHECK(!lv_textarea_get_text(s_text_ta)[0]);
    on_text_show(NULL);
    CHECK(!lv_textarea_get_password_mode(s_text_ta));
    on_text_cancel(NULL);
    CHECK(!strcmp(config.api_key, "new-private-key"));
    flush_deletes();
    edit.user = (void *)(intptr_t)FIELD_MODEL;
    on_config_text(&edit);
    CHECK(!strcmp(lv_textarea_get_text(s_text_ta), "Off"));
    config.chinese = !config.chinese;
    muse_settings_ui_tick(false);
    flush_deletes();
    CHECK(s_current == s_config && !s_text && !s_text_back && !s_text_done);
    muse_settings_ui_tick(true);
    CHECK(!strcmp(lv_label_get_text(s_model_val), "Off"));
}
static void portal_case(void)
{
    nav(&CONFIG);
    portal_fail = true;
    changed(s_portal_sw, on_portal_switch, true);
    CHECK(!lv_obj_has_state(s_portal_sw, LV_STATE_CHECKED));
    CHECK(!strcmp(s_config_notice, "Portal unavailable"));
    CHECK(!lv_label_get_text(s_portal_info)[0]);
    portal_fail = false;
    changed(s_portal_sw, on_portal_switch, true);
    CHECK(portal_active && lv_obj_has_state(s_portal_sw, LV_STATE_CHECKED));
    CHECK(strstr(lv_label_get_text(s_portal_info), "123456"));
    CHECK(strstr(lv_label_get_text(s_portal_info), "192.168.4.2"));
    portal_remaining = 17;
    tick_config();
    CHECK(strstr(lv_label_get_text(s_portal_info), "17"));
    wifi.state = MUSE_WIFI_OFF;
    tick_config();
    CHECK(!strstr(lv_label_get_text(s_portal_info), "192.168.4.2"));
    portal_active = false;
    tick_config();
    CHECK(!lv_obj_has_state(s_portal_sw, LV_STATE_CHECKED));
    CHECK(s_portal_info->flags & LV_OBJ_FLAG_HIDDEN);
    CHECK(!lv_label_get_text(s_portal_info)[0]);
    changed(s_portal_sw, on_portal_switch, true);
    changed(s_portal_sw, on_portal_switch, false);
    CHECK(!portal_active);
}
static void proxy_case(void)
{
    nav(&PROXY);
    changed(s_socks5_sw, on_socks5_switch, true);
    changed(s_socks5_auth, on_socks5_switch, true);
    CHECK(!proxy.on && !proxy.auth);
    on_socks5_apply(NULL);
    CHECK(!strcmp(s_socks5_notice, "Save failed"));
    s_socks5_field = PROXY_HOST; on_socks5_text_done("proxy.local");
    s_socks5_field = PROXY_USER; on_socks5_text_done("admin");
    s_socks5_field = PROXY_PASS; on_socks5_text_done("private-password");
    CHECK(!strcmp(lv_label_get_text(s_socks5_pass), "********"));
    s_socks5_field = PROXY_PORT; on_socks5_text_done("1080");
    const char *invalid[] = { "", "0", "-1", "+1", " 80", "65536", "1080x", "9999999999999999999999999" };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
        on_socks5_text_done(invalid[i]);
        CHECK(s_socks5_draft.port == 1080 && !strcmp(s_socks5_notice, "Invalid number"));
    }
    on_socks5_apply(NULL);
    CHECK(proxy.on && proxy.auth && proxy.port == 1080);
    CHECK(!strcmp(proxy.username, "admin") && !strcmp(proxy.password, "private-password"));
    CHECK(!strcmp(s_socks5_notice, "Applied"));
    s_socks5_field = PROXY_HOST; on_socks5_text_done("new.local");
    proxy_fail = true;
    on_socks5_apply(NULL);
    CHECK(!strcmp(proxy.host, "proxy.local") && !strcmp(s_socks5_notice, "Save failed"));
    show(s_home);
    CHECK(!s_socks5_draft.password[0]);
    flush_deletes();
    nav(&PROXY);
    CHECK(!strcmp(s_socks5_draft.host, "proxy.local"));
    CHECK(!strcmp(s_socks5_draft.password, "private-password"));
}
#endif
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    muse_state_init();
    if (!strcmp(argv[1], "caption")) {
#if CONFIG_MUSE_DEVICE_CONFIG
        config.chinese = true;
        muse_state_set_caption("LISTENING..."); caption_is("正在聆听...");
        muse_state_set_caption("SPEAKER OFF"); caption_is("扬声器已关闭");
#else
        muse_state_set_caption("LISTENING..."); caption_is("LISTENING...");
#endif
        muse_state_set_caption("%s", "LISTENING..."); caption_is("LISTENING...");
        muse_state_set_caption("%s", "Sound"); caption_is("Sound");
        muse_state_set_caption("LISTENING... reply"); caption_is("LISTENING... reply");
        muse_state_set_caption("%s", "Muse 回复：你好"); caption_is("Muse 回复：你好");
        return 0;
    }
#if CONFIG_MUSE_DEVICE_CONFIG
    if (!strcmp(argv[1], "locale")) { locale_case(); return 0; }
#endif
    lv_obj_t *tile = lv_obj_create(NULL);
    muse_settings_ui_build(tile);
    muse_settings_ui_tick(true);
#if CONFIG_MUSE_DEVICE_CONFIG
    if (!strcmp(argv[1], "config")) config_case();
    else if (!strcmp(argv[1], "text")) text_case();
    else if (!strcmp(argv[1], "portal")) portal_case();
    else if (!strcmp(argv[1], "proxy")) proxy_case();
    else CHECK(false);
#else
    CHECK(!strcmp(argv[1], "disabled"));
    CHECK(!strcmp(muse_locale_text("Sound"), "Sound"));
    CHECK(muse_locale_font(&lv_font_montserrat_20) == &lv_font_montserrat_20);
    CHECK(!strcmp(lv_label_get_text(s_home_wifi), "Sound"));
    CHECK(!monitor);
#endif
    flush_deletes();
    for (size_t i = 0; i < object_count; i++) free(objects[i]);
    return 0;
}
'''


class MuseLocaleTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cc = shlex.split(os.environ.get("CC", "cc"))
        if not cc or not shutil.which(cc[0]):
            raise unittest.SkipTest("C compiler not available")
        cls.tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(cls.tmp.cleanup)
        out = Path(cls.tmp.name)
        source = (MUSE / "muse_settings_ui.c").read_text()
        constants = set(re.findall(r"\bLV_[A-Z0-9_]+\b", source + (MUSE / "muse_locale.c").read_text()))
        constants -= {"LV_FONT_DECLARE", "LV_MIN"}
        header = LVGL
        # Each flag/event gets a distinct value; symbols remain nonempty strings.
        for i, constant in enumerate(sorted(constants)):
            value = f'"<{constant}>"' if constant.startswith("LV_SYMBOL_") else str(1 << i)
            if not constant.startswith("LV_SYMBOL_") and not any(
                prefix in constant for prefix in ("FLAG_", "STATE_")
            ):
                value = str(i + 1)
            # Separate namespaces keep flags within unsigned's width.
            if "FLAG_" in constant:
                value = str(1 << sorted(c for c in constants if "FLAG_" in c).index(constant))
            elif "STATE_" in constant:
                value = str(1 << sorted(c for c in constants if "STATE_" in c).index(constant))
            header += f"\n#define {constant} {value}\n"
        functions = set(re.findall(r"\b(lv_\w+)\s*\(", source))
        for function in sorted(functions):
            if re.search(rf"\b{function}\b", header):
                continue
            if function.endswith("_create"):
                header += f"#define {function}(p) lv_obj_create(p)\n"
            else:
                header += f"#define {function}(...) fake_style(__VA_ARGS__)\n"
        (out / "lvgl.h").write_text(header)
        fakes = {
            "sdkconfig.h": "#pragma once\n",
            "esp_err.h": "#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n",
            "esp_log.h": "#pragma once\n#define ESP_LOGI(tag, ...) ((void)(tag))\n#define ESP_LOGW(tag, ...) ((void)(tag))\n#define ESP_LOGE(tag, ...) ((void)(tag))\n#define ESP_LOGD(tag, ...) ((void)(tag))\n",
            "esp_timer.h": "#pragma once\n#include <stdint.h>\nstatic inline int64_t esp_timer_get_time(void) { return 10000000; }\n",
            "esp_codec_dev.h": "typedef void *esp_codec_dev_handle_t;\n",
            "driver/gpio.h": "typedef int gpio_num_t;\n",
            "esp_tls.h": "#include \"esp_err.h\"\ntypedef int esp_tls_t;\ntypedef int esp_tls_cfg_t;\n",
            "esp_transport.h": "typedef void *esp_transport_handle_t;\n",
            "esp_app_desc.h": "#pragma once\ntypedef struct { const char *version; } esp_app_desc_t;\nstatic inline const esp_app_desc_t *esp_app_get_description(void) { static const esp_app_desc_t d = { \"test\" }; return &d; }\n",
            "esp_mac.h": "#pragma once\n#include <stdint.h>\n#include <string.h>\n#include \"esp_err.h\"\n#define ESP_MAC_WIFI_STA 0\nstatic inline int esp_read_mac(uint8_t *m, int type) { (void)type; memset(m, 0, 6); return ESP_OK; }\n",
            "freertos/FreeRTOS.h": r'''
#pragma once
#include "sdkconfig.h"
typedef int portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED 0
#define portENTER_CRITICAL(p) ((void)(p))
#define portEXIT_CRITICAL(p) ((void)(p))
#define portMAX_DELAY 0
#define BIT0 1
#define BIT1 2
#define pdFALSE 0
#define pdMS_TO_TICKS(n) (n)
''',
            "freertos/semphr.h": r'''
#pragma once
typedef int StaticSemaphore_t;
typedef void *SemaphoreHandle_t;
static inline void *xSemaphoreCreateMutexStatic(void *p) { return p; }
static inline void xSemaphoreTake(void *p, int t) { (void)p; (void)t; }
static inline void xSemaphoreGive(void *p) { (void)p; }
''',
            "freertos/event_groups.h": r'''
#pragma once
typedef int StaticEventGroup_t;
typedef void *EventGroupHandle_t;
static inline void *xEventGroupCreateStatic(void *p) { return p; }
static inline void xEventGroupSetBits(void *p, int b) { (void)p; (void)b; }
static inline void xEventGroupClearBits(void *p, int b) { (void)p; (void)b; }
static inline void xEventGroupWaitBits(void *p, int b, int c, int all, int t)
{ (void)p; (void)b; (void)c; (void)all; (void)t; }
''',
        }
        for name, contents in fakes.items():
            path = out / name
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text(contents)
        # Use real public contracts; only platform includes in this TU are
        # replaced, matching the existing chat-link host harnesses.
        source = re.sub(r"^#include .*?$", "", source, flags=re.MULTILINE)
        harness = out / "ui.c"
        harness.write_text(PLATFORM + source + CASES)
        cls.binaries = {}
        for enabled, cjk, diy in ((0, 0, 0), (1, 0, 1), (1, 1, 1), (1, 1, 0)):
            binary = out / f"locale-{enabled}-{cjk}-{diy}"
            command = [
                *cc, "-std=gnu11", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function", "-include", str(ROOT / "tests/host_compat.h"),
                f"-DCONFIG_MUSE_DEVICE_CONFIG={enabled}", f"-DCONFIG_MUSE_CJK_FONT={cjk}",
                f"-DCONFIG_MUSE_QWEN_TTS={enabled}", f"-DCONFIG_MUSE_DIY={diy}",
                "-I", str(out), "-I", str(ROOT / "tests"), "-I", str(MUSE),
                "-I", str(ROOT / "components/muse_proxy"),
                str(harness), str(MUSE / "muse_locale.c"), str(MUSE / "muse_state.c"),
                str(MUSE / "muse_text.c"), "-o", str(binary),
            ]
            proc = subprocess.run(command, text=True, capture_output=True)
            if proc.returncode:
                raise AssertionError(proc.stdout + proc.stderr)
            cls.binaries[enabled, cjk, diy] = binary

    def run_case(self, case, *, enabled=1, cjk=1, diy=None):
        if diy is None:
            diy = enabled
        proc = subprocess.run([str(self.binaries[enabled, cjk, diy]), case], text=True, capture_output=True)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_exact_lookup_and_immutable_font_fallback(self):
        self.run_case("locale")

    def test_optional_cjk_font(self):
        self.run_case("locale", cjk=0)

    def test_disabled_build_needs_no_config_portal_or_proxy_symbols(self):
        self.run_case("disabled", enabled=0, cjk=0)

    def test_fixed_captions_not_replies_or_names(self):
        self.run_case("caption")
        self.run_case("caption", enabled=0, cjk=0)

    def test_language_rebuild_save_failures_and_config_preservation(self):
        self.run_case("config")

    def test_text_entry_secrets_cancel_and_external_language_change(self):
        self.run_case("text")

    def test_portal_failures_expiry_ip_and_pin(self):
        self.run_case("portal")

    def test_socks5_full_auth_atomic_commit_and_port_validation(self):
        self.run_case("proxy")

    def test_no_diy_settings_locale_rebuild_and_cleanup(self):
        for case in ("locale", "config", "text", "portal", "proxy"):
            with self.subTest(case=case):
                self.run_case(case, diy=0)

    def test_translation_keys_unique_and_printf_contracts_unchanged(self):
        source = (MUSE / "muse_locale.c").read_text()
        token = r'(?:"(?:\\.|[^"\\])*"|LV_SYMBOL_\w+)'
        pairs = re.findall(rf"\{{\s*((?:{token}\s*)+),\s*((?:{token}\s*)+)\}}", source)
        self.assertGreater(len(pairs), 150)
        seen = set()
        for english, chinese in pairs:
            def literal(value):
                value = re.sub(r"LV_SYMBOL_\w+", '""', value)
                return "".join(ast.literal_eval(t) for t in re.findall(r'"(?:\\.|[^"\\])*"', value))
            english, chinese = literal(english), literal(chinese)
            self.assertNotIn(english, seen)
            seen.add(english)
            spec = r"%(?:[-+#0]*\d*(?:\.\d+)?[a-zA-Z]|%)"
            self.assertEqual(re.findall(spec, english), re.findall(spec, chinese), english)


if __name__ == "__main__":
    unittest.main()
