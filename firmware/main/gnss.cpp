// SPDX-License-Identifier: MIT OR Apache-2.0
//
// GNSS reader (gnss.h): one UART, SondeFox's NMEA parser (libsonde_app), and
// the module's power pins. Built only for boards with BOARD_HAS_GNSS.
//
// Pins, levels and the reset time for the Meshnology W12's L76K header are
// from the Meshtastic variant for that board (hardware facts only; board.h).
#include "gnss.h"

#include <math.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "sonde_app/nmea.h"

extern "C" {
#include "board.h"
#include "net.h"
}

#if BOARD_HAS_GNSS

namespace nmea = sonde_app::nmea;

namespace {

const char *TAG = "gnss";
constexpr uart_port_t kUart = UART_NUM_1;
constexpr int64_t kSilentUs = 5 * 1000000ll; // no sentence for this long: nothing is talking
constexpr int64_t kClockEveryUs = 30 * 1000000ll;

SemaphoreHandle_t s_mu;
volatile bool s_want;   // gnss_set_enabled
bool s_on;              // powered (reader task)
gnss_status_t s_st;     // s_mu
int64_t s_last_sentence_us, s_last_position_us; // s_mu

void power(bool on)
{
#ifdef GNSS_PIN_EN
    gpio_set_level((gpio_num_t)GNSS_PIN_EN, on ? GNSS_EN_ACTIVE : !GNSS_EN_ACTIVE);
#endif
#ifdef GNSS_PIN_WAKE
    gpio_set_level((gpio_num_t)GNSS_PIN_WAKE, on ? 1 : 0); // high holds the module awake
#endif
#ifdef GNSS_PIN_RESET
    if (on) {
        // Out of whatever state the last power-down left it in.
        gpio_set_level((gpio_num_t)GNSS_PIN_RESET, GNSS_RESET_ACTIVE);
        vTaskDelay(pdMS_TO_TICKS(150));
        gpio_set_level((gpio_num_t)GNSS_PIN_RESET, !GNSS_RESET_ACTIVE);
    }
#endif
}

void reader(void *arg)
{
    (void)arg;
    static nmea::Parser parser;
    uint8_t buf[128];
    uint32_t seq = 0;
    int64_t clock_at = 0, prev_utc = 0;
    for (;;) {
        if (s_want != s_on) {
            s_on = s_want;
            power(s_on);
            parser.reset();
            uart_flush_input(kUart);
            seq = 0;
            xSemaphoreTake(s_mu, portMAX_DELAY);
            s_last_sentence_us = s_last_position_us = 0;
            xSemaphoreGive(s_mu);
            ESP_LOGI(TAG, "GNSS %s", s_on ? "on" : "off");
        }
        if (!s_on) {
            vTaskDelay(pdMS_TO_TICKS(200));
            continue;
        }
        const int n = uart_read_bytes(kUart, buf, sizeof(buf), pdMS_TO_TICKS(100));
        const uint32_t before = parser.stats().sentences;
        if (n > 0) {
            parser.feed(buf, (size_t)n);
        }
        const int64_t now = esp_timer_get_time();
        const nmea::Fix &f = parser.fix();
        const bool sentence = parser.stats().sentences != before;
        xSemaphoreTake(s_mu, portMAX_DELAY);
        if (sentence) {
            s_last_sentence_us = now;
        }
        if (f.position_seq != seq) {
            seq = f.position_seq;
            s_last_position_us = now;
        }
        const bool seen = s_last_sentence_us && now - s_last_sentence_us < kSilentUs;
        if (!seen && f.valid) {
            parser.invalidate(); // the module went quiet: its last fix is history
        }
        s_st.enabled = true;
        s_st.seen = seen;
        s_st.valid = seen && f.valid;
        s_st.lat = f.lat_deg;
        s_st.lon = f.lon_deg;
        s_st.alt_msl = f.alt_msl_m;
        s_st.sats = f.sats_used;
        s_st.hdop = f.hdop;
        s_st.utc_ms = f.utc_ms;
        s_st.sentences = parser.stats().sentences;
        s_st.checksum_errors = parser.stats().checksum_errors;
        xSemaphoreGive(s_mu);
        // The time, for a node with no time server in reach: from a sentence
        // that just arrived and carries a date, while the receiver has a fix
        // (its clock is the satellites', not its own free-running one). Only
        // from the read that brought it: the time it names is a second old by
        // the next sentence, and older still after a gap in the stream.
        const bool fresh = f.utc_ms != prev_utc; // this read brought the sentence that carries date and time
        prev_utc = f.utc_ms;
        if (fresh && f.valid && f.utc_ms > 0 && now - clock_at > kClockEveryUs) {
            clock_at = now;
            net_clock_set_from_gnss(f.utc_ms);
        }
    }
}

} // namespace

extern "C" bool gnss_built(void) { return true; }

extern "C" esp_err_t gnss_start(void)
{
    s_mu = xSemaphoreCreateMutex();
    memset(&s_st, 0, sizeof(s_st));
    s_st.built = true;
    s_st.alt_msl = NAN;
    s_st.hdop = NAN;
    uint64_t outs = 0;
#ifdef GNSS_PIN_EN
    outs |= 1ull << GNSS_PIN_EN;
#endif
#ifdef GNSS_PIN_WAKE
    outs |= 1ull << GNSS_PIN_WAKE;
#endif
#ifdef GNSS_PIN_RESET
    outs |= 1ull << GNSS_PIN_RESET;
#endif
    if (outs) {
        gpio_config_t io = {};
        io.pin_bit_mask = outs;
        io.mode = GPIO_MODE_OUTPUT;
        gpio_config(&io);
    }
#ifdef GNSS_PIN_RESET
    gpio_set_level((gpio_num_t)GNSS_PIN_RESET, !GNSS_RESET_ACTIVE);
#endif
    power(false);
    uart_config_t uc = {};
    uc.baud_rate = GNSS_BAUD;
    uc.data_bits = UART_DATA_8_BITS;
    uc.parity = UART_PARITY_DISABLE;
    uc.stop_bits = UART_STOP_BITS_1;
    uc.flow_ctrl = UART_HW_FLOWCTRL_DISABLE;
    uc.source_clk = UART_SCLK_DEFAULT;
    esp_err_t e = uart_driver_install(kUart, 1024, 0, 0, nullptr, 0);
    if (e == ESP_OK) {
        e = uart_param_config(kUart, &uc);
    }
    if (e == ESP_OK) {
#ifdef GNSS_PIN_TX
        const int tx = GNSS_PIN_TX;
#else
        const int tx = UART_PIN_NO_CHANGE;
#endif
        e = uart_set_pin(kUart, tx, GNSS_PIN_RX, UART_PIN_NO_CHANGE, UART_PIN_NO_CHANGE);
    }
    if (e != ESP_OK || !s_mu) {
        ESP_LOGW(TAG, "GNSS UART not set up: %s", esp_err_to_name(e));
        return e != ESP_OK ? e : ESP_ERR_NO_MEM;
    }
    // The stack from PSRAM when the board has some (the reader does nothing
    // with flash); internal RAM is what such a board is short of.
    const bool psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM) > 64 * 1024;
    if (xTaskCreatePinnedToCoreWithCaps(reader, "gnss", 4096, nullptr, 2, nullptr, 0,
                                        (psram ? MALLOC_CAP_SPIRAM : MALLOC_CAP_INTERNAL) | MALLOC_CAP_8BIT) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

extern "C" void gnss_set_enabled(bool on) { s_want = on; }

extern "C" void gnss_status(gnss_status_t *out)
{
    if (!s_mu) {
        memset(out, 0, sizeof(*out));
        out->built = true;
        out->alt_msl = NAN;
        out->hdop = NAN;
        out->fix_age_ms = -1;
        return;
    }
    xSemaphoreTake(s_mu, portMAX_DELAY);
    *out = s_st;
    out->enabled = s_want;
    if (!s_want) {
        out->seen = out->valid = false;
    }
    out->fix_age_ms = s_last_position_us ? (esp_timer_get_time() - s_last_position_us) / 1000 : -1;
    xSemaphoreGive(s_mu);
}

extern "C" bool gnss_fix(double *lat, double *lon, double *alt_msl, int64_t *age_ms)
{
    gnss_status_t st;
    gnss_status(&st);
    if (!st.enabled || st.fix_age_ms < 0 || !isfinite(st.lat) || !isfinite(st.lon)) {
        return false;
    }
    *lat = st.lat;
    *lon = st.lon;
    *alt_msl = st.alt_msl;
    *age_ms = st.fix_age_ms;
    return true;
}

#endif // BOARD_HAS_GNSS
