"""Execute real C3 lazy/virtualized menus and unchanged eager S3 menus."""

import os
from pathlib import Path
import re
import shlex
import subprocess
import unittest

import test_muse_locale as fixtures

ROOT = Path(__file__).resolve().parents[1]
MUSE = ROOT / "components/muse"

MENU_PLATFORM = r'''
#include "muse_menu.h"
#define ESP_LOGI(tag, ...) ((void)(tag))
#define pdTRUE 1
const lv_font_t lv_font_montserrat_12 = { (void *)1, 12, NULL };
const lv_font_t lv_font_montserrat_14 = { (void *)1, 14, NULL };
const lv_font_t lv_font_unscii_8 = { (void *)1, 8, NULL };
typedef struct { uint8_t bytes[8]; unsigned count, head; } menu_queue_t;
typedef menu_queue_t *QueueHandle_t;
static menu_queue_t keys;
static unsigned queue_creates;
static QueueHandle_t xQueueCreate(unsigned n, unsigned size)
{ CHECK(n == 8 && size == 1); queue_creates++; return &keys; }
static int xQueueSend(QueueHandle_t q, const void *data, unsigned wait)
{ CHECK(q && !wait); if (q->count == 8) return 0; q->bytes[(q->head + q->count++) % 8] = *(const uint8_t *)data; return pdTRUE; }
static int xQueueReceive(QueueHandle_t q, void *out, unsigned wait)
{ CHECK(q && !wait); if (!q->count) return 0; *(uint8_t *)out = q->bytes[q->head]; q->head = (q->head + 1) % 8; q->count--; return pdTRUE; }
#if CONFIG_MUSE_DEVICE_CONFIG
static esp_err_t portal_https_error;
esp_err_t muse_portal_https_error(void) { return portal_https_error; }
#endif
#if CONFIG_MUSE_BOARD_AI_PASSPORT && CONFIG_MUSE_PROXY
bool muse_proxy_on(void) { return proxy.on; }
esp_err_t muse_proxy_toggle(void) {
    muse_proxy_config_t copy = proxy; copy.on = !copy.on;
    return muse_proxy_set_config(&copy);
}
static void muse_socks5_clear(void *data, size_t n) { memset(data, 0, n); }
#endif
'''

CASES = r'''
static float now = 1;
static size_t live_objects(void)
{
    size_t live = 0;
    for (size_t i = 0; i < object_count; i++) if (objects[i]->alive) live++;
    return live;
}
static void press(muse_menu_key_t key)
{ muse_menu_key(key); now += .1f; CHECK(muse_menu_tick(now)); }
static void choose(int item)
{ s_sel = item; refresh(); press(MUSE_MENU_SELECT); }
static int physical_index(int item)
{
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    CHECK(item >= s_first && item < s_first + s_visible_rows);
    return item - s_first;
#else
    return item;
#endif
}
static lv_obj_t *item_name(int item) { return s_names[physical_index(item)]; }
static void check_rows(void)
{
    CHECK(s_view == VIEW_LIST);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    CHECK(s_visible_rows == 6 && s_list->child_count == 6);
    int expected_first = s_sel - 2;
    if (expected_first < 0) expected_first = 0;
    if (expected_first > ITEM_COUNT - s_visible_rows) expected_first = ITEM_COUNT - s_visible_rows;
    CHECK(s_first == expected_first);
    CHECK(s_list->child_count < ITEM_COUNT);
    int rows = s_visible_rows;
#else
    CHECK(s_list->child_count == ITEM_COUNT);
    int rows = ITEM_COUNT;
#endif
    unsigned selected = 0;
    for (int i = 0; i < rows; i++) {
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        int item = s_first + i;
#else
        int item = i;
#endif
        CHECK(s_rows[i]->child_count == 2); /* row + name + value, no hidden logical rows */
        CHECK(!strcmp(lv_label_get_text(s_names[i]), L(ITEM_NAMES[item])));
        CHECK(s_names[i]->text_color == (item == ITEM_POWER ? COLOR_DANGER : COLOR_TEXT));
        CHECK(s_rows[i]->bg_opa == (item == s_sel ? LV_OPA_COVER : LV_OPA_TRANSP));
        if (s_rows[i]->bg_opa == LV_OPA_COVER) selected++;
        char expected[384]; value_text(item, expected, sizeof(expected));
        CHECK(!strcmp(lv_label_get_text(s_values[i]), expected));
    }
    CHECK(selected == 1);
}
static void check_closed(lv_obj_t *parent, size_t eager_live)
{
    CHECK(!muse_menu_is_open() && s_view == VIEW_CLOSED && queue_creates == 1);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    (void)eager_live;
    CHECK(live_objects() == 1 && !parent->child_count);
    CHECK(!s_root && !s_title && !s_list && !s_page && !s_hint_down && !s_hint_select && !s_down_text);
    CHECK(!s_visible_rows && !s_first && !s_sel && s_shown_sel == -1);
    for (int i = 0; i < MENU_ROW_COUNT; i++) CHECK(!s_rows[i] && !s_names[i] && !s_values[i]);
#else
    CHECK(s_root && s_root->alive && (s_root->flags & LV_OBJ_FLAG_HIDDEN));
    CHECK(parent->child_count == 1 && live_objects() == eager_live);
#endif
}
static void lifecycle(lv_obj_t *parent)
{
    size_t open_live = live_objects();
    lv_obj_t *first_root = s_root;
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    /* A closed view must not make rebuild skip deleting its retained widgets. */
    s_view = VIEW_CLOSED;
    s_open = false;
    muse_menu_build(parent, 240, 320);
    CHECK(!first_root->alive && !s_root && queue_creates == 1);
    check_closed(parent, open_live);
    press(MUSE_MENU_SELECT);
    CHECK(s_sel == 0 && s_first == 0);
    check_rows();
    open_live = live_objects();
#endif
    for (int cycle = 0; cycle < 24; cycle++) {
        CHECK(live_objects() == open_live && queue_creates == 1);
#if !CONFIG_MUSE_BOARD_AI_PASSPORT
        CHECK(s_root == first_root);
#else
        (void)first_root;
#endif
        /* Scroll both directions through every logical item, including wrap.
         * A recycled physical row must update its title, value and danger tint. */
        for (int i = 0; i < ITEM_COUNT + 2; i++) { press(MUSE_MENU_DOWN); check_rows(); }
        for (int i = 0; i < ITEM_COUNT + 2; i++) { press(MUSE_MENU_UP); check_rows(); }
        lv_obj_t *old_root = s_root;
        if (cycle & 1) {
            muse_menu_key(MUSE_MENU_BACK); now += .1f;
            CHECK(!muse_menu_tick(now));
        } else muse_menu_close();
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        CHECK(!old_root->alive);
#else
        CHECK(old_root->alive);
#endif
        check_closed(parent, open_live);
        press(MUSE_MENU_SELECT); /* root NULL on C3, queue still dispatches */
        CHECK(s_sel == 0 && s_first == 0); check_rows();
    }
    now += IDLE_CLOSE_S + .1f;
    CHECK(!muse_menu_tick(now));
    check_closed(parent, open_live);
    /* Close/reopen in a single queue drain cannot refresh a freed root. */
    muse_menu_key(MUSE_MENU_SELECT); muse_menu_key(MUSE_MENU_BACK); muse_menu_key(MUSE_MENU_DOWN);
    now += .1f; CHECK(muse_menu_tick(now)); check_rows();
    CHECK(live_objects() == open_live && queue_creates == 1);
    choose(ITEM_RESET); CHECK(s_view == VIEW_RESET);
    press(MUSE_MENU_UP); CHECK(s_view == VIEW_LIST && !reset_requests);
    choose(ITEM_POWER); CHECK(s_view == VIEW_POWER);
    press(MUSE_MENU_DOWN); CHECK(s_view == VIEW_LIST && !power_requests);
    choose(ITEM_RESET); muse_menu_key(MUSE_MENU_SELECT); now += .1f;
    CHECK(!muse_menu_tick(now) && reset_requests == 1); check_closed(parent, open_live);
    press(MUSE_MENU_UP); choose(ITEM_POWER); muse_menu_key(MUSE_MENU_SELECT); now += .1f;
    CHECK(!muse_menu_tick(now) && power_requests == 1); check_closed(parent, open_live);
    press(MUSE_MENU_DOWN);
}
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    board.width = 240; board.height = 320; board.round = false;
    board.talk_button = "ok"; board.aux_button = "down";
    muse_state_init();
    CHECK(!muse_menu_tick(0));
    lv_obj_t *parent = lv_obj_create(NULL);
    muse_menu_build(parent, 240, 320);
    CHECK(!muse_menu_is_open() && queue_creates == 1);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    CHECK(!s_root && live_objects() == 1 && !parent->child_count);
#else
    CHECK(s_root && live_objects() > 1);
#endif
    press(MUSE_MENU_UP);
    CHECK(muse_menu_is_open() && s_view == VIEW_LIST && s_sel == 0);
    press(MUSE_MENU_UP); CHECK(s_sel == ITEM_COUNT - 1); check_rows();
    press(MUSE_MENU_DOWN); CHECK(s_sel == 0); check_rows();
    if (!strcmp(argv[1], "lifecycle")) lifecycle(parent);
#if CONFIG_MUSE_BOARD_AI_PASSPORT && CONFIG_MUSE_PROXY
    else if (!strcmp(argv[1], "proxy")) {
        CHECK(!strcmp(L(ITEM_NAMES[ITEM_PHONE]), "Muse setup"));
        config.chinese = true;
        CHECK(!strcmp(L(ITEM_NAMES[ITEM_PHONE]), "Muse 配置"));
        config.chinese = false;
        strcpy(proxy.host, "saved.proxy"); proxy.port = 1082;
        strcpy(proxy.username, "private-user"); strcpy(proxy.password, "private-password"); proxy.auth = true;
        choose(ITEM_PROXY);
        CHECK(s_view == VIEW_PROXY && strstr(lv_label_get_text(s_page), "saved.proxy"));
        CHECK(strstr(lv_label_get_text(s_page), "1082") && strstr(lv_label_get_text(s_page), "Configured"));
        CHECK(!strstr(lv_label_get_text(s_page), "private-user") && !strstr(lv_label_get_text(s_page), "private-password"));
        CHECK(!proxy.on); press(MUSE_MENU_SELECT); CHECK(proxy.on);
        CHECK(!strcmp(lv_label_get_text(s_hint_select), "Turn off"));
        // An external Portal save changes the live record while this page is open.
        strcpy(proxy.host, "web-updated.proxy"); proxy.port = 2345;
        now += .3f; CHECK(muse_menu_tick(now));
        CHECK(strstr(lv_label_get_text(s_page), "web-updated.proxy") && strstr(lv_label_get_text(s_page), "2345"));
        press(MUSE_MENU_SELECT); CHECK(!proxy.on && proxy.auth && !strcmp(proxy.password, "private-password"));
        proxy_fail = true; press(MUSE_MENU_SELECT);
        CHECK(!proxy.on && strstr(lv_label_get_text(s_page), "Save failed"));
        proxy_fail = false;
        press(MUSE_MENU_DOWN); CHECK(s_view == VIEW_LIST); check_rows();
        CHECK(!strcmp(lv_label_get_text(s_values[physical_index(ITEM_PROXY)]), "Off"));
    }
#endif
#if CONFIG_MUSE_DEVICE_CONFIG
    else if (!strcmp(argv[1], "locale")) {
        CHECK(!strcmp(lv_label_get_text(item_name(ITEM_LANGUAGE)), "Language"));
        CHECK(item_name(ITEM_LANGUAGE)->font->fallback == &muse_font_cjk_16);
        CHECK(s_page->font->line_height == 16 && s_page->font->fallback == &muse_font_cjk_16);
        muse_device_config_t before = config;
        choose(ITEM_LANGUAGE);
        CHECK(config.chinese && !strcmp(lv_label_get_text(item_name(ITEM_LANGUAGE)), "语言"));
        CHECK(!strcmp(lv_label_get_text(s_title), "菜单"));
        CHECK(config.extras == before.extras && config.version == before.version &&
              !memcmp(config.actions, before.actions, sizeof(config.actions)));
#if CONFIG_MUSE_QWEN_TTS
        bool old_enabled = config.tts_enabled, old_mode = config.triggered;
        choose(ITEM_READ_ALOUD); CHECK(config.tts_enabled != old_enabled);
        choose(ITEM_TTS_MODE); CHECK(config.triggered != old_mode && config.tts_enabled != old_enabled);
#endif
        config.chinese = false;
        s_sel = ITEM_LANGUAGE; now += .3f; CHECK(muse_menu_tick(now)); check_rows();
        CHECK(!strcmp(lv_label_get_text(item_name(ITEM_LANGUAGE)), "Language"));
        CHECK(!strcmp(lv_label_get_text(s_hint_select), "Change"));
#if CONFIG_MUSE_QWEN_TTS && CONFIG_MUSE_BOARD_AI_PASSPORT
        choose(ITEM_TTS_LIMIT);
        CHECK(s_view == VIEW_TTS_INFO && strstr(lv_label_get_text(s_page), "64"));
        press(MUSE_MENU_SELECT); CHECK(s_view == VIEW_LIST); check_rows();
#endif
        config_fail = true; choose(ITEM_LANGUAGE); CHECK(!config.chinese);
        char text[MUSE_CAPTION_MAX]; uint32_t version = UINT32_MAX;
        CHECK(muse_state_caption(text, sizeof(text), &version) && !strcmp(text, "Save failed"));
    } else {
        CHECK(!strcmp(argv[1], "portal"));
        portal_fail = true; choose(ITEM_PORTAL);
        CHECK(s_view == VIEW_PORTAL && !portal_active && strstr(lv_label_get_text(s_page), "Portal busy"));
        portal_fail = false; press(MUSE_MENU_SELECT);
        CHECK(portal_active && strstr(lv_label_get_text(s_page), "https://192.168.4.2/"));
        CHECK(strstr(lv_label_get_text(s_page), "123456") && strstr(lv_label_get_text(s_page), "60 s"));
#if CONFIG_MUSE_BOARD_AI_PASSPORT
        portal_preparing = true;
        now += 31; CHECK(muse_menu_tick(now));
        CHECK(!strstr(lv_label_get_text(s_page), "https://") && !strstr(lv_label_get_text(s_page), "123456"));
        CHECK(strstr(lv_label_get_text(s_page), "Preparing HTTPS"));
        portal_https_error = ESP_ERR_NO_MEM;
        now += .3f; CHECK(muse_menu_tick(now));
        CHECK(strstr(lv_label_get_text(s_page), "HTTPS needs more memory"));
        CHECK(!strstr(lv_label_get_text(s_page), "BLE ready"));
        config.chinese = true; now += .3f; CHECK(muse_menu_tick(now));
        CHECK(strstr(lv_label_get_text(s_page), "所需内存"));
        portal_https_error = ESP_OK; portal_preparing = false;
        s_last_key = now;
#endif
        portal_remaining = 17; config.chinese = true;
        now += .3f; CHECK(muse_menu_tick(now));
        CHECK(!strcmp(lv_label_get_text(s_title), "配置平台"));
        CHECK(strstr(lv_label_get_text(s_page), "17 秒") && strstr(lv_label_get_text(s_page), "就绪"));
        wifi.state = MUSE_WIFI_OFF; now += .3f; CHECK(muse_menu_tick(now));
        CHECK(!strstr(lv_label_get_text(s_page), "192.168.4.2") && strstr(lv_label_get_text(s_page), "等待网络"));
        press(MUSE_MENU_SELECT); CHECK(!portal_active && !strstr(lv_label_get_text(s_page), "123456"));
        press(MUSE_MENU_DOWN); CHECK(s_view == VIEW_LIST); check_rows();
        choose(ITEM_RESET); CHECK(s_view == VIEW_RESET);
        press(MUSE_MENU_UP); CHECK(s_view == VIEW_LIST); check_rows();
    }
#else
    else CHECK(false);
#endif
    size_t open_live = live_objects();
    muse_menu_close(); check_closed(parent, open_live);
    for (size_t i = 0; i < object_count; i++) free(objects[i]);
    return 0;
}
'''


class MuseMenuTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        fixtures.MuseLocaleTest.setUpClass.__func__(cls)
        out = Path(cls.tmp.name)
        source = (MUSE / "muse_menu.c").read_text()
        header = (out / "lvgl.h").read_text().replace(
            "int value, kind, max_length;", "int value, kind, max_length, bg_opa, text_color;"
        )
        extra = r'''
LV_FONT_DECLARE(lv_font_montserrat_12)
LV_FONT_DECLARE(lv_font_montserrat_14)
LV_FONT_DECLARE(lv_font_unscii_8)
#define lv_color_black() 0
#undef lv_obj_set_style_bg_opa
static void lv_obj_set_style_bg_opa(lv_obj_t *o, int value, int part)
{ valid(o); (void)part; o->bg_opa = value; }
#undef lv_obj_set_style_text_color
static void lv_obj_set_style_text_color(lv_obj_t *o, int value, int part)
{ valid(o); (void)part; o->text_color = value; }
static void lv_obj_delete(lv_obj_t *o)
{
    valid(o);
    if (o->parent) {
        lv_obj_t *p = o->parent; unsigned i = 0;
        while (i < p->child_count && p->children[i] != o) i++;
        CHECK(i < p->child_count);
        memmove(&p->children[i], &p->children[i + 1], (p->child_count - i - 1) * sizeof(p->children[0]));
        p->child_count--;
    }
    dead_tree(o);
}
'''
        for i, constant in enumerate(sorted(set(re.findall(r"\bLV_[A-Z0-9_]+\b", source)))):
            if re.search(rf"\b{constant}\b", header + extra):
                continue
            value = f'"<{constant}>"' if constant.startswith("LV_SYMBOL_") else str(100 + i)
            extra += f"#define {constant} {value}\n"
        for function in sorted(set(re.findall(r"\b(lv_\w+)\s*\(", source))):
            if not re.search(rf"\b{function}\b", header + extra):
                extra += f"#define {function}(...) fake_style(__VA_ARGS__)\n"
        (out / "lvgl.h").write_text(header + extra)
        (out / "esp_err.h").write_text("#pragma once\ntypedef int esp_err_t;\n#define ESP_OK 0\n#define ESP_FAIL -1\n#define ESP_ERR_NO_MEM 0x101\n#define ESP_ERR_TIMEOUT 0x107\n#define ESP_ERR_INVALID_ARG 0x102\n")
        platform = "static _Bool __attribute__((unused)) portal_preparing;\nstatic unsigned reset_requests, power_requests;\n" + fixtures.PLATFORM.replace(
            "bool muse_portal_ready(void) { return portal_active; }",
            "bool muse_portal_ready(void) { return portal_active && !portal_preparing && wifi.state == MUSE_WIFI_CONNECTED; }",
        ).replace("void muse_link_reset_setup(void) {}", "void muse_link_reset_setup(void) { reset_requests++; }")
        platform = platform.replace("void muse_input_request_power_off(void) {}", "void muse_input_request_power_off(void) { power_requests++; }")
        generated = out / "menu.c"
        generated.write_text(platform + MENU_PLATFORM + re.sub(r"^#include .*?$", "", source, flags=re.MULTILINE) + CASES)
        cls.menu_binaries = {}
        for profile, passport, base, qwen in (("c3", 1, 1, 1), ("c3-base", 1, 1, 0), ("s3", 0, 1, 1), ("legacy", 0, 0, 0)):
            binary = out / f"menu-{profile}"
            args = [*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
                    "-fsanitize=address,undefined", "-fno-omit-frame-pointer",
                    f"-DCONFIG_MUSE_DEVICE_CONFIG={base}", f"-DCONFIG_MUSE_BOARD_AI_PASSPORT={passport}", f"-DCONFIG_MUSE_QWEN_TTS={qwen}",
                    "-DCONFIG_MUSE_DIY=0", "-DCONFIG_MUSE_PROXY=1", f"-DCONFIG_MUSE_CJK_FONT={base}",
                    "-I", str(out), "-I", str(ROOT / "tests"), "-I", str(MUSE), "-I", str(ROOT / "components/muse_proxy"),
                    str(generated), str(MUSE / "muse_locale.c"), str(MUSE / "muse_state.c"), str(MUSE / "muse_text.c"), "-o", str(binary)]
            proc = subprocess.run(args, text=True, capture_output=True)
            if proc.returncode:
                raise AssertionError(proc.stdout + proc.stderr)
            cls.menu_binaries[profile] = binary

    def run_case(self, profile, case):
        proc = subprocess.run([str(self.menu_binaries[profile]), case], capture_output=True, text=True, timeout=10)
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_c3_closed_menu_has_no_widgets_and_reopens_without_queue_or_object_leaks(self):
        for profile in ("c3", "c3-base"):
            with self.subTest(profile=profile):
                self.run_case(profile, "lifecycle")

    def test_c3_proxy_page_reads_live_settings_toggles_and_hides_credentials(self):
        for profile in ("c3", "c3-base"):
            with self.subTest(profile=profile):
                self.run_case(profile, "proxy")

    def test_three_button_navigation_local_language_and_live_portal_refresh(self):
        for profile in ("c3", "c3-base", "s3"):
            for case in ("locale", "portal"):
                with self.subTest(profile=profile, case=case):
                    self.run_case(profile, case)

    def test_non_c3_retains_eager_full_list_and_hidden_widgets_on_close(self):
        for profile in ("s3", "legacy"):
            with self.subTest(profile=profile):
                self.run_case(profile, "lifecycle")


if __name__ == "__main__":
    unittest.main()
