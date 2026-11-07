// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The X1's only link: a USB CDC-NCM network device at 192.168.7.1/24, with
// a DHCP server (no router, no DNS) and mDNS (sdrfox.local, _rtl-tcp._tcp,
// _rtltcp._tcp, _sondefox-sdr._tcp, _http._tcp). lwIP runs NO_SYS in the
// main loop; TinyUSB's NCM driver hands frames over in tud_task().
#pragma once

#include <stdbool.h>
#include <stdint.h>

extern uint8_t tud_network_mac_address[6]; // host side of the link (TinyUSB)

#define USBNET_IP "192.168.7.1"
#define USBNET_HOSTNAME "sdrfox"

typedef struct {
    bool mounted;     // configured by the host
    bool suspended;   // bus suspended (host asleep, iPhone locked, cable pulled on battery)
    bool link_up;     // NCM data interface selected
    uint32_t rx_frames, tx_frames;
    uint32_t rx_drops, tx_drops, tx_retries;
    uint32_t tx_wait_us;   // time linkoutput spent waiting for a free NTB (cumulative)
    bool tx_stalled;
    uint32_t dhcp_leases;
} usbnet_status_t;

void usbnet_init(const char *instance_name);
void usbnet_poll(void);
void usbnet_get_status(usbnet_status_t *st);
// Cycles spent in the USB interrupt since the last call.
uint32_t usbnet_take_isr_cycles(void);
// Detach from the bus (pull-up off) and wait so the host forgets the device
// before a restart.
void usbnet_detach(void);
// A terminal opened the console at 1200 baud: restart into serial DFU.
bool usbnet_bootloader_requested(void);
