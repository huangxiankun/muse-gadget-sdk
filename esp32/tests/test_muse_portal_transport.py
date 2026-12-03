"""Exercise actual HTTPS configuration/route registration, not a start_http fake."""
import os
from pathlib import Path
import shlex
import subprocess
import tempfile
import unittest

from test_link_ble_lifecycle_contract import _function_body

ROOT = Path(__file__).resolve().parents[1]


class PortalHttpsTransportTests(unittest.TestCase):
    def test_normal_server_start_routes_headers_and_cleanup_on_both_boards(self):
        portal = (ROOT / "components/muse/muse_portal.c").read_text()
        platform = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <pthread.h>
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define MALLOC_CAP_INTERNAL 1
#define MALLOC_CAP_8BIT 2
#define PORTAL_HTTPS_FREE_MIN (48 * 1024)
#define PORTAL_HTTPS_BLOCK_MIN (16 * 1024)
#define PORTAL_SCRIPT_CSP_HASH "'sha256-test-script'"
#define PORTAL_STYLE_CSP_HASH "'sha256-test-style'"
#define ESP_LOGI(tag, ...) ((void)(tag))
#define ESP_LOGE(tag, ...) ((void)(tag))
#define HTTP_GET 0
#define HTTP_POST 1
typedef int esp_err_t;
typedef void *httpd_handle_t;
typedef struct { int unused; } httpd_req_t;
typedef struct {
    const char *uri; int method; esp_err_t (*handler)(httpd_req_t *);
} httpd_uri_t;
typedef struct {
    struct { unsigned max_open_sockets, backlog_conn, max_uri_handlers, stack_size;
        unsigned recv_wait_timeout, send_wait_timeout; bool lru_purge_enable; } httpd;
    const uint8_t *servercert, *prvtkey_pem;
    size_t servercert_len, prvtkey_len;
    unsigned tls_handshake_timeout_ms;
    void (*user_cb)(void *);
} httpd_ssl_config_t;
#define HTTPD_SSL_CONFIG_DEFAULT() ((httpd_ssl_config_t){0})
static pthread_mutex_t s_http_lock = PTHREAD_MUTEX_INITIALIZER;
static httpd_handle_t s_http;
static const char *TAG = "portal";
static size_t free_heap = 128 * 1024, largest_heap = 64 * 1024;
static unsigned starts, stops, routes, fail_route;
static esp_err_t start_error;
static httpd_ssl_config_t actual;
static const char *csp;
static const char *paths[4];
static int methods[4];
static esp_err_t asset(httpd_req_t *req) { (void)req; return ESP_OK; }
static esp_err_t api(httpd_req_t *req) { (void)req; return ESP_OK; }
#if CONFIG_MUSE_BOARD_AI_PASSPORT
static size_t heap_caps_get_free_size(unsigned caps) { (void)caps; return free_heap; }
static size_t heap_caps_get_largest_free_block(unsigned caps) { (void)caps; return largest_heap; }
static void portal_heap(const char *stage) { (void)stage; }
static void portal_tls_event(void *event) { (void)event; }
#endif
static esp_err_t httpd_resp_set_hdr(httpd_req_t *req, const char *key, const char *value) {
    (void)req;
    if (!strcmp(key, "Content-Security-Policy")) csp = value;
    return ESP_OK;
}
static esp_err_t httpd_ssl_start(httpd_handle_t *handle, const httpd_ssl_config_t *config) {
    actual = *config; starts++;
    if (start_error) return start_error;
    *handle = (void *)1; return ESP_OK;
}
static esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *route) {
    assert(handle); paths[routes] = route->uri; methods[routes] = route->method; routes++;
    return fail_route == routes ? ESP_FAIL : ESP_OK;
}
static esp_err_t httpd_ssl_stop(httpd_handle_t handle) { assert(handle); stops++; return ESP_OK; }
__asm__(".globl _binary_portal_cert_pem_start\n"
        "_binary_portal_cert_pem_start:\n.ascii \"test-cert\"\n"
        ".globl _binary_portal_cert_pem_end\n_binary_portal_cert_pem_end:\n"
        ".globl _binary_portal_key_pem_start\n_binary_portal_key_pem_start:\n.ascii \"test-key\"\n"
        ".globl _binary_portal_key_pem_end\n_binary_portal_key_pem_end:\n");
'''
        for signature in ("static void headers(httpd_req_t *req)",
                          "static esp_err_t start_http(void)",
                          "static void stop_http(void)"):
            platform += signature + " {" + _function_body(portal, signature + "\n{") + "}\n"
        platform += r'''
int main(void) {
    httpd_req_t req = {0}; headers(&req);
    assert(csp && strstr(csp, "frame-ancestors 'none'") && !strstr(csp, "unsafe-inline"));
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    assert(strstr(csp, PORTAL_SCRIPT_CSP_HASH) && strstr(csp, PORTAL_STYLE_CSP_HASH));
    free_heap = PORTAL_HTTPS_FREE_MIN - 1;
    assert(start_http() == ESP_ERR_NO_MEM && !s_http && !starts);
    free_heap = 128 * 1024;
#endif
    assert(start_http() == ESP_OK && s_http && starts == 1);
    assert(actual.servercert && actual.prvtkey_pem && actual.servercert_len == 9 && actual.prvtkey_len == 8);
    assert(actual.httpd.stack_size == 10240 && actual.tls_handshake_timeout_ms == 3000);
    assert(actual.httpd.lru_purge_enable && actual.httpd.recv_wait_timeout == 3);
    assert(!strcmp(paths[0], "/") && methods[0] == HTTP_GET);
#if CONFIG_MUSE_BOARD_AI_PASSPORT
    assert(routes == 2 && actual.httpd.max_open_sockets == 1 && actual.httpd.backlog_conn == 1);
    assert(actual.httpd.max_uri_handlers == 2 && actual.user_cb);
    assert(!strcmp(paths[1], "/api") && methods[1] == HTTP_POST);
#else
    assert(routes == 4 && actual.httpd.max_open_sockets == 4);
    assert(!strcmp(paths[1], "/portal.js") && !strcmp(paths[2], "/portal.css"));
    assert(!strcmp(paths[3], "/api") && methods[3] == HTTP_POST);
#endif
    assert(start_http() == ESP_OK && starts == 1);
    stop_http(); assert(!s_http && stops == 1);
    routes = 0; fail_route = 2;
    assert(start_http() == ESP_FAIL && !s_http && stops == 2);
    fail_route = 0; routes = 0; start_error = ESP_FAIL;
    assert(start_http() == ESP_FAIL && !s_http);
    (void)free_heap; (void)largest_heap;
}
'''
        for passport in (0, 1):
            with self.subTest(passport=passport), tempfile.TemporaryDirectory() as tmp:
                source, binary = Path(tmp) / "https.c", Path(tmp) / "https"
                source.write_text(platform)
                result = subprocess.run([*shlex.split(os.environ.get("CC", "cc")), "-std=gnu11", "-pthread",
                                         "-Wall", "-Wextra", "-Werror", f"-DCONFIG_MUSE_BOARD_AI_PASSPORT={passport}",
                                         str(source), "-o", str(binary)], capture_output=True, text=True)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
                result = subprocess.run([str(binary)], capture_output=True, text=True, timeout=5)
                self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


if __name__ == "__main__":
    unittest.main()
