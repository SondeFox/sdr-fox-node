// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Screen text for the on-device UI: ui_view() turns the state machine and its
// model into 8 rows of 21 characters plus attributes; ui_raster() then draws
// that into the frame. Plain C, host-testable.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ui.h"
#include "ui_button.h"

#define UI_SOLID_CELL '\x7f' // a filled 5x7 block (bar cells); dumped as '#'

typedef struct {
    char row[8][22];       // 21 characters + NUL; UI_SOLID_CELL = solid cell
    uint8_t inv_rows;      // bit r: row r inverted
    uint32_t inv_cells[8]; // bit c: cell c of row r inverted
    int8_t big_row;        // -1 = none; else the large line covers rows big_row, big_row+1
    char big[15];
    bool big_grouped;      // 12-char generated password drawn as 4+4+4
    bool qr;               // JOIN QR field in columns 0-10
    char qr_payload[224];
    bool screen_on, dimmed;
    uint8_t shift;
} ui_screen_t;

void ui_view(const ui_t *u, ui_hold_t hold, uint32_t now_ms, ui_screen_t *out);
// Golden text form (docs/UI.md "Canonical frame, dump"): 8 lines "|...21...|"
// then one "@ inv=... big=... qr=... on=... dim=..." line. Returns length.
size_t ui_dump(const ui_screen_t *s, char *out, size_t cap);
// Li-ion percent: -1 = no battery (< 2600 mV or mv < 0), 101 = charging /
// external (> 4200 mV), else 0..100.
int ui_batt_pct(int mv);
