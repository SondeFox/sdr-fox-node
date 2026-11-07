// SPDX-License-Identifier: MIT OR Apache-2.0
// Host stand-in: the console is never connected in the test.
#pragma once
#include <stdbool.h>
#include <stdint.h>
static inline bool tud_cdc_connected(void) { return false; }
static inline uint32_t tud_cdc_write_available(void) { return 0; }
static inline uint32_t tud_cdc_write(const void *b, uint32_t n) { (void)b; return n; }
static inline uint32_t tud_cdc_write_flush(void) { return 0; }
