// SPDX-License-Identifier: Apache-2.0
#include "indicators.h"

#include "app.h"
#include "board_x1.h"
#include "hw.h"
#include "log.h"

#define HOLD_OFF_MS 3000u
#define HOLD_BOOT_MS 10000u
#define BAT_PERIOD_MS 10000u

// Meshtastic's OCV_ARRAY for this board: 100 % ... 0 % in 10 % steps.
static const uint16_t s_ocv[11] = {4290, 4118, 4002, 3889, 3798, 3728, 3677, 3643, 3594, 3500, 3100};

static battery_t s_bat;
static uint32_t s_bat_ms;
static bool s_pressed;
static uint32_t s_press_ms;
static uint32_t s_losses_seen;
static uint32_t s_red_until;

static int8_t pct_for(uint16_t mv)
{
    if (mv >= s_ocv[0]) return 100;
    for (int i = 1; i < 11; ++i) {
        if (mv >= s_ocv[i]) {
            const int hi = s_ocv[i - 1], lo = s_ocv[i];
            return (int8_t)(100 - 10 * i + 10 * (mv - lo) / (hi - lo));
        }
    }
    return 0;
}

static void saadc_read(void)
{
    static volatile int16_t result;
    NRF_SAADC->ENABLE = SAADC_ENABLE_ENABLE_Enabled << SAADC_ENABLE_ENABLE_Pos;
    NRF_SAADC->RESOLUTION = SAADC_RESOLUTION_VAL_12bit;
    NRF_SAADC->OVERSAMPLE = SAADC_OVERSAMPLE_OVERSAMPLE_Over8x;
    NRF_SAADC->CH[0].PSELN = SAADC_CH_PSELN_PSELN_NC;
    NRF_SAADC->CH[0].PSELP = BAT_AIN;
    // Internal 0.6 V reference with gain 1/5: 0-3.0 V full scale (Meshtastic AREF 3.0).
    NRF_SAADC->CH[0].CONFIG = (SAADC_CH_CONFIG_GAIN_Gain1_5 << SAADC_CH_CONFIG_GAIN_Pos) |
                              (SAADC_CH_CONFIG_REFSEL_Internal << SAADC_CH_CONFIG_REFSEL_Pos) |
                              (SAADC_CH_CONFIG_TACQ_40us << SAADC_CH_CONFIG_TACQ_Pos) |
                              (SAADC_CH_CONFIG_BURST_Enabled << SAADC_CH_CONFIG_BURST_Pos);
    NRF_SAADC->RESULT.PTR = (uint32_t)&result;
    NRF_SAADC->RESULT.MAXCNT = 1;
    NRF_SAADC->EVENTS_STARTED = 0;
    NRF_SAADC->TASKS_START = 1;
    uint32_t t0 = hw_us();
    while (!NRF_SAADC->EVENTS_STARTED && hw_us() - t0 < 1000) {
    }
    NRF_SAADC->EVENTS_END = 0;
    NRF_SAADC->TASKS_SAMPLE = 1;
    t0 = hw_us();
    while (!NRF_SAADC->EVENTS_END && hw_us() - t0 < 2000) {
    }
    const bool ok = NRF_SAADC->EVENTS_END != 0;
    NRF_SAADC->EVENTS_STOPPED = 0;
    NRF_SAADC->TASKS_STOP = 1;
    t0 = hw_us();
    while (!NRF_SAADC->EVENTS_STOPPED && hw_us() - t0 < 1000) {
    }
    NRF_SAADC->ENABLE = 0;
    if (!ok) {
        return;
    }
    const int raw = result < 0 ? 0 : result;
    s_bat.mv = (uint16_t)((float)raw * 3000.f / 4096.f * BAT_MULTIPLIER);
    s_bat.valid = s_bat.mv > 2500 && s_bat.mv < 4600;
    s_bat.pct = s_bat.valid ? pct_for(s_bat.mv) : -1;
    s_bat.usb_power = gpio_get(PIN_EXT_PWR);
    s_bat.charging = s_bat.usb_power && !gpio_get(PIN_CHRG_STA);
}

void indicators_init(void)
{
    gpio_out(PIN_LED_RED, false);
    gpio_out(PIN_LED_GREEN, false);
    gpio_out(PIN_LED_BLUE, false);
    gpio_in(PIN_BUTTON, GPIO_PIN_CNF_PULL_Pulldown);
    gpio_in(PIN_EXT_PWR, GPIO_PIN_CNF_PULL_Disabled);
    gpio_in(PIN_CHRG_STA, GPIO_PIN_CNF_PULL_Pullup);
    gpio_out(PIN_BAT_ADC_EN, true);
    // Offset calibration once.
    NRF_SAADC->ENABLE = SAADC_ENABLE_ENABLE_Enabled << SAADC_ENABLE_ENABLE_Pos;
    NRF_SAADC->EVENTS_CALIBRATEDONE = 0;
    NRF_SAADC->TASKS_CALIBRATEOFFSET = 1;
    const uint32_t t0 = hw_us();
    while (!NRF_SAADC->EVENTS_CALIBRATEDONE && hw_us() - t0 < 10000) {
    }
    NRF_SAADC->ENABLE = 0;
    s_bat.pct = -1;
    saadc_read();
    s_bat_ms = hw_ms();
}

void indicators_poll(bool usb_mounted, bool usb_suspended, bool client, bool radio_ok, uint32_t losses)
{
    const uint32_t now = hw_ms();
    // Button: hold 3 s, release -> power off; hold 10 s, release -> UF2 bootloader.
    const bool down = gpio_get(PIN_BUTTON);
    if (down && !s_pressed) {
        s_pressed = true;
        s_press_ms = now;
    } else if (!down && s_pressed) {
        s_pressed = false;
        if (now - s_press_ms >= HOLD_BOOT_MS) {
            log_printf("button: restart into the bootloader");
            app_request_restart(BOOT_MAGIC_UF2, 100);
        } else if (now - s_press_ms >= HOLD_OFF_MS) {
            log_printf("button: power off");
            app_request_power_off(100);
        }
    }
    if (s_pressed && now - s_press_ms >= HOLD_OFF_MS) {
        const bool boot = now - s_press_ms >= HOLD_BOOT_MS;
        gpio_set(PIN_LED_RED, true);
        gpio_set(PIN_LED_GREEN, boot);
        gpio_set(PIN_LED_BLUE, boot);
        return;
    }
    if (losses != s_losses_seen) {
        s_losses_seen = losses;
        s_red_until = now + 100;
    }
    bool blue;
    if (!usb_mounted) {
        blue = (now % 2000) < 100; // short blink every 2 s: waiting for a host
    } else if (usb_suspended) {
        blue = (now % 500) < 50;
    } else {
        blue = true;
    }
    gpio_set(PIN_LED_BLUE, blue);
    gpio_set(PIN_LED_GREEN, client);
    gpio_set(PIN_LED_RED, !radio_ok || (int32_t)(s_red_until - now) > 0);
    if (now - s_bat_ms >= BAT_PERIOD_MS) {
        s_bat_ms = now;
        saadc_read();
    }
}

void indicators_battery(battery_t *b)
{
    *b = s_bat;
}
