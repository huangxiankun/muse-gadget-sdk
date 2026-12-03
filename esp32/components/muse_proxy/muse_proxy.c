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

#include "muse_proxy.h"
#include "muse_socks5.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "nvs.h"

static const char *TAG = "muse_proxy";

#define NVS_NS "muse_proxy"
#define DEFAULT_HOST "172.20.10.1"
#define DEFAULT_PORT 1082
#define DEFAULT_TIMEOUT_MS 15000

static muse_proxy_config_t s = {
    .on = false,
    .host = DEFAULT_HOST,
    .port = DEFAULT_PORT,
};

static pthread_once_t s_once = PTHREAD_ONCE_INIT;
static pthread_mutex_t s_lock = PTHREAD_MUTEX_INITIALIZER;
/* Serialize the complete proxy handshake. Configuration reads use s_lock;
 * this lock is deliberately separate and is not held across NVS/network I/O. */
static pthread_mutex_t s_handshake_lock = PTHREAD_MUTEX_INITIALIZER;

static bool config_valid(const muse_proxy_config_t *config)
{
    return config &&
        ((const uint8_t *)&config->on)[0] <= 1 &&
        ((const uint8_t *)&config->auth)[0] <= 1 &&
        memchr(config->host, 0, sizeof(config->host)) &&
        memchr(config->username, 0, sizeof(config->username)) &&
        memchr(config->password, 0, sizeof(config->password)) &&
        (!config->on || (config->host[0] && config->port)) &&
        (!config->auth || (config->username[0] && config->password[0]));
}

/* Loaded on first use; NVS is up by then (every caller runs after boot). */
static void load(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "no stored config, using default %s:%d", s.host, (int)s.port);
        return;
    }
    muse_proxy_config_t config = { 0 };
    size_t size = sizeof(config);
    esp_err_t err = nvs_get_blob(h, "config_v1", &config, &size);
    if (err != ESP_ERR_NVS_NOT_FOUND) {
        if (err == ESP_OK && size == sizeof(config) && config_valid(&config)) {
            s = config;
        } else {
            /* A damaged new record must not resurrect a legacy no-auth one. */
            ESP_LOGE(TAG, "invalid stored proxy config; proxy disabled");
            s.on = false;
        }
        muse_socks5_clear(&config, sizeof(config));
        nvs_close(h);
        return;
    }
    muse_socks5_clear(&config, sizeof(config));
    uint8_t b;
    if (nvs_get_u8(h, "on", &b) == ESP_OK) {
        s.on = b;
    }
    if (nvs_get_u8(h, "auth", &b) == ESP_OK) s.auth = b;
    size_t credential_n = sizeof(s.username);
    nvs_get_str(h, "username", s.username, &credential_n);
    credential_n = sizeof(s.password);
    nvs_get_str(h, "password", s.password, &credential_n);
    size_t n = sizeof(s.host);
    nvs_get_str(h, "host", s.host, &n);
    uint16_t port;
    if (nvs_get_u16(h, "port", &port) == ESP_OK) {
        s.port = port;
    }
    nvs_close(h);
    if (!config_valid(&s)) {
        s.on = false;
        muse_socks5_clear(s.username, sizeof(s.username));
        muse_socks5_clear(s.password, sizeof(s.password));
    }
    ESP_LOGI(TAG, "socks5 %s: %s:%d", s.on ? "on" : "off", s.host, (int)s.port);
}

static void ensure_loaded(void)
{
    pthread_once(&s_once, load);
}

/* Called with s_lock held. Publish only after the complete record commits. */
static esp_err_t save_config(const muse_proxy_config_t *config)
{
    if (!config_valid(config)) return ESP_ERR_INVALID_ARG;
    muse_proxy_config_t clean = { 0 };
    clean.on = config->on;
    clean.port = config->port;
    clean.auth = config->auth;
    strlcpy(clean.host, config->host, sizeof(clean.host));
    strlcpy(clean.username, config->username, sizeof(clean.username));
    strlcpy(clean.password, config->password, sizeof(clean.password));
    nvs_handle_t h;
    esp_err_t err = nvs_open(NVS_NS, NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_set_blob(h, "config_v1", &clean, sizeof(clean));
        if (err == ESP_OK) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err == ESP_OK) {
        muse_socks5_clear(&s, sizeof(s));
        s = clean;
    }
    muse_socks5_clear(&clean, sizeof(clean));
    return err;
}

void muse_proxy_get_config(muse_proxy_config_t *out)
{
    if (!out) return;
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    *out = s;
    pthread_mutex_unlock(&s_lock);
}

esp_err_t muse_proxy_set_config(const muse_proxy_config_t *config)
{
    if (!config_valid(config)) return ESP_ERR_INVALID_ARG;
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    esp_err_t err = save_config(config);
    pthread_mutex_unlock(&s_lock);
    return err;
}

bool muse_proxy_on(void)
{
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    bool on = s.on && s.host[0] && s.port;
    pthread_mutex_unlock(&s_lock);
    return on;
}

void muse_proxy_host(char out[MUSE_PROXY_HOST_MAX + 1])
{
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    strlcpy(out, s.host, MUSE_PROXY_HOST_MAX + 1);
    pthread_mutex_unlock(&s_lock);
}

uint16_t muse_proxy_port(void)
{
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    uint16_t port = s.port;
    pthread_mutex_unlock(&s_lock);
    return port;
}

void muse_proxy_set_on(bool on)
{
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    muse_proxy_config_t config = s;
    config.on = on && config.host[0] && config.port;
    esp_err_t err = save_config(&config);
    muse_socks5_clear(&config, sizeof(config));
    pthread_mutex_unlock(&s_lock);
    if (err != ESP_OK) ESP_LOGE(TAG, "can't save proxy config (%s)", esp_err_to_name(err));
}

esp_err_t muse_proxy_toggle(void)
{
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    muse_proxy_config_t config = s;
    config.on = !config.on;
    esp_err_t err = save_config(&config);
    muse_socks5_clear(&config, sizeof(config));
    pthread_mutex_unlock(&s_lock);
    return err;
}

void muse_proxy_set_host(const char *host)
{
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    muse_proxy_config_t config = s;
    strlcpy(config.host, host ? host : "", sizeof(config.host));
    if (!config.host[0]) config.on = false;
    esp_err_t err = save_config(&config);
    muse_socks5_clear(&config, sizeof(config));
    pthread_mutex_unlock(&s_lock);
    if (err != ESP_OK) ESP_LOGE(TAG, "can't save proxy config (%s)", esp_err_to_name(err));
}

void muse_proxy_set_port(uint16_t port)
{
    ensure_loaded();
    pthread_mutex_lock(&s_lock);
    muse_proxy_config_t config = s;
    config.port = port;
    if (!port) config.on = false;
    esp_err_t err = save_config(&config);
    muse_socks5_clear(&config, sizeof(config));
    pthread_mutex_unlock(&s_lock);
    if (err != ESP_OK) ESP_LOGE(TAG, "can't save proxy config (%s)", esp_err_to_name(err));
}

/* ---------- SOCKS5 (RFC 1928 / RFC 1929) ---------- */

static bool send_all(int fd, const void *buf, size_t len, int timeout_ms)
{
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    const uint8_t *p = buf;
    while (len) {
        ssize_t n = send(fd, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

static bool recv_all(int fd, void *buf, size_t len, int timeout_ms)
{
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    uint8_t *p = buf;
    while (len) {
        ssize_t n = recv(fd, p, len, 0);
        if (n <= 0) {
            return false;
        }
        p += n;
        len -= (size_t)n;
    }
    return true;
}

typedef struct { int fd; int timeout; } auth_io_t;
static bool auth_write(void *ctx, void *buf, size_t len)
{
    auth_io_t *io = ctx;
    return send_all(io->fd, buf, len, io->timeout);
}
static bool auth_read(void *ctx, void *buf, size_t len)
{
    auth_io_t *io = ctx;
    return recv_all(io->fd, buf, len, io->timeout);
}

static int connect_with_timeout(int fd, const struct sockaddr *addr, socklen_t addrlen,
                                int timeout_ms)
{
    int flags = fcntl(fd, F_GETFL, 0);
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    int r = connect(fd, addr, addrlen);
    if (r != 0 && errno == EINPROGRESS) {
        fd_set wfds;
        FD_ZERO(&wfds);
        FD_SET(fd, &wfds);
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        r = select(fd + 1, NULL, &wfds, NULL, &tv) == 1 ? 0 : -1;
        if (r == 0) {
            int err = 0;
            socklen_t len = sizeof(err);
            getsockopt(fd, SOL_SOCKET, SO_ERROR, &err, &len);
            if (err) {
                errno = err;
                r = -1;
            }
        } else if (r != 0) {
            errno = ETIMEDOUT;
        }
    }
    fcntl(fd, F_SETFL, flags);
    return r;
}

static int socks5_connect_unlocked(const muse_proxy_config_t *config, const char *host,
                                    uint16_t port, int timeout_ms)
{
    if (timeout_ms <= 0) {
        timeout_ms = DEFAULT_TIMEOUT_MS;
    }
    const char *proxy_host = config->host;
    uint16_t proxy_port = config->port;
    if (!proxy_host[0] || !proxy_port || !host || !host[0] || !port) {
        return -1;
    }
    size_t hostlen = strlen(host);
    if (hostlen > 255) {
        return -1;
    }

    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port_str[6];
    snprintf(port_str, sizeof(port_str), "%u", proxy_port);
    if (getaddrinfo(proxy_host, port_str, &hints, &res) != 0 || !res) {
        ESP_LOGW(TAG, "proxy DNS resolve failed for %s", proxy_host);
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0 && connect_with_timeout(fd, res->ai_addr, res->ai_addrlen, timeout_ms) != 0) {
        ESP_LOGW(TAG, "proxy TCP connect failed for %s:%u (errno %d)", proxy_host, proxy_port, errno);
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    if (fd < 0) {
        return -1;
    }

    auth_io_t auth_io = { fd, timeout_ms };
    bool authenticated = muse_socks5_auth(&auth_io, auth_write, auth_read,
                                         config->auth, config->username, config->password);
    if (!authenticated) {
        ESP_LOGW(TAG, "SOCKS5 method negotiation/authentication failed");
        close(fd);
        return -1;
    }

    /* CONNECT, addressed by domain name so the proxy resolves it. */
    uint8_t req[7 + 255];
    size_t n = 0;
    req[n++] = 0x05;   /* version */
    req[n++] = 0x01;   /* CONNECT */
    req[n++] = 0x00;   /* reserved */
    req[n++] = 0x03;   /* domain name */
    req[n++] = (uint8_t)hostlen;
    memcpy(req + n, host, hostlen);
    n += hostlen;
    req[n++] = (uint8_t)(port >> 8);
    req[n++] = (uint8_t)(port & 0xff);
    if (!send_all(fd, req, n, timeout_ms)) {
        ESP_LOGW(TAG, "SOCKS5 CONNECT request send failed");
        close(fd);
        return -1;
    }

    /* Reply: VER REP RSV ATYP BND.ADDR BND.PORT; the address length depends
     * on ATYP. Read the fixed head, then the address, then the port. */
    uint8_t head[4];
    if (!recv_all(fd, head, sizeof(head), timeout_ms) || head[0] != 0x05 || head[2] != 0) {
        ESP_LOGW(TAG, "SOCKS5 CONNECT reply malformed");
        close(fd);
        return -1;
    }
    if (head[1] != 0x00) {
        ESP_LOGW(TAG, "socks5 CONNECT to %s:%u refused: reply code 0x%02x", host, port, head[1]);
        close(fd);
        return -1;
    }
    size_t addr_len = head[3] == 0x01 ? 4 : head[3] == 0x04 ? 16 : 0;
    uint8_t len_byte = 0;
    if (head[3] == 0x03) {
        if (!recv_all(fd, &len_byte, 1, timeout_ms)) {
            ESP_LOGW(TAG, "SOCKS5 CONNECT reply missing domain length");
            close(fd);
            return -1;
        }
        addr_len = len_byte;
        if (!addr_len) {
            ESP_LOGW(TAG, "SOCKS5 CONNECT reply has empty domain address");
            close(fd);
            return -1;
        }
    } else if (addr_len == 0) {
        ESP_LOGW(TAG, "SOCKS5 CONNECT reply has bad ATYP 0x%02x", head[3]);
        close(fd);
        return -1;
    }
    uint8_t discard[255];
    if (addr_len > sizeof(discard) || !recv_all(fd, discard, addr_len, timeout_ms) ||
        !recv_all(fd, discard, 2, timeout_ms)) {
        ESP_LOGW(TAG, "SOCKS5 CONNECT reply truncated");
        close(fd);
        return -1;
    }
    ESP_LOGI(TAG, "socks5: connected to %s:%u via %s:%u", host, port, proxy_host, proxy_port);
    return fd;
}

static int socks5_connect(const muse_proxy_config_t *config, const char *host,
                          uint16_t port, int timeout_ms)
{
    pthread_mutex_lock(&s_handshake_lock);
    int fd = socks5_connect_unlocked(config, host, port, timeout_ms);
    pthread_mutex_unlock(&s_handshake_lock);
    return fd;
}

int muse_proxy_socks5_connect(const char *host, uint16_t port, int timeout_ms)
{
    muse_proxy_config_t config;
    muse_proxy_get_config(&config);
    int fd = socks5_connect(&config, host, port, timeout_ms);
    muse_socks5_clear(&config, sizeof(config));
    return fd;
}

int muse_proxy_tls_connect(const char *hostname, int hostlen, int port,
                           const esp_tls_cfg_t *cfg, esp_tls_t *tls)
{
    muse_proxy_config_t config;
    muse_proxy_get_config(&config);
    if (!config.on) {
        muse_socks5_clear(&config, sizeof(config));
        return esp_tls_conn_new_sync(hostname, hostlen, port, cfg, tls);
    }
    /* CONNECT wants a NUL-terminated name; esp_tls keeps (hostname, hostlen). */
    char host[256];
    if (!hostname || hostlen <= 0 || (size_t)hostlen >= sizeof(host) || port <= 0 || port > 65535) {
        muse_socks5_clear(&config, sizeof(config));
        ESP_LOGE(TAG, "hostname too long for socks5");
        return -1;
    }
    memcpy(host, hostname, (size_t)hostlen);
    host[hostlen] = '\0';

    int timeout_ms = cfg && cfg->timeout_ms > 0 ? cfg->timeout_ms : DEFAULT_TIMEOUT_MS;
    int fd = socks5_connect(&config, host, (uint16_t)port, timeout_ms);
    muse_socks5_clear(&config, sizeof(config));
    if (fd < 0) {
        return -1;
    }
    /* Hand the connected socket to esp_tls and skip its TCP-connect states:
     * from ESP_TLS_CONNECTING it builds the SSL handle on tls->sockfd (with
     * hostname for SNI and verification) and runs the handshake. esp_tls owns
     * the fd from here; esp_tls_conn_destroy() closes it on any failure. */
    esp_tls_set_conn_sockfd(tls, fd);
    esp_tls_set_conn_state(tls, ESP_TLS_CONNECTING);
    int r = esp_tls_conn_new_sync(hostname, hostlen, port, cfg, tls);
    if (r != 1) {
        esp_tls_error_handle_t eh = NULL;
        int code = 0, flags = 0;
        esp_err_t err = ESP_OK;
        if (esp_tls_get_error_handle(tls, &eh) == ESP_OK && eh) {
            err = esp_tls_get_and_clear_last_error(eh, &code, &flags);
        }
        ESP_LOGW(TAG, "TLS via proxy to %s:%d failed: r=%d %s code=0x%x flags=0x%x",
                 host, port, r, esp_err_to_name(err), code, flags);
    }
    return r;
}

/* ---------- esp_transport for esp_http_client ---------- */

typedef struct {
    bool tls;
    esp_tls_t *tls_h;
    int fd;
} pt_ctx_t;

static int direct_connect(const char *host, int port, int timeout_ms)
{
    struct addrinfo hints = { .ai_family = AF_INET, .ai_socktype = SOCK_STREAM };
    struct addrinfo *res = NULL;
    char port_str[6];
    snprintf(port_str, sizeof(port_str), "%d", port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        return -1;
    }
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd >= 0 && connect_with_timeout(fd, res->ai_addr, res->ai_addrlen, timeout_ms) != 0) {
        close(fd);
        fd = -1;
    }
    freeaddrinfo(res);
    return fd;
}

static pt_ctx_t *pt_ctx(esp_transport_handle_t t)
{
    return esp_transport_get_context_data(t);
}

static int pt_connect(esp_transport_handle_t t, const char *host, int port, int timeout_ms)
{
    pt_ctx_t *c = pt_ctx(t);
    if (!c) {
        return -1;
    }
    if (timeout_ms <= 0) {
        timeout_ms = DEFAULT_TIMEOUT_MS;
    }
    if (c->tls) {
        c->tls_h = esp_tls_init();
        if (!c->tls_h) {
            return -1;
        }
        esp_tls_cfg_t cfg = { 0 };
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
        cfg.timeout_ms = timeout_ms;
        if (muse_proxy_tls_connect(host, (int)strlen(host), port, &cfg, c->tls_h) != 1) {
            esp_tls_conn_destroy(c->tls_h);
            c->tls_h = NULL;
            return -1;
        }
        if (esp_tls_get_conn_sockfd(c->tls_h, &c->fd) != ESP_OK) {
            c->fd = -1;
        }
        return c->fd;
    }
    muse_proxy_config_t config;
    muse_proxy_get_config(&config);
    c->fd = config.on ? socks5_connect(&config, host, (uint16_t)port, timeout_ms)
                       : direct_connect(host, port, timeout_ms);
    muse_socks5_clear(&config, sizeof(config));
    if (c->fd >= 0) {
        struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
        setsockopt(c->fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(c->fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }
    return c->fd;
}

static int pt_poll(esp_transport_handle_t t, int timeout_ms, bool for_write)
{
    pt_ctx_t *c = pt_ctx(t);
    if (!c || c->fd < 0) {
        return -1;
    }
    if (!for_write && c->tls_h && esp_tls_get_bytes_avail(c->tls_h) > 0) {
        return 1;   /* decrypted record already buffered */
    }
    fd_set fds;
    FD_ZERO(&fds);
    FD_SET(c->fd, &fds);
    struct timeval tv = { timeout_ms / 1000, (timeout_ms % 1000) * 1000 };
    int r = select(c->fd + 1, for_write ? NULL : &fds, for_write ? &fds : NULL, NULL, &tv);
    return r > 0 ? 1 : r == 0 ? 0 : -1;
}

static int pt_poll_read(esp_transport_handle_t t, int timeout_ms)
{
    return pt_poll(t, timeout_ms, false);
}

static int pt_poll_write(esp_transport_handle_t t, int timeout_ms)
{
    return pt_poll(t, timeout_ms, true);
}

static int pt_read(esp_transport_handle_t t, char *buf, int len, int timeout_ms)
{
    pt_ctx_t *c = pt_ctx(t);
    if (!c) {
        return -1;
    }
    if (c->tls_h) {
        int r = pt_poll_read(t, timeout_ms);
        if (r <= 0) {
            return r;   /* 0 on timeout, -1 on error */
        }
        ssize_t n = esp_tls_conn_read(c->tls_h, buf, (size_t)len);
        return n >= 0 ? (int)n : -1;
    }
    if (c->fd < 0) {
        return -1;
    }
    ssize_t n = recv(c->fd, buf, (size_t)len, 0);
    return n >= 0 ? (int)n : -1;
}

static int pt_write(esp_transport_handle_t t, const char *buf, int len, int timeout_ms)
{
    pt_ctx_t *c = pt_ctx(t);
    if (!c) {
        return -1;
    }
    if (pt_poll_write(t, timeout_ms) <= 0) {
        return -1;
    }
    ssize_t n = c->tls_h ? esp_tls_conn_write(c->tls_h, buf, (size_t)len)
                         : send(c->fd, buf, (size_t)len, 0);
    return n >= 0 ? (int)n : -1;
}

static int pt_close(esp_transport_handle_t t)
{
    pt_ctx_t *c = pt_ctx(t);
    if (!c) {
        return -1;
    }
    if (c->tls_h) {
        esp_tls_conn_destroy(c->tls_h);   /* closes the fd too */
        c->tls_h = NULL;
    } else if (c->fd >= 0) {
        close(c->fd);
    }
    c->fd = -1;
    return 0;
}

static int pt_destroy(esp_transport_handle_t t)
{
    pt_ctx_t *c = pt_ctx(t);
    if (c) {
        pt_close(t);
        free(c);
    }
    return 0;
}

esp_transport_handle_t muse_proxy_transport_new(bool tls)
{
    pt_ctx_t *c = calloc(1, sizeof(*c));
    if (!c) {
        return NULL;
    }
    c->tls = tls;
    c->fd = -1;
    esp_transport_handle_t t = esp_transport_init();
    if (!t || esp_transport_set_context_data(t, c) != ESP_OK ||
        esp_transport_set_func(t, pt_connect, pt_read, pt_write, pt_close,
                               pt_poll_read, pt_poll_write, pt_destroy) != ESP_OK ||
        esp_transport_set_default_port(t, tls ? 443 : 80) != ESP_OK) {
        free(c);
        if (t) {
            esp_transport_destroy(t);
        }
        return NULL;
    }
    return t;
}
