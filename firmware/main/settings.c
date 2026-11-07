// SPDX-License-Identifier: MIT OR Apache-2.0
#include "settings.h"

#include "board.h"

#include <stddef.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "sdkconfig.h"

static const char *TAG = "settings";

static node_settings_t s_cur;
static node_settings_t s_boot;
static SemaphoreHandle_t s_mu;
static bool s_otg, s_usb_net_now;

static void defaults(node_settings_t *s)
{
    memset(s, 0, sizeof(*s));
    s->version = SETTINGS_VERSION;
    s->frontend = BOARD_DEFAULT_FRONTEND;
    s->listen_mode = LISTEN_FOLLOW;
    s->profile = 0;
    s->afc = 1;
    s->noise = 6;
    s->iq_shift = 255; // automatic digital gain
    s->usb_mode = USB_MODE_NETWORK;
    s->ap_enabled = 1;
    s->screen_off = 6; // 60 s
    s->lr_gain_step = 12; // fixed gain beats the chip AGC on weak signals
    s->ap_channel = CONFIG_FOXNODE_AP_CHANNEL;
    s->fixed_hz = 403000000u;
    strncpy(s->ap_pass, CONFIG_FOXNODE_AP_PASSWORD, sizeof(s->ap_pass) - 1);
}

// A stored value outside its range (an older firmware, a bit flip) would make
// settings_validate() refuse every later edit, Recovery included: put each
// such field back to its default when loading.
static void sanitise(node_settings_t *s)
{
    node_settings_t d;
    defaults(&d);
    if (s->frontend > FRONTEND_LR2021) s->frontend = d.frontend;
    if (s->listen_mode > LISTEN_SCAN) s->listen_mode = d.listen_mode;
    if (s->afc > 1) s->afc = d.afc;
    if (s->invert > 1) s->invert = d.invert;
    if (s->noise > 40) s->noise = d.noise;
    if (s->iq_shift > 12 && s->iq_shift != 255) s->iq_shift = d.iq_shift;
    if (s->ap_channel < 1 || s->ap_channel > 11) s->ap_channel = d.ap_channel;
    if (s->lr_gain_step > 13) s->lr_gain_step = d.lr_gain_step;
    if (s->usb_mode > USB_MODE_SERIAL) s->usb_mode = d.usb_mode;
    if (s->ap_enabled > 1) s->ap_enabled = 1;
    s->ap_ssid[sizeof(s->ap_ssid) - 1] = '\0';
    s->ap_pass[sizeof(s->ap_pass) - 1] = '\0';
    const size_t lp = strlen(s->ap_pass);
    if ((lp > 0 && lp < 8) || lp > 63) {
        memcpy(s->ap_pass, d.ap_pass, sizeof(s->ap_pass));
    }
    for (const char *c = s->ap_ssid; *c; ++c) {
        if (*c < 0x20 || *c > 0x7e) {
            memset(s->ap_ssid, 0, sizeof(s->ap_ssid));
            break;
        }
    }
    for (const char *c = s->ap_pass; *c; ++c) {
        if (*c < 0x20 || *c > 0x7e) {
            memcpy(s->ap_pass, d.ap_pass, sizeof(s->ap_pass));
            break;
        }
    }
    // The link rule as stored: with no OTG information yet, never boot with
    // the AP off and USB serial (main.c forces the AP on anyway).
    if (!s->ap_enabled && s->usb_mode != USB_MODE_NETWORK) {
        s->ap_enabled = 1;
    }
}

esp_err_t settings_init(void)
{
    s_mu = xSemaphoreCreateMutex();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        err = nvs_flash_init();
    }
    if (err != ESP_OK) {
        return err;
    }
    defaults(&s_cur);
    nvs_handle_t h;
    if (nvs_open("foxnode", NVS_READONLY, &h) == ESP_OK) {
        node_settings_t tmp;
        size_t len = sizeof(tmp);
        uint32_t was = 0;
        const bool got = nvs_get_blob(h, "cfg", &tmp, &len) == ESP_OK;
        if (got) {
            was = tmp.version;
        }
        if (got && len == sizeof(tmp) && settings_migrate(&tmp, len, CONFIG_FOXNODE_AP_CHANNEL)) {
            sanitise(&tmp);
            s_cur = tmp;
            // A migrated blob is not written back here: the next commit stores v7.
            if (was == SETTINGS_VERSION) {
                ESP_LOGI(TAG, "loaded settings");
            } else {
                ESP_LOGI(TAG, "loaded settings (v%lu, migrated to v%u)", (unsigned long)was, SETTINGS_VERSION);
            }
        } else {
            ESP_LOGI(TAG, "using defaults");
        }
        nvs_close(h);
    }
    s_boot = s_cur;
    return ESP_OK;
}

void settings_get(node_settings_t *out)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    *out = s_cur;
    xSemaphoreGive(s_mu);
}

void settings_boot(node_settings_t *out)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    *out = s_boot;
    xSemaphoreGive(s_mu);
}

void settings_set_link_state(bool otg, bool usb_net_now)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    s_otg = otg;
    s_usb_net_now = usb_net_now;
    xSemaphoreGive(s_mu);
}

uint32_t settings_pending_restart(void)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    const uint32_t m = settings_pending_mask(&s_cur, &s_boot);
    xSemaphoreGive(s_mu);
    return m;
}

// Bytes after a string's terminator are not settings: clear them so equal
// settings compare (and store) equal.
static void normalise(node_settings_t *s)
{
    s->ap_ssid[sizeof(s->ap_ssid) - 1] = '\0';
    s->ap_pass[sizeof(s->ap_pass) - 1] = '\0';
    const size_t ls = strlen(s->ap_ssid), lp = strlen(s->ap_pass);
    memset(s->ap_ssid + ls, 0, sizeof(s->ap_ssid) - ls);
    memset(s->ap_pass + lp, 0, sizeof(s->ap_pass) - lp);
    s->version = SETTINGS_VERSION;
}

static bool same(const node_settings_t *a, const node_settings_t *b)
{
    // Up to the end of the last field: the tail padding is not compared.
    return !memcmp(a, b, offsetof(node_settings_t, ap_pass) + sizeof(a->ap_pass));
}

esp_err_t settings_update(settings_edit_fn fn, void *ctx, node_settings_t *before, node_settings_t *after)
{
    xSemaphoreTake(s_mu, portMAX_DELAY);
    node_settings_t old = s_cur, next = s_cur;
    if (fn) {
        fn(&next, ctx);
    }
    normalise(&next);
    esp_err_t err = ESP_OK;
    switch (settings_validate(&next, &old, s_otg, s_usb_net_now)) {
    case SETTINGS_OK:
        break;
    case SETTINGS_BAD_RANGE:
        err = ESP_ERR_INVALID_ARG;
        break;
    case SETTINGS_NO_LINK:
        err = ESP_ERR_INVALID_STATE;
        break;
    }
    if (err == ESP_OK && !same(&next, &old)) {
        // Hold the lock across the NVS write and adopt the new values only
        // once they are committed: RAM never runs ahead of flash.
        nvs_handle_t h;
        err = nvs_open("foxnode", NVS_READWRITE, &h);
        if (err == ESP_OK) {
            err = nvs_set_blob(h, "cfg", &next, sizeof(next));
            if (err == ESP_OK) {
                err = nvs_commit(h);
            }
            nvs_close(h);
        }
        if (err == ESP_OK) {
            s_cur = next;
        } else {
            ESP_LOGW(TAG, "settings not saved: %s", esp_err_to_name(err));
        }
    }
    if (before) {
        *before = old;
    }
    if (after) {
        *after = err == ESP_OK ? next : old;
    }
    xSemaphoreGive(s_mu);
    return err;
}

static void replace_all(node_settings_t *s, void *ctx)
{
    *s = *(const node_settings_t *)ctx;
}

esp_err_t settings_put(const node_settings_t *in)
{
    return settings_update(replace_all, (void *)in, NULL, NULL);
}

esp_err_t settings_flag_set(const char *key, bool on)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open("foxnode", NVS_READWRITE, &h);
    if (err != ESP_OK) {
        return err;
    }
    if (on) {
        err = nvs_set_u8(h, key, 1);
    } else {
        err = nvs_erase_key(h, key);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    }
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

bool settings_flag_take(const char *key)
{
    nvs_handle_t h;
    if (nvs_open("foxnode", NVS_READWRITE, &h) != ESP_OK) {
        return false;
    }
    uint8_t v = 0;
    const bool set = nvs_get_u8(h, key, &v) == ESP_OK && v;
    if (set) {
        esp_err_t err = nvs_erase_key(h, key);
        if (err == ESP_OK) {
            err = nvs_commit(h);
        }
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "could not clear flag %s: %s", key, esp_err_to_name(err));
        }
    }
    nvs_close(h);
    return set;
}
