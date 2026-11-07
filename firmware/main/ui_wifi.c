// SPDX-License-Identifier: MIT OR Apache-2.0
#include "ui_wifi.h"

#include <string.h>

static bool put(char *out, size_t cap, size_t *n, char c)
{
    if (*n + 1 >= cap) {
        return false;
    }
    out[(*n)++] = c;
    return true;
}

static bool put_str(char *out, size_t cap, size_t *n, const char *s)
{
    for (; *s; ++s) {
        if (!put(out, cap, n, *s)) {
            return false;
        }
    }
    return true;
}

static bool put_escaped(char *out, size_t cap, size_t *n, const char *s)
{
    for (; *s; ++s) {
        if (strchr("\\;,:\"", *s) && !put(out, cap, n, '\\')) {
            return false;
        }
        if (!put(out, cap, n, *s)) {
            return false;
        }
    }
    return true;
}

size_t ui_wifi_qr_payload(char *out, size_t cap, const char *ssid, const char *pass)
{
    if (!out || cap == 0) {
        return 0;
    }
    size_t n = 0;
    const bool open = !pass || strlen(pass) < 8;
    bool ok = put_str(out, cap, &n, open ? "WIFI:T:nopass;S:" : "WIFI:T:WPA;S:") &&
              put_escaped(out, cap, &n, ssid ? ssid : "");
    if (ok && !open) {
        ok = put_str(out, cap, &n, ";P:") && put_escaped(out, cap, &n, pass);
    }
    ok = ok && put_str(out, cap, &n, ";;");
    if (!ok) {
        out[0] = '\0';
        return 0;
    }
    out[n] = '\0';
    return n;
}

void ui_wifi_gen_pass(char *out, size_t len, uint32_t (*rand32)(void))
{
    static const char A[] = UI_WIFI_PASS_ALPHABET;
    const uint32_t k = (uint32_t)(sizeof(A) - 1);
    // Largest multiple of k that fits in 32 bits: values above it are redrawn.
    const uint32_t limit = UINT32_MAX - (UINT32_MAX % k);
    for (size_t i = 0; i < len; ++i) {
        uint32_t r;
        do {
            r = rand32();
        } while (r >= limit);
        out[i] = A[r % k];
    }
    out[len] = '\0';
}

bool ui_wifi_pass_generated(const char *p)
{
    if (!p || strlen(p) != UI_WIFI_PASS_LEN) {
        return false;
    }
    for (; *p; ++p) {
        if (!strchr(UI_WIFI_PASS_ALPHABET, *p)) {
            return false;
        }
    }
    return true;
}
