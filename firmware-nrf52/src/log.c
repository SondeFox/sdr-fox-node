// SPDX-License-Identifier: MIT OR Apache-2.0
#include "log.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "hw.h"
#include "tusb.h"

#define LOG_BYTES 8192u

// RAM0-6 (not zeroed at start-up; s_head says what is valid).
static char s_ring[LOG_BYTES] RAM_LO_SECTION;
static uint32_t s_head; // total bytes written
#if CFG_TUD_CDC
static uint32_t s_console; // bytes of s_ring already sent to the console
static bool s_connected;
#endif

static void put(const char *s, size_t n)
{
    for (size_t i = 0; i < n; ++i) {
        s_ring[(s_head + i) & (LOG_BYTES - 1)] = s[i];
    }
    s_head += (uint32_t)n;
}

void log_printf(const char *fmt, ...)
{
    char line[256];
    const uint32_t ms = hw_ms();
    int k = snprintf(line, sizeof(line), "%lu.%03lu ", (unsigned long)(ms / 1000), (unsigned long)(ms % 1000));
    va_list ap;
    va_start(ap, fmt);
    int m = vsnprintf(line + k, sizeof(line) - (size_t)k - 2, fmt, ap);
    va_end(ap);
    if (m < 0) {
        m = 0;
    }
    size_t n = (size_t)k + (size_t)m;
    if (n > sizeof(line) - 2) {
        n = sizeof(line) - 2;
    }
    line[n++] = '\r';
    line[n++] = '\n';
    put(line, n);
    log_poll();
}

const char *u64s(uint64_t v, char *buf)
{
    char tmp[21];
    int n = 0;
    do {
        tmp[n++] = (char)('0' + v % 10u);
        v /= 10u;
    } while (v);
    for (int i = 0; i < n; ++i) buf[i] = tmp[n - 1 - i];
    buf[n] = 0;
    return buf;
}

size_t log_snapshot(char *out, size_t cap)
{
    const uint32_t have = s_head < LOG_BYTES ? s_head : LOG_BYTES;
    const size_t n = have < cap ? have : cap;
    const uint32_t start = s_head - (uint32_t)n;
    for (size_t i = 0; i < n; ++i) {
        out[i] = s_ring[(start + i) & (LOG_BYTES - 1)];
    }
    return n;
}

void log_poll(void)
{
#if !CFG_TUD_CDC
    return;
#else
    if (!tud_cdc_connected()) {
        s_connected = false;
        return;
    }
    if (!s_connected) {
        // A terminal just opened the port: replay what the ring holds.
        s_connected = true;
        s_console = s_head > LOG_BYTES ? s_head - LOG_BYTES : 0;
    }
    if (s_head - s_console > LOG_BYTES) {
        s_console = s_head - LOG_BYTES;
    }
    while (s_console != s_head) {
        const uint32_t off = s_console & (LOG_BYTES - 1);
        uint32_t n = s_head - s_console;
        if (n > LOG_BYTES - off) n = LOG_BYTES - off;
        const uint32_t room = tud_cdc_write_available();
        if (room == 0) break;
        if (n > room) n = room;
        s_console += tud_cdc_write(s_ring + off, n);
    }
    tud_cdc_write_flush();
#endif
}
