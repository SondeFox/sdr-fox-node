// SPDX-License-Identifier: Apache-2.0
//
// Things main.c owns that the web server reports or triggers.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define FW_VERSION "0.1.0-x1"

typedef struct {
    float cpu_total;  // fraction of wall time not asleep in WFI
    float cpu_usb;    // USB interrupt share
    float cpu_tx_wait; // share spent waiting in linkoutput for the USB link (inside cpu_total)
    float mbit_s;     // rtl_tcp payload acknowledged over the last second
    uint32_t uptime_s;
} app_stats_t;

void app_get_stats(app_stats_t *st);
// Restart after `delay_ms` (so a web reply can go out first), detaching USB.
void app_request_restart(uint8_t boot_magic, uint32_t delay_ms);
// Power off (nRF52840 System OFF) after `delay_ms`: USB detached, radio rail,
// GPS, LEDs and battery divider off. A press of the button starts it again.
void app_request_power_off(uint32_t delay_ms);
const char *app_instance_name(void);
