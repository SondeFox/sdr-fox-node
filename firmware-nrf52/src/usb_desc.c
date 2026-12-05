// SPDX-License-Identifier: Apache-2.0 AND MIT
//
// USB descriptors: CDC-NCM ("SDR-FOX node", the network link) plus an
// optional CDC-ACM console. Layout follows TinyUSB's net_lwip_webserver and
// cdc examples (MIT).
//
// Portions of this file (the device and configuration descriptors and their
// callbacks) are adapted from the usb_descriptors.c of those examples, which
// carries the notice below. The rest of the file is this project's and is
// under Apache-2.0.
//
//   The MIT License (MIT)
//
//   Copyright (c) 2019 Ha Thach (tinyusb.org)
//
//   Permission is hereby granted, free of charge, to any person obtaining a copy
//   of this software and associated documentation files (the "Software"), to deal
//   in the Software without restriction, including without limitation the rights
//   to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
//   copies of the Software, and to permit persons to whom the Software is
//   furnished to do so, subject to the following conditions:
//
//   The above copyright notice and this permission notice shall be included in
//   all copies or substantial portions of the Software.
//
//   THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
//   IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
//   FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
//   AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
//   LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
//   OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
//   THE SOFTWARE.
//
#include <string.h>

#include "hw.h"
#include "tusb.h"
#include "usbnet.h"

// pid.codes test VID/PID: fine for development, not for distribution. A
// released build needs its own PID (https://pid.codes).
#define USB_VID 0x1209
#define USB_PID 0x0001
#define USB_BCD_DEVICE 0x0100

enum {
    ITF_NCM = 0,
    ITF_NCM_DATA,
#if USB_CONSOLE
    ITF_ACM,
    ITF_ACM_DATA,
#endif
    ITF_TOTAL
};

enum {
    STR_LANG = 0,
    STR_MANUFACTURER,
    STR_PRODUCT,
    STR_SERIAL,
    STR_NCM,
    STR_MAC,
    STR_ACM,
};

#define EP_NCM_NOTIF 0x81
#define EP_NCM_OUT 0x02
#define EP_NCM_IN 0x82
#define EP_ACM_NOTIF 0x83
#define EP_ACM_OUT 0x04
#define EP_ACM_IN 0x84

static const tusb_desc_device_t s_device = {
    .bLength = sizeof(tusb_desc_device_t),
    .bDescriptorType = TUSB_DESC_DEVICE,
    .bcdUSB = 0x0200,
    // Interface Association: composite of CDC functions.
    .bDeviceClass = TUSB_CLASS_MISC,
    .bDeviceSubClass = MISC_SUBCLASS_COMMON,
    .bDeviceProtocol = MISC_PROTOCOL_IAD,
    .bMaxPacketSize0 = CFG_TUD_ENDPOINT0_SIZE,
    .idVendor = USB_VID,
    .idProduct = USB_PID,
    .bcdDevice = USB_BCD_DEVICE,
    .iManufacturer = STR_MANUFACTURER,
    .iProduct = STR_PRODUCT,
    .iSerialNumber = STR_SERIAL,
    .bNumConfigurations = 1,
};

const uint8_t *tud_descriptor_device_cb(void)
{
    return (const uint8_t *)&s_device;
}

#if USB_CONSOLE
#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_NCM_DESC_LEN + TUD_CDC_DESC_LEN)
#else
#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + TUD_CDC_NCM_DESC_LEN)
#endif

static const uint8_t s_config[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_TOTAL, 0, CONFIG_LEN, 0, 100),
    // Capabilities as in TinyUSB's own example: the NTB_INPUT_SIZE bit is the
    // macOS/iOS 26 workaround (hosts that never re-enable the data interface
    // without it, TinyUSB #3630).
    TUD_CDC_NCM_DESCRIPTOR(ITF_NCM, STR_NCM, STR_MAC, EP_NCM_NOTIF, 64, EP_NCM_OUT, EP_NCM_IN, 64,
                           CFG_TUD_NET_MTU, 50,
                           (uint8_t)(NCM_NETWORK_CAPS_ETH_FILTER | NCM_NETWORK_CAPS_NTB_INPUT_SIZE)),
#if USB_CONSOLE
    TUD_CDC_DESCRIPTOR(ITF_ACM, STR_ACM, EP_ACM_NOTIF, 8, EP_ACM_OUT, EP_ACM_IN, 64),
#endif
};

const uint8_t *tud_descriptor_configuration_cb(uint8_t index)
{
    (void)index;
    return s_config;
}

static uint16_t s_str[33];

static size_t ascii_to_utf16(const char *s)
{
    size_t n = strlen(s);
    if (n > 32) n = 32;
    for (size_t i = 0; i < n; ++i) {
        s_str[1 + i] = (uint8_t)s[i];
    }
    return n;
}

const uint16_t *tud_descriptor_string_cb(uint8_t index, uint16_t langid)
{
    (void)langid;
    static const char hex[] = "0123456789ABCDEF";
    char buf[24];
    size_t n = 0;
    switch (index) {
    case STR_LANG:
        s_str[1] = 0x0409;
        n = 1;
        break;
    case STR_MANUFACTURER: n = ascii_to_utf16("SDR-FOX"); break;
    case STR_PRODUCT: n = ascii_to_utf16("SDR-FOX node"); break;
    case STR_SERIAL: {
        const uint64_t id = hw_device_id();
        for (int i = 0; i < 16; ++i) {
            buf[i] = hex[(id >> (60 - 4 * i)) & 0xF];
        }
        buf[16] = 0;
        n = ascii_to_utf16(buf);
        break;
    }
    case STR_NCM: n = ascii_to_utf16("SDR-FOX node network"); break;
    case STR_MAC:
        // The host side's MAC (iMACAddress), 12 hex digits.
        for (int i = 0; i < 6; ++i) {
            buf[2 * i] = hex[tud_network_mac_address[i] >> 4];
            buf[2 * i + 1] = hex[tud_network_mac_address[i] & 0xF];
        }
        buf[12] = 0;
        n = ascii_to_utf16(buf);
        break;
    case STR_ACM: n = ascii_to_utf16("SDR-FOX node console"); break;
    default:
        return NULL;
    }
    s_str[0] = (uint16_t)((TUSB_DESC_STRING << 8) | (2 * n + 2));
    return s_str;
}
