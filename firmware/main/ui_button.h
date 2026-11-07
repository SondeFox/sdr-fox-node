// SPDX-License-Identifier: MIT OR Apache-2.0
//
// One-button gesture classifier (plain C, host-testable). Fed with raw
// samples every UI_BTN_SAMPLE_MS. Every gesture fires on release; while the
// button is held, ui_btn_hold() says what letting go would do.
//
//   held <   500 ms  SHORT       (tap)
//   500 ..   799 ms  TOO_SHORT   (dead zone: nothing happens)
//   800 ..  3999 ms  LONG        (hold)
//  4000 ..  9999 ms  CANCEL
// 10000 .. 19999 ms  VLONG       (opens Recovery)
//        >= 20000 ms  stuck: no event, the classifier disarms itself
//
// Debounce: a level counts after 30 ms unchanged, timed from its first
// sample. The classifier starts disarmed if the button is down at init and
// re-arms after 500 ms released.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define UI_BTN_SAMPLE_MS 10
#define UI_BTN_DEBOUNCE_MS 30
#define UI_BTN_TAP_MAX_MS 500
#define UI_BTN_LONG_MS 800
#define UI_BTN_CANCEL_MS 4000
#define UI_BTN_VLONG_MS 10000
#define UI_BTN_STUCK_MS 20000
#define UI_BTN_REARM_MS 500

typedef enum {
    UI_BTN_NONE = 0,
    UI_BTN_DOWN,
    UI_BTN_SHORT,
    UI_BTN_TOO_SHORT,
    UI_BTN_LONG,
    UI_BTN_CANCEL,
    UI_BTN_VLONG,
} ui_btn_event_t;

typedef enum {
    UI_HOLD_NONE = 0, // up, disarmed, or held < 500 ms
    UI_HOLD_BAR,      // 500-799 ms: permille fills the bar
    UI_HOLD_LONG,     // 800-3999 ms: letting go = LONG
    UI_HOLD_CANCEL,   // 4000-9999 ms: secs_left until Recovery (6..1)
    UI_HOLD_VLONG,    // 10000-19999 ms: letting go = Recovery
    UI_HOLD_STUCK,    // >= 20000 ms
} ui_hold_phase_t;

typedef struct {
    ui_hold_phase_t phase;
    uint16_t permille;
    uint8_t secs_left;
    uint32_t held_ms;
} ui_hold_t;

typedef struct {
    bool armed;
    bool raw;           // last raw sample
    uint32_t raw_since; // time of the first sample at the current raw level
    bool down;          // debounced level
    uint32_t down_at;   // press start (first sample of the press)
    // private
    bool stuck;         // disarmed itself after UI_BTN_STUCK_MS; reports STUCK while held
} ui_btn_t;

void ui_btn_init(ui_btn_t *b, bool raw_pressed, uint32_t now_ms);
// Call with every sample; returns at most one event.
ui_btn_event_t ui_btn_feed(ui_btn_t *b, bool raw_pressed, uint32_t now_ms);
ui_hold_t ui_btn_hold(const ui_btn_t *b, uint32_t now_ms);
// Drop the current press (after an effect blocked the loop while it was held).
void ui_btn_disarm(ui_btn_t *b);
