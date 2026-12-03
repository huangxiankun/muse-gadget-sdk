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
#include <stdint.h>

#include "esp_tls.h"
#include "esp_transport.h"

/*
 * Optional SOCKS5 proxy (RFC1929 optional authentication) for outbound connections,
 * configured from the settings UI and kept in NVS. When it is on, CONNECT
 * carries the target's domain name, so the proxy resolves DNS too.
 */

#define MUSE_PROXY_HOST_MAX 63
#define MUSE_PROXY_CREDENTIAL_MAX 255

typedef struct {
    bool on;
    char host[MUSE_PROXY_HOST_MAX + 1];
    uint16_t port;
    bool auth;
    char username[MUSE_PROXY_CREDENTIAL_MAX + 1];
    char password[MUSE_PROXY_CREDENTIAL_MAX + 1];
} muse_proxy_config_t;

/* The caller owns the snapshot and must clear its credentials after use. */
void muse_proxy_get_config(muse_proxy_config_t *out);
/* Atomically saves the full record; errors leave the live config unchanged. */
esp_err_t muse_proxy_set_config(const muse_proxy_config_t *config);

bool muse_proxy_on(void);
void muse_proxy_host(char out[MUSE_PROXY_HOST_MAX + 1]);
uint16_t muse_proxy_port(void);

/* Setters save to NVS immediately. An empty host or port 0 turns the proxy off. */
void muse_proxy_set_on(bool on);
/* Toggle only the enabled flag under the config lock, preserving concurrent
 * web edits. Returns the NVS/validation error instead of silently ignoring it. */
esp_err_t muse_proxy_toggle(void);
void muse_proxy_set_host(const char *host);
void muse_proxy_set_port(uint16_t port);

/* TCP-connect to host:port through the proxy. Returns the socket (>= 0) or -1.
 * Works regardless of muse_proxy_on(); callers decide. */
int muse_proxy_socks5_connect(const char *host, uint16_t port, int timeout_ms);

/* Drop-in for esp_tls_conn_new_sync(): direct when the proxy is off, through
 * it when on. Same contract: 1 on success, <= 0 on failure. On failure the
 * caller still owns tls and should esp_tls_conn_destroy() it, which closes
 * any socket involved. */
int muse_proxy_tls_connect(const char *hostname, int hostlen, int port,
                           const esp_tls_cfg_t *cfg, esp_tls_t *tls);

/* An esp_transport for esp_http_client (CONFIG_ESP_HTTP_CLIENT_ENABLE_CUSTOM_
 * TRANSPORT): TLS or plain TCP, through the proxy when it is on, direct when
 * off. The caller owns it: esp_http_client_cleanup() does NOT destroy it, so
 * esp_transport_destroy() it afterwards. NULL on allocation failure, in which
 * case callers can fall back to the client's default transports. */
esp_transport_handle_t muse_proxy_transport_new(bool tls);
