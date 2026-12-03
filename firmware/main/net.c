// SPDX-License-Identifier: MIT OR Apache-2.0
#include "net.h"

#include <stdio.h>
#include <string.h>
#include <sys/time.h>

#include "battery.h"
#include "esp_heap_caps.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/def.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mdns.h"
#include "nvs.h"
#include "rtltcp_server.h"
#include "sdkconfig.h"
#include "settings.h"
#include "ui_wifi.h"

#if CONFIG_FOXNODE_UPLINK
#include "esp_netif_sntp.h"
#define UPLINK 1
#else
#define UPLINK 0
#endif

static const char *TAG = "net";

static void uplink_load(void);

static char s_ssid[33];
static char s_host[32];
static volatile uint8_t s_stations;
static volatile bool s_up;      // WIFI_EVENT_AP_START seen, no AP_STOP since
static wifi_mode_t s_mode = WIFI_MODE_NULL; // mode Wi-Fi was started in; NULL: stopped
static bool s_forced;
static wifi_config_t s_applied; // configuration the running AP uses
static uint8_t s_mac[6];
static SemaphoreHandle_t s_mu;

#define AP_IN(mode) ((mode) == WIFI_MODE_AP || (mode) == WIFI_MODE_APSTA)
#define STA_IN(mode) ((mode) == WIFI_MODE_STA || (mode) == WIFI_MODE_APSTA)

// ---- uplink: the node as a client of another Wi-Fi network (net.h) ----
//
// Its settings are their own NVS blob: node_settings_t is shared with ports
// that have no Wi-Fi and must not grow.
#define UPLINK_VERSION 1
typedef struct {
    uint32_t version;
    net_uplink_config_t c;
} uplink_blob_t;

static net_uplink_config_t s_ul;        // saved settings
static volatile bool s_clock_set;       // the system clock has been set
static volatile uint8_t s_clock_src;    // NET_CLOCK_*: by what
#if UPLINK
static esp_netif_t *s_sta_netif;
static wifi_config_t s_sta_applied;     // station configuration in use
static volatile bool s_sta_want;        // Wi-Fi was started with the station in it (set before the start)
static volatile bool s_sta_assoc, s_sta_ip, s_sta_conflict;
static volatile bool s_sta_deferred;    // the last attempt was put off for a Wi-Fi SDR client
static volatile bool s_sta_leaving;     // the node itself is leaving the network (its addresses conflict)
static volatile uint8_t s_sta_reason, s_sta_channel;
static volatile uint16_t s_sta_fails;
static volatile int64_t s_sta_retry_at; // esp_timer time of the next attempt; 0: none armed
static char s_sta_ipstr[16];
static char s_sta_ifname[8];
static esp_timer_handle_t s_sta_timer;
static bool s_sntp_started;
#endif

const char *net_ssid(void) { return s_ssid; }
const char *net_hostname(void) { return s_host; }
uint8_t net_station_count(void) { return s_stations; }
bool net_ap_up(void) { return s_up; }

#if UPLINK
static void sta_retry_in(uint32_t ms);
#endif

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
#if UPLINK
    else if (id == WIFI_EVENT_STA_START) {
        sta_retry_in(0);
    } else if (id == WIFI_EVENT_STA_CONNECTED) {
        wifi_event_sta_connected_t *e = data;
        s_sta_conflict = false; // judged again by the address this association gets
        s_sta_assoc = true;
        s_sta_channel = e->channel;
    } else if (id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *e = data;
        const bool was_up = s_sta_ip;
        s_sta_assoc = false;
        s_sta_ip = false;
        s_sta_deferred = false;
        if (s_sta_leaving) {
            // We left it ourselves: its addresses are the node's own. It may
            // have been renumbered by the time this looks again.
            s_sta_leaving = false;
            sta_retry_in(300000);
            return;
        }
        s_sta_conflict = false; // any other end is an ordinary failure, with its own reason
        s_sta_reason = e->reason;
        if (s_sta_fails < UINT16_MAX) {
            s_sta_fails++;
        }
        if (was_up) {
            ESP_LOGW(TAG, "uplink lost (reason %u)", e->reason);
        }
        // One attempt per timer shot, further and further apart: a connect
        // scans every channel, and the access point is off its own channel
        // meanwhile. Wrong-password reasons start a minute out.
        static const uint16_t wait_s[] = {1, 5, 10, 20, 40, 80, 160, 300};
        const unsigned n = s_sta_fails ? s_sta_fails - 1u : 0u;
        uint32_t s = wait_s[n < 8 ? n : 7];
        const bool auth = e->reason == WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT || e->reason == WIFI_REASON_AUTH_FAIL ||
                          e->reason == WIFI_REASON_HANDSHAKE_TIMEOUT;
        if (auth && s < 60) {
            s = 60;
        }
        sta_retry_in(s * 1000u);
    }
#endif
}

#if UPLINK
static void on_ip(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == IP_EVENT_STA_GOT_IP) {
        const ip_event_got_ip_t *e = data;
        const uint32_t ip = ntohl(e->ip_info.ip.addr), mask = ntohl(e->ip_info.netmask.addr);
        snprintf(s_sta_ipstr, sizeof(s_sta_ipstr), IPSTR, IP2STR(&e->ip_info.ip));
        // An upstream network numbered like one of the node's own two (or
        // containing one of them) would make every route ambiguous, and would
        // put an address of the node's own ranges on the uplink: leave it.
        const bool overlap = (ip & 0xFFFFFF00u) == 0xC0A80400u || (ip & 0xFFFFFF00u) == 0xC0A80700u ||
                             ((ip ^ 0xC0A80401u) & mask) == 0 || ((ip ^ 0xC0A80701u) & mask) == 0;
        if (overlap) {
            s_sta_conflict = true;
            s_sta_ip = false;
            ESP_LOGW(TAG, "uplink address %s overlaps the node's own networks: leaving that network", s_sta_ipstr);
            s_sta_leaving = true;
            if (esp_wifi_disconnect() != ESP_OK) {
                s_sta_leaving = false; // no event will follow
            }
            return;
        }
        s_sta_conflict = false;
        s_sta_fails = 0;
        s_sta_retry_at = 0;
        if (esp_netif_get_netif_impl_name(s_sta_netif, s_sta_ifname) != ESP_OK) {
            s_sta_ifname[0] = 0;
        }
        s_sta_ip = true;
        ESP_LOGI(TAG, "uplink up: %s", s_sta_ipstr);
        if (!s_sntp_started) {
            s_sntp_started = esp_netif_sntp_start() == ESP_OK;
        }
    } else if (id == IP_EVENT_STA_LOST_IP) {
        s_sta_ip = false;
    }
}

static void on_time(struct timeval *tv)
{
    (void)tv;
    s_clock_src = NET_CLOCK_SNTP;
    s_clock_set = true; // lwIP has just called settimeofday()
}

// esp_timer task. The station may be gone, or connected, by the time this runs.
static void sta_timer_cb(void *arg)
{
    s_sta_retry_at = 0;
    if (!s_sta_want || s_sta_assoc) {
        return;
    }
    // A connect attempt scans, which takes the radio off the access point's
    // channel: not while a client is streaming over Wi-Fi. (The tracker has
    // nothing to upload while a client has the radio anyway.)
    rtltcp_stats_t st;
    rtltcp_server_stats(&st);
    if (st.connected && st.link == RTLTCP_LINK_WIFI) {
        s_sta_deferred = true;
        sta_retry_in(10000);
        return;
    }
    s_sta_deferred = false;
    if (esp_wifi_connect() != ESP_OK) {
        sta_retry_in(5000); // refused (still busy with the last one): no event will follow
    }
}

static void sta_retry_in(uint32_t ms)
{
    if (!s_sta_timer) {
        return;
    }
    esp_timer_stop(s_sta_timer);
    s_sta_retry_at = esp_timer_get_time() + (int64_t)ms * 1000;
    esp_timer_start_once(s_sta_timer, (uint64_t)ms * 1000u + 1000u);
}
#endif

#if CONFIG_MDNS_MEMORY_CUSTOM_IMPL
// mDNS's memory and its task's stack (sdkconfig.defaults.esp32s3): PSRAM
// where the board has some, internal RAM where it has not. The component's
// own PSRAM setting has no such fallback.
#define MDNS_CAPS 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT
void *mdns_mem_malloc(size_t size) { return heap_caps_malloc_prefer(size, MDNS_CAPS); }
void *mdns_mem_calloc(size_t num, size_t size) { return heap_caps_calloc_prefer(num, size, MDNS_CAPS); }
void mdns_mem_free(void *ptr) { heap_caps_free(ptr); }
char *mdns_mem_strndup(const char *s, size_t n)
{
    if (!s) {
        return NULL;
    }
    const size_t len = strnlen(s, n);
    char *d = heap_caps_malloc_prefer(len + 1, MDNS_CAPS);
    if (d) {
        memcpy(d, s, len);
        d[len] = 0;
    }
    return d;
}
char *mdns_mem_strdup(const char *s) { return mdns_mem_strndup(s, (size_t)-1); }
void *mdns_mem_task_malloc(size_t size) { return heap_caps_malloc_prefer(size, MDNS_CAPS); }
void mdns_mem_task_free(void *ptr) { heap_caps_free(ptr); }
#endif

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

// Station configuration from the saved uplink settings.
static void build_sta(wifi_config_t *sc)
{
    memset(sc, 0, sizeof(*sc));
    memcpy(sc->sta.ssid, s_ul.ssid, strnlen(s_ul.ssid, sizeof(sc->sta.ssid)));
    memcpy(sc->sta.password, s_ul.pass, strnlen(s_ul.pass, sizeof(sc->sta.password) - 1));
    sc->sta.scan_method = WIFI_ALL_CHANNEL_SCAN; // the strongest of several access points with the name
    sc->sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
    sc->sta.pmf_cfg.capable = true;
}

#if UPLINK
static bool same_sta(const wifi_config_t *a, const wifi_config_t *b)
{
    return !memcmp(a->sta.ssid, b->sta.ssid, sizeof(a->sta.ssid)) &&
           !memcmp(a->sta.password, b->sta.password, sizeof(a->sta.password));
}
#endif

// (Re)start Wi-Fi in `mode` from stopped: the access point, the station, or both.
static esp_err_t wifi_begin(wifi_mode_t mode, const wifi_config_t *wc, const wifi_config_t *sc)
{
    esp_err_t e = esp_wifi_set_mode(mode);
    if (e == ESP_OK && AP_IN(mode)) {
        wifi_config_t c = *wc;
        e = esp_wifi_set_config(WIFI_IF_AP, &c);
    }
#if UPLINK
    if (e == ESP_OK && STA_IN(mode)) {
        wifi_config_t c = *sc;
        e = esp_wifi_set_config(WIFI_IF_STA, &c);
        s_sta_applied = *sc;
        s_sta_fails = 0;
        s_sta_reason = 0;
        s_sta_conflict = false;
        s_sta_leaving = false;
    }
    // Before the start: its WIFI_EVENT_STA_START arms the first attempt, and
    // the timer may fire before this function gets the CPU back.
    s_sta_want = e == ESP_OK && STA_IN(mode);
#endif
    if (e == ESP_OK) {
        e = esp_wifi_start();
    }
    if (e != ESP_OK) {
#if UPLINK
        s_sta_want = false;
#endif
        return e;
    }
    s_mode = mode;
    esp_wifi_set_ps(WIFI_PS_NONE);
    if (AP_IN(mode)) {
        s_applied = *wc;
        esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
        ESP_LOGI(TAG, "AP \"%s\" (%s) on channel %u, node at 192.168.4.1%s%s", s_ssid,
                 wc->ap.authmode == WIFI_AUTH_OPEN ? "open" : "WPA2", wc->ap.channel,
                 s_forced ? " (on for this boot: no other link)" : "",
                 STA_IN(mode) ? "; the channel follows the uplink's once that connects" : "");
    }
    if (STA_IN(mode)) {
        ESP_LOGI(TAG, "uplink: joining \"%s\"", s_ul.ssid);
    }
    return ESP_OK;
}

static esp_err_t wifi_end(void)
{
    const esp_err_t e = esp_wifi_stop();
    if (e == ESP_OK) {
        s_mode = WIFI_MODE_NULL;
#if UPLINK
        s_sta_want = false;
        esp_timer_stop(s_sta_timer);
        s_sta_retry_at = 0;
        s_sta_assoc = s_sta_ip = s_sta_deferred = s_sta_leaving = false;
#endif
    }
    return e;
}

esp_err_t net_ap_apply(void)
{
    if (!s_mu) {
        return ESP_ERR_INVALID_STATE;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    node_settings_t cfg;
    settings_get(&cfg);
    wifi_config_t wc, sc;
    build_config(&cfg, &wc);
    build_sta(&sc);
    const bool ap = cfg.ap_enabled || s_forced;
    const bool sta = UPLINK && s_ul.enabled && s_ul.ssid[0];
    const wifi_mode_t mode = ap && sta ? WIFI_MODE_APSTA : ap ? WIFI_MODE_AP : sta ? WIFI_MODE_STA : WIFI_MODE_NULL;
    esp_err_t e = ESP_OK;
    if (mode == WIFI_MODE_NULL) {
        if (s_mode != WIFI_MODE_NULL) {
            e = wifi_end();
            if (e == ESP_OK) {
                ESP_LOGI(TAG, "Wi-Fi off");
            }
        }
    } else if (s_mode != mode || (AP_IN(mode) && !same_ap(&wc, &s_applied))) {
        // Stop, reconfigure, start: what happens to joined stations when a
        // running AP is reconfigured in place is undocumented.
        if (s_mode != WIFI_MODE_NULL) {
            e = wifi_end();
        }
        if (e == ESP_OK) {
            e = wifi_begin(mode, &wc, &sc);
        }
    }
#if UPLINK
    else if (STA_IN(mode) && !same_sta(&sc, &s_sta_applied)) {
        // Another network or password: the access point stays as it is.
        esp_wifi_disconnect();
        e = esp_wifi_set_config(WIFI_IF_STA, &sc);
        s_sta_applied = sc;
        s_sta_fails = 0;
        s_sta_reason = 0;
        s_sta_conflict = false;
        s_sta_deferred = false;
        s_sta_leaving = false;
        sta_retry_in(500);
    }
#endif
    xSemaphoreGive(s_mu);
    if (e != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi apply failed: %s", esp_err_to_name(e));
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
    return s_forced && !cfg.ap_enabled && AP_IN(s_mode);
}

uint8_t net_ap_channel(void)
{
#if UPLINK
    if (AP_IN(s_mode) && s_sta_assoc && s_sta_channel) {
        return s_sta_channel; // the access point shares the uplink's channel
    }
#endif
    if (AP_IN(s_mode)) {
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
    uplink_load();
#if UPLINK
    s_sta_netif = esp_netif_create_default_wifi_sta();
    esp_netif_set_hostname(s_sta_netif, CONFIG_FOXNODE_HOSTNAME);
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, on_ip, NULL));
    const esp_timer_create_args_t ta = {.callback = sta_timer_cb, .name = "uplink"};
    ESP_ERROR_CHECK(esp_timer_create(&ta, &s_sta_timer));
    // The clock: asked for once the uplink has an address (on_ip).
    esp_sntp_config_t sntp = ESP_NETIF_SNTP_DEFAULT_CONFIG("pool.ntp.org");
    sntp.start = false;
    sntp.sync_cb = on_time;
    esp_netif_sntp_init(&sntp);
#endif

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

    if (!cfg.ap_enabled) {
        ESP_LOGI(TAG, "Wi-Fi AP off (setting); \"%s\" configured", s_ssid);
    }
    net_ap_apply(); // starts what the settings ask for: the AP, the uplink, both or neither

    start_mdns(rtltcp_port, frontend_name, s_mac);
    return ESP_OK;
}

// ------------------------------------------------------------------ uplink

static bool uplink_valid(const net_uplink_config_t *c)
{
    if (c->enabled > 1 || c->ssid[sizeof(c->ssid) - 1] || c->pass[sizeof(c->pass) - 1]) {
        return false;
    }
    for (const char *p = c->ssid; *p; ++p) {
        if ((unsigned char)*p < 0x20 || *p == 0x7f) {
            return false; // bytes above 0x7f pass: network names may be UTF-8
        }
    }
    const size_t n = strlen(c->pass);
    if (n && (n < 8 || n > 63)) {
        return false;
    }
    for (const char *p = c->pass; *p; ++p) {
        if (*p < 0x20 || *p > 0x7e) {
            return false;
        }
    }
    return true;
}

static void uplink_load(void)
{
    memset(&s_ul, 0, sizeof(s_ul));
#if UPLINK
    nvs_handle_t h;
    if (nvs_open("foxnode", NVS_READONLY, &h) != ESP_OK) {
        return;
    }
    uplink_blob_t b;
    size_t len = sizeof(b);
    if (nvs_get_blob(h, "sta", &b, &len) == ESP_OK && len == sizeof(b) && b.version == UPLINK_VERSION &&
        uplink_valid(&b.c)) {
        s_ul = b.c;
    }
    nvs_close(h);
#endif
}

bool net_uplink_built(void) { return UPLINK; }

void net_uplink_get(net_uplink_config_t *out)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    *out = s_ul;
    xSemaphoreGive(s_mu);
}

esp_err_t net_uplink_set(const net_uplink_config_t *in)
{
    if (!UPLINK) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    uplink_blob_t b;
    memset(&b, 0, sizeof(b)); // whole-struct compare and a stable blob: no stray bytes after the strings
    b.version = UPLINK_VERSION;
    b.c.enabled = in->enabled;
    snprintf(b.c.ssid, sizeof(b.c.ssid), "%s", in->ssid);
    snprintf(b.c.pass, sizeof(b.c.pass), "%s", in->pass);
    if (!uplink_valid(in) || (b.c.enabled && !b.c.ssid[0])) {
        return ESP_ERR_INVALID_ARG;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    const bool changed = memcmp(&s_ul, &b.c, sizeof(s_ul)) != 0;
    xSemaphoreGive(s_mu);
    if (!changed) {
        return ESP_OK;
    }
    nvs_handle_t h;
    esp_err_t e = nvs_open("foxnode", NVS_READWRITE, &h);
    if (e == ESP_OK) {
        e = nvs_set_blob(h, "sta", &b, sizeof(b));
        if (e == ESP_OK) {
            e = nvs_commit(h);
        }
        nvs_close(h);
    }
    if (e != ESP_OK) {
        return e;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    s_ul = b.c;
    xSemaphoreGive(s_mu);
    ESP_LOGI(TAG, "uplink %s, network \"%s\"", b.c.enabled ? "on" : "off", b.c.ssid);
    return ESP_OK;
}

void net_uplink_status(net_uplink_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->built = UPLINK;
    out->rssi = -128;
    out->clock_set = s_clock_set;
    snprintf(out->state, sizeof(out->state), "off");
#if UPLINK
    xSemaphoreTake(s_mu, portMAX_DELAY);
    out->enabled = s_ul.enabled;
    out->pass_set = s_ul.pass[0] != 0;
    snprintf(out->ssid, sizeof(out->ssid), "%s", s_ul.ssid);
    xSemaphoreGive(s_mu);
    out->connected = s_sta_assoc;
    out->has_ip = s_sta_ip;
    out->last_reason = s_sta_reason;
    out->fails = s_sta_fails;
    out->channel = s_sta_assoc ? s_sta_channel : 0;
    const int64_t at = s_sta_retry_at, now = esp_timer_get_time();
    out->retry_in_s = at > now ? (uint32_t)((at - now + 999999) / 1000000) : 0;
    if (STA_IN(s_mode)) {
        if (s_sta_ip) {
            snprintf(out->state, sizeof(out->state), "up");
            snprintf(out->ip, sizeof(out->ip), "%s", s_sta_ipstr);
            wifi_ap_record_t ap;
            if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
                out->rssi = ap.rssi;
            }
        } else if (s_sta_conflict) {
            snprintf(out->state, sizeof(out->state), "address-conflict");
        } else if (s_sta_assoc) {
            snprintf(out->state, sizeof(out->state), "no-address");
        } else if (s_sta_deferred) {
            snprintf(out->state, sizeof(out->state), "deferred");
        } else {
            snprintf(out->state, sizeof(out->state), out->retry_in_s > 1 ? "waiting" : "connecting");
        }
    } else if (out->enabled) {
        snprintf(out->state, sizeof(out->state), "no-network-name");
    }
#endif
}

bool net_uplink_active(void) { return STA_IN(s_mode); }

bool net_uplink_up(void)
{
#if UPLINK
    return STA_IN(s_mode) && s_sta_ip;
#else
    return false;
#endif
}

const char *net_uplink_ifname(void)
{
#if UPLINK
    return net_uplink_up() && s_sta_ifname[0] ? s_sta_ifname : NULL;
#else
    return NULL;
#endif
}

bool net_local_is_own(uint32_t ip)
{
    // Exactly the node's two addresses, not their ranges: an uplink network
    // may be numbered like either of them.
    return ip == 0xC0A80401u || ip == 0xC0A80701u;
}

int64_t net_clock_ms(void)
{
    if (!s_clock_set) {
        return 0;
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (int64_t)tv.tv_sec * 1000 + tv.tv_usec / 1000;
}

static void clock_set(int64_t ms, uint8_t src)
{
    const struct timeval tv = {.tv_sec = (time_t)(ms / 1000), .tv_usec = (suseconds_t)(ms % 1000) * 1000};
    settimeofday(&tv, NULL);
    s_clock_src = src;
    s_clock_set = true;
}

void net_clock_set_for_test(int64_t ms) { clock_set(ms, NET_CLOCK_TEST); }

void net_clock_set_from_gnss(int64_t ms)
{
    // A time server, once heard, is the better clock: an NMEA sentence
    // arrives some tenths of a second after the moment it names.
    if (s_clock_src != NET_CLOCK_SNTP && ms > 1704067200000ll) {
        clock_set(ms, NET_CLOCK_GNSS);
    }
}

uint8_t net_clock_source(void) { return s_clock_set ? s_clock_src : NET_CLOCK_NONE; }
