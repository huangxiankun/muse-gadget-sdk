#pragma once
#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool active;
    unsigned failures;
    int64_t deadline_us;
    char pin[7];
    char token[33];
    bool authenticated;
} muse_portal_auth_t;

void muse_portal_auth_close(muse_portal_auth_t *state);
void muse_portal_auth_open(muse_portal_auth_t *state, int64_t now, const char *pin, const char *token);
bool muse_portal_auth_active(muse_portal_auth_t *state, int64_t now);
bool muse_portal_auth_login(muse_portal_auth_t *state, int64_t now, const char *pin);
bool muse_portal_auth_check(muse_portal_auth_t *state, int64_t now, const char *token);
