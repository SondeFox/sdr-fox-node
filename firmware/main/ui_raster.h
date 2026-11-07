// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Draws a ui_screen_t into the canonical (unshifted) 128x64 frame: fonts,
// inverted rows/cells, bar cells, the large line and the JOIN QR code.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "ui_fb.h"
#include "ui_view.h"

typedef struct {
    char payload[224];
    uint8_t qr[353], tmp[353]; // qrcodegen_BUFFER_LEN_FOR_VERSION(9)
    bool ok;
    int version, scale, x, y;  // geometry of the last encoded code (for /api/ui)
} ui_qr_cache_t;

void ui_raster(const ui_screen_t *s, ui_qr_cache_t *qc, ui_fb_t *fb);
