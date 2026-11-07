// SPDX-License-Identifier: MIT OR Apache-2.0
//
// SX127x front end: continuous FSK, raw demodulator decision on DIO2, each
// DIO2 edge timestamped with the core-1 cycle counter in an IRAM ISR.
#include <stdlib.h>

#include "board.h"
#include "clock.h"
#include "driver/gpio.h"
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "frontend.h"
#include "hal/gpio_ll.h"
#include "soc/gpio_struct.h"
#include "sx127x.h"

static const char *TAG = "fe_sx127x";

// 2048 edges: 165 ms of pure noise at 12.4k edges/s (the measured maximum,
// RxBw 12.5 kHz); a signal gives fewer. 16 KB of DRAM mattered on the
// classic ESP32 boards, which have no PSRAM.
#define EDGE_RING_SIZE 2048u

static DRAM_ATTR uint32_t s_edge_buf[EDGE_RING_SIZE];
static DRAM_ATTR fox_edge_ring_t s_ring;
static uint32_t s_freq = 403000000u;
static bool s_agc = true;
static uint8_t s_lna = 1;
static uint32_t s_rxbw = 12500;
static uint32_t s_bitrate = 9600;
static uint32_t s_last_agc_change;

// Six LNA steps, expressed as an rtl_tcp-style gain ladder (tenths of a dB,
// ascending): G6 (-48 dB) .. G1 (max).
static const int s_ladder[6] = {0, 120, 240, 360, 420, 480};

static void IRAM_ATTR dio2_isr(void *arg)
{
    (void)arg;
    const uint32_t t = clock_now32();
    const uint32_t lvl = (uint32_t)gpio_ll_get_level(&GPIO, PIN_DIO2);
    fox_edge_push(&s_ring, t, lvl);
}

static esp_err_t fe_init(void)
{
#if !BOARD_HAS_SX127X
    ESP_LOGE(TAG, "%s has no SX127x", BOARD_NAME);
    return ESP_ERR_NOT_SUPPORTED;
#else
    fox_edge_ring_init(&s_ring, s_edge_buf, EDGE_RING_SIZE);
    sx127x_pins_t pins = {.sck = PIN_SCK, .miso = PIN_MISO, .mosi = PIN_MOSI, .cs = PIN_CS,
                          .rst = PIN_RST};
    uint8_t ver = 0;
    esp_err_t err = sx127x_init(&pins, &ver);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SX127x not found on %s pins (version 0x%02x)", BOARD_NAME, ver);
        return err;
    }
    uint32_t lo, hi;
    sx127x_freq_range(&lo, &hi);
    if (s_freq < lo || s_freq > hi) {
        s_freq = 915000000u; // SX1272: no 400 MHz band; the engine retunes anyway
    }
    ESP_LOGI(TAG, "%s (version 0x%02x) on %s, DIO2 = GPIO%d, %lu-%lu MHz", sx127x_chip_name(), ver,
             BOARD_NAME, PIN_DIO2, (unsigned long)(lo / 1000000u), (unsigned long)(hi / 1000000u));
    err = sx127x_start_fsk_continuous_rx(s_freq, s_rxbw, s_bitrate);
    if (err != ESP_OK) {
        return err;
    }

    gpio_config_t io = {
        .pin_bit_mask = 1ULL << PIN_DIO2,
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_ANYEDGE,
    };
    ESP_ERROR_CHECK(gpio_config(&io));
    // Installed from the engine task, so the interrupt is allocated on core 1
    // and shares the cycle counter the engine reads.
    err = gpio_install_isr_service(ESP_INTR_FLAG_IRAM | ESP_INTR_FLAG_LEVEL3);
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    // Seed the ring with the current level so the engine starts in sync.
    fox_edge_push(&s_ring, clock_now32(), (uint32_t)gpio_get_level(PIN_DIO2));
    return gpio_isr_handler_add(PIN_DIO2, dio2_isr, NULL);
#endif
}

static esp_err_t fe_tune(uint32_t hz, bool big_hop)
{
    s_freq = hz;
    sx127x_set_frequency(hz, big_hop);
    return ESP_OK;
}

static uint8_t lna_for_tenth_db(int tenth_db)
{
    // Nearest ladder entry; ladder index 0 = G6 ... 5 = G1.
    int best = 0;
    for (int i = 1; i < 6; ++i) {
        if (abs(s_ladder[i] - tenth_db) < abs(s_ladder[best] - tenth_db)) {
            best = i;
        }
    }
    return (uint8_t)(6 - best);
}

static esp_err_t fe_set_gain(bool agc, int tenth_db)
{
    s_agc = agc;
    s_lna = agc ? 1 : lna_for_tenth_db(tenth_db);
    sx127x_set_lna(s_lna, false); // AGC is done in fe_read_rssi, see below
    return ESP_OK;
}

static esp_err_t fe_set_profile(const fe_profile_t *p)
{
    s_rxbw = sx127x_set_rxbw(p->rxbw_hz);
    s_bitrate = p->bitrate;
    sx127x_set_bitrate(p->bitrate);
    ESP_LOGI(TAG, "profile %s: RxBw %lu Hz, bitrate %lu", p->name, (unsigned long)s_rxbw,
             (unsigned long)s_bitrate);
    return ESP_OK;
}

static bool fe_read_rssi(float *dbm)
{
    *dbm = sx127x_rssi_dbm();
    // Simple software AGC: the chip's RSSI is referred to the antenna, so step
    // the LNA down only for strong signals (close to a launch site) and back
    // up when they fade. Changes are rate-limited to one per 250 ms.
    if (s_agc) {
        uint32_t now = clock_now32();
        if (now - s_last_agc_change > (uint32_t)(clock_tick_hz() / 4)) {
            uint8_t want = s_lna;
            if (*dbm > -45.f && s_lna < 6) {
                want = s_lna + 1;
            } else if (*dbm < -75.f && s_lna > 1) {
                want = s_lna - 1;
            }
            if (want != s_lna) {
                s_lna = want;
                sx127x_set_lna(s_lna, false);
                s_last_agc_change = now;
            }
        }
    }
    return true;
}

static fox_edge_ring_t *fe_edges(void)
{
    return &s_ring;
}

// One stats line every 10 s on the serial console (no USB network on the
// classic ESP32 boards, so this is the cable-only health check).
static void fe_poll(uint64_t now)
{
    static uint64_t next;
    static uint32_t head0, ovf0;
    const uint64_t period = clock_tick_hz() * 10u;
    if (next == 0) {
        next = now + period;
        head0 = s_ring.head;
        return;
    }
    if (now < next) {
        return;
    }
    next = now + period;
    const uint32_t head = s_ring.head, ovf = s_ring.overflows;
    ESP_LOGI(TAG, "%.4f MHz: %lu edges/s, %lu ring overflows, RSSI %.1f dBm, LNA G%u%s, opmode 0x%02x | "
                  "heap %u (min %u, largest %u)",
             s_freq / 1e6, (unsigned long)((head - head0) / 10u), (unsigned long)(ovf - ovf0),
             (double)sx127x_rssi_dbm(), s_lna, s_agc ? " (AGC)" : "", sx127x_read(0x01),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));
    head0 = head;
    ovf0 = ovf;
}

static void fe_range(uint32_t *lo_hz, uint32_t *hi_hz)
{
    sx127x_freq_range(lo_hz, hi_hz);
}

static const char *fe_chip(void)
{
    return sx127x_chip_name();
}

const frontend_t fe_sx127x = {
    .name = "sx1276",
    .description = "SX127x (SX1272/SX1276) continuous FSK, DIO2 resynthesis",
    .kind = FE_KIND_EDGES,
    .gain_count = 6,
    .gain_ladder = s_ladder,
    .init = fe_init,
    .tune = fe_tune,
    .set_gain = fe_set_gain,
    .set_profile = fe_set_profile,
    .read_rssi = fe_read_rssi,
    .poll = fe_poll,
    .range = fe_range,
    .chip = fe_chip,
    .edges = fe_edges,
};
