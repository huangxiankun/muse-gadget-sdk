/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0. */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>
#include <sys/socket.h>
#include <netdb.h>
#include <fcntl.h>
#include <unistd.h>

typedef int esp_err_t;
typedef int nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
#define ESP_OK 0
#define ESP_FAIL (-1)
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_NVS_NOT_FOUND 0x1102
#define ESP_ERR_NVS_INVALID_LENGTH 0x110c
#define ESP_TLS_CONNECTING 1
#define ESP_LOGI(tag, fmt, ...) do { (void)(tag); if (0) fprintf(stderr, fmt, ##__VA_ARGS__); } while (0)
#define ESP_LOGW ESP_LOGI
#define ESP_LOGE ESP_LOGI

esp_err_t nvs_open(const char *, nvs_open_mode_t, nvs_handle_t *);
void nvs_close(nvs_handle_t);
esp_err_t nvs_get_blob(nvs_handle_t, const char *, void *, size_t *);
esp_err_t nvs_get_u8(nvs_handle_t, const char *, uint8_t *);
esp_err_t nvs_get_u16(nvs_handle_t, const char *, uint16_t *);
esp_err_t nvs_get_str(nvs_handle_t, const char *, char *, size_t *);
esp_err_t nvs_set_blob(nvs_handle_t, const char *, const void *, size_t);
esp_err_t nvs_commit(nvs_handle_t);
const char *esp_err_to_name(esp_err_t);

typedef struct { int fd; } esp_tls_t;
typedef struct { int timeout_ms; esp_err_t (*crt_bundle_attach)(void *); } esp_tls_cfg_t;
typedef void *esp_tls_error_handle_t;
extern unsigned tls_calls, direct_tls_calls;
static inline esp_tls_t *esp_tls_init(void) { return NULL; }
static inline int esp_tls_conn_new_sync(const char *host, int len, int port,
                                      const esp_tls_cfg_t *cfg, esp_tls_t *tls) {
    (void)host; (void)len; (void)port; (void)cfg;
    tls_calls++;
    if (tls->fd < 0) direct_tls_calls++;
    return 1;
}
static inline esp_err_t esp_tls_set_conn_sockfd(esp_tls_t *tls, int fd) { tls->fd = fd; return ESP_OK; }
static inline esp_err_t esp_tls_set_conn_state(esp_tls_t *tls, int state) { (void)tls; (void)state; return ESP_OK; }
static inline esp_err_t esp_tls_get_conn_sockfd(esp_tls_t *tls, int *fd) { *fd = tls->fd; return ESP_OK; }
static inline esp_err_t esp_tls_get_error_handle(esp_tls_t *tls, esp_tls_error_handle_t *out) {
    (void)tls; *out = NULL; return ESP_OK;
}
static inline esp_err_t esp_tls_get_and_clear_last_error(esp_tls_error_handle_t h, int *code, int *flags) {
    (void)h; *code = *flags = 0; return ESP_OK;
}
static inline void esp_tls_conn_destroy(esp_tls_t *tls) { (void)tls; }
static inline int esp_tls_get_bytes_avail(esp_tls_t *tls) { (void)tls; return 0; }
static inline ssize_t esp_tls_conn_read(esp_tls_t *tls, void *buf, size_t n) {
    (void)tls; (void)buf; (void)n; return -1;
}
static inline ssize_t esp_tls_conn_write(esp_tls_t *tls, const void *buf, size_t n) {
    (void)tls; (void)buf; return (ssize_t)n;
}
static inline esp_err_t esp_crt_bundle_attach(void *cfg) { (void)cfg; return ESP_OK; }

typedef struct fake_transport { void *ctx; } *esp_transport_handle_t;
typedef int (*connect_fn)(esp_transport_handle_t, const char *, int, int);
typedef int (*read_fn)(esp_transport_handle_t, char *, int, int);
typedef int (*write_fn)(esp_transport_handle_t, const char *, int, int);
typedef int (*close_fn)(esp_transport_handle_t);
typedef int (*poll_fn)(esp_transport_handle_t, int);
static inline void *esp_transport_get_context_data(esp_transport_handle_t t) { return t->ctx; }
static inline esp_transport_handle_t esp_transport_init(void) { return NULL; }
static inline esp_err_t esp_transport_set_context_data(esp_transport_handle_t t, void *ctx) {
    t->ctx = ctx; return ESP_OK;
}
static inline esp_err_t esp_transport_set_func(esp_transport_handle_t t, connect_fn c,
        read_fn r, write_fn w, close_fn cl, poll_fn pr, poll_fn pw, close_fn d) {
    (void)t; (void)c; (void)r; (void)w; (void)cl; (void)pr; (void)pw; (void)d; return ESP_OK;
}
static inline esp_err_t esp_transport_set_default_port(esp_transport_handle_t t, int p) {
    (void)t; (void)p; return ESP_OK;
}
static inline void esp_transport_destroy(esp_transport_handle_t t) { (void)t; }

int fake_getaddrinfo(const char *, const char *, const struct addrinfo *, struct addrinfo **);
void fake_freeaddrinfo(struct addrinfo *);
int fake_socket(int, int, int);
int fake_connect(int, const struct sockaddr *, socklen_t);
int fake_fcntl(int, int, ...);
int fake_setsockopt(int, int, int, const void *, socklen_t);
int fake_getsockopt(int, int, int, void *, socklen_t *);
ssize_t fake_send(int, const void *, size_t, int);
ssize_t fake_recv(int, void *, size_t, int);
int fake_close(int);
int fake_select(int, fd_set *, fd_set *, fd_set *, struct timeval *);

#define getaddrinfo fake_getaddrinfo
#define freeaddrinfo fake_freeaddrinfo
#define socket fake_socket
#define connect fake_connect
#define fcntl fake_fcntl
#define setsockopt fake_setsockopt
#define getsockopt fake_getsockopt
#define send fake_send
#define recv fake_recv
#define close fake_close
#define select fake_select
