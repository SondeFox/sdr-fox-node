// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Memory report (memstat.h).
#include "memstat.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "esp_heap_caps.h"
#include "esp_memory_utils.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MARKS 16

static struct {
    const char *after;
    uint32_t free, min;
} s_mark[MARKS];
static uint8_t s_marks;

void memstat_mark(const char *after)
{
    if (s_marks < MARKS) {
        s_mark[s_marks].after = after;
        s_mark[s_marks].free = (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        s_mark[s_marks].min = (uint32_t)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL);
        ++s_marks;
    }
}

typedef struct {
    char *p;
    size_t cap, len;
} out_t;

static void add(out_t *o, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void add(out_t *o, const char *fmt, ...)
{
    if (o->len + 1 >= o->cap) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    const int n = vsnprintf(o->p + o->len, o->cap - o->len, fmt, ap);
    va_end(ap);
    if (n > 0) {
        o->len = (size_t)n < o->cap - o->len ? o->len + (size_t)n : o->cap - 1;
    }
}

static void heap(out_t *o, const char *name, uint32_t caps)
{
    add(o, "\"%s\":{\"free\":%u,\"min\":%u,\"largest\":%u,\"total\":%u},", name, (unsigned)heap_caps_get_free_size(caps),
        (unsigned)heap_caps_get_minimum_free_size(caps), (unsigned)heap_caps_get_largest_free_block(caps),
        (unsigned)heap_caps_get_total_size(caps));
}

size_t memstat_json(char *out, size_t cap, bool tasks)
{
    out_t o = {out, cap, 0};
    if (cap) {
        out[0] = 0;
    }
    add(&o, "{");
    heap(&o, "internal", MALLOC_CAP_INTERNAL);
    heap(&o, "psram", MALLOC_CAP_SPIRAM);
    add(&o, "\"boot\":[");
    for (unsigned i = 0; i < s_marks; ++i) {
        add(&o, "%s{\"after\":\"%s\",\"free\":%u,\"min\":%u}", i ? "," : "", s_mark[i].after, (unsigned)s_mark[i].free,
            (unsigned)s_mark[i].min);
    }
    add(&o, "]");
    if (tasks) {
        // FreeRTOS takes this list with both cores stopped while it measures
        // every stack: a few milliseconds, which costs the radio a capture
        // session. Hence only on request.
        typedef struct {
            char name[configMAX_TASK_NAME_LEN];
            uint32_t stack;
            uint16_t headroom;
            uint8_t prio;
            int8_t core;
            bool ext;
        } row_t;
        UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
        TaskStatus_t *t = heap_caps_malloc_prefer(n * (sizeof(*t) + sizeof(row_t)), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                                  MALLOC_CAP_8BIT);
        uint32_t stacks_internal = 0;
        add(&o, ",\"tasks\":[");
        if (t) {
            row_t *row = (row_t *)(t + n);
            n = uxTaskGetSystemState(t, n, NULL);
            // What the entries point at can go with its task: copied out at
            // once, before any formatting.
            UBaseType_t rows = 0;
            for (UBaseType_t i = 0; i < n; ++i) {
                if (t[i].eCurrentState == eDeleted) {
                    continue;
                }
                row_t *r = &row[rows++];
                size_t k = 0;
                for (const char *c = t[i].pcTaskName; *c && k + 1 < sizeof(r->name); ++c) {
                    r->name[k++] = *c >= 0x20 && *c < 0x7f && *c != '"' && *c != '\\' ? *c : '?';
                }
                r->name[k] = 0;
                r->ext = esp_ptr_external_ram(t[i].pxStackBase);
                r->stack = (uint32_t)heap_caps_get_allocated_size(t[i].pxStackBase);
                r->headroom = (uint16_t)t[i].usStackHighWaterMark;
                r->prio = (uint8_t)t[i].uxCurrentPriority;
                const BaseType_t core = xTaskGetCoreID(t[i].xHandle);
                r->core = core > 1 ? -1 : (int8_t)core;
            }
            for (UBaseType_t i = 0; i < rows; ++i) {
                const row_t *r = &row[i];
                if (!r->ext) {
                    stacks_internal += r->stack;
                }
                add(&o, "%s{\"name\":\"%s\",\"prio\":%u,\"core\":%d,\"stack\":%u,\"stack_free\":%u,\"psram\":%s}", i ? "," : "",
                    r->name, r->prio, r->core, (unsigned)r->stack, r->headroom, r->ext ? "true" : "false");
            }
            heap_caps_free(t);
        }
        add(&o, "],\"stacks_internal\":%u", (unsigned)stacks_internal);
    }
    add(&o, "}");
    return o.len;
}
