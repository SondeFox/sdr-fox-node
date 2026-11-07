// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Settings in one 4 KB flash page (0xEC000, between the application and the
// bootloader; a firmware update does not touch it). The blob is the ESP32
// build's node_settings_t (settings_types.h), checked by the shared
// settings_rules.c. Records are appended; the page is erased only when full.
// A page erase stalls the CPU for ~85 ms and each word write ~41 us, so the
// LR2021 FIFO overflows once per save (a new session follows), exactly as an
// NVS commit does on the W12. Saves happen only on an explicit change.
//
// Each record also carries x1_settings_t, this board's own fields (the
// shared node_settings_t has no room). Records written before it existed
// ("SFX1", without these fields) still load, with the X1 defaults.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "settings_types.h"

typedef struct {
    uint8_t gps;         // 1: GPS module powered; 0 (default): fully off (live)
    uint8_t reserved[3]; // zero
} x1_settings_t;

void store_init(void);
void store_get(node_settings_t *out);
// Validate (shared rules + X1 ranges) and save. Returns 0, or 400 (range) /
// 409 (would leave no link) / 500 (flash).
int store_put(const node_settings_t *next);
// Settings this boot started with (restart-class changes show as pending).
void store_boot(node_settings_t *out);
void store_get_x1(x1_settings_t *out);
// Save this board's fields (0, 400 or 500 as store_put).
int store_put_x1(const x1_settings_t *next);
