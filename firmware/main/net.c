// SPDX-License-Identifier: MIT OR Apache-2.0
#include "net.h"

#include <stdio.h>
#include <string.h>

#include "battery.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mdns.h"
#include "sdkconfig.h"
#include "settings.h"
#include "ui_wifi.h"

static const char *TAG = "net";

static char s_ssid[33];
static char s_host[32];
static volatile uint8_t s_stations;
static volatile bool s_up;      // WIFI_EVENT_AP_START seen, no AP_STOP since
static bool s_started;          // esp_wifi_start() commanded
static bool s_forced;
static wifi_config_t s_applied; // configuration the running AP uses
static uint8_t s_mac[6];
static SemaphoreHandle_t s_mu;

const char *net_ssid(void) { return s_ssid; }
const char *net_hostname(void) { return s_host; }
uint8_t net_station_count(void) { return s_stations; }
bool net_ap_up(void) { return s_up; }

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == WIFI_EVENT_AP_STACONNECTED) {
        wifi_event_ap_staconnected_t *e = data;
        s_stations++;
        ESP_LOGI(TAG, "station " MACSTR " joined (aid %d)", MAC2STR(e->mac), e->aid);
    } else if (id == WIFI_EVENT_AP_STADISCONNECTED) {
        wifi_event_ap_stadisconnected_t *e = data;
        if (s_stations) s_stations--;
        ESP_LOGI(TAG, "station " MACSTR " left", MAC2STR(e->mac));
    } else if (id == WIFI_EVENT_AP_START) {
        s_up = true;
    } else if (id == WIFI_EVENT_AP_STOP) {
        s_up = false;
        s_stations = 0;
    }
}

static void start_mdns(uint16_t port, const char *fe, const uint8_t mac[6])
{
    if (mdns_init() != ESP_OK) {
        ESP_LOGW(TAG, "mDNS init failed");
        return;
    }
    snprintf(s_host, sizeof(s_host), "%s", CONFIG_FOXNODE_HOSTNAME);
    mdns_hostname_set(s_host);
    char inst[48];
    snprintf(inst, sizeof(inst), "SDR-FOX node %02X%02X", mac[4], mac[5]);
    mdns_instance_name_set(inst);
    mdns_txt_item_t txt[] = {
        {"frontend", fe},
        {"project", "sdr-fox-node"},
        {"rates", "250000"},
    };
    // SondeFox's Bonjour browser looks for these three types.
    mdns_service_add(inst, "_rtl-tcp", "_tcp", port, txt, 3);
    mdns_service_add(inst, "_rtltcp", "_tcp", port, txt, 3);
    mdns_service_add(inst, "_sondefox-sdr", "_tcp", port, txt, 3);
    mdns_service_add(inst, "_http", "_tcp", 80, NULL, 0);
    ESP_LOGI(TAG, "mDNS: %s.local, _rtl-tcp._tcp port %u", s_host, port);
}

// AP configuration from the saved settings; also refreshes s_ssid.
static void build_config(const node_settings_t *cfg, wifi_config_t *wc)
{
    if (cfg->ap_ssid[0]) {
        snprintf(s_ssid, sizeof(s_ssid), "%s", cfg->ap_ssid);
    } else {
        snprintf(s_ssid, sizeof(s_ssid), "%s%02X%02X", CONFIG_FOXNODE_AP_SSID_PREFIX, s_mac[4], s_mac[5]);
    }
    memset(wc, 0, sizeof(*wc));
    memcpy(wc->ap.ssid, s_ssid, strlen(s_ssid));
    wc->ap.ssid_len = (uint8_t)strlen(s_ssid);
    // 1-11 only: the IDF's default country ("01") refuses 12 and 13.
    wc->ap.channel = (cfg->ap_channel >= 1 && cfg->ap_channel <= 11) ? cfg->ap_channel : CONFIG_FOXNODE_AP_CHANNEL;
    wc->ap.max_connection = 3;
    const size_t plen = strnlen(cfg->ap_pass, sizeof(cfg->ap_pass));
    if (plen >= 8) {
        memcpy(wc->ap.password, cfg->ap_pass, plen);
        wc->ap.authmode = WIFI_AUTH_WPA2_PSK;
    } else {
        wc->ap.authmode = WIFI_AUTH_OPEN;
    }
    wc->ap.pmf_cfg.required = false;
}

static bool same_ap(const wifi_config_t *a, const wifi_config_t *b)
{
    return a->ap.ssid_len == b->ap.ssid_len && !memcmp(a->ap.ssid, b->ap.ssid, a->ap.ssid_len) &&
           !strncmp((const char *)a->ap.password, (const char *)b->ap.password, sizeof(a->ap.password)) &&
           a->ap.channel == b->ap.channel && a->ap.authmode == b->ap.authmode;
}

static esp_err_t ap_start(const wifi_config_t *wc)
{
    wifi_config_t c = *wc;
    esp_err_t e = esp_wifi_set_config(WIFI_IF_AP, &c);
    if (e == ESP_OK) {
        e = esp_wifi_start();
    }
    if (e != ESP_OK) {
        return e;
    }
    s_started = true;
    s_applied = *wc;
    esp_wifi_set_ps(WIFI_PS_NONE);
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
    ESP_LOGI(TAG, "AP \"%s\" (%s) on channel %u, node at 192.168.4.1%s", s_ssid,
             wc->ap.authmode == WIFI_AUTH_OPEN ? "open" : "WPA2", wc->ap.channel,
             s_forced ? " (on for this boot: no other link)" : "");
    return ESP_OK;
}

esp_err_t net_ap_apply(void)
{
    if (!s_mu) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    node_settings_t cfg;
    settings_get(&cfg);
    wifi_config_t wc;
    build_config(&cfg, &wc);
    const bool want = cfg.ap_enabled || s_forced;
    esp_err_t e = ESP_OK;
    if (!want && s_started) {
        e = esp_wifi_stop();
        if (e == ESP_OK) {
            s_started = false;
            ESP_LOGI(TAG, "Wi-Fi AP off");
        }
    } else if (want && !s_started) {
        e = ap_start(&wc);
    } else if (want && !same_ap(&wc, &s_applied)) {
        // Stop, reconfigure, start: what happens to joined stations when a
        // running AP is reconfigured in place is undocumented.
        e = esp_wifi_stop();
        if (e == ESP_OK) {
            s_started = false;
            e = ap_start(&wc);
        }
    }
    xSemaphoreGive(s_mu);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "AP apply failed: %s", esp_err_to_name(e));
    }
    return e;
}

void net_ap_force_on(bool on)
{
    s_forced = on;
    net_ap_apply();
}

bool net_ap_forced(void)
{
    node_settings_t cfg;
    settings_get(&cfg);
    return s_forced && !cfg.ap_enabled && s_started;
}

uint8_t net_ap_channel(void)
{
    if (s_started) {
        return s_applied.ap.channel;
    }
    node_settings_t cfg;
    settings_get(&cfg);
    return (cfg.ap_channel >= 1 && cfg.ap_channel <= 11) ? cfg.ap_channel : CONFIG_FOXNODE_AP_CHANNEL;
}

esp_err_t net_new_password(char out[13])
{
    if (!s_up) {
        return ESP_ERR_INVALID_STATE; // esp_random() is a true RNG only with the radio on
    }
    battery_adc_lock();
    ui_wifi_gen_pass(out, UI_WIFI_PASS_LEN, esp_random);
    battery_adc_unlock();
    return ESP_OK;
}

esp_err_t net_start(uint16_t rtltcp_port, const char *frontend_name)
{
    node_settings_t cfg;
    settings_get(&cfg);
    s_mu = xSemaphoreCreateMutex();

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_t *ap = esp_netif_create_default_wifi_ap();

    wifi_init_config_t wcfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&wcfg));
    // Live AP changes must not also write Wi-Fi's own NVS copy (every flash
    // write stalls core 1); the settings blob is the only stored copy.
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL));

    esp_read_mac(s_mac, ESP_MAC_WIFI_SOFTAP);
    wifi_config_t wc;
    build_config(&cfg, &wc);
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_AP));
    // A stored configuration the driver refuses must never stop the boot
    // (that would be a boot loop with no way back but erasing flash): fall
    // back to the default channel and an open-or-default setup instead.
    esp_err_t e = esp_wifi_set_config(WIFI_IF_AP, &wc);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi refused the saved AP settings (%s): using channel %d", esp_err_to_name(e),
                 CONFIG_FOXNODE_AP_CHANNEL);
        wc.ap.channel = CONFIG_FOXNODE_AP_CHANNEL;
        esp_wifi_set_config(WIFI_IF_AP, &wc);
    }

    // No default route in DHCP offers: iOS then treats this network as
    // local-only and keeps cellular for SondeHub uploads and map tiles. The
    // options live in the DHCP server object and survive AP stop/start.
    esp_netif_dhcps_stop(ap);
    uint8_t offer_router = 0;
    esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS,
                           &offer_router, sizeof(offer_router));
    uint8_t offer_dns = 0;
    esp_netif_dhcps_option(ap, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &offer_dns,
                           sizeof(offer_dns));
    esp_netif_dhcps_start(ap);

    if (cfg.ap_enabled) {
        e = ap_start(&wc);
        if (e != ESP_OK) {
            ESP_LOGE(TAG, "AP start failed: %s", esp_err_to_name(e));
        }
    } else {
        ESP_LOGI(TAG, "Wi-Fi AP off (setting); \"%s\" configured", s_ssid);
    }

    start_mdns(rtltcp_port, frontend_name, s_mac);
    return ESP_OK;
}
