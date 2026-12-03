/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0. */
#include "muse_socks5_fakes.h"
#include "muse_socks5.h"
#include <assert.h>
#include <stdlib.h>
#include <string.h>

static unsigned config_clears;
static void checked_clear(void *data, size_t size)
{
    muse_socks5_clear(data, size);
    const uint8_t *bytes = data;
    for (size_t i = 0; i < size; i++) assert(!bytes[i]);
    config_clears++;
}
#define muse_socks5_clear checked_clear
#include "muse_proxy.c"
#undef muse_socks5_clear

static muse_proxy_config_t stored, pending, legacy, replacement;
static bool have_blob, have_legacy, staged, change_at_dns;
static int open_error, set_error, commit_error, blob_error;
static size_t stored_size = sizeof(stored);
static unsigned legacy_reads, commits, closes, lookups;
unsigned tls_calls, direct_tls_calls;
static uint8_t tx[1024], rx[1024];
static size_t tx_n, rx_n, rx_at;
static int network_error;
static char resolved_host[64], resolved_port[6];

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    assert(!strcmp(ns, "muse_proxy"));
    if (mode == NVS_READWRITE && open_error) return open_error;
    *out = 1;
    return ESP_OK;
}
void nvs_close(nvs_handle_t h) { assert(h == 1); staged = false; }
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    assert(h == 1 && !strcmp(key, "config_v1"));
    if (blob_error) return blob_error;
    if (!have_blob) return ESP_ERR_NVS_NOT_FOUND;
    if (*len < stored_size) { *len = stored_size; return ESP_ERR_NVS_INVALID_LENGTH; }
    memcpy(out, &stored, stored_size);
    *len = stored_size;
    return ESP_OK;
}
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out)
{
    assert(h == 1);
    legacy_reads++;
    if (!have_legacy) return ESP_ERR_NVS_NOT_FOUND;
    if (!strcmp(key, "on")) *out = legacy.on;
    else { assert(!strcmp(key, "auth")); *out = legacy.auth; }
    return ESP_OK;
}
esp_err_t nvs_get_u16(nvs_handle_t h, const char *key, uint16_t *out)
{
    assert(h == 1 && !strcmp(key, "port"));
    legacy_reads++;
    if (!have_legacy) return ESP_ERR_NVS_NOT_FOUND;
    *out = legacy.port;
    return ESP_OK;
}
esp_err_t nvs_get_str(nvs_handle_t h, const char *key, char *out, size_t *len)
{
    assert(h == 1);
    legacy_reads++;
    if (!have_legacy) return ESP_ERR_NVS_NOT_FOUND;
    const char *value = !strcmp(key, "host") ? legacy.host :
                        !strcmp(key, "username") ? legacy.username : legacy.password;
    size_t need = strlen(value) + 1;
    if (*len < need) { *len = need; return ESP_ERR_NVS_INVALID_LENGTH; }
    memcpy(out, value, need);
    *len = need;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *value, size_t len)
{
    assert(h == 1 && !strcmp(key, "config_v1") && len == sizeof(pending));
    if (set_error) return set_error;
    memcpy(&pending, value, len);
    staged = true;
    return ESP_OK;
}
esp_err_t nvs_commit(nvs_handle_t h)
{
    assert(h == 1 && staged);
    if (commit_error) return commit_error;
    stored = pending;
    have_blob = true;
    stored_size = sizeof(stored);
    commits++;
    return ESP_OK;
}
const char *esp_err_to_name(esp_err_t err) { (void)err; return "fake error"; }

int fake_getaddrinfo(const char *host, const char *port, const struct addrinfo *hints,
                     struct addrinfo **out)
{
    static struct sockaddr addr;
    static struct addrinfo result;
    assert(hints->ai_family == AF_INET);
    lookups++;
    strlcpy(resolved_host, host, sizeof(resolved_host));
    strlcpy(resolved_port, port, sizeof(resolved_port));
    if (change_at_dns) {
        change_at_dns = false;
        assert(muse_proxy_set_config(&replacement) == ESP_OK);
    }
    if (network_error == 1) return -1;
    result.ai_family = AF_INET;
    result.ai_socktype = SOCK_STREAM;
    result.ai_addr = &addr;
    result.ai_addrlen = sizeof(addr);
    *out = &result;
    return 0;
}
void fake_freeaddrinfo(struct addrinfo *p) { assert(p); }
int fake_socket(int family, int type, int proto)
{
    (void)proto; assert(family == AF_INET && type == SOCK_STREAM);
    return network_error == 2 ? -1 : 42;
}
int fake_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    assert(fd == 42 && addr && len);
    return network_error == 3 ? -1 : 0;
}
int fake_fcntl(int fd, int cmd, ...) { assert(fd == 42); (void)cmd; return 0; }
int fake_setsockopt(int fd, int level, int key, const void *value, socklen_t len)
{
    assert(fd == 42 && level == SOL_SOCKET && value && len); (void)key; return 0;
}
int fake_getsockopt(int fd, int level, int key, void *value, socklen_t *len)
{
    assert(fd == 42 && level == SOL_SOCKET && key == SO_ERROR && *len == sizeof(int));
    *(int *)value = 0; return 0;
}
ssize_t fake_send(int fd, const void *data, size_t len, int flags)
{
    assert(fd == 42 && !flags);
    if (network_error == 4) return -1;
    size_t n = len > 2 ? 2 : len; /* Exercise production partial-write loops. */
    assert(tx_n + n <= sizeof(tx));
    memcpy(tx + tx_n, data, n); tx_n += n;
    return (ssize_t)n;
}
ssize_t fake_recv(int fd, void *data, size_t len, int flags)
{
    assert(fd == 42 && !flags && len);
    if (network_error == 5 || rx_at == rx_n) return 0;
    *(uint8_t *)data = rx[rx_at++]; /* Also exercise partial reads. */
    return 1;
}
int fake_close(int fd) { assert(fd == 42); closes++; return 0; }
int fake_select(int n, fd_set *r, fd_set *w, fd_set *e, struct timeval *t)
{
    (void)n; (void)r; (void)w; (void)e; (void)t; return 1;
}

static muse_proxy_config_t authenticated(void)
{
    muse_proxy_config_t c = {.on = true, .host = "old.proxy", .port = 1080,
                             .auth = true, .username = "alice", .password = "secret"};
    return c;
}
static void equal_config(const muse_proxy_config_t *a, const muse_proxy_config_t *b)
{
    assert(a->on == b->on && a->port == b->port && a->auth == b->auth);
    assert(!strcmp(a->host, b->host) && !strcmp(a->username, b->username) &&
           !strcmp(a->password, b->password));
}
static void restart_config(void)
{
    s_once = (pthread_once_t)PTHREAD_ONCE_INIT;
    muse_socks5_clear(&s, sizeof(s));
    strlcpy(s.host, DEFAULT_HOST, sizeof(s.host));
    s.port = DEFAULT_PORT;
    muse_proxy_get_config(NULL);
}
static void replies(void)
{
    const uint8_t bytes[] = {5, 2, 1, 0, 5, 0, 0, 1, 127, 0, 0, 1, 0, 80};
    memcpy(rx, bytes, sizeof(bytes)); rx_n = sizeof(bytes);
    rx_at = tx_n = closes = lookups = 0;
}
static void check_snapshot(int kind)
{
    muse_proxy_config_t c = authenticated();
    assert(muse_proxy_set_config(&c) == ESP_OK);
    replacement = c;
    strlcpy(replacement.host, "new.proxy", sizeof(replacement.host));
    replacement.port = 9999;
    replacement.auth = replacement.on = false;
    strlcpy(replacement.username, "bob", sizeof(replacement.username));
    change_at_dns = true;
    replies();
    unsigned cleared = config_clears;
    if (kind == 0) assert(muse_proxy_socks5_connect("target.example", 443, 100) == 42);
    else if (kind == 1) {
        esp_tls_t tls = {.fd = -1};
        assert(muse_proxy_tls_connect("target.example", 14, 443, NULL, &tls) == 1);
        assert(tls.fd == 42 && tls_calls == 1 && !direct_tls_calls);
    } else {
        pt_ctx_t ctx = {.fd = -1};
        struct fake_transport t = {.ctx = &ctx};
        assert(pt_connect(&t, "target.example", 443, 100) == 42);
    }
    const uint8_t auth[] = {5, 1, 2, 1, 5, 'a', 'l', 'i', 'c', 'e', 6, 's', 'e', 'c', 'r', 'e', 't'};
    assert(tx_n > sizeof(auth) && !memcmp(tx, auth, sizeof(auth)));
    assert(!strcmp(resolved_host, "old.proxy") && !strcmp(resolved_port, "1080"));
    assert(lookups == 1 && !closes && config_clears > cleared);
    muse_proxy_get_config(&c); equal_config(&c, &replacement);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    int mode = atoi(argv[1]);
    muse_proxy_config_t c = authenticated(), out;
    if (mode == 0) { /* New records take precedence over stale legacy keys. */
        stored = c; have_blob = have_legacy = true;
        legacy.on = true; strlcpy(legacy.host, "stale", sizeof(legacy.host)); legacy.port = 8888;
        muse_proxy_get_config(&out); equal_config(&c, &out); assert(!legacy_reads);
    } else if (mode == 1) {
        have_legacy = true; legacy = c;
        muse_proxy_get_config(&out); equal_config(&c, &out); assert(legacy_reads == 6);
        muse_proxy_set_port(7777); c.port = 7777;
        restart_config(); muse_proxy_get_config(&out); equal_config(&c, &out);
    } else if (mode == 2) {
        assert(muse_proxy_set_config(&c) == ESP_OK);
        muse_proxy_set_host("updated.proxy"); strlcpy(c.host, "updated.proxy", sizeof(c.host));
        muse_proxy_set_port(2222); c.port = 2222;
        muse_proxy_set_on(false); c.on = false;
        equal_config(&c, &stored);
        restart_config(); muse_proxy_get_config(&out); equal_config(&c, &out);
        muse_proxy_set_on(true); c.on = true;
        restart_config(); muse_proxy_get_config(&out); equal_config(&c, &out);
        muse_proxy_set_host(NULL); assert(!muse_proxy_on() && !stored.on && !stored.host[0]);
        muse_proxy_set_on(true); assert(!muse_proxy_on());
        muse_proxy_set_host("restored"); muse_proxy_set_on(true); assert(muse_proxy_on());
        muse_proxy_set_port(0); assert(!muse_proxy_on() && !stored.on && !stored.port);
    } else if (mode == 3) {
        assert(muse_proxy_set_config(&c) == ESP_OK);
        for (int stage = 0; stage < 3; stage++) {
            open_error = stage == 0 ? ESP_FAIL : 0;
            set_error = stage == 1 ? ESP_FAIL : 0;
            commit_error = stage == 2 ? ESP_FAIL : 0;
            replacement = c; replacement.port++;
            assert(muse_proxy_set_config(&replacement) == ESP_FAIL);
            muse_proxy_set_host("unsaved"); muse_proxy_set_port(1); muse_proxy_set_on(false);
            muse_proxy_get_config(&out); equal_config(&c, &out); equal_config(&c, &stored);
        }
        assert(commits == 1);
    } else if (mode == 4) {
        assert(muse_proxy_set_config(&c) == ESP_OK);
        replacement = c; memset(replacement.host, 'x', sizeof(replacement.host));
        assert(muse_proxy_set_config(&replacement) == ESP_ERR_INVALID_ARG);
        replacement = c; memset(replacement.username, 'x', sizeof(replacement.username));
        assert(muse_proxy_set_config(&replacement) == ESP_ERR_INVALID_ARG);
        replacement = c; memset(replacement.password, 'x', sizeof(replacement.password));
        assert(muse_proxy_set_config(&replacement) == ESP_ERR_INVALID_ARG);
        replacement = c; replacement.password[0] = 0;
        assert(muse_proxy_set_config(&replacement) == ESP_ERR_INVALID_ARG);
        replacement = c; replacement.port = 0;
        assert(muse_proxy_set_config(&replacement) == ESP_ERR_INVALID_ARG);
        assert(muse_proxy_set_config(NULL) == ESP_ERR_INVALID_ARG && commits == 1);
    } else if (mode >= 5 && mode <= 7) {
        check_snapshot(mode - 5);
    } else if (mode == 8) {
        assert(muse_proxy_set_config(&c) == ESP_OK);
        for (int kind = 0; kind < 3; kind++) {
            replies(); rx[1] = 0; /* Refuse a no-auth downgrade, never CONNECT or direct. */
            int result;
            if (!kind) result = muse_proxy_socks5_connect("target", 443, 100);
            else if (kind == 1) {
                esp_tls_t tls = {.fd = -1};
                result = muse_proxy_tls_connect("target", 6, 443, NULL, &tls);
            } else {
                pt_ctx_t ctx = {.fd = -1}; struct fake_transport t = {.ctx = &ctx};
                result = pt_connect(&t, "target", 443, 100);
            }
            assert(result == -1 && tx_n == 3 && closes == 1 && lookups == 1 && !tls_calls);
        }
    } else if (mode == 9) {
        assert(muse_proxy_set_config(&c) == ESP_OK);
        for (int stage = 1; stage <= 5; stage++) {
            replies(); network_error = stage;
            unsigned cleared = config_clears;
            assert(muse_proxy_socks5_connect("target", 443, 100) == -1);
            assert(config_clears == cleared + 1 && closes == (stage >= 3 ? 1u : 0u));
        }
        network_error = 0;
        unsigned cleared = config_clears;
        assert(muse_proxy_socks5_connect(NULL, 443, 100) == -1);
        esp_tls_t tls = {.fd = -1};
        assert(muse_proxy_tls_connect("target", -1, 443, NULL, &tls) == -1);
        assert(config_clears == cleared + 2 && !tls_calls);
    } else if (mode == 10) {
        have_blob = have_legacy = true; stored = c; legacy = c; legacy.auth = false;
        stored_size--;
        muse_proxy_get_config(&out); assert(!out.on && !legacy_reads);
        stored_size = sizeof(stored) + 1; restart_config();
        muse_proxy_get_config(&out); assert(!out.on && !legacy_reads);
        stored_size = sizeof(stored); stored.password[0] = 0; restart_config();
        muse_proxy_get_config(&out); assert(!out.on && !legacy_reads);
        stored = c; ((uint8_t *)&stored.auth)[0] = 0xff; restart_config();
        muse_proxy_get_config(&out); assert(!out.on && !legacy_reads);
        stored = c; blob_error = ESP_FAIL; restart_config();
        muse_proxy_get_config(&out); assert(!out.on && !legacy_reads);
    } else if (mode == 11) {
        c.on = false; assert(muse_proxy_set_config(&c) == ESP_OK);
        esp_tls_t tls = {.fd = -1};
        assert(muse_proxy_tls_connect("target", 6, 443, NULL, &tls) == 1);
        assert(direct_tls_calls == 1 && !lookups);
        replies(); assert(muse_proxy_socks5_connect("target", 443, 100) == 42);
    } else if (mode == 12) {
        c.auth = false; assert(muse_proxy_set_config(&c) == ESP_OK);
        replies(); rx[1] = 0; memmove(rx + 2, rx + 4, rx_n - 4); rx_n -= 2;
        assert(muse_proxy_socks5_connect("target", 80, 100) == 42);
        assert(tx[2] == 0 && tx[3] == 5 && tx[4] == 1); /* CONNECT immediately after greeting. */
    } else if (mode == 13) {
        /* Saving discards bytes past string terminators, including old secrets. */
        memset(&c, 0xa5, sizeof(c)); c.on = c.auth = true; c.port = 1080;
        memcpy(c.host, "proxy", 6); memcpy(c.username, "u", 2); memcpy(c.password, "p", 2);
        assert(muse_proxy_set_config(&c) == ESP_OK);
        for (size_t i = 6; i < sizeof(stored.host); i++) assert(!stored.host[i]);
        for (size_t i = 2; i < sizeof(stored.password); i++) assert(!stored.password[i]);
        for (size_t i = 2; i < sizeof(stored.username); i++) assert(!stored.username[i]);
    } else if (mode == 14) {
        assert(muse_proxy_set_config(&c) == ESP_OK);
        replies(); rx[7] = 3; rx[8] = 255;
        memset(rx + 9, 'a', 255); rx[264] = 0; rx[265] = 80; rx_n = 266;
        assert(muse_proxy_socks5_connect("target", 443, 100) == 42 && rx_at == rx_n);
        replies(); rx[6] = 1;
        assert(muse_proxy_socks5_connect("target", 443, 100) == -1 && closes == 1);
        replies(); rx[7] = 3; rx[8] = 0;
        assert(muse_proxy_socks5_connect("target", 443, 100) == -1 && closes == 1);
    } else if (mode == 15) {
        assert(muse_proxy_set_config(&c) == ESP_OK);
        assert(muse_proxy_toggle() == ESP_OK); c.on = false;
        muse_proxy_get_config(&out); equal_config(&c, &out); equal_config(&c, &stored);
        restart_config(); muse_proxy_get_config(&out); equal_config(&c, &out);
        strlcpy(c.host, "latest-web.proxy", sizeof(c.host)); c.port = 2345;
        assert(muse_proxy_set_config(&c) == ESP_OK);
        assert(muse_proxy_toggle() == ESP_OK); c.on = true;
        muse_proxy_get_config(&out); equal_config(&c, &out);
        commit_error = ESP_FAIL;
        assert(muse_proxy_toggle() == ESP_FAIL);
        muse_proxy_get_config(&out); equal_config(&c, &out);
        commit_error = ESP_OK;
        c.on = false; c.host[0] = 0;
        assert(muse_proxy_set_config(&c) == ESP_OK);
        assert(muse_proxy_toggle() == ESP_ERR_INVALID_ARG);
        muse_proxy_get_config(&out); equal_config(&c, &out);
    } else return 2;
    return 0;
}
