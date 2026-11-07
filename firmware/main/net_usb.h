// SPDX-License-Identifier: MIT OR Apache-2.0
//
// USB network device (CDC-NCM, or ECM/RNDIS when selected in the TinyUSB
// menu) on chips with USB OTG (ESP32-S2/S3/P4). The node becomes a USB
// Ethernet adapter with its own subnet (192.168.7.1/24), a DHCP server that
// offers no gateway and no DNS (the host keeps its normal internet route),
// and the same mDNS adverts as the Wi-Fi AP. The rtl_tcp server and web UI
// listen on every interface, so a phone or laptop can use either link.
//
// On the ESP32-S3 the USB OTG controller and USB-Serial-JTAG share one PHY:
// while the network device runs, the serial console and esptool's automatic
// reset are gone. net_usb_reboot_to_serial() (web UI / API) restarts the node
// with the port left to USB-Serial-JTAG for that one boot, so esptool's usual
// auto-reset into download mode works and the board can be reflashed without
// touching it; the next boot is a network device again. Holding BOOT while
// resetting also works, as on any ESP32-S3.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

typedef struct {
    bool compiled;     // feature present in this build
    bool enabled;      // the network device runs this boot
    bool serial_once;  // this boot took the one-boot "serial for flashing" flag
    bool failed;       // the setting was network but the start failed
    bool mounted;      // host has configured the device
    bool suspended;    // bus suspended: host asleep, screen locked, or cable pulled
    uint32_t rx_frames, tx_frames, tx_retries, tx_drops;
    char ip[16];
    const char *mode;  // "ncm", "ecm", or "off"
} net_usb_status_t;

// Start the USB network device if compiled in and enabled in settings.
// Returns ESP_ERR_NOT_SUPPORTED when not compiled for this target.
esp_err_t net_usb_start(void);
void net_usb_get_status(net_usb_status_t *out);
// Store / withdraw the request for one boot with USB-Serial-JTAG (S2/S3;
// ESP_ERR_NOT_SUPPORTED elsewhere). Takes effect at the next restart.
esp_err_t net_usb_request_serial_once(void);
void net_usb_cancel_serial_once(void);
// Restart, first dropping off the bus so the host does not keep a stale
// network device. Never returns.
void net_usb_restart(void) __attribute__((noreturn));
// Request + restart. Never returns on success.
esp_err_t net_usb_reboot_to_serial(void);
