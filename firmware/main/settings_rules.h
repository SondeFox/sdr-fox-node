// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Rules every settings change goes through, from the web UI or the device:
// ranges, the network-link rule and the stored-blob migration. Plain C.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "settings_types.h"

typedef enum {
    SETTINGS_OK = 0,
    SETTINGS_BAD_RANGE,
    SETTINGS_NO_LINK, // no network link now, or none after the next boot
} settings_check_t;

#define SETTINGS_PENDING_USB_MODE 1u
#define SETTINGS_PENDING_FRONTEND 2u

// next: the candidate; before: the saved values; otg: the USB network device
// is compiled in; usb_net_now: the network device runs this boot.
//   next_boot = next->ap_enabled || (otg && next->usb_mode == USB_MODE_NETWORK)
//   now       = next->ap_enabled || !before->ap_enabled || usb_net_now
//   return next_boot && now
bool settings_links_ok(const node_settings_t *next, const node_settings_t *before, bool otg,
                       bool usb_net_now);

// Ranges: ap_enabled 0/1; ap_channel 1-11 (the IDF's default country "01"
// refuses 12 and 13); ap_ssid at most 32 printable ASCII characters; ap_pass
// empty or 8-63 printable ASCII characters (0x20-0x7E, as WPA2 requires);
// frontend 0-3; usb_mode 0/1 (screen_off is 0-255 by type). Then the link
// rule.
settings_check_t settings_validate(const node_settings_t *next, const node_settings_t *before,
                                   bool otg, bool usb_net_now);

// Restart-class settings that differ between the saved values and the ones
// this boot runs with.
uint32_t settings_pending_mask(const node_settings_t *cur, const node_settings_t *boot);

// Loads a stored blob in place. len != 128: false. Version 6: ap_enabled = 1,
// screen_off = 6 (60 s), version = 7 (the padding was not guaranteed to be
// zero). Version 7: ap_enabled clamped to 0/1 (else 1). Then, for both, an
// ap_channel outside 1-11 becomes default_channel, and the result is true.
// Any other version: false.
bool settings_migrate(node_settings_t *s, size_t len, uint8_t default_channel);
