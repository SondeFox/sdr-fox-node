// SPDX-License-Identifier: MIT OR Apache-2.0
#include "logbuf.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"

#define LOGBUF_SIZE 8192u

static char s_buf[LOGBUF_SIZE];
static size_t s_head;
static bool s_wrapped;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static vprintf_like_t s_prev;

static int hook(const char *fmt, va_list ap)
{
    char line[256];
    va_list copy;
    va_copy(copy, ap);
    int n = vsnprintf(line, sizeof(line), fmt, copy);
    va_end(copy);
    if (n > 0) {
        if (n >= (int)sizeof(line)) {
            n = (int)sizeof(line) - 1;
        }
        portENTER_CRITICAL(&s_mux);
        for (int i = 0; i < n; ++i) {
            s_buf[s_head++] = line[i];
            if (s_head == LOGBUF_SIZE) {
                s_head = 0;
                s_wrapped = true;
            }
        }
        portEXIT_CRITICAL(&s_mux);
    }
    return s_prev ? s_prev(fmt, ap) : n;
}

void logbuf_init(void)
{
    s_prev = esp_log_set_vprintf(hook);
}

size_t logbuf_copy(char *out, size_t cap)
{
    // At most two memcpy() calls under the lock (a few microseconds), so a
    // log line on the real-time core never waits for a byte-by-byte copy.
    portENTER_CRITICAL(&s_mux);
    const size_t start = s_wrapped ? s_head : 0;
    size_t len = s_wrapped ? LOGBUF_SIZE : s_head;
    if (len > cap) {
        len = cap;
    }
    const size_t first = (LOGBUF_SIZE - start < len) ? LOGBUF_SIZE - start : len;
    memcpy(out, s_buf + start, first);
    memcpy(out + first, s_buf, len - first);
    portEXIT_CRITICAL(&s_mux);
    return len;
}
