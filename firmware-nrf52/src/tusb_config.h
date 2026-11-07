// SPDX-License-Identifier: MIT OR Apache-2.0
//
// TinyUSB configuration for the X1: a CDC-NCM network device (the link) and,
// unless USB_CONSOLE=0, a CDC-ACM console (logs, 1200-baud touch into the
// bootloader for adafruit-nrfutil).
#pragma once

#ifndef CFG_TUSB_MCU
#error CFG_TUSB_MCU must be defined
#endif

#ifndef USB_CONSOLE
#define USB_CONSOLE 1
#endif

#define CFG_TUSB_OS OPT_OS_NONE
#define CFG_TUSB_DEBUG 0
#define CFG_TUD_ENABLED 1
#define CFG_TUD_MAX_SPEED OPT_MODE_FULL_SPEED
#define CFG_TUSB_MEM_SECTION
#define CFG_TUSB_MEM_ALIGN __attribute__((aligned(4)))
#define CFG_TUD_ENDPOINT0_SIZE 64

#define CFG_TUD_NCM 1
#define CFG_TUD_CDC USB_CONSOLE
#define CFG_TUD_MSC 0
#define CFG_TUD_HID 0
#define CFG_TUD_MIDI 0
#define CFG_TUD_VENDOR 0

#define CFG_TUD_NET_MTU 1514
// NCM 1.0 Table 6-4: hosts select IN NTBs of at least 2048 bytes. Three IN
// NTBs keep one filling while the others are on the bus.
#define CFG_TUD_NCM_IN_NTB_MAX_SIZE 3200
#define CFG_TUD_NCM_OUT_NTB_MAX_SIZE 3200
#define CFG_TUD_NCM_IN_NTB_N 3
#define CFG_TUD_NCM_OUT_NTB_N 2

#define CFG_TUD_CDC_RX_BUFSIZE 256
#define CFG_TUD_CDC_TX_BUFSIZE 2048
#define CFG_TUD_CDC_EP_BUFSIZE 64
