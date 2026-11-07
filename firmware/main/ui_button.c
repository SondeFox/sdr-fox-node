// SPDX-License-Identifier: MIT OR Apache-2.0
//
// One-button gesture classifier (docs/UI.md §4). Every event but DOWN fires on
// release and is classified by the time between the two debounced edges, each
// timestamped at the first sample of its new level. A level is accepted on its
// third equal sample (UI_BTN_DEBOUNCE_MS / UI_BTN_SAMPLE_MS).
#include "ui_button.h"

#include <string.h>

void ui_btn_init(ui_btn_t *b, bool raw_pressed, uint32_t now_ms)
{
    memset(b, 0, sizeof(*b));
    b->raw = raw_pressed;
    b->raw_since = now_ms;
    // A press already down at start-up (or a pinned button) produces nothing:
    // wait for UI_BTN_REARM_MS released first.
    b->armed = !raw_pressed;
}

static ui_btn_event_t classify(uint32_t held)
{
    if (held < UI_BTN_TAP_MAX_MS) {
        return UI_BTN_SHORT;
    }
    if (held < UI_BTN_LONG_MS) {
        return UI_BTN_TOO_SHORT;
    }
    if (held < UI_BTN_CANCEL_MS) {
        return UI_BTN_LONG;
    }
    if (held < UI_BTN_VLONG_MS) {
        return UI_BTN_CANCEL;
    }
    if (held < UI_BTN_STUCK_MS) {
        return UI_BTN_VLONG;
    }
    return UI_BTN_NONE;
}

ui_btn_event_t ui_btn_feed(ui_btn_t *b, bool raw_pressed, uint32_t now_ms)
{
    if (raw_pressed != b->raw) {
        b->raw = raw_pressed;
        b->raw_since = now_ms;
    }
    // How long the raw level has held, each sample standing for its own
    // sample period: at the 10 ms rate, 3 equal samples are 30 ms (the
    // debounce) and 50 released samples are 500 ms (the re-arm).
    const uint32_t stable_ms = (uint32_t)(now_ms - b->raw_since) + UI_BTN_SAMPLE_MS;

    if (!b->armed) {
        if (!b->raw && stable_ms >= UI_BTN_REARM_MS) {
            b->armed = true;
            b->down = false;
            b->stuck = false;
        }
        return UI_BTN_NONE;
    }

    if (stable_ms >= UI_BTN_DEBOUNCE_MS && b->raw != b->down) {
        b->down = b->raw;
        if (b->down) {
            b->down_at = b->raw_since;
            return UI_BTN_DOWN;
        }
        const ui_btn_event_t ev = classify((uint32_t)(b->raw_since - b->down_at));
        if (ev == UI_BTN_NONE) {
            // Released only after the stuck limit: nothing, and re-arm first.
            b->armed = false;
        }
        return ev;
    }

    if (b->down && b->raw && (uint32_t)(now_ms - b->down_at) >= UI_BTN_STUCK_MS) {
        // Pinned in a bag: drop the press and wait for a clean release.
        b->armed = false;
        b->down = false;
        b->stuck = true;
    }
    return UI_BTN_NONE;
}

ui_hold_t ui_btn_hold(const ui_btn_t *b, uint32_t now_ms)
{
    ui_hold_t h = {UI_HOLD_NONE, 0, 0, 0};
    if (!b->armed) {
        if (b->stuck && b->raw) {
            h.phase = UI_HOLD_STUCK;
            h.held_ms = (uint32_t)(now_ms - b->down_at);
        }
        return h;
    }
    if (!b->down) {
        return h;
    }
    // While a release is still being debounced, report what it will classify as.
    const uint32_t end = b->raw ? now_ms : b->raw_since;
    const uint32_t held = (uint32_t)(end - b->down_at);
    h.held_ms = held;
    if (held < UI_BTN_TAP_MAX_MS) {
        h.phase = UI_HOLD_NONE;
    } else if (held < UI_BTN_LONG_MS) {
        h.phase = UI_HOLD_BAR;
        h.permille = (uint16_t)((held - UI_BTN_TAP_MAX_MS) * 1000u / (UI_BTN_LONG_MS - UI_BTN_TAP_MAX_MS));
    } else if (held < UI_BTN_CANCEL_MS) {
        h.phase = UI_HOLD_LONG;
    } else if (held < UI_BTN_VLONG_MS) {
        h.phase = UI_HOLD_CANCEL;
        h.secs_left = (uint8_t)((UI_BTN_VLONG_MS - held + 999u) / 1000u);
    } else if (held < UI_BTN_STUCK_MS) {
        h.phase = UI_HOLD_VLONG;
    } else {
        h.phase = UI_HOLD_STUCK;
    }
    return h;
}

void ui_btn_disarm(ui_btn_t *b)
{
    b->armed = false;
    b->down = false;
    b->stuck = false;
}
