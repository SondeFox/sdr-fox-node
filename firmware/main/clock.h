// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Engine timebase: the CPU cycle counter of the core the engine runs on.
// 240 MHz gives ~4 ns edge timestamps; the 32-bit counter wraps every ~18 s
// and is extended to 64 bits here. CCOUNT is per core, so everything that
// stamps or reads engine time (DIO2 ISR, engine task) runs on core 1, and
// power management / DFS must stay off (sdkconfig.defaults).
#pragma once

#include <stdint.h>

#include "esp_cpu.h"
#include "esp_private/esp_clk.h"

static inline uint32_t clock_now32(void)
{
    return (uint32_t)esp_cpu_get_cycle_count();
}

static inline uint64_t clock_tick_hz(void)
{
    return (uint64_t)esp_clk_cpu_freq();
}

typedef struct {
    uint32_t last;
    uint64_t hi;
} clock_ext_t;

// Call at least every few seconds, from the engine core only.
static inline uint64_t clock_now64(clock_ext_t *c)
{
    uint32_t now = clock_now32();
    if (now < c->last) {
        c->hi += 1ull << 32;
    }
    c->last = now;
    return c->hi | now;
}
