// SPDX-License-Identifier: MIT OR Apache-2.0
//
// Battery sense. W12 (hardware facts from the Meshtastic meshnology-w12
// variant and schematic W12-MB-V0.2): GPIO1 = ADC1_CH0 behind a 390k/100k
// divider (x4.9), switched in by GPIO2 driven high. T3 v1.6: GPIO35 = ADC1_CH7
// behind 100k/100k. T-Beam: read from the PMU. See docs/UI.md §3.
#include "battery.h"

#include "board.h"
#include "esp_log.h"

#if BOARD_HAS_BATTERY && BOARD_HAS_PMU // T-Beam: the AXP2101/AXP192 measures the cell

#include "pmu.h"

static int s_last = -1;
static bool s_charging;

esp_err_t battery_init(void)
{
    return pmu_kind() == PMU_NONE ? ESP_ERR_NOT_FOUND : ESP_OK;
}

bool battery_read(int *mv)
{
    if (!pmu_battery_mv(mv)) {
        s_last = -1;
        s_charging = false;
        return false;
    }
    s_last = *mv;
    s_charging = pmu_charging(); // sampled with the voltage, every 10 s
    return true;
}

bool battery_last(int *mv)
{
    if (s_last < 0) {
        return false;
    }
    *mv = s_last;
    return true;
}

bool battery_calibrated(void) { return true; } // the PMU's own ADC

bool battery_charging(void)
{
    return s_charging;
}
void battery_adc_lock(void) {}                 // no ESP32 ADC involved
void battery_adc_unlock(void) {}

#elif BOARD_HAS_BATTERY

#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

static const char *TAG = "battery";

// A full cell (4.3 V) behind the divider: W12 x4.9 gives 0.88 V (2.5 dB,
// up to ~1 V); T3 x2 gives 2.15 V, which needs 12 dB (up to ~2.45 V).
#if BAT_MULT_X1000 > 0 && 4300 * 1000 / BAT_MULT_X1000 > 1000
#define ATTEN ADC_ATTEN_DB_12
#else
#define ATTEN ADC_ATTEN_DB_2_5
#endif

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static SemaphoreHandle_t s_mu;
static float s_mv;   // smoothed, < 0 = none yet
static bool s_have;

esp_err_t battery_init(void)
{
    s_mu = xSemaphoreCreateMutex();
#if BAT_EN_PIN >= 0
    gpio_set_level(BAT_EN_PIN, BAT_EN_ON);
    gpio_config_t io = {.pin_bit_mask = 1ull << BAT_EN_PIN, .mode = GPIO_MODE_OUTPUT};
    gpio_config(&io);
    gpio_set_level(BAT_EN_PIN, BAT_EN_ON); // left on: ~9 uA through the divider
#endif
    adc_oneshot_unit_init_cfg_t uc = {.unit_id = ADC_UNIT_1};
    esp_err_t e = adc_oneshot_new_unit(&uc, &s_adc);
    if (e != ESP_OK) {
        s_adc = NULL;
        return e;
    }
    adc_oneshot_chan_cfg_t cc = {.atten = ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT};
    e = adc_oneshot_config_channel(s_adc, (adc_channel_t)BAT_ADC_CHANNEL, &cc);
    if (e != ESP_OK) {
        return e;
    }
#if ADC_CALI_SCHEME_CURVE_FITTING_SUPPORTED
    adc_cali_curve_fitting_config_t kc = {
        .unit_id = ADC_UNIT_1, .chan = (adc_channel_t)BAT_ADC_CHANNEL, .atten = ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT};
    if (adc_cali_create_scheme_curve_fitting(&kc, &s_cali) != ESP_OK) {
        s_cali = NULL;
    }
#elif ADC_CALI_SCHEME_LINE_FITTING_SUPPORTED // classic ESP32
    adc_cali_line_fitting_config_t lc = {
        .unit_id = ADC_UNIT_1, .atten = ATTEN, .bitwidth = ADC_BITWIDTH_DEFAULT};
    if (adc_cali_create_scheme_line_fitting(&lc, &s_cali) != ESP_OK) {
        s_cali = NULL;
    }
#endif
    if (!s_cali) {
        ESP_LOGW(TAG, "no ADC calibration in eFuse: battery readings are approximate");
    }
    vTaskDelay(pdMS_TO_TICKS(50)); // divider switch settles before the first read
    return ESP_OK;
}

bool battery_read(int *mv)
{
    if (!s_adc) {
        return false;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    int sum = 0, n = 0;
    for (int i = 0; i < 32; ++i) {
        int raw = 0, v = 0;
        if (adc_oneshot_read(s_adc, (adc_channel_t)BAT_ADC_CHANNEL, &raw) != ESP_OK) {
            continue;
        }
        if (!s_cali || adc_cali_raw_to_voltage(s_cali, raw, &v) != ESP_OK) {
            v = raw * 1100 / 4095; // uncalibrated 2.5 dB full scale
        }
        sum += v;
        ++n;
    }
    xSemaphoreGive(s_mu);
    if (!n) {
        return false;
    }
    const float cell = (float)sum / (float)n * (float)BAT_MULT_X1000 / 1000.f;
    s_mv = s_have ? s_mv + 0.25f * (cell - s_mv) : cell;
    s_have = true;
    *mv = (int)(s_mv + 0.5f);
    return true;
}

bool battery_last(int *mv)
{
    if (!s_have) {
        return false;
    }
    *mv = (int)(s_mv + 0.5f);
    return true;
}

bool battery_calibrated(void)
{
    return s_cali != NULL;
}

bool battery_charging(void) { return false; } // only the voltage is known (> 4.2 V: ui_batt_pct)

void battery_adc_lock(void)
{
    if (s_mu) {
        xSemaphoreTake(s_mu, portMAX_DELAY);
    }
}

void battery_adc_unlock(void)
{
    if (s_mu) {
        xSemaphoreGive(s_mu);
    }
}

#else // no battery input on this board

esp_err_t battery_init(void) { return ESP_ERR_NOT_SUPPORTED; }
bool battery_read(int *mv) { (void)mv; return false; }
bool battery_last(int *mv) { (void)mv; return false; }
bool battery_calibrated(void) { return false; }
bool battery_charging(void) { return false; }
void battery_adc_lock(void) {}
void battery_adc_unlock(void) {}

#endif
