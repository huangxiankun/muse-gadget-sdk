#include "muse_portal_auth.h"
#include <string.h>

static bool equal(const char *a, const char *b, unsigned n)
{
    if (!a || strlen(a) != n) return false;
    unsigned diff = 0;
    for (unsigned i = 0; i < n; i++) diff |= (unsigned char)a[i] ^ (unsigned char)b[i];
    return diff == 0;
}

void muse_portal_auth_close(muse_portal_auth_t *s)
{
    memset(s, 0, sizeof(*s));
}

void muse_portal_auth_open(muse_portal_auth_t *s, int64_t now, const char *pin, const char *token)
{
    muse_portal_auth_close(s);
    if (!pin || !token || strlen(pin) != 6 || strlen(token) != 32) return;
    memcpy(s->pin, pin, 7);
    memcpy(s->token, token, 33);
    s->active = true;
    s->deadline_us = now + 60000000LL;
}

bool muse_portal_auth_active(muse_portal_auth_t *s, int64_t now)
{
    if (s->active && now >= s->deadline_us) muse_portal_auth_close(s);
    return s->active;
}

bool muse_portal_auth_login(muse_portal_auth_t *s, int64_t now, const char *pin)
{
    if (!muse_portal_auth_active(s, now) || s->authenticated) return false;
    if (!equal(pin, s->pin, 6)) {
        if (++s->failures >= 5) muse_portal_auth_close(s);
        return false;
    }
    s->authenticated = true;
    memset(s->pin, 0, sizeof(s->pin));
    s->deadline_us = now + 60000000LL;
    return true;
}

bool muse_portal_auth_check(muse_portal_auth_t *s, int64_t now, const char *token)
{
    if (!muse_portal_auth_active(s, now) || !s->authenticated || !equal(token, s->token, 32)) return false;
    s->deadline_us = now + 60000000LL;
    return true;
}
