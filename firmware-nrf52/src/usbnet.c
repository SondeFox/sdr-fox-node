// SPDX-License-Identifier: Apache-2.0 AND MIT
//
// TinyUSB NCM <-> lwIP glue after TinyUSB's examples/device/net_lwip_webserver
// (MIT), with the W12's transmit rules (firmware/main/net_usb.c): drop at
// once while the bus is suspended, wait at most 10 ms for a free NTB, and
// once a frame has used the whole 10 ms give later frames one attempt each
// until one gets through.
//
// Portions of this file (the netif set-up, the skeleton of linkoutput and the
// tud_network_* callbacks) are adapted from that example's src/main.c, which
// carries the notice below. The rest of the file is this project's and is
// under Apache-2.0.
//
//   The MIT License (MIT)
//
//   Copyright (c) 2020 Peter Lawrence
//
//   influenced by lrndis https://github.com/fetisov/lrndis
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
#include "usbnet.h"

#include <stdio.h>
#include <string.h>

#include "dhcpd.h"
#include "hw.h"
#include "log.h"
#include "lwip/apps/mdns.h"
#include "lwip/etharp.h"
#include "lwip/init.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/timeouts.h"
#include "netif/ethernet.h"
#include "tusb.h"

uint8_t tud_network_mac_address[6];

static struct netif s_netif;
static usbnet_status_t s_st;
static volatile bool s_boot_req;
static volatile bool s_mount_event;

#define RXQ 8u
static struct pbuf *s_rxq[RXQ];
static uint32_t s_rxq_head, s_rxq_tail;
static bool s_renew;

// ------------------------------------------------------------- USB power

extern void tusb_hal_nrf_power_event(uint32_t event);

void CLOCK_POWER_IRQHandler(void)
{
    if (NRF_POWER->EVENTS_USBDETECTED) {
        NRF_POWER->EVENTS_USBDETECTED = 0;
        tusb_hal_nrf_power_event(0);
    }
    if (NRF_POWER->EVENTS_USBREMOVED) {
        NRF_POWER->EVENTS_USBREMOVED = 0;
        tusb_hal_nrf_power_event(1);
    }
    if (NRF_POWER->EVENTS_USBPWRRDY) {
        NRF_POWER->EVENTS_USBPWRRDY = 0;
        tusb_hal_nrf_power_event(2);
    }
}

static volatile uint32_t s_usb_cycles;

void USBD_IRQHandler(void)
{
    const uint32_t c0 = hw_cycles();
    tusb_int_handler(0, true);
    s_usb_cycles += hw_cycles() - c0;
}

uint32_t usbnet_take_isr_cycles(void)
{
    __disable_irq();
    const uint32_t c = s_usb_cycles;
    s_usb_cycles = 0;
    __enable_irq();
    return c;
}

uint32_t tusb_time_millis_api(void)
{
    return hw_ms();
}

// ------------------------------------------------------------- callbacks

void tud_mount_cb(void)
{
    s_mount_event = true;
}

void tud_umount_cb(void)
{
}

void tud_suspend_cb(bool remote_wakeup_en)
{
    (void)remote_wakeup_en;
}

void tud_resume_cb(void)
{
    s_mount_event = true;
}

#if CFG_TUD_CDC
void tud_cdc_line_coding_cb(uint8_t itf, cdc_line_coding_t const *coding)
{
    (void)itf;
    if (coding->bit_rate == 1200) {
        s_boot_req = true; // Arduino/Adafruit convention: 1200-baud touch -> bootloader
    }
}
#endif

bool usbnet_bootloader_requested(void)
{
    return s_boot_req;
}

void tud_network_init_cb(void)
{
    while (s_rxq_tail != s_rxq_head) {
        pbuf_free(s_rxq[s_rxq_tail++ % RXQ]);
    }
    s_renew = false;
}

bool tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    s_renew = true; // ask for the next datagram from the main loop
    if (s_rxq_head - s_rxq_tail >= RXQ) {
        return false; // keep it in the driver until there is room
    }
    struct pbuf *p = pbuf_alloc(PBUF_RAW, size, PBUF_POOL);
    if (!p) {
        ++s_st.rx_drops;
        return true; // out of buffers: drop it rather than stall the driver
    }
    pbuf_take(p, src, size);
    s_rxq[s_rxq_head++ % RXQ] = p;
    ++s_st.rx_frames;
    return true;
}

uint16_t tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t arg)
{
    (void)arg;
    struct pbuf *p = ref;
    return pbuf_copy_partial(p, dst, p->tot_len, 0);
}

// ------------------------------------------------------------------ lwIP

// linkoutput waits (calling tud_task) for a free NTB, as the W12's netif
// does: this paces TCP by the link, so nothing is dropped while the host
// reads. A queue that let TCP run ahead (tried on the X1) overflowed and
// cost retransmissions. Rules: drop at once while the bus is suspended, wait
// at most 10 ms, and once a frame has used the whole 10 ms give later frames
// one attempt each until one gets through. The waiting is counted
// (tx_wait_us): it shows as busy CPU but is the link, not work.
static err_t linkoutput(struct netif *netif, struct pbuf *p)
{
    (void)netif;
    if (p->tot_len > CFG_TUD_NET_MTU) {
        return ERR_BUF;
    }
    if (!tud_ready()) {
        ++s_st.tx_drops; // suspended or not configured: nothing will drain
        return ERR_IF;
    }
    const uint32_t t0 = hw_us();
    bool retried = false;
    for (;;) {
        if (tud_network_can_xmit(p->tot_len)) {
            tud_network_xmit(p, 0);
            ++s_st.tx_frames;
            s_st.tx_stalled = false;
            if (retried) s_st.tx_wait_us += hw_us() - t0;
            return ERR_OK;
        }
        if (s_st.tx_stalled || hw_us() - t0 > 10000) {
            s_st.tx_stalled = true;
            break;
        }
        if (!retried) {
            retried = true;
            ++s_st.tx_retries;
        }
        tud_task(); // let the IN transfers complete
        if (!tud_ready()) {
            break;
        }
    }
    ++s_st.tx_drops;
    s_st.tx_wait_us += hw_us() - t0;
    return ERR_IF;
}

static err_t netif_init_cb(struct netif *netif)
{
    netif->mtu = CFG_TUD_NET_MTU - SIZEOF_ETH_HDR;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP | NETIF_FLAG_LINK_UP | NETIF_FLAG_UP | NETIF_FLAG_IGMP;
    netif->name[0] = 'u';
    netif->name[1] = 's';
    netif->linkoutput = linkoutput;
    netif->output = etharp_output;
    netif->hostname = USBNET_HOSTNAME;
    return ERR_OK;
}

static char s_instance[48];

static void txt_rtltcp(struct mdns_service *service, void *userdata)
{
    (void)userdata;
    static const char *items[] = {"frontend=lr2021", "project=sdr-fox-node", "rates=250000", "board=x1"};
    for (size_t i = 0; i < sizeof(items) / sizeof(items[0]); ++i) {
        mdns_resp_add_service_txtitem(service, items[i], (u8_t)strlen(items[i]));
    }
}

void usbnet_init(const char *instance_name)
{
    snprintf(s_instance, sizeof(s_instance), "%s", instance_name);
    hw_mac(tud_network_mac_address);

    // USB power events, then the current state (no event fires for a cable
    // that was already in at boot), then the stack: TinyUSB's nrf family order.
    NRF_POWER->EVENTS_USBDETECTED = 0;
    NRF_POWER->EVENTS_USBREMOVED = 0;
    NRF_POWER->EVENTS_USBPWRRDY = 0;
    NRF_POWER->INTENSET = POWER_INTENSET_USBDETECTED_Msk | POWER_INTENSET_USBREMOVED_Msk | POWER_INTENSET_USBPWRRDY_Msk;
    NVIC_SetPriority(CLOCK_POWER_IRQn, IRQ_PRIO_USB);
    NVIC_SetPriority(USBD_IRQn, IRQ_PRIO_USB);
    NVIC_ClearPendingIRQ(CLOCK_POWER_IRQn);
    NVIC_EnableIRQ(CLOCK_POWER_IRQn);
    const uint32_t reg = NRF_POWER->USBREGSTATUS;
    if (reg & POWER_USBREGSTATUS_VBUSDETECT_Msk) {
        tusb_hal_nrf_power_event(0);
    }
    if (reg & POWER_USBREGSTATUS_OUTPUTRDY_Msk) {
        tusb_hal_nrf_power_event(2);
    }

    // DHCP and mDNS must be up before the host sees the device: iOS sends
    // DHCP once, as soon as the NCM link reports connected.
    lwip_init();
    ip4_addr_t ip, mask, gw;
    IP4_ADDR(&ip, 192, 168, 7, 1);
    IP4_ADDR(&mask, 255, 255, 255, 0);
    IP4_ADDR(&gw, 0, 0, 0, 0);
    memcpy(s_netif.hwaddr, tud_network_mac_address, 6);
    s_netif.hwaddr[5] ^= 0x01; // our side must differ from the host's
    s_netif.hwaddr_len = 6;
    netif_add(&s_netif, &ip, &mask, &gw, NULL, netif_init_cb, ethernet_input);
    netif_set_default(&s_netif);
    netif_set_up(&s_netif);
    netif_set_link_up(&s_netif);
    dhcpd_init(&s_netif);
    mdns_resp_init();
    mdns_resp_add_netif(&s_netif, USBNET_HOSTNAME);
    // SondeFox's Bonjour browser lists these three types.
    mdns_resp_add_service(&s_netif, s_instance, "_rtl-tcp", DNSSD_PROTO_TCP, 1234, txt_rtltcp, NULL);
    mdns_resp_add_service(&s_netif, s_instance, "_rtltcp", DNSSD_PROTO_TCP, 1234, txt_rtltcp, NULL);
    mdns_resp_add_service(&s_netif, s_instance, "_sondefox-sdr", DNSSD_PROTO_TCP, 1234, txt_rtltcp, NULL);
    mdns_resp_add_service(&s_netif, s_instance, "_http", DNSSD_PROTO_TCP, 80, NULL, NULL);

    const tusb_rhport_init_t dev_init = {.role = TUSB_ROLE_DEVICE, .speed = TUSB_SPEED_AUTO};
    tusb_init(0, &dev_init);
    log_printf("usb: NCM %s (%s.local), MAC %02x:%02x:%02x:%02x:%02x:%02x, console %s", USBNET_IP,
               USBNET_HOSTNAME, s_netif.hwaddr[0], s_netif.hwaddr[1], s_netif.hwaddr[2], s_netif.hwaddr[3],
               s_netif.hwaddr[4], s_netif.hwaddr[5], CFG_TUD_CDC ? "on" : "off");
}

void usbnet_poll(void)
{
    tud_task();
    // Frames TinyUSB handed over, then ask for the next ones.
    while (s_rxq_tail != s_rxq_head) {
        struct pbuf *p = s_rxq[s_rxq_tail % RXQ];
        ++s_rxq_tail;
        if (s_netif.input(p, &s_netif) != ERR_OK) {
            pbuf_free(p);
        }
    }
    for (int i = 0; i < 8 && s_renew && s_rxq_head - s_rxq_tail < RXQ; ++i) {
        s_renew = false;
        tud_network_recv_renew();
    }
    if (s_mount_event) {
        s_mount_event = false;
        mdns_resp_restart(&s_netif); // announce again to a host that (re)configured us
    }
    sys_check_timeouts();
}

void usbnet_get_status(usbnet_status_t *st)
{
    s_st.mounted = tud_mounted();
    s_st.suspended = tud_suspended();
    s_st.link_up = s_st.mounted && !s_st.suspended;
    s_st.dhcp_leases = dhcpd_leases();
    *st = s_st;
}

void usbnet_detach(void)
{
    tud_disconnect();
    const uint32_t t0 = hw_ms();
    while (hw_ms() - t0 < 250) {
        hw_watchdog_feed();
    }
}

// lwIP NO_SYS hooks.
u32_t sys_now(void)
{
    return hw_ms();
}
