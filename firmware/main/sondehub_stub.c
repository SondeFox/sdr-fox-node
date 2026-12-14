// SPDX-License-Identifier: Apache-2.0
//
// SondeHub upload, built without SondeFox's uploader library (sondehub.h).
#include <stdio.h>
#include <string.h>

#include "sondehub.h"
#include "sondehub_record.h"

bool sondehub_built(void) { return false; }
bool sondehub_running(void) { return false; }
esp_err_t sondehub_start(void) { return ESP_ERR_NOT_SUPPORTED; }
void sondehub_get_config(sondehub_config_t *out) { memset(out, 0, sizeof(*out)); }
esp_err_t sondehub_edit(sondehub_config_t *cfg, const char *key, const char *value)
{
    (void)cfg;
    (void)key;
    (void)value;
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t sondehub_commit(const sondehub_config_t *cfg)
{
    (void)cfg;
    return ESP_ERR_NOT_SUPPORTED;
}
size_t sondehub_json(char *out, size_t cap)
{
    const int n = snprintf(out, cap, "{\"built\":false}");
    return n < 0 ? 0 : (size_t)n < cap ? (size_t)n : cap - 1;
}
size_t sondehub_last_batch(int api, char *out, size_t cap)
{
    (void)api;
    if (cap) {
        out[0] = 0;
    }
    return 0;
}
esp_err_t sondehub_test_clock(int64_t utc_ms)
{
    (void)utc_ms;
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t sondehub_selftest(char *tsv, size_t len, char *report, size_t cap)
{
    (void)tsv;
    (void)len;
    (void)report;
    (void)cap;
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t sondehub_link_test(void) { return ESP_ERR_NOT_SUPPORTED; }
void sondehub_status(sondehub_status_t *out) { memset(out, 0, sizeof(*out)); }

size_t sondehub_record_json(char *out, size_t cap)
{
    return cap ? (size_t)snprintf(out, cap, "{\"built\":false}") : 0;
}
esp_err_t sondehub_record_set(const char *key, const char *value)
{
    (void)key;
    (void)value;
    return ESP_ERR_NOT_SUPPORTED;
}
esp_err_t sondehub_record_export(const char *key, char **out, size_t *len)
{
    (void)key;
    *out = NULL;
    *len = 0;
    return ESP_ERR_NOT_SUPPORTED;
}
