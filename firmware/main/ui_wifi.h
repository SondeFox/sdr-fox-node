// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Wi-Fi helpers for the on-device UI. Plain C (host-testable).
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// "WIFI:" join payload as read by iOS Camera and Android (ZXing format):
// WIFI:T:WPA;S:<ssid>;P:<pass>;; or WIFI:T:nopass;S:<ssid>;; for an open AP.
// \ ; , : " in the SSID or password are backslash-escaped. Returns the length,
// or 0 if it does not fit in cap (including the terminator).
size_t ui_wifi_qr_payload(char *out, size_t cap, const char *ssid, const char *pass);

// Password alphabet: lower-case letters and digits that cannot be misread on
// a small screen or typed wrong on a phone (no 0/o, 1/l/i).
#define UI_WIFI_PASS_ALPHABET "abcdefghjkmnpqrstuvwxyz23456789"

#define UI_WIFI_PASS_LEN 12

// True for a password the generator could have made: UI_WIFI_PASS_LEN
// characters, all from the alphabet (the UI then shows it in groups of 4).
bool ui_wifi_pass_generated(const char *p);

// Fills out[0..len-1] from the alphabet and terminates it. rand32 must return
// uniformly random 32-bit values (esp_random() on the device). Uses rejection
// sampling, so there is no modulo bias.
void ui_wifi_gen_pass(char *out, size_t len, uint32_t (*rand32)(void));
