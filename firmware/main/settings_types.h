// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Node settings layout, shared by the firmware and the host tests (plain C,
// no ESP-IDF includes). Stored as one NVS blob; see settings_rules.h for the
// v6 -> v7 migration.
#pragma once

#include <stddef.h>
#include <stdint.h>

#define SETTINGS_VERSION 7u

typedef enum {
    LISTEN_FOLLOW = 0, // listen at the client's centre + follow_offset_hz
    LISTEN_FIXED = 1,  // listen at fixed_hz (must lie inside the client's span)
    LISTEN_SCAN = 2,   // RSSI-sweep the client's span, lock on the strongest
} listen_mode_t;

typedef enum {
    FRONTEND_SX127X = 0,
    FRONTEND_TESTGEN_EDGES = 1,
    FRONTEND_TESTGEN_IQ = 2,
    FRONTEND_LR2021 = 3,
} frontend_id_t;

typedef enum {
    USB_MODE_NETWORK = 0, // USB OTG port is a CDC-NCM/ECM network device (S2/S3/P4)
    USB_MODE_SERIAL = 1,  // leave the port to USB-Serial-JTAG (console, esptool)
} usb_mode_t;

typedef struct {
    uint32_t version;         // 0
    uint8_t frontend;         // 4   frontend_id_t (restart to apply)
    uint8_t listen_mode;      // 5   listen_mode_t
    uint8_t profile;          // 6   index into engine profiles
    uint8_t afc;              // 7   duty-cycle AFC on/off
    uint8_t invert;           // 8
    uint8_t noise;            // 9   synthetic noise sigma, LSB
    uint8_t iq_shift;         // 10  native-IQ path: 255 = auto, else int16 >> shift
    uint8_t ap_channel;       // 11  Wi-Fi channel (applies live)
    uint8_t lr_gain_step;     // 12  LR20xx: 0 = chip AGC, 1..13 fixed
    uint8_t usb_mode;         // 13  usb_mode_t (restart to apply)
    uint8_t ap_enabled;       // 14  v7: 1 = Wi-Fi AP on (live); see settings_links_ok()
    uint8_t screen_off;       // 15  v7: OLED off after N x 10 s idle, 0 = never (live)
    uint32_t fixed_hz;        // 16
    int32_t follow_offset_hz; // 20
    int32_t ppm_trim;         // 24  added to the client's ppm
    char ap_ssid[33];         // 28  empty: prefix + MAC suffix
    char ap_pass[65];         // 61  empty: open network (live)
} node_settings_t;            // 128 bytes, the same blob size as v6

// v7 put its two new bytes in what was padding in v6, so a v6 blob keeps its
// size and every v6 field its offset.
_Static_assert(offsetof(node_settings_t, ap_enabled) == 14, "v7 field in v6 padding");
_Static_assert(offsetof(node_settings_t, screen_off) == 15, "v7 field in v6 padding");
_Static_assert(offsetof(node_settings_t, fixed_hz) == 16, "v6 layout");
_Static_assert(offsetof(node_settings_t, ap_ssid) == 28, "v6 layout");
_Static_assert(offsetof(node_settings_t, ap_pass) == 61, "v6 layout");
_Static_assert(sizeof(node_settings_t) == 128, "v6 blob size");
