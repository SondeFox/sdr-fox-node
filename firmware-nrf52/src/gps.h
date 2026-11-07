// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The X1's GPS module: held fully off by default (main and backup supplies
// off, every signal pin low or disconnected so nothing back-powers it). A
// setting turns it on with Meshtastic's pin states; while on, its NMEA
// output is counted (UARTE0 receive only), which shows the module runs.
// Nothing here uses the position: the switch exists to test whether the
// GPS adds spurs to the LR2021's IQ.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool on;
    uint32_t on_ms;      // since it was switched on
    uint32_t rx_bytes;   // UART bytes since it was switched on
    uint32_t sentences;  // NMEA sentences with a good checksum
    uint32_t bad;        // with a bad checksum or junk
    uint32_t uart_errors;
    char last[84];       // last RMC or GGA sentence
} gps_status_t;

// All GPS pins to the off state (call early, before the radio starts).
void gps_init(void);
// Power the module on (Meshtastic's pin states) or fully off.
void gps_set(bool on);
void gps_get_status(gps_status_t *st);
