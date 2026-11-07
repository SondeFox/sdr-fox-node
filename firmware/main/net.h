// SPDX-License-Identifier: MIT OR Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

// Wi-Fi access point (no default gateway offered, so a phone keeps using
// cellular for the internet) plus mDNS adverts for rtl_tcp and the web UI.
// esp_netif, the event loop, Wi-Fi and mDNS are always initialised (the USB
// network device needs them); the AP itself starts only when the setting
// ap_enabled is on, or when net_ap_force_on() asks for it.
esp_err_t net_start(uint16_t rtltcp_port, const char *frontend_name);
const char *net_ssid(void);     // configured SSID, also while the AP is down
const char *net_hostname(void);
uint8_t net_station_count(void);

// Brings the AP in line with the saved settings (ap_enabled, SSID, password,
// channel) and the force flag: stop, or set_config + start, or stop +
// set_config + start when the configuration changed. Never call it from an
// esp_event handler.
esp_err_t net_ap_apply(void);
// For this boot only (never saved): keep the AP up even if ap_enabled is off,
// because no other network link exists (USB is serial, failed or absent).
void net_ap_force_on(bool on);
bool net_ap_up(void);           // the AP is running
bool net_ap_forced(void);       // running only because of net_ap_force_on()
uint8_t net_ap_channel(void);   // channel in use (or configured, while down)
// 12 random characters from the UI alphabet (true random only while the
// radio is on: ESP_ERR_INVALID_STATE while the AP is down).
esp_err_t net_new_password(char out[13]);
