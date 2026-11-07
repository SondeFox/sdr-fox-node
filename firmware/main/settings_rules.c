// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Settings rules shared by the web UI and the device (docs/UI.md §11.2-11.3).
// Plain C: no ESP-IDF headers, so the host tests run the same code.
#include "settings_rules.h"

// Channels 12 and 13 are not allowed: ESP-IDF's default country "01" (world
// safe) allows only 1-11, and esp_wifi_set_config() refuses 12-13 with
// ESP_ERR_INVALID_ARG, which would leave the AP down.
#define AP_CHANNEL_MAX 11u

bool settings_links_ok(const node_settings_t *next, const node_settings_t *before, bool otg,
                       bool usb_net_now)
{
    const bool next_boot = next->ap_enabled || (otg && next->usb_mode == USB_MODE_NETWORK);
    const bool now = next->ap_enabled || !before->ap_enabled || usb_net_now;
    return next_boot && now;
}

// Length of a string field when it is terminated inside the field and every
// character is printable ASCII (0x20-0x7E); otherwise cap (invalid). A WPA2
// passphrase must be printable ASCII anyway, and the screen, the QR payload
// and the web page show both strings as they are.
static size_t printable_len(const char *s, size_t cap)
{
    for (size_t n = 0; n < cap; ++n) {
        const unsigned char c = (unsigned char)s[n];
        if (c == 0) {
            return n;
        }
        if (c < 0x20 || c > 0x7e) {
            return cap;
        }
    }
    return cap; // not terminated inside the field
}

static bool channel_ok(uint8_t ch)
{
    return ch >= 1 && ch <= AP_CHANNEL_MAX;
}

settings_check_t settings_validate(const node_settings_t *next, const node_settings_t *before,
                                   bool otg, bool usb_net_now)
{
    const size_t ssid_len = printable_len(next->ap_ssid, sizeof(next->ap_ssid));
    const size_t pass_len = printable_len(next->ap_pass, sizeof(next->ap_pass));
    if (next->ap_enabled > 1 || !channel_ok(next->ap_channel) || ssid_len > 32 ||
        (pass_len != 0 && (pass_len < 8 || pass_len > 63)) || next->frontend > FRONTEND_LR2021 ||
        next->usb_mode > USB_MODE_SERIAL) {
        return SETTINGS_BAD_RANGE;
    }
    if (!settings_links_ok(next, before, otg, usb_net_now)) {
        return SETTINGS_NO_LINK;
    }
    return SETTINGS_OK;
}

uint32_t settings_pending_mask(const node_settings_t *cur, const node_settings_t *boot)
{
    uint32_t m = 0;
    if (cur->usb_mode != boot->usb_mode) {
        m |= SETTINGS_PENDING_USB_MODE;
    }
    if (cur->frontend != boot->frontend) {
        m |= SETTINGS_PENDING_FRONTEND;
    }
    return m;
}

bool settings_migrate(node_settings_t *s, size_t len, uint8_t default_channel)
{
    if (!s || len != sizeof(node_settings_t)) {
        return false;
    }
    if (s->version == 6u) {
        // Offsets 14-15 were padding in v6 and are not guaranteed to be zero.
        s->ap_enabled = 1;
        s->screen_off = 6;
        s->version = 7u;
    } else if (s->version == 7u) {
        if (s->ap_enabled > 1) {
            s->ap_enabled = 1;
        }
    } else {
        return false;
    }
    // A channel the AP cannot use (0, or 12-13 saved by an older firmware)
    // would make settings_validate() refuse every later change.
    if (!channel_ok(s->ap_channel)) {
        s->ap_channel = default_channel;
    }
    return true;
}
