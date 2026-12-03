/* Copyright (c) Meta Platforms, Inc. and affiliates.
 * Licensed under the Apache License, Version 2.0. */

#include "muse_socks5.h"

#include <assert.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint8_t rx[4], tx[520];
    size_t available, consumed, written;
    unsigned calls, fail_at;
} io_t;

static bool write_bytes(void *ctx, void *data, size_t len)
{
    io_t *io = ctx;
    if (++io->calls == io->fail_at) return false;
    assert(io->written + len <= sizeof(io->tx));
    memcpy(io->tx + io->written, data, len);
    io->written += len;
    return true;
}

static bool read_bytes(void *ctx, void *data, size_t len)
{
    io_t *io = ctx;
    if (++io->calls == io->fail_at || io->consumed + len > io->available) return false;
    memcpy(data, io->rx + io->consumed, len);
    io->consumed += len;
    return true;
}

static io_t success(bool auth)
{
    io_t io = { .rx = {5, auth ? 2 : 0, 1, 0}, .available = auth ? 4 : 2 };
    return io;
}

static bool authenticate(io_t *io, bool auth, const char *user, const char *pass)
{
    return muse_socks5_auth(io, write_bytes, read_bytes, auth, user, pass);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    int mode = atoi(argv[1]);
    io_t io = success(true);
    switch (mode) {
    case 0: {
        assert(authenticate(&io, true, "alice", "secret"));
        const uint8_t expected[] = {5, 1, 2, 1, 5, 'a', 'l', 'i', 'c', 'e',
                                   6, 's', 'e', 'c', 'r', 'e', 't'};
        assert(io.written == sizeof(expected) && !memcmp(io.tx, expected, sizeof(expected)));
        assert(io.calls == 4 && io.consumed == 4);
        break;
    }
    case 1: {
        io = success(false);
        char unterminated[1] = {'x'}; /* No-auth must not read credential memory. */
        assert(authenticate(&io, false, unterminated, unterminated));
        const uint8_t expected[] = {5, 1, 0};
        assert(io.written == 3 && !memcmp(io.tx, expected, 3) && io.calls == 2);
        break;
    }
    case 2:
        for (int method = 0; method <= 255; method++) {
            if (method == 2) continue;
            io = success(true);
            io.rx[1] = (uint8_t)method;
            assert(!authenticate(&io, true, "u", "p"));
            assert(io.written == 3 && io.calls == 2); /* No retry or leaked credentials. */
        }
        break;
    case 3:
        for (int method = 1; method <= 255; method++) {
            io = success(false);
            io.rx[1] = (uint8_t)method;
            assert(!authenticate(&io, false, "u", "p") && io.written == 3);
        }
        break;
    case 4:
        for (int version = 0; version <= 255; version++) {
            if (version != 5) {
                io = success(true);
                io.rx[0] = (uint8_t)version;
                assert(!authenticate(&io, true, "u", "p") && io.written == 3);
            }
            if (version != 1) {
                io = success(true);
                io.rx[2] = (uint8_t)version;
                assert(!authenticate(&io, true, "u", "p"));
            }
        }
        break;
    case 5:
        for (int status = 1; status <= 255; status++) {
            io = success(true);
            io.rx[3] = (uint8_t)status;
            assert(!authenticate(&io, true, "u", "p") && io.calls == 4);
        }
        break;
    case 6:
        for (unsigned call = 1; call <= 4; call++) {
            io = success(true);
            io.fail_at = call;
            assert(!authenticate(&io, true, "u", "p") && io.calls == call);
        }
        for (size_t len = 0; len < 4; len++) {
            io = success(true);
            io.available = len;
            assert(!authenticate(&io, true, "u", "p"));
        }
        break;
    case 7: {
        char longest[256];
        memset(longest, 0x9f, 255);
        longest[255] = 0;
        assert(authenticate(&io, true, longest, longest));
        assert(io.written == 516 && io.tx[4] == 255 && io.tx[260] == 255);
        assert(!memcmp(io.tx + 5, longest, 255) && !memcmp(io.tx + 261, longest, 255));
        break;
    }
    case 8: {
        char oversized[256];
        memset(oversized, 'x', sizeof(oversized));
        const char *invalid[] = {NULL, "", oversized};
        for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
            assert(!authenticate(&io, true, invalid[i], "p"));
            assert(!authenticate(&io, true, "u", invalid[i]));
        }
        assert(io.calls == 0 && io.written == 0);
        break;
    }
    case 9:
        assert(!muse_socks5_auth(&io, NULL, read_bytes, true, "u", "p"));
        assert(!muse_socks5_auth(&io, write_bytes, NULL, true, "u", "p"));
        assert(io.calls == 0);
        break;
    case 10: {
        uint8_t secret[513];
        memset(secret, 0xa5, sizeof(secret));
        muse_socks5_clear(secret, sizeof(secret));
        for (size_t i = 0; i < sizeof(secret); i++) assert(secret[i] == 0);
        muse_socks5_clear(NULL, 0);
        break;
    }
    default: return 2;
    }
    return 0;
}
