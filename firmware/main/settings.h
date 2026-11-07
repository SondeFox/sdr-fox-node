// SPDX-License-Identifier: MIT OR Apache-2.0
// Persistent node settings (NVS) shared by the web UI, the on-device UI and
// the engine. The layout and the rules are portable (settings_types.h,
// settings_rules.h) so the host tests use the same code.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "settings_rules.h"
#include "settings_types.h"

esp_err_t settings_init(void);
void settings_get(node_settings_t *out);
// The values this boot started with (restart-class settings run from these).
void settings_boot(node_settings_t *out);

// Read-modify-write under the settings mutex: fn edits a copy of the current
// values, settings_validate() checks ranges and the network-link rule, and
// NVS is written only if something changed (every flash write briefly stalls
// core 1, so callers commit only on an explicit user action).
// ESP_ERR_INVALID_ARG: out of range. ESP_ERR_INVALID_STATE: no network link
// would remain. before/after (may be NULL) receive the old and new values.
typedef void (*settings_edit_fn)(node_settings_t *s, void *ctx);
esp_err_t settings_update(settings_edit_fn fn, void *ctx, node_settings_t *before, node_settings_t *after);
// Replace everything (through settings_update, so the same rules apply).
esp_err_t settings_put(const node_settings_t *in);

// Link state for the link rule; main.c sets it after net_usb_start(). Until
// then: no OTG, no USB network.
void settings_set_link_state(bool otg, bool usb_net_now);
// SETTINGS_PENDING_* bits: saved restart-class values that differ from the
// ones this boot runs with.
uint32_t settings_pending_restart(void);

// One-shot flags stored beside the settings blob, never inside it, so saving
// the configuration can never re-arm one. settings_flag_take() returns the
// flag and clears it.
esp_err_t settings_flag_set(const char *key, bool on);
bool settings_flag_take(const char *key);
