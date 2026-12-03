#include "muse_socks5.h"

#include <string.h>

void muse_socks5_clear(void *data, size_t len)
{
    volatile uint8_t *p = data;
    while (len--) {
        *p++ = 0;
    }
}

bool muse_socks5_auth(void *ctx, muse_socks5_io_t write, muse_socks5_io_t read,
                     bool auth, const char *username, const char *password)
{
    if (!write || !read) return false;
    size_t un = 0, pn = 0;
    if (auth) {
        /* Read at most the protocol limit plus a terminator. */
        while (username && un < 256 && username[un]) un++;
        while (password && pn < 256 && password[pn]) pn++;
    }
    if (auth && (!un || !pn || un > 255 || pn > 255)) return false;
    uint8_t hello[] = { 5, 1, auth ? 2 : 0 }, reply[2];
    if (!write(ctx, hello, sizeof(hello)) || !read(ctx, reply, 2) ||
        reply[0] != 5 || reply[1] != hello[2]) return false;
    if (!auth) return true;
    uint8_t req[513];
    req[0] = 1;
    req[1] = (uint8_t)un;
    memcpy(req + 2, username, un);
    req[2 + un] = (uint8_t)pn;
    memcpy(req + 3 + un, password, pn);
    bool ok = write(ctx, req, 3 + un + pn) && read(ctx, reply, 2) && reply[0] == 1 && reply[1] == 0;
    muse_socks5_clear(req, sizeof(req));
    return ok;
}
