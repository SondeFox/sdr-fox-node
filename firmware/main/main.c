// SPDX-License-Identifier: MIT OR Apache-2.0
//
// SDR-FOX node: an ESP32 + LoRa-class radio as an rtl_tcp source over its own
// Wi-Fi access point. All demodulation and decoding stays on the client
// (SondeFox, SDR++, ...); the node only moves samples.
#include "engine.h"
#include "gnss.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "fox/rtltcp.h"
#include "http_ui.h"
#include "logbuf.h"
#include "memstat.h"
#include "net.h"
#include "pmu.h"
#include "net_usb.h"
#include "rtltcp_server.h"
#include "settings.h"
#include "sondehub.h"
#include "tracker.h"
#include "ui_task.h"

static const char *TAG = "main";

#if CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC
#include "mbedtls/platform.h"
// mbedTLS's memory: PSRAM for anything sizeable (TLS's record buffers are
// 17 KB and 4 KB, and internal RAM is short while the tracker runs), internal
// RAM for the small pieces and whenever PSRAM is missing or full. Wi-Fi's own
// key handling allocates through this too and must never be left with nothing.
static void *tls_calloc(size_t n, size_t size)
{
    const bool big = n * size >= 256;
    return heap_caps_calloc_prefer(n, size, 2, (big ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL) | MALLOC_CAP_8BIT,
                                   (big ? MALLOC_CAP_INTERNAL : MALLOC_CAP_SPIRAM) | MALLOC_CAP_8BIT);
}
#endif

void app_main(void)
{
    logbuf_init(); // first, so /api/log has the whole boot
#if CONFIG_MBEDTLS_CUSTOM_MEM_ALLOC
    mbedtls_platform_set_calloc_free(tls_calloc, heap_caps_free); // before anything uses mbedTLS (Wi-Fi does)
#endif
    memstat_mark("boot");
    ESP_ERROR_CHECK(settings_init());
    // T-Beam: the PMU switches the radio's rail; on before anything probes it.
    esp_err_t pmu = pmu_init();
    if (pmu != ESP_OK && pmu != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "PMU: %s", esp_err_to_name(pmu));
    }
    esp_err_t ui = ui_start(); // splash while the rest comes up
    if (ui != ESP_OK && ui != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "on-device UI not started: %s", esp_err_to_name(ui));
    }
    memstat_mark("display");
    node_settings_t cfg;
    settings_get(&cfg);
    static const char *fe_names[] = {"sx1276", "testgen-edges", "testgen-iq", "lr2021"};
    const char *fe = cfg.frontend < 4 ? fe_names[cfg.frontend] : "sx1276";

    ESP_ERROR_CHECK(net_start(FOX_RTLTCP_DEFAULT_PORT, fe)); // AP only if ap_enabled
    memstat_mark("wifi");
    esp_err_t usb = net_usb_start(); // after net_start: needs esp_netif and mDNS
    if (usb != ESP_OK && usb != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "USB network device not started: %s", esp_err_to_name(usb));
    }
    memstat_mark("usb");
    net_usb_status_t us;
    net_usb_get_status(&us);
    settings_set_link_state(us.compiled, us.enabled);
    // Never boot without a network link: with no USB network device this
    // boot (serial mode, the flashing boot, a failed start, or no USB OTG),
    // the AP runs even if its setting is off. Not saved.
    net_ap_force_on(!us.enabled);
    ESP_ERROR_CHECK(engine_start());
    memstat_mark("radio");
    esp_err_t trk = tracker_start(); // after the engine: needs its front end
    if (trk != ESP_OK && trk != ESP_ERR_NOT_SUPPORTED) {
        ESP_LOGW(TAG, "tracker not started: %s", esp_err_to_name(trk));
    }
    if (trk == ESP_OK) {
        esp_err_t gn = gnss_start(); // powered down until the uploader's settings ask for it
        if (gn != ESP_OK && gn != ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "GNSS reader not started: %s", esp_err_to_name(gn));
        }
        esp_err_t shub = sondehub_start(); // after the tracker: takes its frames
        if (shub != ESP_OK && shub != ESP_ERR_NOT_SUPPORTED) {
            ESP_LOGW(TAG, "SondeHub uploader not started: %s", esp_err_to_name(shub));
        }
    }
    memstat_mark("tracker");
    ESP_ERROR_CHECK(rtltcp_server_start(FOX_RTLTCP_DEFAULT_PORT));
    ESP_ERROR_CHECK(http_ui_start());
    ui_set_ready();
    memstat_mark("servers");
    if (net_ap_up() || !us.enabled) {
        ESP_LOGI(TAG, "SDR-FOX node up: join Wi-Fi \"%s\", rtl_tcp at 192.168.4.1:%u or %s.local, "
                      "web UI http://192.168.4.1/%s (free heap %u)",
                 net_ssid(), FOX_RTLTCP_DEFAULT_PORT, net_hostname(), us.enabled ? ", or 192.168.7.1 over USB" : "",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    } else {
        ESP_LOGI(TAG, "SDR-FOX node up: Wi-Fi off, rtl_tcp at 192.168.7.1:%u over USB or %s.local, "
                      "web UI http://192.168.7.1/ (free heap %u)",
                 FOX_RTLTCP_DEFAULT_PORT, net_hostname(), (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT));
    }
}
