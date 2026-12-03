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

// ---- uplink: the node as a client ("station") of another Wi-Fi network ----
//
// The node's own route to the internet, for the SondeHub uploader
// (sondehub.h) and the clock. Beside the access point, not instead of it:
// both run at once, on the uplink network's channel. Nothing is routed
// between the networks, and the node answers on port 80 and 1234 only on its
// own two (net_local_is_own). ESP32-S3 boards only (CONFIG_FOXNODE_UPLINK).
typedef struct {
    uint8_t enabled;
    char ssid[33];
    char pass[65]; // empty: an open network
} net_uplink_config_t;

typedef struct {
    bool built;      // this firmware has the uplink
    bool enabled;
    bool pass_set;   // a password is saved (it is never reported itself)
    bool connected;  // associated with the access point
    bool has_ip;     // and has an address: usable
    bool clock_set;  // the node knows the time (net_clock_ms)
    char state[20];  // off, no-network-name, connecting, waiting, deferred (an SDR client is
                     // streaming over the node's Wi-Fi), no-address, address-conflict, up
    char ssid[33];
    char ip[16];
    int8_t rssi;     // dBm, -128: unknown
    uint8_t channel; // 0: not connected
    uint8_t last_reason; // Wi-Fi's reason code of the last disconnect (wifi_err_reason_t)
    uint16_t fails;  // attempts since it last worked
    uint32_t retry_in_s;
} net_uplink_status_t;

bool net_uplink_built(void);
void net_uplink_get(net_uplink_config_t *out); // with the password: never show or log it
// Validate and save. ESP_ERR_INVALID_ARG: a bad name or password (8 to 63
// printable characters, or none), or enabled without a name. Takes effect at
// the next net_ap_apply().
esp_err_t net_uplink_set(const net_uplink_config_t *cfg);
void net_uplink_status(net_uplink_status_t *out);
bool net_uplink_active(void); // Wi-Fi runs with the uplink in it (connected or trying)
bool net_uplink_up(void);     // and it has an address
// The uplink interface's lwIP name while it is up (for SO_BINDTODEVICE), else NULL.
const char *net_uplink_ifname(void);
// `ip` (host byte order) is the node's address on its access point or on its
// USB network (192.168.4.1, 192.168.7.1): the two its own clients use.
bool net_local_is_own(uint32_t ip);
// UTC in milliseconds since 1970, from SNTP over the uplink; 0 while the
// node has not been told the time.
int64_t net_clock_ms(void);
// Test builds only (sondehub.cpp, mock server): set the clock by hand.
void net_clock_set_for_test(int64_t ms);
// From the board's GNSS receiver (gnss.h), while no time server has answered.
void net_clock_set_from_gnss(int64_t ms);
#define NET_CLOCK_NONE 0
#define NET_CLOCK_SNTP 1
#define NET_CLOCK_GNSS 2
#define NET_CLOCK_TEST 3
uint8_t net_clock_source(void);
