// SPDX-License-Identifier: Apache-2.0
//
// The X1's only local UI: three LEDs, one button, and the battery.
//   blue   USB: slow blink = no host, on = host configured us, fast = suspended
//   green  rtl_tcp client streaming
//   red    radio problem (no chip, not ROM 1.24, TCXO); a short flash on each
//          FIFO loss
//   button hold 3 s: red LED on; release: power off (a press starts it again)
//   button hold 10 s: all LEDs on; release: restart into the UF2 bootloader
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    bool valid;
    uint16_t mv;
    int8_t pct;       // -1 unknown
    bool usb_power;   // charger detect
    bool charging;
} battery_t;

void indicators_init(void);
// Main loop: LEDs from the current state, button gestures, battery every 10 s.
void indicators_poll(bool usb_mounted, bool usb_suspended, bool client, bool radio_ok, uint32_t losses);
void indicators_battery(battery_t *b);
