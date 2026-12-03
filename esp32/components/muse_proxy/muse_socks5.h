#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef bool (*muse_socks5_io_t)(void *ctx, void *data, size_t len);

/* Clear credentials even in optimized builds. */
void muse_socks5_clear(void *data, size_t len);

/* Authentication is deliberately not allowed to downgrade to method 0. */
bool muse_socks5_auth(void *ctx, muse_socks5_io_t write, muse_socks5_io_t read,
                     bool auth, const char *username, const char *password);
