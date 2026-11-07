// SPDX-License-Identifier: MIT OR Apache-2.0
//
// The netif glue (TinyUSB NET <-> lwIP "ethernetif", DHCP server on a custom
// esp_netif) follows ESP-IDF's sta2eth example (examples/network/sta2eth,
// usb_ncm_iface.c, Unlicense/CC0).
#include "net_usb.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "settings.h"
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S2
#include "soc/rtc_cntl_reg.h"
#endif

static const char *TAG = "net_usb";
#define SERIAL_ONCE_KEY "usb_ser1"


// TinyUSB moves the internal PHY to USB-OTG via RTC registers that survive a
// software reset; give it back to USB-Serial-JTAG explicitly (same bits as
// usb_serial_jtag_ll_phy_enable_external(false)).
static void phy_to_usb_serial_jtag(void)
{
#if CONFIG_IDF_TARGET_ESP32S3
    REG_SET_BIT(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_HW_USB_PHY_SEL);
    REG_CLR_BIT(RTC_CNTL_USB_CONF_REG, RTC_CNTL_SW_USB_PHY_SEL);
#endif
}

#if defined(CONFIG_FOXNODE_USB_NET) && CONFIG_FOXNODE_USB_NET && !defined(CONFIG_TINYUSB_NET_MODE_NONE)

#include "dhcpserver/dhcpserver_options.h"
#include "esp_netif.h"
#include "lwip/esp_netif_net_stack.h"
#include "mdns.h"
#include "tinyusb.h"
#include "tinyusb_default_config.h"
#include "tinyusb_net.h"
#include "tusb.h"

static esp_netif_t *s_netif;
static volatile bool s_mounted;
static volatile bool s_tx_stalled;
static volatile uint32_t s_rx, s_tx, s_tx_retries, s_tx_drops;
static bool s_enabled;
static bool s_serial_once, s_failed;

// Device side of the link: lwIP's own MAC must differ from the MAC the NCM
// function reports to the host (the host's virtual NIC). Locally administered.
static uint8_t s_host_mac[6];
static uint8_t s_lwip_mac[6];

static void l2_free(void *h, void *buffer)
{
    (void)h;
    free(buffer);
}

// Longest a single frame may hold the lwIP thread (shared with Wi-Fi) while
// all IN NTB buffers are busy. After one frame uses the whole budget, the link
// counts as stalled and later frames get one attempt each until one goes
// through: a host that stopped reading (alt setting 0, interface down, a
// stuck driver) then costs microseconds per frame, not milliseconds.
#define TX_BUDGET_US 10000

static esp_err_t netif_transmit(void *h, void *buffer, size_t len)
{
    (void)h;
    // tud_ready(): configured and not suspended. A suspended bus (iOS locks
    // the screen, a laptop sleeps, or the cable is pulled on battery: without
    // VBUS sensing that looks the same) never drains, so drop at once.
    if (!tud_ready()) {
        ++s_tx_drops;
        return ESP_OK;
    }
    const int64_t deadline = esp_timer_get_time() + (s_tx_stalled ? 0 : TX_BUDGET_US);
    for (;;) {
        esp_err_t e = tinyusb_net_send_sync(buffer, (uint16_t)len, NULL, pdMS_TO_TICKS(TX_BUDGET_US / 1000));
        if (e == ESP_OK) {
            s_tx_stalled = false;
            ++s_tx;
            return ESP_OK;
        }
        // TinyUSB rejects a frame outright while all IN NTB buffers are busy;
        // retry briefly so lwIP sees backpressure instead of a lost segment.
        if (e == ESP_ERR_INVALID_STATE || !tud_ready() || esp_timer_get_time() >= deadline) {
            break;
        }
        ++s_tx_retries;
        vTaskDelay(1);
    }
    s_tx_stalled = true;
    ++s_tx_drops;
    return ESP_OK; // lwIP frees the pbuf either way
}

static esp_err_t netif_recv(void *buffer, uint16_t len, void *ctx)
{
    (void)ctx;
    if (!s_netif) {
        return ESP_OK;
    }
    // TinyUSB reuses its buffer after this returns: hand lwIP a copy.
    void *copy = malloc(len);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, buffer, len);
    ++s_rx;
    return esp_netif_receive(s_netif, copy, len, NULL);
}

// Runs in the TinyUSB task. Nothing reports an unplug on boards without VBUS
// sensing (the PHY ties VBUS valid high), so a pulled cable shows up only as
// a suspend; status therefore reports tud_ready(), not this flag alone.
static void usb_event(tinyusb_event_t *ev, void *arg)
{
    (void)arg;
    switch (ev->id) {
    case TINYUSB_EVENT_ATTACHED:
        s_mounted = true;
        s_tx_stalled = false;
        ESP_LOGI(TAG, "host attached");
        break;
    case TINYUSB_EVENT_DETACHED:
        s_mounted = false;
        ESP_LOGI(TAG, "host detached");
        break;
#ifdef CONFIG_TINYUSB_SUSPEND_CALLBACK
    case TINYUSB_EVENT_SUSPENDED:
        ESP_LOGI(TAG, "bus suspended (host asleep, screen locked, or cable pulled)");
        break;
#endif
#ifdef CONFIG_TINYUSB_RESUME_CALLBACK
    case TINYUSB_EVENT_RESUMED:
        s_tx_stalled = false;
        ESP_LOGI(TAG, "bus resumed");
        break;
#endif
    default:
        break;
    }
}

// A failed start must not leave the port on USB-OTG with nothing behind it:
// undo what was set up and give the port back to the serial console, so the
// board stays reachable and status shows the link as off.
static esp_err_t start_failed(esp_err_t err, const char *what, bool driver_installed)
{
    ESP_LOGE(TAG, "%s failed: %s; USB port falls back to USB-Serial-JTAG", what, esp_err_to_name(err));
    if (driver_installed) {
        tinyusb_driver_uninstall();
    }
    if (s_netif) {
        esp_netif_t *n = s_netif;
        s_netif = NULL;
        esp_netif_destroy(n);
    }
    phy_to_usb_serial_jtag();
    s_enabled = false;
    s_failed = true;
    return err;
}

esp_err_t net_usb_start(void)
{
    node_settings_t cfg;
    settings_get(&cfg);
    // One-shot "USB serial for flashing" request (stored in NVS so it survives
    // any reset type); consumed by this boot.
    const bool serial_once = settings_flag_take(SERIAL_ONCE_KEY);
    s_serial_once = serial_once;
    s_enabled = (cfg.usb_mode == USB_MODE_NETWORK) && !serial_once;
    if (!s_enabled) {
        phy_to_usb_serial_jtag();
        ESP_LOGI(TAG, "USB port left to USB-Serial-JTAG (%s)",
                 serial_once ? "one boot, for flashing" : "settings");
        return ESP_OK;
    }

    esp_err_t err;
    uint8_t base[6];
    esp_read_mac(base, ESP_MAC_WIFI_SOFTAP);
    memcpy(s_host_mac, base, 6);
    s_host_mac[0] = 0x02; // locally administered
    memcpy(s_lwip_mac, s_host_mac, 6);
    s_lwip_mac[5] ^= 0x01;

    static esp_netif_ip_info_t ip = {
        .ip = {.addr = ESP_IP4TOADDR(192, 168, 7, 1)},
        .gw = {.addr = 0}, // no gateway: the DHCP server then never offers a router
        .netmask = {.addr = ESP_IP4TOADDR(255, 255, 255, 0)},
    };
    esp_netif_inherent_config_t base_cfg = {
        .flags = ESP_NETIF_DHCP_SERVER | ESP_NETIF_FLAG_AUTOUP,
        .ip_info = &ip,
        .if_key = "usb_ncm",
        .if_desc = "usb",
        .route_prio = 5,
    };
    esp_netif_driver_ifconfig_t drv_cfg = {
        .handle = (void *)1, // TinyUSB NET is a singleton; must be non-NULL
        .transmit = netif_transmit,
        .driver_free_rx_buffer = l2_free,
    };
    struct esp_netif_netstack_config stack_cfg = {
        .lwip = {.init_fn = ethernetif_init, .input_fn = ethernetif_input},
    };
    esp_netif_config_t ncfg = {.base = &base_cfg, .driver = &drv_cfg, .stack = &stack_cfg};
    s_netif = esp_netif_new(&ncfg);
    if (!s_netif) {
        return start_failed(ESP_FAIL, "esp_netif_new", false);
    }
    esp_netif_set_mac(s_netif, s_lwip_mac);

    // Same DHCP policy as the AP: no router, no DNS, short leases.
    uint8_t no = 0;
    esp_netif_dhcps_option(s_netif, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS, &no, sizeof(no));
    esp_netif_dhcps_option(s_netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &no, sizeof(no));
    uint32_t lease_min = 60;
    esp_netif_dhcps_option(s_netif, ESP_NETIF_OP_SET, IP_ADDRESS_LEASE_TIME, &lease_min, sizeof(lease_min));
    esp_netif_action_start(s_netif, 0, 0, 0);

    // Only now bring USB up: hosts (iOS in particular) send DHCP once, as soon
    // as the NCM link reports connected, so the server must already be running.
    tinyusb_config_t tusb_cfg = TINYUSB_DEFAULT_CONFIG(usb_event, NULL);
    // Keep the USB task off core 1: that core belongs to the sample engine
    // and the LR2021 reader.
    tusb_cfg.task.xCoreID = 0;
    tusb_cfg.task.priority = 5;
    err = tinyusb_driver_install(&tusb_cfg);
    if (err != ESP_OK) {
        return start_failed(err, "TinyUSB install", false);
    }

    tinyusb_net_config_t net_cfg = {
        .on_recv_callback = netif_recv,
    };
    memcpy(net_cfg.mac_addr, s_host_mac, 6);
    err = tinyusb_net_init(&net_cfg);
    if (err != ESP_OK) {
        return start_failed(err, "TinyUSB NET init", true);
    }

    // mDNS on this interface as well (services are global).
    err = mdns_register_netif(s_netif);
    if (err == ESP_OK) {
        err = mdns_netif_action(s_netif, MDNS_EVENT_ENABLE_IP4 | MDNS_EVENT_ANNOUNCE_IP4);
    }
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mDNS on USB not available: %s (CONFIG_MDNS_MAX_INTERFACES?)", esp_err_to_name(err));
    }
#if CONFIG_TINYUSB_NET_MODE_NCM
    const char *mode = "CDC-NCM";
#else
    const char *mode = "CDC-ECM/RNDIS";
#endif
    ESP_LOGI(TAG, "USB %s network device up: node at 192.168.7.1 (host NIC %02x:%02x:%02x:%02x:%02x:%02x)",
             mode, s_host_mac[0], s_host_mac[1], s_host_mac[2], s_host_mac[3], s_host_mac[4], s_host_mac[5]);
    return ESP_OK;
}

// Drop off the bus cleanly so the host notices the device going away before
// the ROM's USB-Serial-JTAG appears; otherwise a fast restart can leave the
// host holding a stale NCM device and never enumerate the new one.
static void usb_detach_for_handover(void)
{
    if (s_enabled) {
        tud_disconnect();
        vTaskDelay(pdMS_TO_TICKS(250));
    }
}

void net_usb_get_status(net_usb_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->compiled = true;
    out->enabled = s_enabled;
    out->serial_once = s_serial_once;
    out->failed = s_failed;
    out->mounted = s_enabled && s_mounted && tud_mounted();
    out->suspended = out->mounted && tud_suspended();
    out->rx_frames = s_rx;
    out->tx_frames = s_tx;
    out->tx_retries = s_tx_retries;
    out->tx_drops = s_tx_drops;
    snprintf(out->ip, sizeof(out->ip), "%s", s_enabled ? "192.168.7.1" : "");
#if CONFIG_TINYUSB_NET_MODE_NCM
    out->mode = s_enabled ? "ncm" : "off";
#else
    out->mode = s_enabled ? "ecm" : "off";
#endif
}

#else // feature not built

static void usb_detach_for_handover(void)
{
}

esp_err_t net_usb_start(void)
{
    return ESP_ERR_NOT_SUPPORTED;
}

void net_usb_get_status(net_usb_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->mode = "off";
}

#endif

esp_err_t net_usb_request_serial_once(void)
{
#if CONFIG_IDF_TARGET_ESP32S3 || CONFIG_IDF_TARGET_ESP32S2
    return settings_flag_set(SERIAL_ONCE_KEY, true);
#else
    return ESP_ERR_NOT_SUPPORTED; // USB-UART bridge boards: esptool resets them itself
#endif
}

void net_usb_cancel_serial_once(void)
{
    settings_flag_set(SERIAL_ONCE_KEY, false);
}

void net_usb_restart(void)
{
    usb_detach_for_handover(); // let the host see the network device leave
    esp_restart();
}

esp_err_t net_usb_reboot_to_serial(void)
{
    esp_err_t err = net_usb_request_serial_once();
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGW(TAG, "restarting with USB-Serial-JTAG for one boot (flash with esptool now)");
    net_usb_restart();
    return ESP_OK; // not reached
}
