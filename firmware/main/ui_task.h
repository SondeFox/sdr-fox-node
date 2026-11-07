// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The on-device UI task (docs/UI.md): button, OLED, battery, the state
// machine in ui.c, and the effects it asks for. Runs on core 0 at priority 2.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

// Starts the task (splash first). ESP_ERR_NOT_SUPPORTED: no display or
// button on this board, or CONFIG_FOXNODE_UI is off.
esp_err_t ui_start(void);
// Everything the status model reads is up (call after http_ui_start()).
void ui_set_ready(void);
bool ui_present(void);

// Web/API hooks (http_ui.c).
typedef enum { UI_SCREEN_PBM = 0, UI_SCREEN_RAW, UI_SCREEN_TXT } ui_screen_fmt_t;
// Canonical (unshifted) frame. Returns bytes written, 0 if cap is too small.
size_t ui_api_screen(ui_screen_fmt_t fmt, uint8_t *out, size_t cap, uint32_t *frame, char *state, size_t state_cap);
// GET /api/ui body. Returns length (0 if cap is too small).
size_t ui_api_json(char *out, size_t cap);
// Short status for /api/status: {"present","panel","screen_on","state"}.
size_t ui_api_status_json(char *out, size_t cap);
// Virtual press OR'ed with the button for ms (10..25000), through the real
// debouncer. ESP_ERR_INVALID_STATE while one is still playing.
esp_err_t ui_api_press_ms(uint32_t ms);
// Classified event ("short", "too_short", "long", "cancel", "vlong") or
// "home"; waits up to 300 ms until the UI task has handled and drawn it.
esp_err_t ui_api_event(const char *ev);
