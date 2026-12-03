/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0. */
/* Production handlers and input_task are inserted at MUSE_POWER_PRODUCTION. */
#include <assert.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <setjmp.h>

#define ESP_OK 0
#define ESP_FAIL (-1)
#define MUSE_MODE_OFF 6
#define MUSE_MODE_IDLE 1
#define MUSE_MENU_DOWN 1
#define ESP_LOGI(tag, fmt, ...) do { (void)(tag); if (0) fprintf(stderr, fmt, ##__VA_ARGS__); } while (0)
#define ESP_LOGE ESP_LOGI
#define ESP_LOGW ESP_LOGI
#define MUSE_RESTART_CONSOLE 1
#define NOTE_TOGGLED() false
static void muse_voice_shutdown(int ms) { (void)ms; }
static void muse_voice_cancel_shutdown(void) {}
static const char *muse_locale_text(const char *s) { return s; }
static void muse_restart(int how) { (void)how; }
__attribute__((unused)) static void muse_state_set_hint(const char *text) { (void)text; }
__attribute__((unused)) static bool muse_state_hint_pending(void) { return false; }
__attribute__((unused)) static int muse_link_state(void) { return 0; }
#define MUSE_LINK_CONFIRM 1
__attribute__((unused)) static bool muse_link_confirm_key_press(void) { return false; }
static void update_wake_take(void) {}
static unsigned update_prompt_press(unsigned own) { return own; }
#define pdMS_TO_TICKS(ms) (ms)
typedef int esp_err_t;
typedef uint32_t TickType_t;
typedef struct { int battery_pct; } muse_power_t;
typedef struct { char name[32]; } muse_ble_status_t;
static const char *TAG = "muse_input";
static void *s_input;
static bool s_talk_down, s_cpu_low, s_power_off_requested;
static bool asleep, ble_on, paused;
static int shutdowns, ble_toggles, menu_down, notifications, wifi_applies;
static int64_t now, off_at;
static int goodbye_delay;
static char caption[64] = "READY";
static bool in_loop;
static jmp_buf loop_done;
static unsigned polls, waits, loop_limit;
static int max_delay;
static unsigned button_script[8];
static int wait_timeout;

int64_t esp_timer_get_time(void) { return now; }
TickType_t xTaskGetTickCount(void) { return (TickType_t)(now / 1000); }
void vTaskDelay(int ticks)
{
    if (!shutdowns) goodbye_delay += ticks;
    now += (int64_t)ticks * 1000;
    if (in_loop) {
        if (shutdowns) longjmp(loop_done, 1);
        if (ticks > max_delay) max_delay = ticks;
        if (polls >= loop_limit) longjmp(loop_done, 1);
    }
}
void xTaskNotifyGive(void *task) { (void)task; notifications++; }
bool muse_state_asleep(void) { return asleep; }
void muse_state_set_asleep(bool value) { asleep = value; }
void muse_state_set_progress(int n) { (void)n; }
void muse_state_set_level(int n) { (void)n; }
void muse_state_set_mode(int mode) { (void)mode; }
void muse_state_set_caption(const char *fmt, ...)
{
    va_list ap; va_start(ap, fmt); vsnprintf(caption, sizeof(caption), fmt, ap); va_end(ap);
}
void muse_state_caption(char *out, size_t size, uint32_t *v)
{
    snprintf(out, size, "%s", caption); *v = 0;
}
void muse_state_poke(void) {}
bool muse_wifi_connected(void) { return false; }
void muse_wifi_apply(void) { wifi_applies++; }
bool muse_settings_ble_on(void) { return ble_on; }
void muse_ble_phone_setup(bool on) { ble_on = on; ble_toggles++; }   /* upstream's toggle path */
void muse_settings_set_ble_on(bool on) { ble_on = on; }
void muse_ble_status(muse_ble_status_t *b) { memset(b, 0, sizeof(*b)); }
void muse_menu_key(int key) { assert(key == MUSE_MENU_DOWN); menu_down++; }
const char *esp_err_to_name(esp_err_t err) { (void)err; return "fake failure"; }
int board_power_off(void) { shutdowns++; off_at = now; return ESP_FAIL; }
muse_power_t muse_state_power(void) { muse_power_t p = {0}; return p; }
bool muse_power_off_ok(bool battery_only, const muse_power_t *p) {
    (void)battery_only; (void)p; return true;
}
unsigned poll_buttons(void)
{
    unsigned ev = polls < 8 ? button_script[polls] : 0;
    polls++;
    return ev;
}
void wait_buttons(int timeout)
{
    waits++; wait_timeout = timeout;
    now += (int64_t)timeout * 1000;
    if (in_loop && polls >= loop_limit) longjmp(loop_done, 1);
}
struct board {
    const char *aux_button;
    bool touch;
    int (*power_off)(void);
    unsigned (*poll_buttons)(void);
    void (*wait_buttons)(int);
    bool power_off_battery_only;
    int (*read_power)(muse_power_t *);
};
static struct board board = {"pwr", true, board_power_off, poll_buttons, wait_buttons, false, NULL};
static struct board *muse_board = &board;
void talk_button(unsigned ev) { (void)ev; (void)s_talk_down; }
void keyboard_buttons(unsigned ev) { (void)ev; }
void check_sleep(void) {}
bool update_wifi_nap(TickType_t tick, bool p) { (void)tick; (void)p; return true; }
void muse_state_set_power(muse_power_t *p) { (void)p; }
bool muse_state_on_battery(void) { return true; }
void muse_battery_note_power(muse_power_t *p, bool b) { (void)p; (void)b; }
void muse_battery_note_state(bool a, bool low) { (void)a; (void)low; }

/* input_task's talk path, which the power cases never take, and the rest of
 * what it touches outside the power slice. */
#include <stdatomic.h>
typedef enum { MUSE_PRESS_KEY = 1, MUSE_PRESS_PANEL = 2 } muse_press_t;
__attribute__((unused)) void muse_input_press(muse_press_t src) { (void)src; }
static atomic_uint s_touch_down_seq, s_touch_talk_events, s_bench_keys, s_bench_keys_wireless;
static atomic_bool s_user_touch, s_bench_talk_busy;
static uint32_t s_down_seq;
static bool s_power_off_armed, s_restart_requested;
static TickType_t s_power_off_at;
__attribute__((unused)) static unsigned talk_key_filter(unsigned ev) { return ev; }
__attribute__((unused)) static unsigned bench_talk(void) { return 0; }
__attribute__((unused)) static void talk_input(unsigned ev) { (void)ev; }
__attribute__((unused)) static void link_user_keys(unsigned ev) { (void)ev; }
__attribute__((unused)) static void link_user(const char *why) { (void)why; }
__attribute__((unused)) static bool muse_input_talk_ok(bool real) { (void)real; return true; }
__attribute__((unused)) static uint32_t muse_link_prompt_seq(void) { return 0; }
__attribute__((unused)) static void muse_touch_poll(void) {}
__attribute__((unused)) static void muse_perf_talk_press(void) {}
__attribute__((unused)) static void dedicated_buttons(unsigned ev) { (void)ev; }
#define MUSE_WDT_MUSE_INPUT 0
__attribute__((unused)) static void muse_wdt_feed(int id) { (void)id; }
__attribute__((unused)) static int32_t bench_hold_due_ms(void) { return -1; }
__attribute__((unused)) static void note_power(const muse_power_t *p, bool ok) { (void)p; (void)ok; }
__attribute__((unused)) static void voice_stuck_watch(void) {}

/* MUSE_POWER_PRODUCTION */

static bool update_power(void) { return paused; }

static void loop(unsigned limit)
{
    loop_limit = limit;
    in_loop = true;
    if (!setjmp(loop_done)) input_task(NULL);
    in_loop = false;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    int mode = atoi(argv[1]);
#if CONFIG_MUSE_BOARD_WAVESHARE_S3_175C
    switch (mode) {
    case 0: /* Two quick taps turn the display off and back on, never BLE. */
        aux_key(true, true, false); now = 100000; aux_key(false, true, false); assert(asleep);
        now = 200000; aux_key(true, true, false); assert(!asleep);
        now = 300000; aux_key(false, true, false);
        assert(!asleep && !ble_toggles && !shutdowns && !goodbye_delay);
        break;
    case 1: /* Exactly 3 s elapsed, independent of the number of polls. */
        aux_key(true, true, false);
        for (int i = 0; i < 500; i++) aux_key(true, false, false);
        assert(!shutdowns);
        now = 2999999; aux_key(true, false, false); assert(!shutdowns);
        now = 3000000; aux_key(true, false, false);
        assert(shutdowns == 1 && off_at == 3000000 && goodbye_delay == 0);
        aux_key(true, false, false); aux_key(false, true, false); assert(shutdowns == 1);
        break;
    case 2: /* Wake on press without swallowing the hold, even at large uptimes. */
        asleep = true; s_input = &board;
        now = ((int64_t)UINT32_MAX + 100) * 1000;
        int64_t start = now;
        aux_key(true, true, false); assert(!asleep && notifications == 1 && wifi_applies == 1);
        now = start + 3000000; aux_key(true, false, false);
        assert(shutdowns == 1 && off_at - start == 3000000 && goodbye_delay == 0);
        break;
    case 3: /* A cancelled hold restores the caption and doesn't sleep. */
        aux_key(true, true, false); now = 600000; aux_key(true, false, false);
        assert(!strcmp(caption, "HOLD TO POWER OFF"));
        now = 2999999; aux_key(false, true, false);
        assert(!strcmp(caption, "READY") && !asleep && !shutdowns);
        now += 10000000; aux_key(false, false, false); assert(!shutdowns);
        break;
    case 4: /* A release after a delayed poll still observes the deadline. */
        aux_key(true, true, false); now = 3100000; aux_key(false, true, false);
        assert(shutdowns == 1 && off_at == 3100000 && !goodbye_delay);
        break;
    case 5: /* Full task, asleep/napping: don't wait 10 s between held polls. */
        asleep = paused = true; button_script[0] = MUSE_BTN_AUX_PRESS;
        loop(400);
        assert(shutdowns == 1 && off_at == 3000000 && !waits && max_delay <= POLL_MS);
        assert(goodbye_delay == 3000); /* Polls only, no goodbye. */
        break;
    case 6: /* Latched press+release stays ordered and acts as a single tap. */
        button_script[0] = MUSE_BTN_AUX_PRESS | MUSE_BTN_AUX_RELEASE;
        loop(1); assert(asleep && !shutdowns && !ble_toggles);
        break;
    case 7: /* Sleep can resume long waits once PWR is released. */
        paused = asleep = true;
        loop(1); assert(waits == 1 && wait_timeout == NAP_WAIT_MS);
        break;
    case 8: /* External shutdown requests retain their existing animation. */
        s_power_off_requested = true; loop(400);
        assert(shutdowns == 1 && off_at == GOODBYE_MS * 1000 && goodbye_delay == GOODBYE_MS);
        break;
    default: return 2;
    }
#else
    switch (mode) {
    case 0: /* Other touch boards retain delayed single-click and double BLE. */
        aux_key(true, true, false); aux_key(false, true, false); assert(!asleep);
        for (int i = 0; i < DOUBLE_TICKS; i++) aux_key(false, false, false);
        assert(asleep && !ble_toggles);
        aux_key(true, true, false); assert(!asleep); aux_key(false, true, false);
        aux_key(true, true, false); aux_key(false, true, false); aux_key(true, true, false);
        assert(ble_toggles == 1 && !shutdowns);
        break;
    case 1:
        aux_key(true, true, false);
        for (int i = 0; i < LONG_TICKS; i++) aux_key(true, false, false);
        assert(shutdowns == 1 && off_at == GOODBYE_MS * 1000 && goodbye_delay == GOODBYE_MS);
        break;
    case 2:
        board.touch = false; aux_key(true, true, false); assert(menu_down == 1);
        asleep = true; aux_key(true, true, false); assert(!asleep && menu_down == 1);
        break;
    case 3:
        asleep = paused = true; button_script[0] = MUSE_BTN_AUX_PRESS;
        loop(1); assert(waits == 1 && wait_timeout == NAP_WAIT_MS && !shutdowns);
        break;
    default: return 2;
    }
#endif
    return 0;
}
